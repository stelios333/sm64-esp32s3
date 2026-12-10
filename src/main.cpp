// Phase 1 entry point: boot the engine, run N frames, print what happened.
//
// No display and no audio yet, so all the reporting goes over the UART.

#include <Arduino.h>
#include <esp_heap_caps.h>
#include "multi_heap.h"
#include <esp_timer.h>

#include "esp_platform.h"

#ifdef ENABLE_SOFTRAST
#include "softrast/gfx_soft.h"
#include <PR/gbi.h>
#include "gfx/gfx_pc.h"
#endif
#ifdef ENABLE_DISPLAY
#include "esp_display.h"
#endif

#ifdef ESP_FRAME_PROFILE
extern "C" uint32_t esp_frame_gfx_us;
extern "C" uint32_t esp_frame_rast_us;
extern "C" uint32_t esp_frame_clear_us;
extern "C" uint32_t esp_frame_fill_us;
extern "C" uint32_t esp_frame_vtx_us;
extern "C" uint32_t esp_frame_tri_us;
extern "C" uint32_t esp_frame_cmds;
extern "C" uint32_t esp_frame_flushes;
extern "C" uint32_t esp_frame_opcode[256];
#endif

#include "sm64_log.h"

#ifdef ESP_AUDIO
extern "C" uint32_t esp_audio_synth_us(void);
extern "C" uint32_t esp_audio_synth_blocks(void);
extern "C" uint32_t esp_audio_dropped_bytes(void);
extern "C" uint32_t esp_audio_game_us(void);
extern "C" uint32_t esp_audio_join_us(void);
extern "C" uint32_t esp_audio_start_latency_us(void);
extern "C" uint32_t esp_audio_end_latency_us(void);
extern "C" int esp_audio_synth_core(void);
extern "C" uint32_t esp_audio_last_kick_us(void);
extern "C" uint32_t esp_audio_max_kick_us(void);
extern "C" uint32_t esp_audio_last_kick_blocks(void);
extern "C" uint32_t esp_audio_slow_kicks(void);
extern "C" int esp_audio_note_count(void);
#endif

// How many frames to run before reporting. The intro level script runs the
// castle grounds; enough frames to get past setup and into steady state.
// Overridable from the build: every softrast env sets 30, because a frame there
// costs 40-150 ms and 60 frames would add a minute per run for nothing.
//
// 0 means "no limit": run until the board is reset (env:tdeck-soft-run). The
// per-frame pacing, the display push and the watchdog yield are all unchanged;
// only the stop condition and the reporting cadence differ.
#ifndef SM64_FRAMES
#define SM64_FRAMES 30
#endif

// tdeck-soft-run defines this instead of passing -DSM64_FRAMES=0, because the
// env inherits -DSM64_FRAMES=30 from tdeck-soft and gcc warns about a macro
// redefined on the command line. Undefining it in the source is silent.
#if defined(SM64_FREE_RUN)
#undef SM64_FRAMES
#define SM64_FRAMES 0
#endif

// Frame interval for progress lines when the frame count is unlimited. The
// UART is polled and blocking, so these are deliberately sparse: 30 frames is
// about 3 s of wall time at 320x240.
#ifndef SM64_REPORT_EVERY
#define SM64_REPORT_EVERY 30
#endif

static int sFramesLeft;
static bool sFreeRun;
static uint32_t sFrameNo;
static int64_t sStartUs;

// Triangles actually submitted this run. The dummy renderer counts them in
// esp_gfx_stats; the software rasteriser counts its own.
static uint32_t scene_triangles(void) {
#ifdef ENABLE_SOFTRAST
    return esp_soft_triangles;
#else
    return esp_gfx_stats.triangles;
#endif
}

#ifdef ENABLE_SOFTRAST
// Sanity check that the rasteriser produced an image and not a blank or
// garbage buffer. There is no display attached yet, so this is the only
// evidence that the frame is real: a coarse ASCII luminance map of the last
// frame, plus how much of it is non-black and a checksum.
static void dump_frame_ascii(void) {
    const uint32_t w = gfx_current_dimensions.width;
    const uint32_t h = gfx_current_dimensions.height;
    if (gfx_output == NULL || w == 0 || h == 0) {
        ESP_LOG("[soft] no framebuffer to dump\n");
        return;
    }

    // Checksum in the *panel's* domain, so a 565 build and the ARGB8888 A/B
    // build can be compared directly: both sum soft_pixel_to_565() of every
    // pixel. A blend that reads the framebuffer back differs between the two
    // by the 5/6/5 round trip, so the sums are not expected to be equal, but
    // they should be close - a channel swap or a bad pack moves them a lot.
    uint32_t nonzero = 0;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < w * h; i++) {
        sum += soft_pixel_to_565(gfx_output[i]);
        if (soft_pixel_lum(gfx_output[i]) != 0) {
            nonzero++;
        }
    }
    ESP_LOG("[soft] frame %ux%u nonzero=%u%% checksum=%08x\n", (unsigned) w,
            (unsigned) h, (unsigned) ((uint64_t) nonzero * 100 / (w * h)),
            (unsigned) sum);

#ifdef ESP_SOFT_DUMP_FRAME
    // Full frame as RGB565 hex, 64 pixels per line (`y x0 hex...`), for the
    // host-side A/B in 08-testing-and-debug.md. 320x240 is 307 KB of text,
    // ~27 s at 115200, so this is a one-off gate behind a flag, not a normal
    // run.
    static const char hex[] = "0123456789abcdef";
    const uint32_t CHUNK = 64;
    ESP_LOG("[frame] begin %u %u\n", (unsigned) w, (unsigned) h);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x0 = 0; x0 < w; x0 += CHUNK) {
            const uint32_t n = (w - x0 < CHUNK) ? (w - x0) : CHUNK;
            char line[CHUNK * 4 + 1];
            for (uint32_t i = 0; i < n; i++) {
                const uint16_t v = soft_pixel_to_565(gfx_output[y * w + x0 + i]);
                line[i * 4 + 0] = hex[(v >> 12) & 0xF];
                line[i * 4 + 1] = hex[(v >> 8) & 0xF];
                line[i * 4 + 2] = hex[(v >> 4) & 0xF];
                line[i * 4 + 3] = hex[v & 0xF];
            }
            line[n * 4] = 0;
            ESP_LOG("[frame] %u %u %s\n", (unsigned) y, (unsigned) x0, line);
        }
    }
    ESP_LOG("[frame] end\n");
#endif

    static const char ramp[] = " .:-=+*#%@";
    const uint32_t cols = 40;
    const uint32_t rows = 20;
    char line[cols + 1];
    for (uint32_t ry = 0; ry < rows; ry++) {
        for (uint32_t rx = 0; rx < cols; rx++) {
            uint32_t x = (rx * w) / cols;
            uint32_t y = (ry * h) / rows;
            uint32_t lum = soft_pixel_lum(gfx_output[y * w + x]);
            line[rx] = ramp[lum * (sizeof(ramp) - 2) / 255];
        }
        line[cols] = 0;
        ESP_LOG("[soft] |%s|\n", line);
    }
}
#endif

#ifdef ENABLE_SOFTRAST
// Measure the memory path the renderer depends on, once, at boot. Streaming
// writes to PSRAM are what the depth clear, the sky fill and the framebuffer
// stores all cost, and the rasteriser is bandwidth-bound, so this number is the
// denominator for every optimisation estimate in the plan.
//
// It also settles whether a DMA clear is worth building: GDMA copies measured
// 39.5 MB/s against 34.7 MB/s for a CPU memset, and an async memcpy has no
// memset form, so a DMA clear means copying from a full-size source - twice the
// traffic for a 14 % faster engine. It loses. Measured 2026-11-29.
static void bench_memory(void) {
    const size_t pixels = 320u * 240u;
    const size_t bytes = pixels * 4;
    const size_t kbytes = bytes / 1024;

    uint32_t *dst = (uint32_t *) heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    uint32_t *src = (uint32_t *) heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (dst == NULL || src == NULL) {
        if (dst) heap_caps_free(dst);
        if (src) heap_caps_free(src);
        return;
    }

    memset(src, 0x5A, bytes);

    // 32-bit streaming stores: the framebuffer/clear path.
    int64_t t0 = esp_timer_get_time();
    for (int rep = 0; rep < 4; rep++) {
        volatile uint32_t *p = dst;
        for (size_t i = 0; i < bytes / 4; i++) {
            p[i] = 0x5A5A5A5A;
        }
    }
    const uint32_t store_us = (uint32_t) (esp_timer_get_time() - t0);

    // The same through memset, and a read+write copy, for comparison.
    t0 = esp_timer_get_time();
    for (int rep = 0; rep < 4; rep++) {
        memset(dst, 0x5A, bytes);
    }
    const uint32_t memset_us = (uint32_t) (esp_timer_get_time() - t0);

    t0 = esp_timer_get_time();
    for (int rep = 0; rep < 4; rep++) {
        memcpy(dst, src, bytes);
    }
    const uint32_t copy_us = (uint32_t) (esp_timer_get_time() - t0);

    // MB/s with one decimal. bytes/us is exactly MB/s (1e6 us = 1 s), so
    // MB/s*10 = total_bytes*10/us. Integer math: ets_printf has no %f.
    const uint32_t total_kb = (uint32_t) kbytes * 4;
    const uint32_t total_bytes = total_kb * 1024;
    auto mbps10 = [total_bytes](uint32_t us) {
        return (uint32_t) (((uint64_t) total_bytes * 10) / (us ? us : 1));
    };
    const uint32_t store_mbps = mbps10(store_us);
    const uint32_t memset_mbps = mbps10(memset_us);
    const uint32_t copy_mbps = mbps10(copy_us);
    ESP_LOG("[mem] write32 %u KB: %u us = %u.%u MB/s\n", (unsigned) total_kb,
            (unsigned) store_us, (unsigned) (store_mbps / 10), (unsigned) (store_mbps % 10));
    ESP_LOG("[mem] memset  %u KB: %u us = %u.%u MB/s\n", (unsigned) total_kb,
            (unsigned) memset_us, (unsigned) (memset_mbps / 10), (unsigned) (memset_mbps % 10));
    ESP_LOG("[mem] memcpy  %u KB: %u us = %u.%u MB/s\n", (unsigned) total_kb,
            (unsigned) copy_us, (unsigned) (copy_mbps / 10), (unsigned) (copy_mbps % 10));

    heap_caps_free(dst);
    heap_caps_free(src);
}
#endif

static void print_memory(const char *when) {    // Internal RAM is a normal IDF heap and safe to query at any time.
    multi_heap_info_t internal;
    heap_caps_get_info(&internal, MALLOC_CAP_INTERNAL);

    unsigned static_kb = 0;
    const uint8_t *lo = (const uint8_t *) sm64_psram_bss_start();
    const uint8_t *hi = (const uint8_t *) sm64_psram_bss_end();
    if (lo != NULL && hi != NULL) {
        static_kb = (unsigned) ((hi - lo) / 1024);
    }

    ESP_LOG("[mem] %s int_free=%uKB int_largest=%uKB psram_static=%uKB\n", when,
            (unsigned) (internal.total_free_bytes / 1024),
            (unsigned) (internal.largest_free_block / 1024), static_kb);

    // The PSRAM heap shares its first page with .psram_bss until
    // sm64_psram_init() claims the region, so walking it before then reads
    // memory the engine has not zeroed yet.
    if (sm64_psram_claimed()) {
        multi_heap_info_t psram;
        heap_caps_get_info(&psram, MALLOC_CAP_SPIRAM);
        ESP_LOG("[mem] %s psram_free=%uKB psram_largest=%uKB\n", when,
                (unsigned) (psram.total_free_bytes / 1024),
                (unsigned) (psram.largest_free_block / 1024));
    }
}

void platform_setup_done(void) {
    sFramesLeft = SM64_FRAMES;
    sFreeRun = SM64_FRAMES == 0;
    sFrameNo = 0;
    sStartUs = esp_timer_get_time();
    if (SM64_FRAMES > 0) {
        ESP_LOG("[sm64] engine up, running %d frames\n", SM64_FRAMES);
    } else {
        ESP_LOG("[sm64] engine up, free-running (SM64_FRAMES=0)\n");
    }
    print_memory("init");
}

void platform_frame_done(void) {
    // Per-frame engine time, for the softrast runs where a frame takes long
    // enough that an average hides the warm-up.
    static uint32_t sLastEngineUs;
#ifdef ENABLE_SOFTRAST
    static uint32_t sLastRasterUs;
#endif
    uint32_t frame_us = esp_gfx_stats.engine_us - sLastEngineUs;
    sLastEngineUs = esp_gfx_stats.engine_us;

    sFrameNo++;

    // SM64_FRAMES == 0: reporting only, never stop. A second-by-second summary
    // would swamp the frame time (this UART is polled and blocking), so every
    // SM64_REPORT_EVERY frames is the most that makes sense; the in-game
    // display is the real output anyway.
    if (SM64_FRAMES == 0) {
        if (sFrameNo % SM64_REPORT_EVERY != 0) {
            return;
        }
#ifdef ENABLE_SOFTRAST
        uint32_t raster_us = esp_soft_raster_us - sLastRasterUs;
        sLastRasterUs = esp_soft_raster_us;
        ESP_LOG("[sm64] frame %u us=%u rast=%u\n", (unsigned) sFrameNo,
                (unsigned) frame_us, (unsigned) raster_us);
#ifdef ESP_FRAME_PROFILE
        // Same buckets as the 30-frame summary, as a per-frame average over
        // the report window, so a free-run A/B shows the walk split without
        // ending the run. The counters are cumulative; take deltas.
        {
            static uint32_t last_gfx, last_rast, last_clr, last_fill;
            static uint32_t last_vtx, last_tri;
            const uint32_t n = SM64_REPORT_EVERY;
            const uint32_t gfx = (esp_frame_gfx_us - last_gfx) / n;
            const uint32_t rast = (esp_frame_rast_us - last_rast) / n;
            const uint32_t clr = (esp_frame_clear_us - last_clr) / n;
            const uint32_t fill = (esp_frame_fill_us - last_fill) / n;
            const uint32_t vtx = (esp_frame_vtx_us - last_vtx) / n;
            const uint32_t tri = (esp_frame_tri_us - last_tri) / n;
            last_gfx = esp_frame_gfx_us;
            last_rast = esp_frame_rast_us;
            last_clr = esp_frame_clear_us;
            last_fill = esp_frame_fill_us;
            last_vtx = esp_frame_vtx_us;
            last_tri = esp_frame_tri_us;
            const uint32_t walk = gfx > rast + clr + fill ? gfx - rast - clr - fill : 0;
            const uint32_t logic = frame_us > gfx ? frame_us - gfx : 0;
            const uint32_t decode = walk > vtx + tri ? walk - vtx - tri : 0;
            ESP_LOG("[prof] raster %u, clear %u, fill %u, walk %u "
                    "(vertex %u, tri %u, decode %u), logic %u\n",
                    (unsigned) rast, (unsigned) clr, (unsigned) fill,
                    (unsigned) walk, (unsigned) vtx, (unsigned) tri,
                    (unsigned) decode, (unsigned) logic);
        }
#endif
#ifdef ESP_AUDIO
        // Cumulative averages: by frame 60 the startup bank load is amortised.
        ESP_LOG("[audio] avg synth %u us, start %u us, end %u us, core %d, game %u us, join %u us\n",
                (unsigned) (esp_audio_synth_us() / sFrameNo),
                (unsigned) (esp_audio_start_latency_us() / sFrameNo),
                (unsigned) (esp_audio_end_latency_us() / sFrameNo),
                esp_audio_synth_core(),
                (unsigned) (esp_audio_game_us() / sFrameNo),
                (unsigned) (esp_audio_join_us() / sFrameNo));
        ESP_LOG("[audio] last kick %u us, %u blocks, max %u us, slow %u, notes %d, dropped %u\n",
                (unsigned) esp_audio_last_kick_us(),
                (unsigned) esp_audio_last_kick_blocks(),
                (unsigned) esp_audio_max_kick_us(),
                (unsigned) esp_audio_slow_kicks(),
                esp_audio_note_count(), (unsigned) esp_audio_dropped_bytes());
#endif
#else
        ESP_LOG("[sm64] frame %u us=%u\n", (unsigned) sFrameNo, (unsigned) frame_us);
#endif
        return;
    }

    if (--sFramesLeft <= 0) {
        // ets_printf has no floating point; report microseconds and per-mille
        // triangles/frame so nothing is lost to rounding.
        int64_t elapsed = esp_timer_get_time() - sStartUs;
        uint32_t fps_milli = (uint32_t) (((int64_t) SM64_FRAMES * 1000000000LL) / elapsed);
        uint32_t tri_x10 =
            (uint32_t) (((int64_t) scene_triangles() * 10) / SM64_FRAMES);
        ESP_LOG("[sm64] %d frames in %u us (%u.%03u fps)\n", SM64_FRAMES,
                (unsigned) elapsed, (unsigned) (fps_milli / 1000),
                (unsigned) (fps_milli % 1000));
        // Wall time includes one vTaskDelay(1) per frame, which on a 100 Hz
        // tick is 10 ms and hides the engine entirely. Report the engine's own
        // time separately so the two can be told apart.
        uint32_t engine_us = esp_gfx_stats.engine_us / SM64_FRAMES;
        ESP_LOG("[sm64] engine %u us/frame (%u.%03u ms), wall %u us/frame\n",
                (unsigned) engine_us, (unsigned) (engine_us / 1000),
                (unsigned) (engine_us % 1000), (unsigned) (elapsed / SM64_FRAMES));
#ifdef ESP_FRAME_PROFILE
        // Measurement switch only (-DESP_FRAME_PROFILE). gfx_run() is the
        // display-list walk plus the raster; the remainder of engine_us is the
        // game logic that produced the list.
        {
            const uint32_t gfx_us = esp_frame_gfx_us / SM64_FRAMES;
            const uint32_t rast_us = esp_frame_rast_us / SM64_FRAMES;
            const uint32_t clr_us = esp_frame_clear_us / SM64_FRAMES;
            const uint32_t fill_us = esp_frame_fill_us / SM64_FRAMES;
            const uint32_t walk_us = gfx_us - rast_us - clr_us - fill_us;
            const uint32_t vtx_us = esp_frame_vtx_us / SM64_FRAMES;
            const uint32_t tri_us = esp_frame_tri_us / SM64_FRAMES;
            const uint32_t decode_us = walk_us - vtx_us - tri_us;
            const uint32_t logic_us = engine_us > gfx_us ? engine_us - gfx_us : 0;
            ESP_LOG("[prof] gfx_run %u us: raster %u, clear %u, fill %u, "
                    "walk %u (vertex %u, tri setup %u, decode %u); "
                    "game logic %u us/frame\n",
                    (unsigned) gfx_us, (unsigned) rast_us, (unsigned) clr_us,
                    (unsigned) fill_us, (unsigned) walk_us, (unsigned) vtx_us,
                    (unsigned) tri_us, (unsigned) decode_us,
                    (unsigned) logic_us);
            ESP_LOG("[prof] cmds %u, flushes %u, ops:",
                    (unsigned) (esp_frame_cmds / SM64_FRAMES),
                    (unsigned) (esp_frame_flushes / SM64_FRAMES));
            for (int i = 0; i < 256; i++) {
                if (esp_frame_opcode[i]) {
                    ESP_LOG(" %02x=%u", i,
                            (unsigned) (esp_frame_opcode[i] / SM64_FRAMES));
                }
            }
            ESP_LOG("\n");
        }
#endif
#ifdef ENABLE_SOFTRAST
        ESP_LOG("[soft] raster %u us/frame (%u.%03u ms), texcache %u KB\n",
                (unsigned) (esp_soft_raster_us / SM64_FRAMES),
                (unsigned) (esp_soft_raster_us / SM64_FRAMES / 1000),
                (unsigned) ((esp_soft_raster_us / SM64_FRAMES) % 1000),
                (unsigned) (esp_soft_texcache_bytes / 1024));
#if ESP_SOFT_DUALCORE
        ESP_LOG("[soft] dual main %u us, worker %u us (per frame), worker stack hwm %u words\n",
                (unsigned) (esp_soft_dual_main_us / SM64_FRAMES),
                (unsigned) (esp_soft_dual_worker_us / SM64_FRAMES),
                (unsigned) esp_soft_dual_stack_hwm);
#ifdef ESP_FRAME_PROFILE
        ESP_LOG("[soft] dual head %u us, wake %u us, joinwait %u us (per frame)\n",
                (unsigned) (esp_soft_dual_head_us / SM64_FRAMES),
                (unsigned) (esp_soft_dual_wake_us / SM64_FRAMES),
                (unsigned) (esp_soft_dual_wait_us / SM64_FRAMES));
        ESP_LOG("[soft] dual pick %u us, single %u us, imbalance %u us (per frame)\n",
                (unsigned) (esp_soft_dual_pick_us / SM64_FRAMES),
                (unsigned) (esp_soft_dual_single_us / SM64_FRAMES),
                (unsigned) (esp_soft_dual_imb_us / SM64_FRAMES));
        ESP_LOG("[soft] flush hist (tris: flushes/tris per frame): "
                "1:%u/%u 2-3:%u/%u 4-7:%u/%u 8-15:%u/%u 16-31:%u/%u 32-63:%u/%u 64-127:%u/%u 128-255:%u/%u 256:%u/%u\n",
                (unsigned) (esp_soft_flush_hist[0] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[0] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[1] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[1] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[2] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[2] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[3] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[3] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[4] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[4] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[5] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[5] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[6] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[6] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[7] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[7] / SM64_FRAMES),
                (unsigned) (esp_soft_flush_hist[8] / SM64_FRAMES), (unsigned) (esp_soft_flush_hist_tris[8] / SM64_FRAMES));
#endif // ESP_FRAME_PROFILE
#endif // ESP_SOFT_DUALCORE
        ESP_LOG("[soft] clear %u us, fill %u us, tris %u, frag %u, pass %u, texel %u\n",
                (unsigned) (esp_soft_clear_us / SM64_FRAMES),
                (unsigned) (esp_soft_fill_us / SM64_FRAMES),
                (unsigned) (esp_soft_triangles / SM64_FRAMES),
                (unsigned) (esp_soft_fragments / SM64_FRAMES),
                (unsigned) (esp_soft_fragments_passed / SM64_FRAMES),
                (unsigned) (esp_soft_texels / SM64_FRAMES));
        // Cycles/fragment at 240 MHz, as an integer: this is the number the
        // next round of optimisation has to move. Both the pre-test and the
        // shaded fraction are reported, because overdraw hides real work.
        {
            const uint32_t frags = esp_soft_fragments / SM64_FRAMES;
            const uint32_t passed = esp_soft_fragments_passed / SM64_FRAMES;
            const uint32_t cycles = (esp_soft_raster_us / SM64_FRAMES) * 240u;
            ESP_LOG("[soft] cycles: %u/frag, %u/pass, %u per texel\n",
                    (unsigned) (frags ? cycles / frags : 0),
                    (unsigned) (passed ? cycles / passed : 0),
                    (unsigned) (esp_soft_texels / SM64_FRAMES
                                    ? cycles / (esp_soft_texels / SM64_FRAMES) : 0));
        }
#endif
#ifdef ESP_AUDIO
        // Wall time in the synthesis task (core 0), not CPU cycles: it can be
        // preempted by the display push. Compare with the raster: the part that
        // does not overlap is what the frame actually paid.
        ESP_LOG("[audio] synth %u us/frame (%u blocks), dropped %u bytes, "
                "start %u us, end %u us, core %d, loop %u us, join %u us\n",
                (unsigned) (esp_audio_synth_us() / SM64_FRAMES),
                (unsigned) (esp_audio_synth_blocks() / SM64_FRAMES),
                (unsigned) esp_audio_dropped_bytes(),
                (unsigned) (esp_audio_start_latency_us() / SM64_FRAMES),
                (unsigned) (esp_audio_end_latency_us() / SM64_FRAMES),
                esp_audio_synth_core(),
                (unsigned) (esp_audio_game_us() / SM64_FRAMES),
                (unsigned) (esp_audio_join_us() / SM64_FRAMES));
#endif
#ifdef ENABLE_DISPLAY
        ESP_LOG("[disp] conv %u us, spi %u us (%u.%03u ms), wait %u us, total %u us/frame\n",
                (unsigned) (esp_display_conv_us / SM64_FRAMES),
                (unsigned) (esp_display_push_us / SM64_FRAMES),
                (unsigned) (esp_display_us / SM64_FRAMES / 1000),
                (unsigned) ((esp_display_us / SM64_FRAMES) % 1000),
                (unsigned) (esp_display_wait_us / SM64_FRAMES),
                (unsigned) (esp_display_us / SM64_FRAMES));
#endif
        ESP_LOG("[gfx ] draw_calls=%u triangles=%u avg=%u.%u/frame\n",
                (unsigned) esp_gfx_stats.draw_calls,
                (unsigned) scene_triangles(), (unsigned) (tri_x10 / 10),
                (unsigned) (tri_x10 % 10));
#ifdef ENABLE_SOFTRAST
        esp_soft_census_report();
#endif
        print_memory("after");
#ifdef ENABLE_DISPLAY
        // One full-frame readback after the timing loop: proves the whole
        // transfer arrived intact at the configured SPI clock.
        esp_display_verify(gfx_output, (int) gfx_current_dimensions.width,
                           (int) gfx_current_dimensions.height);
#endif
#ifdef ENABLE_SOFTRAST
        dump_frame_ascii();
#endif
        ESP_LOG("[sm64] PHASE1 DONE\n");
        sFramesLeft = -1;
        return;
    }
    if (SM64_FRAMES <= 20 || sFramesLeft % 15 == 0) {
#ifdef ENABLE_SOFTRAST
        uint32_t raster_us = esp_soft_raster_us - sLastRasterUs;
        sLastRasterUs = esp_soft_raster_us;
        ESP_LOG("[sm64] frame %d/%d tris=%u us=%u rast=%u\n",
                SM64_FRAMES - sFramesLeft, SM64_FRAMES,
                (unsigned) scene_triangles(), (unsigned) frame_us,
                (unsigned) raster_us);
#else
        ESP_LOG("[sm64] frame %d/%d tris=%u us=%u\n", SM64_FRAMES - sFramesLeft, SM64_FRAMES,
                (unsigned) scene_triangles(), (unsigned) frame_us);
#endif
    }
}

void setup() {
    // The frame loop below owns the CPU; the vTaskDelay(1) at the end of each
    // frame is what keeps the scheduler and the task watchdog happy, so the
    // watchdogs are left enabled - if a frame ever wedges, that is a real bug
    // and the WDT firing is the correct outcome.
    //
    // (Do not call disableCore0WDT() here: Arduino only subscribes the idle
    // tasks, and IDF's idle hook keeps calling esp_task_wdt_reset() after they
    // are removed, which floods the UART with "task not found" errors at the
    // tick rate and buries the actual output.)

    Serial.begin(115200);
    delay(200);
#ifdef ENABLE_SOFTRAST
    ESP_LOG("\n[sm64] ESP32-S3 phase 1 (DOS software rasteriser)\n");
#else
    ESP_LOG("\n[sm64] ESP32-S3 phase 1 (dummy platform layer)\n");
#endif
    // Claim and zero .psram_bss before anything else allocates PSRAM. This has
    // to be here, not inside sm64_main(): the display init below allocates its
    // staging buffers from the PSRAM heap (always, in a scaled build such as
    // tdeck-soft-160x2), and bench_memory() allocates 600 KB. TLSF hands out
    // the lowest free block first, which is inside .psram_bss, so an earlier
    // allocation makes sm64_psram_init() refuse to zero the region. The engine
    // then starts on uninitialised PSRAM: in the 160x2 build that surfaced as
    // a bootloop, because audio_init() read a sequence count of 0x5555 (the
    // bootloader's PSRAM test pattern) and DMA'd 174 KB to a NULL pointer.
    // See bench/RESULTS.md, 2026-11-30.
    sm64_psram_init();
    print_memory("boot");

#ifdef ENABLE_DISPLAY
    if (!esp_display_init()) {
        ESP_LOG("[disp] continuing without a panel\n");
    }
#endif
#ifdef ENABLE_SOFTRAST
    bench_memory();
#endif

    sm64_main();

    while (sFreeRun || sFramesLeft > 0) {
        sm64_produce_one_frame();
    }
}

void loop() {
    delay(1000);
}
