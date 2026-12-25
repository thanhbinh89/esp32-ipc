#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Reduce a packed O_UYY_E_VYY frame (see osd.c for the layout) to little-endian
 * RGB565, averaging 2x2 luma at each sample point.
 *
 * src_w / dst_w must be even and src_h / dst_h must be even, both exact. The
 * source must already be coherent with the CPU cache, which frames from the
 * capture device are.
 *
 * This runs on the CPU on purpose. The PPA can do the same job, but takes 69 ms
 * per 1080p frame on an idle system, whatever the output size: it has to read all
 * 3 MB of the frame. Sampling touches only the rows it needs, and at 240x270
 * takes ~18 ms.
 */
void yuv420_sample_rgb565(const uint8_t *src, int src_w, int src_h,
                          uint16_t *dst, int dst_w, int dst_h);

#ifdef __cplusplus
}
#endif
