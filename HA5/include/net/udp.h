#ifndef UDP_H
#define UDP_H

#include <netinet/in.h>
#include "net/protocol.h"

// один фрагмент с заголовком помещается в обычный пакет Ethernet
enum {
    PART_SIZE = 1200,
    MAX_PARTS = (MODEL_WIRE_CAPACITY + PART_SIZE - 1) / PART_SIZE,
    PEER_TIMEOUT = 4
};

typedef struct Packet {
    uint32_t session; // отличает новый запуск клиента на том же порту
    uint32_t type;
    uint32_t sequence;
    size_t total;     // длина всего сообщения
    size_t offset;    // положение фрагмента внутри сообщения
    unsigned char data[PART_SIZE];
} Packet;

// один накопитель на поток однотипных сообщений
typedef struct Assembly {
    uint32_t sequence;
    size_t total;
    size_t received;
    bool present[MAX_PARTS];
    unsigned char data[MODEL_WIRE_CAPACITY];
} Assembly;

Status udp_parse_port(const char *text, unsigned short *port);
Status udp_create_server(const char *host, unsigned short port, int *listen_fd);
Status udp_create_client(const char *host, unsigned short port, int *fd,
                         struct sockaddr_in *server);
bool udp_same_peer(const struct sockaddr_in *first, const struct sockaddr_in *second);
double now_seconds(void);

// для каждой датаграммы указываем адрес получателя или получаем адрес отправителя
Status udp_send(int fd, const struct sockaddr_in *peer, uint32_t session,
                uint32_t type, uint32_t sequence, const void *data, size_t size);
bool udp_receive(int fd, struct sockaddr_in *peer, Packet *packet);
bool assemble(Assembly *message, const Packet *packet);

#endif
