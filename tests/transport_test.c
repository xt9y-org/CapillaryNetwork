#include "../native/shared/transport.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
typedef struct {
    cn_socket listener;
    uint8_t key[32];
    int mode;
} Fixture;
static void *server(void *arg) {
    Fixture *f = arg;
    cn_socket sock = accept(f->listener, NULL, NULL);
    assert(sock != CN_BAD);
    cn_session s;
    int auth = cn_session_open(&s, sock, f->key, 1, CN_LIMIT);
    if (f->mode == 1) {
        assert(!auth);
        cn_close(sock);
        return NULL;
    }
    assert(auth);
    uint8_t type, buf[256];
    uint32_t n = 0;
    assert(cn_recv(&s, &type, buf, sizeof(buf), &n) && type == CN_PING && n == 8);
    assert(!memcmp(buf, "pingpong", 8));
    assert(cn_send(&s, CN_PONG, buf, n));
    if (f->mode == 2) {
        // Forged record with correct sequence and sizing but no valid MAC.
        uint8_t fake[80] = {0};
        fake[0] = CN_VERSION;
        fake[1] = CN_VIDEO;
        cn_put32(fake + 4, 16);
        cn_put64(fake + 8, 1);
        assert(send(sock, fake, sizeof(fake), 0) == sizeof(fake));
    } else {
        assert(cn_recv(&s, &type, buf, sizeof(buf), &n) && type == CN_CLIP && n == 0);
        // Replay a previously authenticated record with the wrong sequence.
        assert(cn_send(&s, CN_CLIP, "test", 4));
        assert(send(sock, s.tx_buf, 80, 0) == 80);
    }
    cn_session_free(&s);
    cn_close(sock);
    return NULL;
}

static void run(int mode) {
    Fixture f = {0};
    f.mode = mode;
    assert(cn_random(f.key, 32));
    f.listener = cn_listen(0);
    assert(f.listener != CN_BAD);
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    assert(!getsockname(f.listener, (struct sockaddr*)&addr, &len));
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, server, &f));
    cn_socket sock = cn_connect("127.0.0.1", ntohs(addr.sin_port));
    assert(sock != CN_BAD);
    uint8_t key[32];
    memcpy(key, f.key, 32);
    if (mode == 1) key[0] ^= 1;
    cn_session s;
    int auth = cn_session_open(&s, sock, key, 0, CN_LIMIT);
    if (mode == 1) assert(!auth);
    else {
        assert(auth);
        assert(cn_send(&s, CN_PING, "pingpong", 8));
        uint8_t type, buf[256];
        uint32_t n;
        assert(cn_recv(&s, &type, buf, sizeof(buf), &n) && type == CN_PONG && n == 8);
        assert(!memcmp(buf, "pingpong", 8));
        assert(!cn_send(&s, CN_VIDEO, buf, CN_LIMIT + 1));
        if (mode == 0) {
            assert(cn_send(&s, CN_CLIP, "", 0));
            assert(cn_recv(&s, &type, buf, sizeof(buf), &n) && type == CN_CLIP && n == 4 && !memcmp(buf, "test", 4));
        }
        assert(!cn_recv(&s, &type, buf, sizeof(buf), &n));
        cn_session_free(&s);
    }
    cn_close(sock);
    assert(!pthread_join(thread, NULL));
    cn_close(f.listener);
}

int main(void) {
    uint8_t key[32], decoded[32];
    char hex[65];
    assert(cn_random(key, 32));
    cn_hex(key, hex);
    assert(cn_unhex(hex, decoded) && cn_equal(key, decoded, 32));
    assert(!cn_unhex("invalid", decoded));
    run(0);
    run(1);
    run(2);
    puts("PASS: bidirectional encrypted records, key parsing, wrong key, size bounds, replay and tampered MAC");
    return 0;
}
