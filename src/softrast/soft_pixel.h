/*
 * The rasteriser's framebuffer pixel format.
 *
 * Default: RGB565. The ST7789 takes RGB565 over SPI, so the rasteriser now
 * stores exactly what the panel needs and the scanout has no conversion pass
 * (see bench/RESULTS.md, tier 2 item 5). That halves the framebuffer's PSRAM
 * traffic and removes the conversion stream entirely.
 *
 * `-DESP_SOFT_ARGB8888` builds the old 32-bit r,g,b,a buffer instead. It exists
 * only to A/B the change on the same silicon: the display layer converts it the
 * way it used to. Do not ship it.
 */
#ifndef SOFT_PIXEL_H
#define SOFT_PIXEL_H

#include <stdint.h>

#ifdef ESP_SOFT_ARGB8888
typedef uint32_t soft_pixel_t;   // r,g,b,a bytes (little endian: r is the low byte)
#else
typedef uint16_t soft_pixel_t;   // rrrrrggggggbbbbb
#endif

// 8-bit -> RGB565. Truncating, exactly like the conversion pass the display
// layer used to run, so the panel sees the same quantisation either way and the
// 565 build's output is comparable with the old pushed frames.
static inline uint16_t soft_pack565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t) (((uint32_t) (r & 0xF8) << 8) |
                       ((uint32_t) (g & 0xFC) << 3) |
                       ((uint32_t) b >> 3));
}

// Post-aliasing expansion: x*255/31 without a divide, exact at both ends.
static inline uint8_t soft_expand5(uint32_t v) {
    return (uint8_t) ((v << 3) | (v >> 2));
}

static inline uint8_t soft_expand6(uint32_t v) {
    return (uint8_t) ((v << 2) | (v >> 4));
}

// Guard the ARGB8888 A/B build's buffer against accidental use: it is 4 bytes a
// pixel, so code that assumes sizeof(soft_pixel_t) == 2 is wrong there. The
// display layer and main.cpp both go through the helpers below.
static inline soft_pixel_t soft_pixel_pack(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
#ifdef ESP_SOFT_ARGB8888
    return (soft_pixel_t) (r | ((uint32_t) g << 8) | ((uint32_t) b << 16) |
                           ((uint32_t) a << 24));
#else
    (void) a;
    return soft_pack565(r, g, b);
#endif
}

static inline uint16_t soft_pixel_to_565(soft_pixel_t p) {
#ifdef ESP_SOFT_ARGB8888
    return soft_pack565((uint8_t) p, (uint8_t) (p >> 8), (uint8_t) (p >> 16));
#else
    return p;
#endif
}

// Split a stored pixel back into 8-bit components. Only blending and the debug
// dump need this; on a 565 build the values are the 5/6/5 levels expanded.
static inline void soft_pixel_unpack(soft_pixel_t p, uint8_t *r, uint8_t *g, uint8_t *b) {
#ifdef ESP_SOFT_ARGB8888
    *r = (uint8_t) p;
    *g = (uint8_t) (p >> 8);
    *b = (uint8_t) (p >> 16);
#else
    *r = soft_expand5((uint32_t) (p >> 11) & 0x1F);
    *g = soft_expand6((uint32_t) (p >> 5) & 0x3F);
    *b = soft_expand5((uint32_t) p & 0x1F);
#endif
}

// Apparent luminance 0..255, for the ASCII frame dump.
static inline uint8_t soft_pixel_lum(soft_pixel_t p) {
    uint8_t r, g, b;
    soft_pixel_unpack(p, &r, &g, &b);
    return (uint8_t) (((int) r * 3 + (int) g * 6 + (int) b) / 10);
}

#endif
