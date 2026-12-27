#include "../native/shared/video.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(void) {
    // 6x4 coded surface, 8-byte stride, visible lower-right 4x2 crop.
    uint8_t nv12[48];
    memset(nv12, 16, 32);
    memset(nv12 + 32, 128, 16);
    for (unsigned y = 2; y < 4; y++) for (unsigned x = 2; x < 6; x++) nv12[y * 8 + x] = 235;
    uint32_t bgra[8] = {0};
    assert(cn_nv12_bgra(nv12, sizeof(nv12), 8, 4, 2, 2, 4, 2, bgra));
    for (unsigned i = 0; i < 8; i++) assert(bgra[i] == 0xffffffffu);
    assert(!cn_nv12_bgra(nv12, sizeof(nv12)-1, 8, 4, 2, 2, 4, 2, bgra));
    assert(!cn_nv12_bgra(nv12, sizeof(nv12), 8, 4, 6, 2, 4, 2, bgra));
    assert(!cn_nv12_bgra(nv12, sizeof(nv12), 8, 4, 1, 2, 4, 2, bgra));
    uint8_t idr[] = {0, 0, 0, 1, 0x67, 1, 2, 0, 0, 1, 0x65, 0x88};
    uint8_t delta[] = {0, 0, 0, 1, 0x41, 0x88};
    assert(cn_h264_idr(idr, sizeof(idr)));
    assert(!cn_h264_idr(delta, sizeof(delta)));
    assert(!cn_h264_idr(idr, 3));
    puts("PASS: NV12 padded stride/crop, bounds and H.264 IDR detection");
}
