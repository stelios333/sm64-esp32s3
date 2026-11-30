#ifndef GFX_SOFT_H
#define GFX_SOFT_H

#include <stdint.h>

#include "gfx_rendering_api.h"
#include "soft_pixel.h"

extern struct GfxRenderingAPI gfx_soft_api;
extern soft_pixel_t *gfx_output;

// ESP32 port additions: counters the phase-1-style frame loop in src/main.cpp
// reports. Times are cumulative microseconds; the loop divides by its frame
// count. Load counters are cumulative too.
extern uint32_t esp_soft_raster_us;   // inside draw_triangles()
extern uint32_t esp_soft_texcache_bytes;
extern uint32_t esp_soft_triangles;
extern uint32_t esp_soft_fragments;         // pixels covered, before depth test
extern uint32_t esp_soft_fragments_passed;  // ...and after
extern uint32_t esp_soft_texels;            // texture reads
extern uint32_t esp_soft_clear_us;          // depth clear (PSRAM streaming write)
extern uint32_t esp_soft_fill_us;           // solid rects, i.e. the sky fill

// Called once per frame by the window manager before the panel push, so the
// display layer can get at the finished frame and state without depending on
// the rasteriser's internals.
void esp_soft_present_hook(void);

// Census dump (-DESP_SOFT_CENSUS): one line per shader program that has drawn,
// with its share of the frame. Empty unless the census is compiled in.
#ifdef __cplusplus
extern "C"
#endif
void esp_soft_census_report(void);

#endif
