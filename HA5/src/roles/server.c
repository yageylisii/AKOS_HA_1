#define _POSIX_C_SOURCE 200809L

#include "roles/server.h"
#include "asserts.h"
#include "components/model.h"
#include "net/protocol.h"
#include "net/udp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

/*
сервер через poll() одновременно ждёт регистрации, команд с клавиатуры
и сообщений от всех клиентов. Такт модели — конечный автомат, который
продвигается по мере прихода ответов участников, поэтому сервер никогда
не блокируется на одном клиенте и в любой момент принимает наблюдателей
*/

enum {
    MAX_OBSERVERS = 32,
    PARTICIPANT_SLOTS = 1 + STATION_COUNT + MAX_CABINS,
    MAX_CLIENTS = PARTICIPANT_SLOTS + MAX_OBSERVERS,
    REPLY_TIMEOUT_SECONDS = 5,
    SLOT_OPERATOR = 0,
    SLOT_FIRST_STATION = 1,
    SLOT_FIRST_CABIN = 1 + STATION_COUNT
};

typedef struct Client {
    struct sockaddr_in address;
    uint32_t session;    // ноль означает свободную запись
    int role;
    int index;
    char peer[64];
    double last_seen;    // момент последней датаграммы клиента
    bool confirmed;      // получено подтверждение завершения
} Client;

typedef struct Server {
    Model model;         // последнее подтверждённое состояние
    EventLog group;      // события текущей модельной секунды от всех участников
    Model incoming;      // модель, пришедшая от участника, до проверки
    Assembly reply;      // собираем только ответ текущего участника
    unsigned char step[MODEL_WIRE_CAPACITY];
    size_t step_size;
    uint32_t step_id;      // общий счётчик запросов ко всем участникам
    uint32_t broadcast_id; // номер сообщения для наблюдателей
    double retry_at;       // время следующей отправки при потере фрагментов

    int listen_fd;
    int out_fd;          // вывод журнала, обычно STDOUT_FILENO
    int file_fd;         // копия журнала в файле или -1
    bool stdin_open;     // клавиатура ещё не закрыта
    bool role_only;      // без интегрированного журнала в базовом режиме

    Client clients[MAX_CLIENTS];
    int slots[PARTICIPANT_SLOTS]; // номер записи клиента в каждом месте участника или -1
    int slot_count;               // оператор, станции и кабины текущей модели
    int observer_count;
    int observer_seq;             // сквозная нумерация наблюдателей

    bool started;        // все участники хотя бы раз собрались, модель запущена
    bool tick_active;    // такт начат, ждём ответов участников
    int step_slot;       // чей ответ ожидается в текущем такте
    double step_deadline;
    double next_tick_at; // момент начала следующего такта с учётом задержки отображения
    bool paused;         // нет одного из участников, о паузе уже сообщено
    bool stop_requested; // команда остановки с клавиатуры
    bool finished;
} Server;

// модель с журналом занимает около 80 КБ, поэтому сервер статический, а не на стеке
static Server g_server;

static volatile sig_atomic_t g_stop_signal = 0;

static void handle_stop_signal(int number)
{
    (void)number;
    g_stop_signal = 1;
}

// сигнал SIGINT (Ctrl+C) и SIGTERM переводят сервер в штатное завершение с эвакуацией
static void install_server_signals(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_stop_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0; // без SA_RESTART: poll() прервётся и флаг будет замечен сразу
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    // запись в закрытый клиентом сокет не должна убивать сервер
    struct sigaction ignore;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, NULL);
}

// служебные сообщения сервера: подключения, паузы. Отличаются от журнала модели префиксом
static void server_say(Server *server, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static void server_say(Server *server, const char *format, ...)
{
    char text[LOG_EVENT_SIZE];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);

    char line[LOG_EVENT_SIZE + 32];
    int length = snprintf(line, sizeof(line), "[сеть] %s\n", text);
    if (length > 0) {
        size_t size = (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1;
        log_write(server->out_fd, line, size);
        log_write(server->file_fd, line, size);
    }
}

static int slot_of(int role, int index)
{
    switch (role) {
        case ROLE_OPERATOR:
            return SLOT_OPERATOR;
        case ROLE_STATION:
            return SLOT_FIRST_STATION + index;
        case ROLE_CABIN:
            return SLOT_FIRST_CABIN + index;
        default:
            return -1;
    }
}

static void slot_title(int slot, char *buffer, size_t capacity)
{
    if (slot == SLOT_OPERATOR) {
        role_title(ROLE_OPERATOR, 0, buffer, capacity);
    } else if (slot < SLOT_FIRST_CABIN) {
        role_title(ROLE_STATION, slot - SLOT_FIRST_STATION, buffer, capacity);
    } else {
        role_title(ROLE_CABIN, slot - SLOT_FIRST_CABIN, buffer, capacity);
    }
}

static void client_title(const Client *client, char *buffer, size_t capacity)
{
    if (client->role < 0) {
        snprintf(buffer, capacity, "клиент %s", client->peer);
        return;
    }
    role_title(client->role, client->index, buffer, capacity);
}

static bool all_participants_present(const Server *server)
{
    for (int slot = 0; slot < server->slot_count; ++slot) {
        if (server->slots[slot] < 0) {
            return false;
        }
    }
    return true;
}

static int present_in_range(const Server *server, int first, int count)
{
    int present = 0;
    for (int slot = first; slot < first + count; ++slot) {
        if (server->slots[slot] >= 0) {
            ++present;
        }
    }
    return present;
}

static void send_message(Server *server, Client *client, uint32_t type,
                         uint32_t sequence, const void *data, size_t size)
{
    udp_send(server->listen_fd, &client->address, client->session, type, sequence, data, size);
}

// потеря сообщения у наблюдателя не должна останавливать движение
static void send_to_observers(Server *server, uint32_t type, const void *data, size_t length)
{
    ++server->broadcast_id;
    for (int index = 0; index < MAX_CLIENTS; ++index) {
        Client *client = &server->clients[index];
        if (client->session && client->role == ROLE_OBSERVER) {
            send_message(server, client, type, server->broadcast_id, data, length);
        }
    }
}

static void notify_observers(Server *server, const char *format, ...)
    __attribute__((format(printf, 2, 3)));

static void notify_observers(Server *server, const char *format, ...)
{
    char text[LOG_EVENT_SIZE];
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    send_to_observers(server, MSG_NOTICE, text, strlen(text));
}

// наблюдателю достаточно готовой таблицы без внутренних массивов модели
static void send_state(Server *server, Client *client)
{
    char board[8192];
    if (model_board_text(&server->model, board, sizeof(board)) == SUCCESS) {
        send_message(server, client, MSG_STATE, ++server->broadcast_id, board, strlen(board));
    }
}

static void report_registration_progress(Server *server)
{
    server_say(server, "ожидание участников: оператор %d/1, станции %d/%d, кабины %d/%d",
               present_in_range(server, SLOT_OPERATOR, 1),
               present_in_range(server, SLOT_FIRST_STATION, STATION_COUNT), STATION_COUNT,
               present_in_range(server, SLOT_FIRST_CABIN, server->model.cabin_count),
               server->model.cabin_count);
}

// события, записанные в журнал модели, переносятся в группу текущей секунды
static void absorb_model_log(Server *server)
{
    log_merge(&server->group, &server->model.log);
    log_init(&server->model.log);
}

/*
вывод группы событий: на консоль сервера, в файл журнала и всем наблюдателям
вместе со снимком состояния. Задержка отображения не выполняется сном:
сервер просто откладывает следующий такт и всё это время продолжает
обслуживать подключения
*/
static void publish_group(Server *server)
{
    if (!server->group.has_events) {
        server->next_tick_at = now_seconds();
        return;
    }
    send_to_observers(server, MSG_EVENTS, server->group.buffer, server->group.length);
    for (int index = 0; index < MAX_CLIENTS; ++index) {
        Client *client = &server->clients[index];
        if (client->session && client->role == ROLE_OBSERVER) {
            send_state(server, client);
        }
    }
    log_flush(&server->group, server->role_only ? -1 : server->out_fd,
              server->role_only ? -1 : server->file_fd, 0);
    server->next_tick_at = now_seconds() + server->model.settings.display_delay_ms / 1000.0;
}

static void drop_client(Server *server, int index, const char *reason)
{
    Client *client = &server->clients[index];
    char title[64];
    client_title(client, title, sizeof(title));
    server_say(server, "отключение — %s: %s", title, reason);

    if (client->role == ROLE_OBSERVER) {
        --server->observer_count;
    } else if (client->role >= 0) {
        int slot = slot_of(client->role, client->index);
        if (slot >= 0 && server->slots[slot] == index) {
            server->slots[slot] = -1;
        }
        if (!server->finished) {
            notify_observers(server, "⚠️  отключение — %s (%s)", title, reason);
        }
    }
    *client = (Client){0};
}

// повторяем тот же запрос с тем же номером до получения полного ответа
static void send_step(Server *server, Client *client)
{
    send_message(server, client, MSG_STEP, server->step_id, server->step, server->step_size);
    server->retry_at = now_seconds() + 0.15;
}

// при потере связи оставляем время и последнюю принятую модель без изменений
static void dispatch_step(Server *server)
{
    int client_index = server->slots[server->step_slot];
    if (client_index < 0) {
        if (!server->paused) {
            char title[64];
            slot_title(server->step_slot, title, sizeof(title));
            server->paused = true;
            server_say(server, "⏸ моделирование приостановлено: нет связи с участником «%s», "
                       "ожидается переподключение", title);
            notify_observers(server, "⏸ моделирование приостановлено: ждём, когда снова "
                             "вернётся участник «%s»", title);
        }
        return;
    }

    if (server->paused) {
        server->paused = false;
        server_say(server, "▶ все участники на месте, моделирование продолжается");
        notify_observers(server, "▶ все участники на месте, моделирование продолжается");
    }

    Client *client = &server->clients[client_index];
    log_init(&server->model.log);
    server->step_deadline = now_seconds() + REPLY_TIMEOUT_SECONDS;
    ++server->step_id;
    if (model_to_wire(&server->model, server->step, sizeof(server->step),
                      &server->step_size) != SUCCESS) {
        server->stop_requested = true;
        return;
    }
    send_step(server, client);
}

static void begin_tick(Server *server)
{
    if (!server->started) {
        server->started = true;
        server->model.status = SERVICE_RUNNING;
        server_say(server, "все участники подключены, моделирование начинается");
        notify_observers(server, "▶ все участники подключены, моделирование начинается");
        log_event(&server->model.log, server->model.current_time,
                  "🧢 Начало работы канатной дороги");
        absorb_model_log(server);
    }
    server->tick_active = true;
    server->step_slot = 0;
    dispatch_step(server);
}

// адрес, порт и номер сеанса вместе определяют отправителя
static Client *find_client(Server *server, const struct sockaddr_in *peer, uint32_t session)
{
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        Client *client = &server->clients[i];
        if (client->session == session && udp_same_peer(&client->address, peer)) {
            return client;
        }
    }
    return NULL;
}

// завершение работы: итоги на консоль и в файл, всем клиентам — MSG_SHUTDOWN
static void finish_server(Server *server, const char *reason)
{
    char report[1024];
    if (model_report_text(&server->model, report, sizeof(report)) != SUCCESS) {
        snprintf(report, sizeof(report), "\n");
    }
    if (!server->role_only) {
        log_write(server->out_fd, report, strlen(report));
        log_write(server->file_fd, report, strlen(report));
    }

    char message[1400];
    snprintf(message, sizeof(message), "%s\n%s", reason, server->role_only ? "" : report);
    server->finished = true;
    int pending = 0;
    for (int index = 0; index < MAX_CLIENTS; ++index) {
        Client *client = &server->clients[index];
        if (client->session) {
            ++pending;
            if (client->role == ROLE_OBSERVER) {
                send_state(server, client);
            }
        }
    }

    // ждём подтверждения ограниченное время, даже если кто-то уже выключен
    int total = pending;
    double deadline = now_seconds() + 1.0;
    double retry = 0;
    while (pending && now_seconds() < deadline) {
        if (now_seconds() >= retry) {
            for (int i = 0; i < MAX_CLIENTS; ++i) {
                Client *client = &server->clients[i];
                if (client->session && !client->confirmed) {
                    send_message(server, client, MSG_SHUTDOWN, 1, message, strlen(message));
                }
            }
            retry = now_seconds() + 0.1;
        }
        struct pollfd socket = {server->listen_fd, POLLIN, 0};
        if (poll(&socket, 1, 50) > 0) {
            struct sockaddr_in peer;
            Packet packet;
            if (udp_receive(socket.fd, &peer, &packet) && packet.type == MSG_ACK) {
                Client *client = find_client(server, &peer, packet.session);
                if (client && !client->confirmed) {
                    client->confirmed = true;
                    --pending;
                }
            }
        }
    }
    server_say(server, "сервер завершает работу, подтверждений: %d/%d", total - pending, total);
}

// аварийная остановка по Ctrl+C или по команде с клавиатуры
static void stop_with_evacuation(Server *server, const char *why)
{
    Model *model = &server->model;
    model->interrupted = true;
    if (model->status != SERVICE_FINISHED) {
        log_event(&model->log, model->current_time,
                  "🛑 %s, выполняется аварийная эвакуация", why);
        model_evacuate(model);
    }
    absorb_model_log(server);
    publish_group(server);
    finish_server(server, "🛑 Работа канатной дороги прервана на сервере");
}

// окончание такта: то же, что делал ведущий процесс HA3 после барьера
static void finish_tick(Server *server)
{
    Model *model = &server->model;
    server->tick_active = false;

    if (!model_check_invariants(model)) {
        log_event(&model->log, model->current_time,
                  "🛑 Нарушен инвариант модели: %s", model->invariant_message);
    }

    const char *reason = "✅ Работа канатной дороги завершена штатно";
    if (model->invariant_failed) {
        reason = "🛑 Работа завершена аварийно: нарушен инвариант";
        model_evacuate(model);
    } else if (model_is_complete(model)) {
        log_event(&model->log, model->current_time,
                  "💵 Все принятые пассажиры доставлены, кабины на стоянке");
        model->status = SERVICE_FINISHED;
    } else if (model->current_time > model->settings.work_time + MAX_DRAIN_TIME) {
        reason = "🛑 Эвакуация по истечении времени работы";
        // защита от бесконечного ожидания при необычном сочетании остановок
        log_event(&model->log, model->current_time,
                  "🛑 Превышено предельное время завершения работы");
        model_evacuate(model);
    }

    absorb_model_log(server);
    publish_group(server);

    if (model->status == SERVICE_FINISHED) {
        finish_server(server, reason);
        return;
    }
    ++model->current_time;
}

/*
участник вернул модель после своего шага. Время и настройки ведёт только
сервер, поэтому эти поля берутся из серверной копии: участник не может
их изменить даже по ошибке
*/
static void accept_step_result(Server *server, int client_index, size_t length)
{
    if (model_from_wire(&server->incoming, server->reply.data, length) != SUCCESS) {
        drop_client(server, client_index, "прислал повреждённую модель");
        dispatch_step(server);
        return;
    }
    server->incoming.current_time = server->model.current_time;
    server->incoming.settings = server->model.settings;
    server->incoming.cabin_count = server->model.cabin_count;

    server->model = server->incoming;
    absorb_model_log(server);

    ++server->step_slot;
    if (server->step_slot < server->slot_count) {
        dispatch_step(server);
    } else {
        finish_tick(server);
    }
}

static void welcome_client(Server *server, Client *client)
{
    WelcomeBody welcome = welcome_make(client->role, client->index, server->model.cabin_count,
                                       server->model.settings.seed);
    send_message(server, client, MSG_WELCOME, 0, &welcome, sizeof(welcome));
}

static void reject_client(Server *server, Client *client, const char *reason)
{
    send_message(server, client, MSG_REJECT, 0, reason, strlen(reason));
    client->session = 0;
}

// выделяем место только после получения приветствия
static void handle_hello(Server *server, const struct sockaddr_in *peer, const Packet *packet)
{
    if (packet->total != sizeof(HelloBody)) {
        return;
    }
    Client entry = {.address = *peer, .session = packet->session, .last_seen = now_seconds()};
    int client_index = 0;
    while (client_index < MAX_CLIENTS && server->clients[client_index].session) {
        ++client_index;
    }
    if (client_index == MAX_CLIENTS) {
        reject_client(server, &entry, "нет свободных мест");
        return;
    }
    Client *client = &server->clients[client_index];
    *client = entry;
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &peer->sin_addr, ip, sizeof(ip));
    snprintf(client->peer, sizeof(client->peer), "%s:%u", ip, (unsigned)ntohs(peer->sin_port));
    int role, index;
    if (hello_parse(packet->data, packet->total, &role, &index) != SUCCESS ||
        index < -1 || index >= MAX_CABINS) {
        reject_client(server, client, "несовместимая версия или неверный номер");
        return;
    }

    if (role == ROLE_OBSERVER) {
        if (server->observer_count >= MAX_OBSERVERS) {
            reject_client(server, client, "превышено число наблюдателей");
            return;
        }
        client->role = ROLE_OBSERVER;
        client->index = server->observer_seq++;
        ++server->observer_count;

    } else {
        int count = role == ROLE_OPERATOR ? 1
                    : role == ROLE_STATION ? STATION_COUNT
                                           : server->model.cabin_count;
        if (index < 0) {
            // первый свободный номер этой роли
            for (int candidate = 0; candidate < count; ++candidate) {
                int candidate_slot = slot_of(role, candidate);
                if (candidate_slot >= 0 && candidate_slot < server->slot_count &&
                    server->slots[candidate_slot] < 0) {
                    index = candidate;
                    break;
                }
            }
        }
        const char *problem = NULL;
        int slot = slot_of(role, index);
        if (index < 0) {
            problem = "все места этой роли уже заняты";
        } else if (index >= count) {
            problem = "такого номера в модели нет";
        } else if (slot < 0 || slot >= server->slot_count) {
            problem = "неверная роль или номер участника";
        } else if (server->slots[slot] >= 0) {
            problem = "это место уже занято другим клиентом";
        }
        if (problem != NULL) {
            reject_client(server, client, problem);
            return;
        }
        client->role = role;
        client->index = index;
        server->slots[slot] = client_index;
    }

    welcome_client(server, client);
    char title[64];
    client_title(client, title, sizeof(title));
    server_say(server, "подключение — %s (%s)", title, client->peer);

    if (client->role == ROLE_OBSERVER) {
        char now[16];
        log_format_time(server->model.current_time, now, sizeof(now));
        char greeting[256];
        snprintf(greeting, sizeof(greeting),
                 "👀 вы подключены к канатной дороге как %s, модельное время %s, режим: %s",
                 title, now, model_status_name(&server->model));
        send_message(server, client, MSG_NOTICE, ++server->broadcast_id, greeting, strlen(greeting));
        send_state(server, client);
        return;
    }

    notify_observers(server, "🔌 подключение — %s", title);
    if (!server->started) {
        report_registration_progress(server);
    } else if (server->tick_active && server->step_slot == slot_of(client->role, client->index)) {
        // такт ждал именно этого участника: продолжаем с того же места
        dispatch_step(server);
    }
}

static void handle_datagram(Server *server, const struct sockaddr_in *peer, const Packet *packet)
{
    Client *client = find_client(server, peer, packet->session);
    if (!client) {
        if (packet->type == MSG_HELLO) {
            handle_hello(server, peer, packet);
        }
        return;
    }

    client->last_seen = now_seconds();
    int index = (int)(client - server->clients);
    bool owner = server->tick_active && server->slots[server->step_slot] == index;
    switch (packet->type) {
        case MSG_HELLO:
            // при потере приветствия возвращаем уже выданный номер
            welcome_client(server, client);
            break;
        case MSG_PING:
            send_message(server, client, MSG_PONG, 0, NULL, 0);
            break;
        case MSG_BYE:
            drop_client(server, index, "клиент завершил работу");
            if (owner) {
                dispatch_step(server);
            }
            break;
        case MSG_DONE:
            // поздние ответы и повторы уже принятого шага ничего не меняют
            if (owner && packet->sequence == server->step_id && assemble(&server->reply, packet)) {
                accept_step_result(server, index, packet->total);
            }
            break;
        default:
            break;
    }
}

// за одно пробуждение читаем сразу несколько фрагментов модели
// ограничиваем число пакетов, чтобы успевать проверять клавиатуру и таймеры
static void read_datagrams(Server *server)
{
    for (int count = 0; count < MAX_PARTS && !server->finished && !g_stop_signal; ++count) {
        Packet packet;
        struct sockaddr_in peer;
        if (!udp_receive(server->listen_fd, &peer, &packet)) {
            break;
        }
        handle_datagram(server, &peer, &packet);
    }
}

static void handle_console(Server *server)
{
    char line[128];
    ssize_t length;
    do {
        length = read(STDIN_FILENO, line, sizeof(line) - 1);
    } while (length < 0 && errno == EINTR);

    if (length <= 0) {
        // ввод закрыт (запуск из скрипта): сервер работает дальше без консоли
        server->stdin_open = false;
        return;
    }
    line[length] = '\0';
    char *newline = strchr(line, '\n');
    if (newline != NULL) {
        *newline = '\0';
    }

    if (strcmp(line, "q") == 0 || strcmp(line, "quit") == 0 || strcmp(line, "stop") == 0) {
        server->stop_requested = true;
    } else if (strcmp(line, "s") == 0 || strcmp(line, "status") == 0) {
        if (server->role_only) {
            report_registration_progress(server);
            return;
        }
        char board[4096];
        if (model_board_text(&server->model, board, sizeof(board)) == SUCCESS) {
            log_write(server->out_fd, board, strlen(board));
        }
        server_say(server, "подключено наблюдателей: %d", server->observer_count);
    } else if (line[0] != '\0') {
        server_say(server, "команды: s — состояние, q — остановить с эвакуацией");
    }
}

// отсутствие пакетов замечаем даже во время ожидания другого участника
static void check_deadlines(Server *server)
{
    double now = now_seconds();
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        Client *client = &server->clients[i];
        if (!client->session) {
            continue;
        }
        bool owner = server->tick_active && server->slots[server->step_slot] == i;
        if (now - client->last_seen > PEER_TIMEOUT || (owner && now > server->step_deadline)) {
            drop_client(server, i, owner ? "не ответил на такт вовремя" : "потеря связи");
            if (owner) {
                dispatch_step(server);
            }
        } else if (owner && now >= server->retry_at) {
            send_step(server, client);
        }
    }
}

static void server_loop(Server *server)
{
    while (!server->finished) {
        if (g_stop_signal) {
            stop_with_evacuation(server, "Получен сигнал прерывания");
            break;
        }
        if (server->stop_requested) {
            stop_with_evacuation(server, "Оператор сервера остановил работу");
            break;
        }
        if (!server->tick_active && all_participants_present(server) &&
            now_seconds() >= server->next_tick_at) {
            begin_tick(server);
            continue;
        }
        if (!server->tick_active && server->started && !all_participants_present(server) &&
            !server->paused) {
            // пауза между тактами: следующий такт начнётся после переподключения
            server->paused = true;
            server_say(server, "⏸ моделирование приостановлено до переподключения участника");
            notify_observers(server, "⏸ моделирование приостановлено до переподключения участника");
        }

        // один сокет обслуживает все роли, клавиатура доступна и во время паузы
        struct pollfd inputs[] = {
            {server->listen_fd, POLLIN, 0},
            {server->stdin_open ? STDIN_FILENO : -1, POLLIN, 0}
        };
        int timeout = 50;
        if (!server->tick_active && all_participants_present(server)) {
            int delay = (int)((server->next_tick_at - now_seconds()) * 1000) + 1;
            timeout = delay < 0 ? 0 : delay < timeout ? delay : timeout;
        }
        if (poll(inputs, 2, timeout) < 0 && errno != EINTR) {
            perror("poll");
            stop_with_evacuation(server, "Ошибка ожидания данных");
            break;
        }
        if (inputs[1].revents & (POLLIN | POLLHUP)) {
            handle_console(server);
        }
        if (inputs[0].revents & POLLIN) {
            read_datagrams(server);
        }
        if (!server->finished) {
            check_deadlines(server);
        }
    }
}

Status server_run(const Settings *settings, const RunOptions *options)
{
    SOFT_ASSERT(settings != NULL && options != NULL, "Не переданы настройки", ERROR);

    Server *server = &g_server;
    memset(server, 0, sizeof(*server));
    TRY(model_init(&server->model, settings));
    log_init(&server->group);
    server->slot_count = 1 + STATION_COUNT + server->model.cabin_count;
    for (int slot = 0; slot < PARTICIPANT_SLOTS; ++slot) {
        server->slots[slot] = -1;
    }
    server->out_fd = STDOUT_FILENO;
    server->stdin_open = true;
    server->role_only = options->role_only;
    server->file_fd = -1;
    if (options->log_path != NULL) {
        server->file_fd = open(options->log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (server->file_fd < 0) {
            perror(options->log_path);
        }
    }

    install_server_signals();
    if (udp_create_server(options->host, options->port, &server->listen_fd) != SUCCESS) {
        if (server->file_fd >= 0) {
            close(server->file_fd);
        }
        return ERROR;
    }

    server_say(server, "сервер канатной дороги слушает %s:%u, кабин в модели: %d, seed %u",
               options->host != NULL ? options->host : "0.0.0.0", (unsigned)options->port,
               server->model.cabin_count, settings->seed);
    server_say(server, "клиенты: оператор, станции A и B, кабины 1..%d; наблюдатели — в любой момент",
               server->model.cabin_count);
    server_say(server, "команды с клавиатуры: s — состояние, q — остановить с эвакуацией");
    report_registration_progress(server);

    server_loop(server);

    close(server->listen_fd);
    if (server->file_fd >= 0) {
        close(server->file_fd);
    }
    return server->model.invariant_failed ? ERROR : SUCCESS;
}
