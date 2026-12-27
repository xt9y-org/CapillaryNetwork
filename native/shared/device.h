#ifndef CN_DEVICE_H
#define CN_DEVICE_H
#include "transport.h"
// Public discovery identifier: domain-separated fingerprint of a random 256-bit pairing secret.
static inline int cn_device_id(const uint8_t key[32], uint8_t id[32]) {
    const char label[] = "CapillaryNetwork/device/v1";
    return cn_hmac(key, label, sizeof(label)-1, id);
}
#define CN_DISCOVER_REQUEST "CN_FIND2"
#define CN_DISCOVER_REPLY "CN_HOST2"
#define CN_DISCOVER_SIZE 40
#define CN_AUDIO_RATE 48000
#define CN_AUDIO_CHANNELS 2
#define CN_AUDIO_MAX 16384
#endif
