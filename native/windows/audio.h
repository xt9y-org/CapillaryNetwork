#ifndef CN_CLIENT_AUDIO_H
#define CN_CLIENT_AUDIO_H
#include <mmsystem.h>
#include "../shared/device.h"
#define CN_AUDIO_BUFFERS 6
// Bounded native Windows PCM playback.
typedef struct {
    HWAVEOUT device;
    WAVEHDR headers[CN_AUDIO_BUFFERS];
    uint8_t data[CN_AUDIO_BUFFERS][CN_AUDIO_MAX];
    unsigned prepared;
} AudioPlayer;

static void audio_close(AudioPlayer *a) {
    if (!a->device) return;
    waveOutReset(a->device);
    for (unsigned i = 0; i < a->prepared; i++) waveOutUnprepareHeader(a->device, &a->headers[i], sizeof(WAVEHDR));
    waveOutClose(a->device);
    a->device = NULL;
    a->prepared = 0;
}

static int audio_open(AudioPlayer *a) {
    WAVEFORMATEX fmt = {0};
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = CN_AUDIO_RATE;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = CN_AUDIO_RATE*4;
    if (waveOutOpen(&a->device, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) return 0;
    for (unsigned i = 0; i < CN_AUDIO_BUFFERS; i++) {
        WAVEHDR *h = &a->headers[i];
        h->lpData = (LPSTR)a->data[i];
        h->dwBufferLength = CN_AUDIO_MAX;
        if (waveOutPrepareHeader(a->device, h, sizeof(*h)) != MMSYSERR_NOERROR) {
            audio_close(a);
            return 0;
        }
        a->prepared++;
    }
    return 1;
}

static int audio_play(AudioPlayer *a, const uint8_t *p, uint32_t n) {
    if (!a->device || !n || n > CN_AUDIO_MAX || n % 4) return 0;
    for (unsigned i = 0; i < a->prepared; i++) {
        WAVEHDR *h = &a->headers[i];
        if (!(h->dwFlags & WHDR_INQUEUE)) {
            memcpy(h->lpData, p, n);
            h->dwBufferLength = n;
            return waveOutWrite(a->device, h, sizeof(*h)) == MMSYSERR_NOERROR;
        }
    }
    return 1; // Drop excess audio rather than delaying video.
}
#endif
