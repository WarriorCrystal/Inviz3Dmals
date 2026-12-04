#pragma once
#include <stdint.h>

/* Decode an 8-bit RGB/RGBA, non-interlaced PNG to packed RGB (malloc'd), or NULL. */
uint8_t *png_decode_rgb(const uint8_t *png, uint32_t size, int *w, int *h);
