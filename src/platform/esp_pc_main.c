/*
 * Platform layer: the ESP32-S3 replacement for src/pc/pc_main.c.
 *
 * Phase 1 is deliberately dumb: no display, no audio, no input. The point is
 * to get the whole engine - game logic, display-list building, RSP command
 * interpretation in gfx_pc.c, and audio synthesis - running on the real
 * Xtensa core and to get honest section sizes out of the linker.
 *
 * The four abstractions the port already exposes (GfxWindowManagerAPI,
 * GfxRenderingAPI, AudioAPI, ControllerAPI) are implemented here, so the game
 * above them is unmodified. Later phases swap the implementations, not the
 * engine.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include "sm64.h"
#include "game/memory.h"
#include "game/game_init.h"
#include "audio/external.h"

#include "gfx/gfx_pc.h"
#include "gfx/gfx_rendering_api.h"
#include "gfx/gfx_window_manager_api.h"
#include "audio/audio_api.h"
#include "audio/audio_null.h"

#include "esp_platform.h"
#include "esp_boot_level.h"
#include "esp_save.h"

#ifdef ENABLE_SOFTRAST
#include "softrast/gfx_soft.h"
#endif
#include "sm64_log.h"

// ---------------------------------------------------------------------------
// Globals the engine expects the platform layer to define (they live in
// pc_main.c on the PC port).
// ---------------------------------------------------------------------------

OSMesg gMainReceivedMesg;
OSMesgQueue gSIEventMesgQueue;

s8 gResetTimer;
s8 gNmiResetBarsTimer;
s8 gDebugLevelSelect;
s8 gShowProfiler;
s8 gShowDebugText;

extern void gfx_run(Gfx *commands);
extern void thread5_game_loop(void *arg);
extern void create_next_audio_buffer(s16 *samples, u32 num_samples);
void game_loop_one_iteration(void);

static struct AudioAPI *audio_api;
static struct GfxWindowManagerAPI *wm_api;
static struct GfxRenderingAPI *rendering_api;

static bool sInited;

// The audio task is never dispatched off-core yet; the buffer is produced
// synchronously in produce_one_frame().
void dispatch_audio_sptask(UNUSED struct SPTask *spTask) {
}

void set_vblank_handler(UNUSED s32 index, UNUSED struct VblankHandler *handler,
                        UNUSED OSMesgQueue *queue, UNUSED OSMesg *msg) {
}

void exec_display_list(struct SPTask *spTask) {
    if (!sInited) {
        return;
    }
    gfx_run((Gfx *) spTask->task.t.data_ptr);
}

// ---------------------------------------------------------------------------
// Frame production - same structure as the PC port, so the engine sees the
// same call order.
// ---------------------------------------------------------------------------

#define SAMPLES_HIGH 544
#define SAMPLES_LOW 528

void sm64_produce_one_frame(void) {
    int64_t t0 = esp_timer_get_time();
    gfx_start_frame();
    game_loop_one_iteration();

    int samples_left = audio_api->buffered();
    u32 num_audio_samples =
        samples_left < (u32) audio_api->get_desired_buffered() ? SAMPLES_HIGH : SAMPLES_LOW;

    static s16 audio_buffer[SAMPLES_HIGH * 2 * 2];
    for (int i = 0; i < 2; i++) {
        create_next_audio_buffer(audio_buffer + i * (num_audio_samples * 2), num_audio_samples);
    }
    audio_api->play((const uint8_t *) audio_buffer, 2 * num_audio_samples * 4);

    gfx_end_frame();

    esp_gfx_stats.engine_us += (uint32_t) (esp_timer_get_time() - t0);

    platform_frame_done();

    // This loop owns the CPU for the whole run. FreeRTOS's idle task never
    // gets scheduled, so the task watchdog would fire on any long frame; yield
    // explicitly to keep the scheduler (and the UART driver's locks) alive.
    vTaskDelay(1);
}

// ---------------------------------------------------------------------------
// Engine bring-up
// ---------------------------------------------------------------------------

void sm64_main(void) {
    // Zero .psram_bss (NOLOAD, so the startup code does not) and make sure the
    // PSRAM heap has been told to keep its hands off it.
    sm64_psram_init();

    // Bring the save image up before the engine reads it: thread5_game_loop()
    // calls save_file_load_all() during setup. This is also where the fake
    // file that skips the intro cutscene is planted (esp_save.c).
    esp_save_init();

    // If -DSM64_BOOT_LEVEL is set, put the game into its debug level-select
    // state so the entry script can start a level directly (esp_boot_level.c).
    esp_boot_level_init();

#ifdef USE_SYSTEM_MALLOC
    main_pool_init();
    gGfxAllocOnlyPool = alloc_only_pool_init();
    gEffectsMemoryPool = mem_pool_init(0x4000, MEMORY_POOL_LEFT);
#else
    static u64 pool[0x165000 / 8 / 4 * sizeof(void *)];
    main_pool_init(pool, pool + sizeof(pool) / sizeof(pool[0]));
    gEffectsMemoryPool = mem_pool_init(0x4000, MEMORY_POOL_LEFT);
#endif

    // No config file on the device yet; defaults are in configfile.c.
#ifdef ENABLE_SOFTRAST
    rendering_api = &gfx_soft_api;
#else
    rendering_api = &esp_rendering_api;
#endif
    wm_api = &esp_window_api;

    gfx_init(wm_api, rendering_api, "Super Mario 64", false);

    audio_api = &audio_null;

    audio_init();
    sound_init();

    thread5_game_loop(NULL);
    sInited = true;

    platform_setup_done();
}
