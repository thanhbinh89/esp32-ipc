#include <stddef.h>

#include "yuv_sample.h"

static inline int clamp8(int v) {
    return v < 0 ? 0 : v > 255 ? 255 : v;
}

void yuv420_sample_rgb565(const uint8_t *src, int src_w, int src_h,
                          uint16_t *dst, int dst_w, int dst_h) {
    const int stride = src_w + (src_w >> 1);
    const int row_step = src_h / dst_h;
    const int group_step = src_w / dst_w / 2 * 3; /* one [C Y Y] group per pixel pair */

    for (int y = 0; y < src_h; y += row_step) {
        const uint8_t *even = src + (size_t)y * stride; /* [U Y Y] */
        const uint8_t *odd = even + stride;             /* [V Y Y] */

        for (int i = 0; i < stride; i += group_step) {
            const int luma = (even[i + 1] + even[i + 2] + odd[i + 1] + odd[i + 2]) >> 2;
            const int u = even[i] - 128;
            const int v = odd[i] - 128;

            /* BT.601, limited range: what the ISP delivers. */
            const int c = 298 * (luma - 16) + 128;
            const int r = clamp8((c + 409 * v) >> 8);
            const int g = clamp8((c - 100 * u - 208 * v) >> 8);
            const int b = clamp8((c + 516 * u) >> 8);

            *dst++ = (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
        }
    }
}
