#define _POSIX_C_SOURCE 200809L

#include "net/protocol.h"
#include "asserts.h"
#include "inputs/input_logs.h"
#include "net/udp.h"

#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>

HelloBody hello_make(int role, int index)
{
    HelloBody body;
    body.version = htonl(PROTOCOL_VERSION);
    body.model_size = htonl((uint32_t)model_wire_header_size());
    body.role = (int32_t)htonl((uint32_t)role);
    body.index = (int32_t)htonl((uint32_t)index);
    return body;
}

Status hello_parse(const void *payload, size_t length, int *role, int *index)
{
    SOFT_ASSERT(payload != NULL && role != NULL && index != NULL, "Неверные параметры", ERROR);
    SOFT_ASSERT(length == sizeof(HelloBody), "Неверный размер приветствия", ERROR);

    HelloBody body;
    memcpy(&body, payload, sizeof(body));
    SOFT_ASSERT(ntohl(body.version) == PROTOCOL_VERSION, "Другая версия протокола", ERROR);
    // версия протокола и размер схемы должны совпадать
    SOFT_ASSERT(ntohl(body.model_size) == model_wire_header_size(),
                "Клиент собран из других исходников: размер модели не совпадает", ERROR);
    *role = (int)(int32_t)ntohl((uint32_t)body.role);
    *index = (int)(int32_t)ntohl((uint32_t)body.index);
    SOFT_ASSERT(*role >= 0 && *role < ROLE_COUNT, "Неизвестная роль клиента", ERROR);
    return SUCCESS;
}

WelcomeBody welcome_make(int role, int index, int cabin_count, unsigned int seed)
{
    WelcomeBody body;
    body.role = (int32_t)htonl((uint32_t)role);
    body.index = (int32_t)htonl((uint32_t)index);
    body.cabin_count = (int32_t)htonl((uint32_t)cabin_count);
    body.seed = htonl(seed);
    return body;
}

Status welcome_parse(const void *payload, size_t length, WelcomeBody *body)
{
    SOFT_ASSERT(payload != NULL && body != NULL, "Неверные параметры", ERROR);
    SOFT_ASSERT(length == sizeof(WelcomeBody), "Неверный размер ответа сервера", ERROR);
    WelcomeBody raw;
    memcpy(&raw, payload, sizeof(raw));
    body->role = (int32_t)ntohl((uint32_t)raw.role);
    body->index = (int32_t)ntohl((uint32_t)raw.index);
    body->cabin_count = (int32_t)ntohl((uint32_t)raw.cabin_count);
    body->seed = ntohl(raw.seed);
    return SUCCESS;
}

void role_title(int role, int index, char *buffer, size_t capacity)
{
    if (buffer == NULL || capacity == 0) {
        return;
    }
    switch (role) {
        case ROLE_OPERATOR:
            snprintf(buffer, capacity, "оператор");
            break;
        case ROLE_STATION:
            snprintf(buffer, capacity, "станция %s", station_name(index));
            break;
        case ROLE_CABIN:
            snprintf(buffer, capacity, "кабина %d", index + 1);
            break;
        case ROLE_OBSERVER:
            snprintf(buffer, capacity, "наблюдатель %d", index + 1);
            break;
        default:
            snprintf(buffer, capacity, "неизвестный клиент");
            break;
    }
}
