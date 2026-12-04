#pragma once
#include <stdint.h>

/* Decode a baseline JPEG into `out` (out_w x out_h, nearest scaling) with row
 * stride `out_stride` pixels; RGBA8888 (PSP byte order) or RGB565.
 * `scratch` must hold the decoded planes (w*h*3 bytes is always enough).
 * Returns 1 on success. */
int jpeg_decode(const uint8_t *data, uint32_t len, uint8_t *scratch, uint32_t scratch_len,
                void *out, int out_stride, int out_w, int out_h, int fmt565);
