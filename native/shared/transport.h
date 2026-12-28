#ifndef CN_TRANSPORT_H
#define CN_TRANSPORT_H
#include <stdint.h>
#include <stddef.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET cn_socket;
#define CN_BAD INVALID_SOCKET
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
typedef int cn_socket;
#define CN_BAD (-1)
#endif

#define CN_LIMIT (4u * 1024u * 1024u)
#define CN_VERSION 2
#define CN_CONFIG 1
#define CN_VIDEO 2
#define CN_INPUT 3
#define CN_CLIP 4
#define CN_PING 5
#define CN_PONG 6
#define CN_HOSTINFO 7
#define CN_AUDIO 8
#define CN_AUDIO_STATE 9
#define CN_NOTICE 10
#define CN_INPUT_SIZE 20
#define CN_INPUT_LAYOUT 6
#define CN_KEY_BYTES 32

typedef struct {
    cn_socket socket;
    uint8_t tx_enc[32], tx_mac[32], rx_enc[32], rx_mac[32];
    uint64_t tx_seq, rx_seq;
    uint32_t limit;
    uint8_t *tx_buf, *rx_buf;
} cn_session;

int cn_random(void *out, size_t n);
int cn_hmac(const uint8_t key[32], const void *data, size_t n, uint8_t out[32]);
int cn_aes(int encrypt, const uint8_t key[32], const uint8_t iv[16], const uint8_t *in,
           uint32_t n, uint8_t *out, uint32_t cap, uint32_t *written);
void cn_zero(void *p, size_t n);
void cn_put32(uint8_t *p, uint32_t v);
uint32_t cn_get32(const uint8_t *p);
void cn_put64(uint8_t *p, uint64_t v);
uint64_t cn_get64(const uint8_t *p);
int cn_equal(const void *a, const void *b, size_t n);
void cn_hex(const uint8_t key[32], char out[65]);
int cn_unhex(const char *text, uint8_t key[32]);
int cn_net_init(void);
void cn_net_stop(void);
void cn_close(cn_socket s);
void cn_interrupt(cn_socket s);
int cn_socket_setup(cn_socket s, int timeout_ms);
cn_socket cn_listen(uint16_t port);
cn_socket cn_connect(const char *ipv4, uint16_t port);
int cn_session_open(cn_session * s, cn_socket sock, const uint8_t key[32], int host, uint32_t limit);
void cn_session_free(cn_session * s);
int cn_send(cn_session * s, uint8_t type, const void *data, uint32_t n);
int cn_recv(cn_session * s, uint8_t *type, void *data, uint32_t capacity, uint32_t *n);
#endif

