#include "../native/shared/device.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    uint8_t a[32] = {1}, b[32] = {2}, id[32], again[32], other[32];
    assert(cn_device_id(a, id) && cn_device_id(a, again) && cn_device_id(b, other));
    assert(cn_equal(id, again, 32) && !cn_equal(id, other, 32) && !cn_equal(id, a, 32));
    assert(CN_AUDIO_MAX % 4 == 0 && CN_DISCOVER_SIZE == 40);
    puts("PASS: stable domain-separated device ID, distinct IDs, wire limits");
}
