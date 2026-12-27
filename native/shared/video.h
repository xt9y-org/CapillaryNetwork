#ifndef CN_VIDEO_H
#define CN_VIDEO_H
#include <stddef.h>
#include <stdint.h>

// Every host keyframe contains SPS/PPS and an IDR in Annex-B form.
static inline int cn_h264_idr(const uint8_t *p, size_t n) {
    for (size_t i = 0; i + 3 < n; i++) {
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 31) == 5) return 1;
    }
    return 0;
}

static inline uint8_t cn_clip_color(int v) {
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}
// Limited-range BT.709 NV12, with explicit coded height and visible crop.
static inline int cn_nv12_bgra(const uint8_t *src, size_t bytes, unsigned pitch,
    unsigned coded_height, unsigned x, unsigned y, unsigned w, unsigned h, uint32_t *dst) {
    if (!src || !dst || !w || !h || !pitch || !coded_height ||
        ((pitch | coded_height | x | y | w | h)&1u) || x > pitch || w > pitch - x ||
        y > coded_height || h > coded_height - y) return 0;
    uint64_t plane = (uint64_t)pitch*coded_height;
    if (plane > bytes || plane / 2 > bytes - (size_t)plane) return 0;
    const uint8_t *uv = src + (size_t)plane;
    for (unsigned row = 0; row < h; row++) {
        const uint8_t *luma = src + (size_t)(row + y)*pitch + x;
        const uint8_t *chroma = uv + (size_t)((row + y) / 2)*pitch + x;
        for (unsigned col = 0; col < w; col += 2) {
            int u = (int)chroma[col] - 128, v = (int)chroma[col + 1] - 128;
            int red = 459 * v, green = -55 * u - 136 * v, blue = 541 * u;
            for (unsigned k = 0; k < 2; k++) {
                int l = 298 * ((int)luma[col + k] - 16);
                dst[(size_t)row*w + col + k] = 0xff000000u |
                    ((uint32_t)cn_clip_color((l + red + 128) >> 8) << 16) |
                    ((uint32_t)cn_clip_color((l + green + 128) >> 8) << 8) |
                    cn_clip_color((l + blue + 128) >> 8);
            }
        }
    }
    return 1;
}
#endif
