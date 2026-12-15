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

#ifdef ESP_AUDIO
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#endif

#include "sm64.h"
#include "game/memory.h"
#include "game/game_init.h"
#include "audio/external.h"

#include "gfx/gfx_pc.h"
#include "gfx/gfx_rendering_api.h"
#include "gfx/gfx_window_manager_api.h"
#include "audio/audio_api.h"
#include "audio/audio_null.h"
#if defined(ESP_AUDIO_NO_REVERB) || defined(ESP_AUDIO)
#include "audio/data.h"
#endif
#ifdef ESP_AUDIO
#include "audio/load.h"
#endif

#include "esp_platform.h"
#include "esp_boot_level.h"
#include "esp_save.h"
#include "esp_audio.h"
#include "esp_sound_data.h"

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

// The N64 audio thread is not used: the US path is driven synchronously by
// create_next_audio_buffer(). When -DESP_AUDIO is on, that runs on a core-0
// task kicked from exec_display_list() so it overlaps the raster; otherwise it
// runs inline in sm64_produce_one_frame().
void dispatch_audio_sptask(UNUSED struct SPTask *spTask) {
}

void set_vblank_handler(UNUSED s32 index, UNUSED struct VblankHandler *handler,
                        UNUSED OSMesgQueue *queue, UNUSED OSMesg *msg) {
}

#ifdef ESP_AUDIO
static bool sAudioAsync;
static void audio_frame_kick(void);
static void audio_frame_join(void);
#endif

#ifdef ESP_FRAME_PROFILE
// Measurement switch only (-DESP_FRAME_PROFILE). engine_us covers the whole
// frame: game logic, display-list building and gfx_run(). These counters split
// gfx_run() (raster + clear + fill + display-list walk) away from the game
// logic that produced the display list, so a frame-time report can say which
// half a change moved.
uint32_t esp_frame_gfx_us;
uint32_t esp_frame_rast_us;
uint32_t esp_frame_clear_us;
uint32_t esp_frame_fill_us;
extern uint32_t esp_soft_raster_us;
extern uint32_t esp_soft_clear_us;
extern uint32_t esp_soft_fill_us;
#endif

void exec_display_list(struct SPTask *spTask) {
    if (!sInited) {
        return;
    }
#ifdef ESP_AUDIO
    // Game logic has finished building this frame's display list, so the audio
    // sequence state is stable. Synthesise on core 0 while core 1 rasterises;
    // join before returning so the next game-logic frame cannot race it.
    if (sAudioAsync) {
        audio_frame_kick();
    }
#endif
#ifdef ESP_FRAME_PROFILE
    const int64_t p0 = esp_timer_get_time();
    const uint32_t r0 = esp_soft_raster_us;
    const uint32_t c0 = esp_soft_clear_us;
    const uint32_t f0 = esp_soft_fill_us;
#endif
    gfx_run((Gfx *) spTask->task.t.data_ptr);
#ifdef ESP_FRAME_PROFILE
    esp_frame_gfx_us += (uint32_t) (esp_timer_get_time() - p0);
    esp_frame_rast_us += esp_soft_raster_us - r0;
    esp_frame_clear_us += esp_soft_clear_us - c0;
    esp_frame_fill_us += esp_soft_fill_us - f0;
#endif
#ifdef ESP_AUDIO
    if (sAudioAsync) {
        audio_frame_join();
    }
#endif
}

// ---------------------------------------------------------------------------
// Frame production - same structure as the PC port, so the engine sees the
// same call order.
// ---------------------------------------------------------------------------

// One block is ~17 ms of audio, not a fixed number of samples. The engine
// splits a block into gAudioUpdatesPerFrame chunks and each chunk has to fit
// DEFAULT_LEN_1CH (0x140 bytes = 160 mono samples) in the staging buffers, so
// the block has to scale with the synthesis rate: 544 samples at 32 kHz, 376
// at 22.05 kHz. Feeding 544 at 22.05 kHz made 3 chunks of 181 samples, overran
// the staging buffer and corrupted static data (seen as gfx_rapi == 0 in
// gfx_flush). See D22.
// Round the block up to a multiple of 4 samples (8 bytes stereo): the ring
// copy and save paths need 16-byte-aligned blocks to use the vector copy.
#define SAMPLES_HIGH ((((ESP_AUDIO_SAMPLE_RATE * 17) / 1000) + 3) & ~3)
#define SAMPLES_LOW  ((((ESP_AUDIO_SAMPLE_RATE * 33) / 2000) + 3) & ~3)

// Two PCM blocks: the classic PC-port pacing, sized for a ~16 ms frame at
// 32 kHz (17 ms of audio per block). SAMPLES_HIGH/LOW scale with
// ESP_AUDIO_SAMPLE_RATE so a block always covers the same audio duration.
// The PCM scratch lives in PSRAM: internal DRAM is the scarce resource, and
// ~88 KB/s of audio traffic is nothing against the 35 MB/s PSRAM measured for
// the rasteriser (bench/RESULTS.md).
#define AUDIO_SCRATCH __attribute__((section(".psram_bss")))

static void audio_produce_blocks(u32 num_audio_samples) {
    static s16 audio_buffer[SAMPLES_HIGH * 2 * 2] AUDIO_SCRATCH __attribute__((aligned(16)));
    for (int i = 0; i < 2; i++) {
        create_next_audio_buffer(audio_buffer + i * (num_audio_samples * 2),
                                 num_audio_samples);
    }
    audio_api->play((const uint8_t *) audio_buffer, 2 * num_audio_samples * 4);
}

#ifdef ESP_AUDIO
// --- Audio synthesis on core 0 ---------------------------------------------
//
// The US audio path is synchronous: create_next_audio_buffer() reads the
// sequence-player state that game_loop_one_iteration() has just updated, so it
// must not run while game logic runs. It does not have to run during the
// raster either. After game logic, exec_display_list() hands the request to
// this task and then rasterises; the join after gfx_run() is the only
// synchronisation, so game logic can never race with the synthesiser.
//
// That makes the audio cost overlap with the raster instead of adding to the
// frame. When the raster is shorter than the synthesis (possible at 160x120),
// the join waits for the difference - still no worse than doing it inline.
#define ESP_AUDIO_MAX_BLOCKS 16
// Voices the mixer can carry and still stay faster than real time. The cost is
// in samples: a 544-sample block costs ~2.3 ms plus ~1.0 ms per voice. At
// 32 kHz that is 17 ms of audio (10 voices ~0.7x real time, 12 ~0.82x); at
// 22.05 kHz the block is 376 samples for the same 17 ms and costs 31 % less,
// so the cap has more headroom. It stays at 10 because extra voices are not
// audible on this speaker and the note pools are sized by it. See D18/D22.
#ifndef ESP_AUDIO_MAX_NOTES
#define ESP_AUDIO_MAX_NOTES 10
#endif
// create_next_audio_buffer() writes num_samples * 2 s16 = one stereo block.
#define ESP_AUDIO_BLOCK_BYTES (SAMPLES_HIGH * 2 * (int) sizeof(s16))
// Keep at least one frame plus this much audio queued. The ring is 743 ms at
// 22.05 kHz, so the cap below leaves room for the burst that refills it.
#define ESP_AUDIO_MARGIN_MS 20
#define ESP_AUDIO_MIN_TARGET_BYTES (60 * ESP_AUDIO_BYTES_PER_MS)   // 60 ms
#define ESP_AUDIO_MAX_TARGET_BYTES (400 * ESP_AUDIO_BYTES_PER_MS)  // 400 ms

static SemaphoreHandle_t sAudioKick;
static SemaphoreHandle_t sAudioDone;
static volatile uint32_t sAudioTargetBytes = 100 * ESP_AUDIO_BYTES_PER_MS;
static volatile uint32_t sPrevFrameUs = 40000;
static volatile uint32_t sAudioSynthUs;
static volatile uint32_t sAudioSynthBlocks;
static volatile uint32_t sGameUs;
static volatile uint32_t sJoinUs;
static volatile uint32_t sKickUs;
static volatile uint32_t sStartLatencyUs;
static volatile uint32_t sEndLatencyUs;
static volatile int sSynthCore = -1;
static volatile uint32_t sLastKickUs;
static volatile uint32_t sMaxKickUs;
static volatile uint32_t sLastKickBlocks;
static volatile uint32_t sSlowKicks;
static s16 sAudioSynthBuf[SAMPLES_HIGH * 2] AUDIO_SCRATCH __attribute__((aligned(16)));

// How many note slots are in use. A number that climbs over time means notes
// are leaking, which makes every synthesis block more expensive.
int esp_audio_note_count(void) {
    int n = 0;
    for (int i = 0; i < gMaxSimultaneousNotes; i++) {
        if (gNotes[i].enabled) {
            n++;
        }
    }
    return n;
}

uint32_t esp_audio_last_kick_us(void) {
    return sLastKickUs;
}

uint32_t esp_audio_max_kick_us(void) {
    return sMaxKickUs;
}

uint32_t esp_audio_last_kick_blocks(void) {
    return sLastKickBlocks;
}

uint32_t esp_audio_slow_kicks(void) {
    return sSlowKicks;
}

uint32_t esp_audio_synth_us(void) {
    return sAudioSynthUs;
}

uint32_t esp_audio_synth_blocks(void) {
    return sAudioSynthBlocks;
}

uint32_t esp_audio_game_us(void) {
    return sGameUs;
}

uint32_t esp_audio_join_us(void) {
    return sJoinUs;
}

uint32_t esp_audio_start_latency_us(void) {
    return sStartLatencyUs;
}

uint32_t esp_audio_end_latency_us(void) {
    return sEndLatencyUs;
}

int esp_audio_synth_core(void) {
    return sSynthCore;
}

static void audio_synth_task(void *) {
    for (;;) {
        xSemaphoreTake(sAudioKick, portMAX_DELAY);
        sSynthCore = xPortGetCoreID();
        sStartLatencyUs += (uint32_t) esp_timer_get_time() - sKickUs;
        const int target = (int) sAudioTargetBytes;
        const int64_t t0 = esp_timer_get_time();
        int64_t last_yield = t0;
        int blocks = 0;
        for (int i = 0; i < ESP_AUDIO_MAX_BLOCKS && audio_api->buffered() < target; i++) {
            create_next_audio_buffer(sAudioSynthBuf, SAMPLES_HIGH);
            audio_api->play((const uint8_t *) sAudioSynthBuf, ESP_AUDIO_BLOCK_BYTES);
            blocks++;
            // A block is normally 5-20 ms. If the mixer ever runs long (more
            // voices than the core can carry), this task would otherwise hold
            // core 0 without a break and trip the task watchdog on IDLE0.
            // One tick every 20 ms is <5% and keeps the idle task alive.
            if (esp_timer_get_time() - last_yield >= 20000) {
                vTaskDelay(1);
                last_yield = esp_timer_get_time();
            }
        }
        const uint32_t kick_us = (uint32_t) (esp_timer_get_time() - t0);
        sAudioSynthUs += kick_us;
        sAudioSynthBlocks += (uint32_t) blocks;
        sLastKickUs = kick_us;
        sLastKickBlocks = (uint32_t) blocks;
        if (kick_us > sMaxKickUs) {
            sMaxKickUs = kick_us;
        }
        if (kick_us > 250000) {
            sSlowKicks++;
            ESP_LOG("[audio] SLOW kick %u us, %d blocks, target %d, buffered %d, "
                    "notes %d/%d, upd %d\n",
                    (unsigned) kick_us, blocks, target,
                    audio_api->buffered(), esp_audio_note_count(),
                    gMaxSimultaneousNotes, gAudioUpdatesPerFrame);
        }
        sEndLatencyUs += (uint32_t) esp_timer_get_time() - sKickUs;
        xSemaphoreGive(sAudioDone);
    }
}

static void audio_frame_kick(void) {
    // Target = the previous frame's wall time plus a margin, converted to
    // stereo s16 bytes at ESP_AUDIO_SAMPLE_RATE. One frame of audio is the
    // minimum that keeps the DAC fed; the margin absorbs jitter. A fixed 100 ms
    // target underran in BOB at 160x2, where a frame is ~114 ms.
    uint32_t target = (sPrevFrameUs / 1000u + ESP_AUDIO_MARGIN_MS)
                      * ESP_AUDIO_BYTES_PER_MS;
    if (target < ESP_AUDIO_MIN_TARGET_BYTES) {
        target = ESP_AUDIO_MIN_TARGET_BYTES;
    } else if (target > ESP_AUDIO_MAX_TARGET_BYTES) {
        target = ESP_AUDIO_MAX_TARGET_BYTES;
    }
    sAudioTargetBytes = target;
    sKickUs = (uint32_t) esp_timer_get_time();
    xSemaphoreGive(sAudioKick);
}

static void audio_frame_join(void) {
    const int64_t j0 = esp_timer_get_time();
    const bool done = xSemaphoreTake(sAudioDone, pdMS_TO_TICKS(5000)) == pdTRUE;
    sJoinUs += (uint32_t) (esp_timer_get_time() - j0);
    if (!done) {
        static bool logged;
        if (!logged) {
            logged = true;
            ESP_LOG("[audio] synthesis join timed out\n");
        }
    }
}
#endif

// The frame loop owns core 1 for the whole run, so IDLE1 only gets scheduled
// when this task blocks. IDLE1 must run once inside the task watchdog's 5 s
// window or the WDT aborts - and that abort is the correct signal for a wedged
// frame, so the watchdog stays armed.
//
// Yielding every frame used to cost a whole 100 Hz tick: vTaskDelay(1) waits
// 0-10 ms (mean ~5 ms) of wall time per frame, which is most of the frame-time
// jitter in bench/RESULTS.md. Yield on a timer instead: one tick per second,
// not one per frame. That gives IDLE1 a 5x margin under the watchdog and costs
// <1 % of a frame, and a frame that really wedges still produces no yield, so
// the watchdog still fires. A 30-frame 320x240 run (~6 s) still gets five
// yields and cannot trip it.
#ifndef SM64_FRAME_YIELD_US
#define SM64_FRAME_YIELD_US 1000000
#endif
static int64_t sLastYieldUs;

void sm64_produce_one_frame(void) {
    int64_t t0 = esp_timer_get_time();
    gfx_start_frame();
#ifdef ESP_AUDIO
    const int64_t g0 = esp_timer_get_time();
#endif
    game_loop_one_iteration();
#ifdef ESP_AUDIO
    sGameUs += (uint32_t) (esp_timer_get_time() - g0);
#endif

#ifdef ESP_AUDIO
    if (!sAudioAsync)
#endif
    {
        int samples_left = audio_api->buffered();
        u32 num_audio_samples =
            samples_left < (u32) audio_api->get_desired_buffered() ? SAMPLES_HIGH : SAMPLES_LOW;
        audio_produce_blocks(num_audio_samples);
    }

    gfx_end_frame();

    const uint32_t frame_us = (uint32_t) (esp_timer_get_time() - t0);
    esp_gfx_stats.engine_us += frame_us;
#ifdef ESP_AUDIO
    sPrevFrameUs = frame_us;
#endif

    platform_frame_done();

    // Let IDLE1 run only when the watchdog needs it, not every frame.
    const int64_t now = esp_timer_get_time();
    if (now - sLastYieldUs >= (int64_t) SM64_FRAME_YIELD_US) {
        sLastYieldUs = now;
        vTaskDelay(1);
    }
}

// ---------------------------------------------------------------------------
// Engine bring-up
// ---------------------------------------------------------------------------

void sm64_main(void) {
    // Zero .psram_bss (NOLOAD, so the startup code does not) and make sure the
    // PSRAM heap has been told to keep its hands off it.
    sm64_psram_init();

    // The writable sound arrays live in .psram_bss; fill them from the
    // flash-resident copy before audio_init() reads them. No-op without
    // -DESP_AUDIO.
    sm64_sound_data_load();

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

#ifdef ESP_AUDIO
    // Experimental I2S output. The synthesiser task is only started if the
    // amplifier came up; otherwise the frame loop keeps the old silent path.
    if (esp_audio_i2s_init()) {
        sAudioKick = xSemaphoreCreateBinary();
        sAudioDone = xSemaphoreCreateBinary();
        audio_api = &audio_i2s;
        if (sAudioKick != NULL && sAudioDone != NULL
            && xTaskCreatePinnedToCore(audio_synth_task, "audio_synth", 6144, NULL, 4,
                                       NULL, 0) == pdPASS) {
            sAudioAsync = true;
        } else {
            ESP_LOG("[audio] synth task failed; staying silent\n");
            audio_api = &audio_null;
        }
    } else {
        audio_api = &audio_null;
    }
#else
    audio_api = &audio_null;
#endif

#ifdef ESP_AUDIO_NO_REVERB
    // Reverb is the largest single synthesis cost and the least noticeable on
    // a small mono speaker. Zeroing the window in every preset makes every
    // audio_reset_session() (level loads included) skip the reverb buffers and
    // mixing. This is an experimental-build switch, not the default.
    for (int i = 0; i < 18; i++) {
        gAudioSessionPresets[i].reverbWindowSize = 0;
    }
#endif

#ifdef ESP_AUDIO
    // Synthesis on this core costs about 1 ms per voice per 544-sample block.
    // At 32 kHz a block is 17 ms, so the stock 16-voice preset reaches real
    // time at ~14 voices: past that the ring can never refill, every kick does
    // the maximum work, and the frame collapses (bench/RESULTS.md 2026-12-01).
    // Cap polyphony before audio_reset_session() sizes the note pools.
    //
    // Same loop sets the synthesis rate (D22). audio_init() copies the preset
    // into gAudioBufferParameters, and heap.c derives resampleRate from it as
    // 32000/frequency, so the 32 kHz assets are resampled and pitch is
    // unchanged. Only entries with a nonzero frequency are live presets.
    for (int i = 0; i < 18; i++) {
        if (gAudioSessionPresets[i].frequency != 0) {
            gAudioSessionPresets[i].frequency = ESP_AUDIO_SAMPLE_RATE;
            if (gAudioSessionPresets[i].maxSimultaneousNotes > ESP_AUDIO_MAX_NOTES) {
                gAudioSessionPresets[i].maxSimultaneousNotes = ESP_AUDIO_MAX_NOTES;
            }
        }
    }
    ESP_LOG("[audio] synthesis %u Hz, polyphony capped at %d voices\n",
            (unsigned) ESP_AUDIO_SAMPLE_RATE, ESP_AUDIO_MAX_NOTES);
#endif

    audio_init();
    sound_init();

    thread5_game_loop(NULL);
    sInited = true;

    platform_setup_done();
}
