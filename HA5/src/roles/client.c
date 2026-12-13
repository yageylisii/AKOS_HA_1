#define _POSIX_C_SOURCE 200809L

#include "roles/client.h"
#include "asserts.h"
#include "components/model.h"
#include "net/udp.h"
#include "roles/roles.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { DEFAULT_WAIT_SECONDS = 10, MAX_WAIT_SECONDS = 600, HELLO_TIMEOUT_MS = 300 };

// модель с журналом занимает около 80 КБ, поэтому буферы статические
static Model g_model;
static Assembly g_step, g_events, g_board, g_shutdown;
static unsigned char g_reply[MODEL_WIRE_CAPACITY];
static size_t g_reply_size;
static uint32_t g_last_step;
static uint32_t g_session;
static struct sockaddr_in g_server; // адрес из командной строки остаётся неизменным

static volatile sig_atomic_t g_interrupted = 0;
static int g_log_fd = -1;

static void handle_interrupt(int number)
{
    (void)number;
    g_interrupted = 1;
}

// при прерывании основной цикл успеет сообщить серверу об уходе
static void install_client_signals(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_interrupt;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    struct sigaction ignore;
    memset(&ignore, 0, sizeof(ignore));
    ignore.sa_handler = SIG_IGN;
    sigemptyset(&ignore.sa_mask);
    sigaction(SIGPIPE, &ignore, NULL);
}

// вывод клиента дублируется в файл, если он задан
static void client_output(const char *text, size_t length)
{
    log_write(STDOUT_FILENO, text, length);
    log_write(g_log_fd, text, length);
}

static void client_say(const char *format, ...) __attribute__((format(printf, 1, 2)));

static void client_say(const char *format, ...)
{
    char text[2048];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(text, sizeof(text), format, arguments);
    va_end(arguments);
    if (length < 0) {
        return;
    }
    size_t size = (size_t)length < sizeof(text) ? (size_t)length : sizeof(text) - 1;
    client_output(text, size);
}

static void client_usage(const char *program, int role)
{
    const char *index_hint = role == ROLE_STATION   ? " A|B"
                             : role == ROLE_CABIN   ? " [НОМЕР_КАБИНЫ]"
                                                    : "";
    fprintf(stderr,
            "Использование: %s АДРЕС_СЕРВЕРА ПОРТ%s [параметры]\n"
            "  --log ФАЙЛ   сохранить вывод клиента в файл\n"
            "  --wait С     ждать запуска сервера до С секунд (по умолчанию %d)\n"
            "%s",
            program, index_hint, DEFAULT_WAIT_SECONDS,
            role == ROLE_OBSERVER ? "  --no-board   не печатать сводную таблицу состояния\n" : "");
}

static Status parse_index(const char *text, int role, int *index)
{
    if (role == ROLE_STATION) {
        if (strcmp(text, "A") == 0 || strcmp(text, "a") == 0 || strcmp(text, "1") == 0) {
            *index = 0;
            return SUCCESS;
        }
        if (strcmp(text, "B") == 0 || strcmp(text, "b") == 0 || strcmp(text, "2") == 0) {
            *index = 1;
            return SUCCESS;
        }
        fprintf(stderr, "Станция задаётся буквой A или B\n");
        return ERROR;
    }
    if (role == ROLE_CABIN) {
        char *end;
        long parsed = strtol(text, &end, 10);
        SOFT_ASSERT(end != text && *end == '\0' && parsed >= 1 && parsed <= MAX_CABINS,
                    "Номер кабины должен быть числом от 1 до 12", ERROR);
        *index = (int)parsed - 1;
        return SUCCESS;
    }
    fprintf(stderr, "Этому клиенту номер не нужен: %s\n", text);
    return ERROR;
}

Status client_parse(int argc, char **argv, int role, ClientOptions *options)
{
    SOFT_ASSERT(options != NULL, "Не переданы параметры", ERROR);
    *options = (ClientOptions){0};
    options->index = -1;
    options->wait_seconds = DEFAULT_WAIT_SECONDS;
    options->show_board = true;

    int positional = 0;
    for (int index = 1; index < argc; ++index) {
        const char *argument = argv[index];
        if (strcmp(argument, "--help") == 0 || strcmp(argument, "-h") == 0) {
            client_usage(argv[0], role);
            return ERROR;
        }
        if (strcmp(argument, "--no-board") == 0 && role == ROLE_OBSERVER) {
            options->show_board = false;
            continue;
        }
        if (strcmp(argument, "--log") == 0 || strcmp(argument, "--wait") == 0) {
            if (index + 1 >= argc) {
                client_usage(argv[0], role);
                return ERROR;
            }
            const char *value = argv[++index];
            if (strcmp(argument, "--log") == 0) {
                options->log_path = value;
            } else {
                char *end;
                long parsed = strtol(value, &end, 10);
                SOFT_ASSERT(end != value && *end == '\0' && parsed >= 0 &&
                            parsed <= MAX_WAIT_SECONDS,
                            "Время ожидания сервера: от 0 до 600 секунд", ERROR);
                options->wait_seconds = (int)parsed;
            }
            continue;
        }
        if (argument[0] == '-' && argument[1] == '-') {
            fprintf(stderr, "Неизвестный параметр: %s\n", argument);
            client_usage(argv[0], role);
            return ERROR;
        }

        // позиционные аргументы: адрес, порт, номер
        if (positional == 0) {
            options->host = argument;
        } else if (positional == 1) {
            TRY(udp_parse_port(argument, &options->port));
        } else if (positional == 2) {
            TRY(parse_index(argument, role, &options->index));
        } else {
            fprintf(stderr, "Лишний аргумент: %s\n", argument);
            return ERROR;
        }
        ++positional;
    }

    if (positional < 2) {
        client_usage(argv[0], role);
        return ERROR;
    }
    if (role == ROLE_STATION && options->index < 0) {
        fprintf(stderr, "Укажите станцию: A или B\n");
        return ERROR;
    }
    return SUCCESS;
}

static Status open_client_log(const ClientOptions *options)
{
    if (options->log_path == NULL) {
        return SUCCESS;
    }
    g_log_fd = open(options->log_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (g_log_fd < 0) {
        perror(options->log_path);
        return ERROR;
    }
    return SUCCESS;
}

static void close_client_log(void)
{
    if (g_log_fd >= 0) {
        close(g_log_fd);
        g_log_fd = -1;
    }
}

// шаг своей роли над копией модели. Логика та же, что в HA3
static void run_own_step(Model *model, int role, int index)
{
    switch (role) {
        case ROLE_OPERATOR:
            operator_step(model);
            break;
        case ROLE_STATION:
            station_step(model, index);
            break;
        case ROLE_CABIN:
            cabin_step(model, index);
            break;
        default:
            break;
    }
}

// чужой пакет не должен продлевать время ожидания сервера
static bool receive_from_server(int fd, Packet *packet)
{
    struct sockaddr_in sender;
    return udp_receive(fd, &sender, packet) && udp_same_peer(&sender, &g_server) &&
           packet->session == g_session;
}

// один и тот же номер сеанса используется при всех повторах приветствия
static Status register_client(int fd, const ClientOptions *options, int role, WelcomeBody *welcome)
{
    struct timespec stamp;
    clock_gettime(CLOCK_REALTIME, &stamp);
    g_session = ((uint32_t)stamp.tv_nsec ^ (uint32_t)getpid() ^ (uint32_t)stamp.tv_sec) | 1u;
    HelloBody hello = hello_make(role, options->index);
    // при нулевом времени ожидания выполняем одну попытку без повторов
    int wait_ms = options->wait_seconds * 1000;
    int attempts = wait_ms ? (wait_ms + HELLO_TIMEOUT_MS - 1) / HELLO_TIMEOUT_MS : 1;
    double deadline = now_seconds() + (wait_ms ? wait_ms : HELLO_TIMEOUT_MS) / 1000.0;
    for (int attempt = 1; attempt <= attempts && !g_interrupted; ++attempt) {
        if (now_seconds() >= deadline) {
            break;
        }
        if (attempt > 1) {
            client_say("Нет ответа сервера, попытка %d из %d\n", attempt, attempts);
        }
        TRY(udp_send(fd, &g_server, g_session, MSG_HELLO, 0, &hello, sizeof(hello)));
        double retry = now_seconds() + HELLO_TIMEOUT_MS / 1000.0;
        if (retry > deadline) {
            retry = deadline;
        }
        // посторонние сообщения не сбрасывают таймер текущей попытки
        while (!g_interrupted) {
            double left = retry - now_seconds();
            if (left <= 0) {
                break;
            }
            struct pollfd input = {fd, POLLIN, 0};
            int ready = poll(&input, 1, (int)(left * 1000) + 1);
            if (ready < 0 && errno != EINTR) {
                perror("poll");
                return ERROR;
            }
            Packet packet;
            if (ready <= 0 || !receive_from_server(fd, &packet) || packet.total > PART_SIZE) {
                continue;
            }
            if (packet.type == MSG_REJECT) {
                client_say("Отказ сервера: %.*s\n", (int)packet.total, (char *)packet.data);
                return ERROR;
            }
            if (packet.type == MSG_WELCOME) {
                TRY(welcome_parse(packet.data, packet.total, welcome));
                return welcome->role == role ? SUCCESS : ERROR;
            }
        }
    }
    client_say("Нет ответа на запрос регистрации\n");
    return ERROR;
}

// при повторном запросе возвращаем сохранённый результат без повторной посадки и вывода
static Status handle_step(int fd, const WelcomeBody *welcome, const Packet *packet)
{
    if (packet->sequence < g_last_step || !packet->sequence || !assemble(&g_step, packet)) {
        return SUCCESS;
    }
    bool first = packet->sequence != g_last_step;
    if (first) {
        TRY(model_from_wire(&g_model, g_step.data, g_step.total));
        log_init(&g_model.log);
        run_own_step(&g_model, welcome->role, welcome->index);
        TRY(model_to_wire(&g_model, g_reply, sizeof(g_reply), &g_reply_size));
        g_last_step = packet->sequence;
    }
    udp_send(fd, &g_server, g_session, MSG_DONE, g_last_step, g_reply, g_reply_size);
    // следующий запрос с тем же номером означает потерю ответа
    g_step.sequence = 0;
    if (first && g_model.log.has_events) {
        client_output(g_model.log.buffer, g_model.log.length);
    }
    return SUCCESS;
}

static Status receive_messages(int fd, const ClientOptions *options, const WelcomeBody *welcome)
{
    double last_seen = now_seconds();
    double next_ping = last_seen + 1;
    while (!g_interrupted) {
        double now = now_seconds();
        if (now - last_seen > PEER_TIMEOUT + 2) {
            client_say("Нет связи с сервером, клиент завершает работу\n");
            return ERROR;
        }
        // во время паузы участники не получают шагов, но остаются на связи
        if (now >= next_ping) {
            udp_send(fd, &g_server, g_session, MSG_PING, 0, NULL, 0);
            next_ping = now + 1;
        }
        struct pollfd input = {fd, POLLIN, 0};
        Packet packet;
        if (poll(&input, 1, 200) <= 0 || !receive_from_server(fd, &packet)) {
            continue;
        }
        last_seen = now_seconds();
        switch (packet.type) {
            case MSG_STEP:
                if (welcome->role != ROLE_OBSERVER) {
                    TRY(handle_step(fd, welcome, &packet));
                }
                break;
            case MSG_EVENTS:
                if (assemble(&g_events, &packet)) {
                    client_output((char *)g_events.data, g_events.total);
                }
                break;
            case MSG_STATE:
                if (options->show_board && assemble(&g_board, &packet)) {
                    client_output((char *)g_board.data, g_board.total);
                }
                break;
            case MSG_NOTICE:
                if (packet.total <= PART_SIZE) {
                    client_say("[сервер] %.*s\n", (int)packet.total, (char *)packet.data);
                }
                break;
            case MSG_SHUTDOWN:
                if (assemble(&g_shutdown, &packet)) {
                    udp_send(fd, &g_server, g_session, MSG_ACK, 0, NULL, 0);
                    client_output((char *)g_shutdown.data, g_shutdown.total);
                    client_say("👋 сервер завершил работу, клиент закрывается\n");
                    return SUCCESS;
                }
                break;
            default:
                break;
        }
    }
    client_say("Отключение по сигналу пользователя\n");
    udp_send(fd, &g_server, g_session, MSG_BYE, 0, NULL, 0);
    return SUCCESS;
}

Status participant_run(int argc, char **argv, int role)
{
    ClientOptions options;
    TRY(client_parse(argc, argv, role, &options));
    TRY(open_client_log(&options));
    install_client_signals();

    int fd = -1;
    WelcomeBody welcome;
    Status result = ERROR;
    if (udp_create_client(options.host, options.port, &fd, &g_server) == SUCCESS) {
        if (register_client(fd, &options, role, &welcome) == SUCCESS) {
            char title[64];
            role_title(welcome.role, welcome.index, title, sizeof(title));
            client_say("✅ подключено к %s:%u как «%s», кабин в модели %d, seed %u\n",
                       options.host, (unsigned)options.port, title, welcome.cabin_count, welcome.seed);
            result = receive_messages(fd, &options, &welcome);
        }
        close(fd);
    }
    close_client_log();
    return result;
}

Status observer_run(int argc, char **argv)
{
    return participant_run(argc, argv, ROLE_OBSERVER);
}
