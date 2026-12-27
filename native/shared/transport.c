#include "transport.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifndef _WIN32
#include <netinet/tcp.h>
#include <sys/time.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#else
#include <windows.h>
#endif

#define HEADER 32u
#define TAG 32u
#define EXTRA 96u
// Wire byte order and pairing key helpers.
void cn_put32(uint8_t *p, uint32_t v) {
    for (int i = 3; i >= 0; i--) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

uint32_t cn_get32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v = (v << 8) | p[i];
    return v;
}

void cn_put64(uint8_t *p, uint64_t v) {
    for (int i = 7; i >= 0; i--) {
        p[i] = (uint8_t)v;
        v >>= 8;
    }
}

uint64_t cn_get64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

int cn_equal(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    uint8_t v = 0;
    while (n--) v |= *x++ ^ *y++;
    return v == 0;
}

void cn_hex(const uint8_t key[32], char out[65]) {
    const char *h = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2] = h[key[i] >> 4];
        out[i * 2 + 1] = h[key[i] & 15];
    }
    out[64] = 0;
}

static int hexval(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a'+10 : c >= 'A' && c <= 'F' ? c - 'A'+10 : -1;
}

int cn_unhex(const char *text, uint8_t key[32]) {
    if (strlen(text) != 64) return 0;
    for (int i = 0; i < 32; i++) {
        int a = hexval(text[i * 2]), b = hexval(text[i * 2 + 1]);
        if (a < 0 || b < 0) {
            cn_zero(key, 32);
            return 0;
        }
        key[i] = (uint8_t)(a * 16 + b);
    }
    return 1;
}

// Platform socket lifecycle.
int cn_net_init(void) {
#ifdef _WIN32
    WSADATA w;
    return WSAStartup(MAKEWORD(2, 2), &w) == 0;
#else
    return 1;
#endif
}

void cn_net_stop(void) {
#ifdef _WIN32
    WSACleanup();
#endif
}

void cn_close(cn_socket s) {
    if (s == CN_BAD) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

void cn_interrupt(cn_socket s) {
    if (s == CN_BAD) return;
#ifdef _WIN32
    shutdown(s, SD_BOTH);
#else
    shutdown(s, SHUT_RDWR);
#endif
}

int cn_socket_setup(cn_socket s, int ms) {
    int one = 1;
    if (setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof(one))) return 0;
#ifdef _WIN32
    DWORD timeout = (DWORD)ms;
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeout, sizeof(timeout))) return 0;
    return setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&timeout, sizeof(timeout)) == 0;
#else
#ifdef SO_NOSIGPIPE
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    struct timeval timeout = {ms / 1000, (ms % 1000)*1000};
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) return 0;
    return setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0;
#endif
}

cn_socket cn_listen(uint16_t port) {
    cn_socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == CN_BAD) return s;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    if (bind(s, (struct sockaddr*)&addr, sizeof(addr)) || listen(s, 1)) {
        cn_close(s);
        return CN_BAD;
    }
    return s;
}

cn_socket cn_connect(const char *ipv4, uint16_t port) {
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ipv4, &addr.sin_addr) != 1) return CN_BAD;
    cn_socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == CN_BAD) return s;
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    int rc = connect(s, (struct sockaddr*)&addr, sizeof(addr));
    if (rc && WSAGetLastError() != WSAEWOULDBLOCK) {
        cn_close(s);
        return CN_BAD;
    }
    if (rc) {
        fd_set wr, ex;
        FD_ZERO(&wr);
        FD_ZERO(&ex);
        FD_SET(s, &wr);
        FD_SET(s, &ex);
        struct timeval tv = {3, 0};
        int err = 0, len = sizeof(err);
        if (select(0, NULL, &wr, &ex, &tv) <= 0 || getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&err, &len) || err) {
            cn_close(s);
            return CN_BAD;
        }
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
#else
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr))) {
        cn_close(s);
        return CN_BAD;
    }
#endif
    return s;
}

// Read or write one complete record fragment.
static int transfer(cn_socket s, void *data, size_t n, int writing) {
    uint8_t *p = data;
    while (n) {
        int chunk = (int)(n > 65536 ? 65536 : n);
#ifdef MSG_NOSIGNAL
        int flags = MSG_NOSIGNAL;
#else
        int flags = 0;
#endif
        int result = writing ? (int)send(s, (const char*)p, chunk, flags) : (int)recv(s, (char*)p, chunk, 0);
        if (result <= 0) return 0;
        p += result;
        n -= (size_t)result;
    }
    return 1;
}
// Each connection has fresh nonces, mutual proof, and distinct keys in both directions.
// Authenticate ciphertext and header before decrypting. Sequence numbers prevent replay.
static int derive(const uint8_t key[32], const uint8_t nonces[64], uint8_t label, uint8_t out[32]) {
    uint8_t msg[69];
    memcpy(msg, "CN02", 4);
    msg[4] = label;
    memcpy(msg + 5, nonces, 64);
    return cn_hmac(key, msg, sizeof(msg), out);
}

int cn_session_open(cn_session * s, cn_socket sock, const uint8_t key[32], int host, uint32_t limit) {
    memset(s, 0, sizeof(*s));
    s->socket = sock;
    if (limit < 65536 || limit > CN_LIMIT || !cn_socket_setup(sock, 5000)) return 0;
    uint8_t nonce[64], proof[32], expected[32], magic[4];
    int ok = 0;
    if (host) {
        if (!cn_random(nonce, 32) || !transfer(sock, "CN02", 4, 1) || !transfer(sock, nonce, 32, 1) ||
           !transfer(sock, nonce + 32, 32, 0) || !transfer(sock, proof, 32, 0) ||
           !derive(key, nonce, 1, expected) || !cn_equal(proof, expected, 32) ||
           !derive(key, nonce, 2, proof) || !transfer(sock, proof, 32, 1)) goto done;
    } else {
        if (!transfer(sock, magic, 4, 0) || memcmp(magic, "CN02", 4) || !transfer(sock, nonce, 32, 0) ||
           !cn_random(nonce + 32, 32) || !derive(key, nonce, 1, proof) ||
           !transfer(sock, nonce + 32, 32, 1) || !transfer(sock, proof, 32, 1) ||
           !transfer(sock, proof, 32, 0) || !derive(key, nonce, 2, expected) || !cn_equal(proof, expected, 32)) goto done;
    }
    if (!derive(key, nonce, host ? 3 : 5, s->tx_enc) || !derive(key, nonce, host ? 4 : 6, s->tx_mac) ||
       !derive(key, nonce, host ? 5 : 3, s->rx_enc) || !derive(key, nonce, host ? 6 : 4, s->rx_mac)) goto done;
    s->limit = limit;
    s->tx_buf = malloc(limit + EXTRA);
    s->rx_buf = malloc(limit + EXTRA);
    if (!s->tx_buf || !s->rx_buf) goto done;
    // A silent peer is allowed while the display is idle. Bound writes separately.
#ifdef _WIN32
    DWORD rx = 0, tx = 250;
#else
    struct timeval rx = {0, 0}, tx = {0, 250000};
#endif
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&rx, sizeof(rx)) ||
       setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tx, sizeof(tx))) goto done;
    ok = 1;
done:
    cn_zero(nonce, sizeof(nonce));
    cn_zero(proof, sizeof(proof));
    cn_zero(expected, sizeof(expected));
    if (!ok) cn_session_free(s);
    return ok;
}

void cn_session_free(cn_session * s) {
    if (s->tx_buf) {
        cn_zero(s->tx_buf, s->limit + EXTRA);
        free(s->tx_buf);
    }
    if (s->rx_buf) {
        cn_zero(s->rx_buf, s->limit + EXTRA);
        free(s->rx_buf);
    }
    cn_zero(s, sizeof(*s));
    s->socket = CN_BAD;
}

// Authenticated, ordered record framing.
int cn_send(cn_session * s, uint8_t type, const void *data, uint32_t n) {
    if (!s->tx_buf || type < CN_CONFIG || type > CN_NOTICE || n > s->limit || s->tx_seq == UINT64_MAX) return 0;
    uint8_t *b = s->tx_buf;
    uint32_t encrypted = 0;
    memset(b, 0, HEADER);
    b[0] = CN_VERSION;
    b[1] = type;
    cn_put64(b + 8, s->tx_seq);
    if (!cn_random(b + 16, 16) || !cn_aes(1, s->tx_enc, b + 16, data, n, b + HEADER, s->limit + 16, &encrypted)) return 0;
    cn_put32(b + 4, encrypted);
    if (!cn_hmac(s->tx_mac, b, HEADER + encrypted, b + HEADER + encrypted)) return 0;
    if (!transfer(s->socket, b, HEADER + encrypted + TAG, 1)) return 0;
    s->tx_seq++;
    return 1;
}

int cn_recv(cn_session * s, uint8_t *type, void *data, uint32_t capacity, uint32_t *n) {
    if (!s->rx_buf || s->rx_seq == UINT64_MAX) return 0;
    uint8_t *b = s->rx_buf, mac[32];
    if (!transfer(s->socket, b, HEADER, 0)) return 0;
    uint32_t len = cn_get32(b + 4);
    if (b[0] != CN_VERSION || b[1] < CN_CONFIG || b[1] > CN_NOTICE || b[2] || b[3] ||
       len < 16 || len > s->limit + 16 || len % 16 || cn_get64(b + 8) != s->rx_seq) return 0;
    if (!transfer(s->socket, b + HEADER, len + TAG, 0) || !cn_hmac(s->rx_mac, b, HEADER + len, mac) ||
       !cn_equal(mac, b + HEADER + len, TAG)) return 0;
    // Caller gives a buffer with block padding space.
    if (capacity < len + 16 || !cn_aes(0, s->rx_enc, b + 16, b + HEADER, len, data, capacity, n) || *n > s->limit) return 0;
    *type = b[1];
    s->rx_seq++;
    return 1;
}

