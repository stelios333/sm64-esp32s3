/*
 * Hooks the platform layer calls into at the end of each frame, and the
 * objects the dummy platform layer exports. Keeping the declarations in one
 * small header means main.cpp does not have to know about sm64's internals.
 */
#ifndef ESP_PLATFORM_H
#define ESP_PLATFORM_H

#include <stdbool.h>
#include <stdint.h>

#include "macros.h"
#include "gfx/gfx_rendering_api.h"
#include "macros.h"
#include "gfx/gfx_window_manager_api.h"

#ifdef __cplusplus
extern "C" {
#endif

// Dummy display/input backend.
extern struct GfxWindowManagerAPI esp_window_api;
// Dummy renderer: counts what the game draws, draws nothing.
extern struct GfxRenderingAPI esp_rendering_api;

// Boot the game engine. Returns once the engine is initialised and the first
// level script has run; from then on sm64_produce_one_frame() advances it.
// Zeroes the .psram_bss region (NOLOAD, so not zeroed by the startup code) and
// claims it from the PSRAM heap, which is registered over the same addresses.
bool sm64_psram_init(void);
// True once the region has been claimed; PSRAM heap queries are only valid
// after that.
bool sm64_psram_claimed(void);
// Bounds of the static PSRAM region, for reporting.
void *sm64_psram_bss_start(void);
void *sm64_psram_bss_end(void);

void sm64_main(void);
void sm64_produce_one_frame(void);

// Called by sm64_main() when the engine is up, and by the frame loop after
// every frame. Phase 1 uses them to drive the N-frame run and print stats.
void platform_setup_done(void);
void platform_frame_done(void);

// Counters filled in by the dummy renderer, for the phase-1 size/behaviour
// report.
struct esp_gfx_stats {
    uint32_t frames;
    uint32_t draw_calls;
    uint32_t triangles;
    uint32_t textures_uploaded;
    // Sum of the time spent inside sm64_produce_one_frame(), excluding the
    // per-frame vTaskDelay and the reporting hook. On the board this is the
    // only number that separates engine cost from the 1-tick sleep.
    uint32_t engine_us;
};
extern struct esp_gfx_stats esp_gfx_stats;

#ifdef __cplusplus
}
#endif

#endif
