#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "net/udp.h"
#include "asserts.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

Status udp_parse_port(const char *text, unsigned short *port)
{
    SOFT_ASSERT(text != NULL && port != NULL, "Не передан порт", ERROR);
    char *end;
    errno = 0;
    long parsed = strtol(text, &end, 10);
    SOFT_ASSERT(end != text && *end == '\0' && errno == 0,
                "Порт должен быть числом", ERROR);
    SOFT_ASSERT(parsed >= 1 && parsed <= 65535, "Порт должен быть от 1 до 65535", ERROR);
    *port = (unsigned short)parsed;
    return SUCCESS;
}

Status udp_create_server(const char *host, unsigned short port, int *listen_fd)
{
    SOFT_ASSERT(listen_fd != NULL, "Не передан дескриптор", ERROR);

    struct sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    if (host == NULL) {
        address.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, host, &address.sin_addr) != 1) {
        fprintf(stderr, "Неверный IPv4-адрес для прослушивания: %s\n", host);
        return ERROR;
    }

    int fd = socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        perror("socket");
        return ERROR;
    }

    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("bind");
        close(fd);
        return ERROR;
    }
    *listen_fd = fd;
    return SUCCESS;
}

Status udp_create_client(const char *host, unsigned short port, int *fd,
                         struct sockaddr_in *server)
{
    SOFT_ASSERT(host != NULL && fd != NULL && server != NULL, "Не передан адрес сервера", ERROR);

    // getaddrinfo принимает и IP-адрес, и имя узла, например localhost
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    char service[16];
    snprintf(service, sizeof(service), "%u", (unsigned)port);

    struct addrinfo *list = NULL;
    int code = getaddrinfo(host, service, &hints, &list);
    if (code != 0) {
        fprintf(stderr, "Не удалось найти сервер %s: %s\n", host, gai_strerror(code));
        return ERROR;
    }

    // сохраняем адрес для sendto и проверки ответов через recvfrom
    *server = *(const struct sockaddr_in *)list->ai_addr;
    freeaddrinfo(list);

    *fd = socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (*fd < 0) {
        perror("socket");
        return ERROR;
    }
    return SUCCESS;
}

// на одном компьютере могут работать сразу несколько клиентов
bool udp_same_peer(const struct sockaddr_in *first, const struct sockaddr_in *second)
{
    return first->sin_port == second->sin_port &&
           first->sin_addr.s_addr == second->sin_addr.s_addr;
}

// монотонные часы не зависят от перевода системного времени
double now_seconds(void)
{
    struct timespec moment;
    clock_gettime(CLOCK_MONOTONIC, &moment);
    return (double)moment.tv_sec + (double)moment.tv_nsec / 1e9;
}

// все поля заголовка имеют одинаковую ширину и передаются в сетевом порядке
enum { MAGIC, SESSION, TYPE, SEQUENCE, TOTAL, OFFSET, HEADER_WORDS };
enum { HEADER_SIZE = HEADER_WORDS * sizeof(uint32_t) };

Status udp_send(int fd, const struct sockaddr_in *peer, uint32_t session,
                uint32_t type, uint32_t sequence, const void *data, size_t size)
{
    if (size > MODEL_WIRE_CAPACITY || (size && !data)) {
        return ERROR;
    }
    unsigned char buffer[HEADER_SIZE + PART_SIZE];
    // даже без тела отправляем заголовок, например для проверки связи
    size_t offset = 0;
    do {
        size_t count = size - offset < PART_SIZE ? size - offset : PART_SIZE;
        uint32_t header[HEADER_WORDS] = {
            htonl(PROTOCOL_MAGIC), htonl(session), htonl(type),
            htonl(sequence), htonl((uint32_t)size), htonl((uint32_t)offset)
        };
        memcpy(buffer, header, HEADER_SIZE);
        if (count) {
            memcpy(buffer + HEADER_SIZE, (const unsigned char *)data + offset, count);
        }
        ssize_t sent = sendto(fd, buffer, HEADER_SIZE + count, MSG_DONTWAIT,
                              (const struct sockaddr *)peer, peer ? sizeof(*peer) : 0);
        if (sent != (ssize_t)(HEADER_SIZE + count)) {
            return ERROR;
        }
        offset += count;
    } while (offset < size);
    return SUCCESS;
}

bool udp_receive(int fd, struct sockaddr_in *peer, Packet *packet)
{
    // лишний байт позволяет заметить слишком длинную датаграмму даже при обрезке
    unsigned char buffer[HEADER_SIZE + PART_SIZE + 1];
    socklen_t length = sizeof(*peer);
    ssize_t size = recvfrom(fd, buffer, sizeof(buffer), MSG_DONTWAIT,
                            (struct sockaddr *)peer, peer ? &length : NULL);
    if (size < HEADER_SIZE || size > HEADER_SIZE + PART_SIZE) {
        return false;
    }
    uint32_t header[HEADER_WORDS];
    memcpy(header, buffer, HEADER_SIZE);
    packet->session = ntohl(header[SESSION]);
    packet->type = ntohl(header[TYPE]);
    packet->sequence = ntohl(header[SEQUENCE]);
    packet->total = ntohl(header[TOTAL]);
    packet->offset = ntohl(header[OFFSET]);

    // фрагменты начинаются на границе блока, коротким бывает только последний
    if (ntohl(header[MAGIC]) != PROTOCOL_MAGIC || !packet->session ||
        packet->total > MODEL_WIRE_CAPACITY || packet->offset % PART_SIZE ||
        (packet->offset && packet->offset >= packet->total)) {
        return false;
    }
    size_t left = packet->total - packet->offset;
    size_t count = left < PART_SIZE ? left : PART_SIZE;
    if ((size_t)size != HEADER_SIZE + count) {
        return false;
    }
    memcpy(packet->data, buffer + HEADER_SIZE, count);
    return true;
}

bool assemble(Assembly *message, const Packet *packet)
{
    if (packet->sequence > message->sequence) {
        message->sequence = packet->sequence;
        message->total = packet->total;
        message->received = 0;
        memset(message->present, 0, sizeof(message->present));
    }
    size_t part = packet->offset / PART_SIZE;
    if (packet->sequence != message->sequence || packet->total != message->total ||
        message->present[part]) {
        return false;
    }
    // при повторе заполняем только пропуски, порядок прихода не важен
    size_t left = packet->total - packet->offset;
    size_t count = left < PART_SIZE ? left : PART_SIZE;
    memcpy(message->data + packet->offset, packet->data, count);
    message->present[part] = true;
    message->received += count;
    return message->received == message->total;
}
