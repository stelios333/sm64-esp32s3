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
// Dual-core band split, on by default; -DESP_SOFT_DUALCORE=0 is the
// single-core A/B. Defined here so consumers see the same default.
#ifndef ESP_SOFT_DUALCORE
#define ESP_SOFT_DUALCORE 1
#endif
#if ESP_SOFT_DUALCORE
// Dual-core band split (-DESP_SOFT_DUALCORE): own-core rasterize time per
// core and the worker task's minimum free stack, in words.
extern uint32_t esp_soft_dual_main_us;
extern uint32_t esp_soft_dual_worker_us;
extern uint32_t esp_soft_dual_stack_hwm;
extern uint32_t esp_soft_dual_head_us;
extern uint32_t esp_soft_dual_wake_us;
extern uint32_t esp_soft_dual_wait_us;
extern uint32_t esp_soft_dual_pick_us;
extern uint32_t esp_soft_dual_single_us;
extern uint32_t esp_soft_dual_imb_us;
extern uint32_t esp_soft_flush_hist[9];
extern uint32_t esp_soft_flush_hist_tris[9];
#endif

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
