#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "components/model.h"
#include "components/status.h"

enum {
    PROTOCOL_MAGIC = 0x41433436, // сигнатура протокола «AC46»
    PROTOCOL_VERSION = 3
};

typedef enum MessageType {
    MSG_HELLO = 1,   // клиент - сервер: роль и желаемый номер
    MSG_WELCOME,     // сервер - клиент: регистрация принята, выдан номер
    MSG_REJECT,      // сервер - клиент: регистрация отклонена, текст причины
    MSG_STEP,        // сервер - участник: разрешение такта и копия модели
    MSG_DONE,        // участник - сервер: изменённая модель и события такта
    MSG_EVENTS,      // сервер - наблюдатель: группа событий одной секунды
    MSG_STATE,       // сервер - наблюдатель: сводная таблица состояния
    MSG_NOTICE,      // сервер - клиент: служебное сообщение (пауза, подключения)
    MSG_PING,        // проверка связи в паузах между тактами
    MSG_PONG,        // сервер подтверждает, что участник зарегистрирован
    MSG_BYE,         // добровольное освобождение места
    MSG_ACK,         // подтверждение получения итогов
    MSG_SHUTDOWN     // сервер - клиент: работа завершена, текст итогов
} MessageType;

typedef enum Role {
    ROLE_OPERATOR = 0,
    ROLE_STATION,
    ROLE_CABIN,
    ROLE_OBSERVER,
    ROLE_COUNT
} Role;

// тело сообщения MSG_HELLO
typedef struct HelloBody {
    uint32_t version;    // версия протокола
    uint32_t model_size; // размер фиксированной части сетевой модели
    int32_t role;        // тип Role
    int32_t index;       // желаемый номер станции или кабины, -1 — любой свободный
} HelloBody;

// тело сообщения MSG_WELCOME
typedef struct WelcomeBody {
    int32_t role;
    int32_t index;       // выданный номер: станция 0/1, кабина 0..N-1
    int32_t cabin_count;
    uint32_t seed;
} WelcomeBody;

// заполнение и проверка тел служебных сообщений
HelloBody hello_make(int role, int index);
Status hello_parse(const void *payload, size_t length, int *role, int *index);
WelcomeBody welcome_make(int role, int index, int cabin_count, unsigned int seed);
Status welcome_parse(const void *payload, size_t length, WelcomeBody *body);

// подпись участника для вывода: «оператор», «станция A», «кабина 3»
void role_title(int role, int index, char *buffer, size_t capacity);

#endif
