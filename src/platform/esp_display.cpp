/*
 * T-Deck display output: ST7789 320x240 on SPI2.
 *
 * The panel is the vendor's own configuration (LilyGo's T_Deck class, see
 * ~/docs/T-deck/lib/LilyGo-display-library/src/LilyGo_T_Deck.h) copied here so
 * the pin map sits next to the code that uses it and the build does not depend
 * on that repository.
 *
 * Memory: the rasteriser's frame is 32-bit (r,g,b,a bytes, see Color4 in
 * src/softrast/gfx_soft.c). The panel wants 16-bit RGB565, so a staging buffer
 * is kept in PSRAM and filled by a straight conversion pass. LovyanGFX copies
 * each chunk through an internal DMA-capable buffer, so the staging buffer does
 * not itself need to be DMA memory.
 *
 * Timing: the push is wire-bound (98 % of pixels*16/clock measured), so the
 * only way to make it cheap is to get it off the critical path. present()
 * therefore hands the finished frame to a task pinned to core 0; the caller
 * continues into the next frame immediately and only blocks in
 * esp_display_wait_idle(), which the rasteriser calls before it starts drawing
 * into the framebuffer that the push is still reading from. Conversion and
 * transfer both happen on core 0, overlapped with the main thread's shading.
 */

#ifdef ENABLE_DISPLAY

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <LovyanGFX.hpp>

#include "esp_display.h"
#include "soft_pixel.h"
#include "sm64_log.h"

// The vendor config uses 40 MHz and the ST7789 write cycle is rated to about
// 62.5 MHz. 80 MHz is out of spec, but the panel tolerates it here; confirmed
// visually with no artefacts over thousands of frames. The peripheral only
// divides its 80 MHz source by integers, so 53.3/60 MHz silently run at 40 MHz
// - there is nothing useful in between (bench/RESULTS.md).
//
// Note the clock is no longer worth much: with the push on the other core it is
// fully hidden behind the raster at 320x240 (40 MHz measured 103.6 ms against
// 102.0 at 80 MHz). Keep it for headroom rather than for the transfer time.
#ifndef ESP_TFT_SPI_HZ
#define ESP_TFT_SPI_HZ 80000000
#endif

#ifndef ESP_TFT_BRIGHTNESS
#define ESP_TFT_BRIGHTNESS 200
#endif

// Push task: core 0, above the idle task, below nothing else that matters
// (audio is not started yet). Both cores are otherwise idle.
#ifndef ESP_DISPLAY_PUSH_CORE
#define ESP_DISPLAY_PUSH_CORE 0
#endif
#ifndef ESP_DISPLAY_PUSH_PRIO
#define ESP_DISPLAY_PUSH_PRIO 2
#endif

class EspTDeckDisplay : public lgfx::LGFX_Device {
    lgfx::Panel_ST7789 _panel_instance;
    lgfx::Bus_SPI _bus_instance;
    lgfx::Light_PWM _light_instance;

public:
    EspTDeckDisplay() {
        {
            auto cfg = _bus_instance.config();
            cfg.spi_host = SPI2_HOST;
            cfg.spi_mode = SPI_MODE0;
            cfg.freq_write = ESP_TFT_SPI_HZ;
            cfg.freq_read = 20000000;
            cfg.pin_sclk = 40;
            cfg.pin_mosi = 41;
            cfg.pin_miso = 38;
            cfg.pin_dc = 11;
            _bus_instance.config(cfg);
            _panel_instance.setBus(&_bus_instance);
        }
        {
            auto cfg = _panel_instance.config();
            cfg.pin_cs = 12;
            cfg.pin_rst = -1;
            cfg.pin_busy = -1;
            cfg.memory_width = 240;
            cfg.memory_height = 320;
            cfg.panel_width = 240;
            cfg.panel_height = 320;
            cfg.offset_x = 0;
            cfg.offset_y = 0;
            cfg.invert = true;
            cfg.rgb_order = false; // My panel's red and blue were swapped so I changed this
            cfg.bus_shared = true;
            _panel_instance.config(cfg);
        }
        {
            auto cfg = _light_instance.config();
            cfg.pin_bl = 42;
            cfg.invert = false;
            cfg.freq = 44100;
            cfg.pwm_channel = 7;
            _light_instance.config(cfg);
            _panel_instance.setLight(&_light_instance);
        }
        setPanel(&_panel_instance);
    }

    bool init() {
        // The SD card and the LoRa radio share this SPI bus; deselect them.
        // GPIO10 is the board's power enable and must be high on battery.
        lgfx::pinMode(39, lgfx::pin_mode_t::output);
        lgfx::gpio_hi(39);
        lgfx::pinMode(9, lgfx::pin_mode_t::output);
        lgfx::gpio_hi(9);
        lgfx::pinMode(10, lgfx::pin_mode_t::output);
        lgfx::gpio_hi(10);
        delay(500);
        return lgfx::LGFX_Device::init();
    }
};

static EspTDeckDisplay sDisplay;
static uint16_t *sFrame565;      // verify/fallback staging, always RGB565
static uint32_t sFrame565_pixels;
static uint16_t *sReadback;
static uint32_t sReadback_pixels;

uint32_t esp_display_us;
uint32_t esp_display_conv_us;
uint32_t esp_display_push_us;
uint32_t esp_display_wait_us;

// The staging buffer is always RGB565, whatever the framebuffer holds: that is
// what the panel takes. A 565 build copies; the ARGB8888 A/B build converts.
//
// ESP_DISPLAY_SCALE (default 1) repeats each source pixel into an SxS block on
// the way to the panel, i.e. integer nearest-neighbour upscaling: 160x120 with
// -DESP_DISPLAY_SCALE=2 fills the whole 320x240 panel. The rasteriser still
// draws at the source resolution, so only the staging pass and the transfer
// see the panel size. That is why it forces the staging path: there is no
// source-sized buffer to push directly.
#ifndef ESP_DISPLAY_SCALE
#define ESP_DISPLAY_SCALE 1
#endif

// The 160x2 build writes its staging buffer in the panel's byte order so the
// push task can hand it straight to the SPI DMA engine (writePixelsDMA with
// swap=false, no CPU copy). The staging pass already touches every pixel, so
// the byte swap is free there; doing it during the push instead costs a full
// read/copy of the 150 KB frame.
#if (ESP_DISPLAY_SCALE == 2) && !defined(ESP_SOFT_ARGB8888)
#define STAGING_PRE_SWAPPED 1
#else
#define STAGING_PRE_SWAPPED 0
#endif

static inline uint16_t to_565(const soft_pixel_t p) {
#ifdef ESP_SOFT_ARGB8888
    const uint32_t v = p;
    return (uint16_t) (((v & 0x000000F8u) << 8) |
                       ((v & 0x0000FC00u) >> 5) |
                       ((v & 0x00F80000u) >> 19));
#else
    return p;
#endif
}

static void stage_frame(const soft_pixel_t *src, uint16_t *dst, int w, int h) {
#if ESP_DISPLAY_SCALE == 1
#ifdef ESP_SOFT_ARGB8888
    const uint32_t pixels = (uint32_t) w * (uint32_t) h;
    for (uint32_t i = 0; i < pixels; i++) {
        dst[i] = to_565(src[i]);
    }
#else
    memcpy(dst, src, (size_t) w * (size_t) h * sizeof(uint16_t));
#endif
#elif STAGING_PRE_SWAPPED && (ESP_DISPLAY_SCALE == 2)
    const int out_w = w * 2;
    for (int y = 0; y < h; y++) {
        const soft_pixel_t *s = src + (size_t) y * (size_t) w;
        uint16_t *d0 = dst + (size_t) (y * 2) * (size_t) out_w;
        uint16_t *d1 = d0 + out_w;
        int x = 0;
        for (; x + 1 < w; x += 2) {
            const uint32_t sp0 = __builtin_bswap16((uint16_t) s[x]);
            const uint32_t sp1 = __builtin_bswap16((uint16_t) s[x + 1]);
            const uint32_t v0 = sp0 | (sp0 << 16);
            const uint32_t v1 = sp1 | (sp1 << 16);
            uint32_t *q0 = (uint32_t *) (d0 + x * 2);
            uint32_t *q1 = (uint32_t *) (d1 + x * 2);
            q0[0] = v0;
            q0[1] = v1;
            q1[0] = v0;
            q1[1] = v1;
        }
        if (x < w) {
            const uint32_t sp = __builtin_bswap16((uint16_t) s[x]);
            const uint32_t v = sp | (sp << 16);
            *(uint32_t *) (d0 + x * 2) = v;
            *(uint32_t *) (d1 + x * 2) = v;
        }
    }
#else
    const int out_w = w * ESP_DISPLAY_SCALE;
    for (int y = 0; y < h; y++) {
        const soft_pixel_t *s = src + (size_t) y * (size_t) w;
        uint16_t *d = dst + (size_t) y * ESP_DISPLAY_SCALE * (size_t) out_w;
        for (int x = 0; x < w; x++) {
            const uint16_t p = to_565(s[x]);
            uint16_t *q = d + x * ESP_DISPLAY_SCALE;
            for (int i = 0; i < ESP_DISPLAY_SCALE; i++) {
                q[i] = p;
            }
        }
        for (int r = 1; r < ESP_DISPLAY_SCALE; r++) {
            memcpy(d + (size_t) r * (size_t) out_w, d,
                   (size_t) out_w * sizeof(uint16_t));
        }
    }
#endif
}

static uint16_t *alloc_psram(uint32_t pixels, uint16_t **slot,
                             uint32_t *slot_pixels) {
    if (*slot != NULL && *slot_pixels >= pixels) {
        return *slot;
    }
    if (*slot != NULL) {
        heap_caps_free(*slot);
        *slot = NULL;
    }
    *slot = (uint16_t *) heap_caps_malloc((size_t) pixels * sizeof(uint16_t),
                                          MALLOC_CAP_SPIRAM);
    if (*slot != NULL) {
        *slot_pixels = pixels;
    }
    return *slot;
}

// ---------------------------------------------------------------------------
// Asynchronous scanout
//
// The push runs on a task of its own, so neither the staging nor the transfer
// costs the main thread anything. The framebuffer is double buffered by the
// rasteriser (see gfx_soft.c), so the push can read frame N while the main
// thread draws frame N+1.
//
// Per frame: esp_display_frame_begin() queues frame N, and the rasteriser calls
// esp_display_frame_wait() at the start of frame N+1 for the buffer it is about
// to reuse. In steady state neither call blocks.
// ---------------------------------------------------------------------------

// A 565 framebuffer is already in the panel's format, so the copy into a
// staging buffer is pure overhead: 300 KB of PSRAM traffic per frame (read the
// framebuffer, write the copy) that nothing consumes. Push the framebuffer
// straight at the panel instead, and the only cost is that the rasteriser must
// leave that buffer alone for the whole transfer instead of just the copy.
// With a double buffer and a frame several times longer than the transfer,
// that slack is already there.
//
// `-DESP_DISPLAY_STAGE` restores the staging copy, which is what the ARGB8888
// build needs regardless, and what A/Bs this change on the same silicon.
#if defined(ESP_SOFT_ARGB8888) || defined(ESP_DISPLAY_STAGE) || \
    (ESP_DISPLAY_SCALE != 1)
#define DISPLAY_DIRECT_PUSH 0
#else
#define DISPLAY_DIRECT_PUSH 1
#endif

#define STAGING_BUFFERS 2

// A push is a burst of 512-byte DMA chunks with no blocking point inside
// LovyanGFX, so on a screen that renders faster than the panel can be fed the
// push task can stay runnable for a whole frame and never let IDLE0 run. The
// file-select screen did exactly that: a task-watchdog abort on IDLE0, with
// disp_push in writePixels. One tick between jobs bounds that at one push
// (~15 ms at 320x240). Set to 0 to reproduce the old behaviour.
#ifndef ESP_DISPLAY_PUSH_YIELD_MS
#define ESP_DISPLAY_PUSH_YIELD_MS 1
#endif

struct PushJob {
    const soft_pixel_t *fb;
    uint16_t *buffer;      // NULL when pushing the framebuffer directly
    int width;
    int height;
    int fb_index;
};

static PushJob sJobs[STAGING_BUFFERS];
static uint16_t *sBuffers[STAGING_BUFFERS];
static uint32_t sBufferPixels;
static int sJobHead;
static int sJobTail;
static SemaphoreHandle_t sJobSem;          // main -> push task: a frame is queued
static SemaphoreHandle_t sFreeSem[2];      // per framebuffer: conversion finished
static SemaphoreHandle_t sPushDoneSem;     // push task -> main: staging buffer free
static TaskHandle_t sPushTask;

static void push_pixels(const uint16_t *src, int out_w, int out_h) {
    const uint32_t pixels = (uint32_t) out_w * (uint32_t) out_h;
    sDisplay.startWrite();
    sDisplay.setAddrWindow(0, 0, out_w, out_h);
#if STAGING_PRE_SWAPPED
    // The staging buffer is already in panel byte order: let the SPI DMA read
    // it directly instead of byte-swapping into the internal flip buffers.
    sDisplay.writePixelsDMA(src, pixels, false);
    sDisplay.waitDMA();
#else
    sDisplay.writePixels(src, pixels, true);
#endif
    sDisplay.endWrite();
}

static void push_task(void *) {
    for (;;) {
        xSemaphoreTake(sJobSem, portMAX_DELAY);
        const PushJob job = sJobs[sJobTail];

        const int out_w = job.width * ESP_DISPLAY_SCALE;
        const int out_h = job.height * ESP_DISPLAY_SCALE;
        const int64_t t0 = esp_timer_get_time();
        const uint16_t *src;
        if (job.buffer != NULL) {
            stage_frame(job.fb, job.buffer, job.width, job.height);
            src = job.buffer;
        } else {
            src = (const uint16_t *) job.fb;
        }
        const int64_t t1 = esp_timer_get_time();

        // On the staging path the framebuffer is free as soon as it has been
        // copied; the SPI transfer only reads the copy. Pushing directly, the
        // transfer reads the framebuffer itself, so it is released afterwards.
        if (job.buffer != NULL) {
            xSemaphoreGive(sFreeSem[job.fb_index]);
        }

        push_pixels(src, out_w, out_h);
        const int64_t t2 = esp_timer_get_time();

        if (job.buffer == NULL) {
            xSemaphoreGive(sFreeSem[job.fb_index]);
        }

        esp_display_conv_us += (uint32_t) (t1 - t0);
        esp_display_push_us += (uint32_t) (t2 - t1);
        esp_display_us += (uint32_t) (t2 - t0);

        sJobTail = (sJobTail + 1) % STAGING_BUFFERS;
#if !DISPLAY_DIRECT_PUSH
        xSemaphoreGive(sPushDoneSem);
#endif
#if ESP_DISPLAY_PUSH_YIELD_MS > 0
        vTaskDelay(pdMS_TO_TICKS(ESP_DISPLAY_PUSH_YIELD_MS));
#endif
    }
}

static bool alloc_staging(void) {
#if DISPLAY_DIRECT_PUSH
    return true;   // nothing to allocate: the framebuffer goes straight out
#endif
    if (sBuffers[0] != NULL) {
        return true;
    }
    for (int i = 0; i < STAGING_BUFFERS; i++) {
        sBuffers[i] = (uint16_t *) heap_caps_malloc(
            (size_t) sBufferPixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
        if (sBuffers[i] == NULL) {
            return false;
        }
    }
    return true;
}

static bool start_push_task(void) {
    if (sPushTask != NULL) {
        return true;
    }
    sJobSem = xSemaphoreCreateCounting(STAGING_BUFFERS, 0);
    sPushDoneSem = xSemaphoreCreateCounting(STAGING_BUFFERS, STAGING_BUFFERS);
    // Both framebuffers start out not being converted.
    for (int i = 0; i < 2; i++) {
        sFreeSem[i] = xSemaphoreCreateBinary();
        if (sFreeSem[i] != NULL) {
            xSemaphoreGive(sFreeSem[i]);
        }
    }
    if (sJobSem == NULL || sPushDoneSem == NULL ||
        sFreeSem[0] == NULL || sFreeSem[1] == NULL) {
        return false;
    }
    if (xTaskCreatePinnedToCore(push_task, "disp_push", 3072, NULL,
                                ESP_DISPLAY_PUSH_PRIO, &sPushTask,
                                ESP_DISPLAY_PUSH_CORE) != pdPASS) {
        sPushTask = NULL;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Panel bring-up and self test
// ---------------------------------------------------------------------------

// Push a small solid block and read it back. This is the only way to tell,
// without eyes on the panel, that the SPI link, the address window and the
// RGB565 byte order all agree. It is advisory: a failed readback does not stop
// the run, because some panel batches do not return GRAM contents reliably.
static void display_self_test(void) {
    static const int N = 16;
    uint16_t src[N * N];
    uint16_t got[N * N];
    const uint16_t red = 0xF800;
    for (int i = 0; i < N * N; i++) {
        src[i] = red;
    }
    sDisplay.pushImage(0, 0, N, N, src);
    for (int i = 0; i < N * N; i++) {
        got[i] = 0;
    }
    sDisplay.readRect(0, 0, N, N, got);

    int bad = 0;
    for (int i = 0; i < N * N; i++) {
        if (got[i] != red) {
            bad++;
        }
    }
    ESP_LOG("[disp] readback %s: pushed %04x, got %04x (%d/%d wrong)\n",
            bad == 0 ? "ok" : "MISMATCH", red, got[0], bad, N * N);
    sDisplay.fillScreen(TFT_BLACK);
}

bool esp_display_init(void) {
    if (!sDisplay.init()) {
        ESP_LOG("[disp] panel init failed\n");
        return false;
    }
    sDisplay.setRotation(1);  // 320x240 landscape
    sDisplay.setBrightness(ESP_TFT_BRIGHTNESS);
    // pushImage()/writePixels() take native-endian RGB565 and byte-swap it for
    // the panel.
    sDisplay.setSwapBytes(true);
    sDisplay.fillScreen(TFT_BLACK);

    sBufferPixels = (uint32_t) sDisplay.width() * (uint32_t) sDisplay.height();

    ESP_LOG("[disp] ST7789 %dx%d, SPI %d MHz, brightness %d\n",
            (int) sDisplay.width(), (int) sDisplay.height(),
            ESP_TFT_SPI_HZ / 1000000, ESP_TFT_BRIGHTNESS);
    display_self_test();

    if (!start_push_task() || !alloc_staging()) {
        ESP_LOG("[disp] no push task; scanout will be synchronous\n");
        sPushTask = NULL;
    }
    return true;
}

void esp_display_frame_begin(const soft_pixel_t *fb, int index, int width, int height) {
    if (fb == NULL || width <= 0 || height <= 0) {
        return;
    }
    const uint32_t pixels =
        (uint32_t) width * (uint32_t) height * ESP_DISPLAY_SCALE * ESP_DISPLAY_SCALE;

    if (pixels > sBufferPixels) {
        // A staging buffer is sized for what actually reaches the panel: the
        // framebuffer, or its scaled version when ESP_DISPLAY_SCALE > 1. At
        // 240x180 (no scale) the push covers only that corner of the panel
        // (see bench/RESULTS.md), so there is no reason to stage 320x240.
        for (int i = 0; i < STAGING_BUFFERS; i++) {
            if (sBuffers[i] != NULL) {
                heap_caps_free(sBuffers[i]);
                sBuffers[i] = NULL;
            }
        }
        sBufferPixels = pixels;
    }
#if !DISPLAY_DIRECT_PUSH
    // Only the staging path needs the handshake; a direct push reuses the
    // per-framebuffer semaphore instead.
    {
        // A staging buffer must be free. Blocks only if a frame finished faster
        // than two conversions plus one transfer, which 160x120 can do.
        const int64_t tw = esp_timer_get_time();
        xSemaphoreTake(sPushDoneSem, portMAX_DELAY);
        esp_display_wait_us += (uint32_t) (esp_timer_get_time() - tw);
    }
#endif

    if (!start_push_task() || !alloc_staging()) {
        return;  // no async path; esp_display_present() still works
    }

    uint16_t *dst = DISPLAY_DIRECT_PUSH ? NULL : sBuffers[sJobHead];
    sJobs[sJobHead] = PushJob{fb, dst, width, height, index};

    // Mark this framebuffer busy until the push task has finished with it, so
    // esp_display_frame_wait() is a real barrier. The token is returned in the
    // push task (after the copy, or after the transfer when pushing directly).
    // It should already be free - the rasteriser waited two frames ago - so
    // this does not block in steady state.
    {
        const int64_t tb = esp_timer_get_time();
        xSemaphoreTake(sFreeSem[index], portMAX_DELAY);
        esp_display_wait_us += (uint32_t) (esp_timer_get_time() - tb);
    }

    sJobHead = (sJobHead + 1) % STAGING_BUFFERS;
    xSemaphoreGive(sJobSem);
}

void esp_display_frame_wait(int index) {
    if (sPushTask == NULL || sFreeSem[0] == NULL) {
        return;
    }
    // Wait until the push task has finished converting from this framebuffer.
    const int64_t tw = esp_timer_get_time();
    xSemaphoreTake(sFreeSem[index % 2], portMAX_DELAY);
    xSemaphoreGive(sFreeSem[index % 2]);
    esp_display_wait_us += (uint32_t) (esp_timer_get_time() - tw);
}

void esp_display_present(const soft_pixel_t *fb, int width, int height) {
    if (fb == NULL || width <= 0 || height <= 0) {
        return;
    }
    if (sPushTask != NULL) {
        // The async path already took this frame in esp_display_frame_begin().
        return;
    }

    // Synchronous fallback: stage (a no-op copy on a 565 build) and push on the
    // calling thread.
    const int out_w = width * ESP_DISPLAY_SCALE;
    const int out_h = height * ESP_DISPLAY_SCALE;
    const uint32_t pixels = (uint32_t) out_w * (uint32_t) out_h;
    if (alloc_psram(pixels, &sFrame565, &sFrame565_pixels) == NULL) {
        ESP_LOG("[disp] no PSRAM for the RGB565 staging buffer\n");
        return;
    }
    const int64_t t0 = esp_timer_get_time();
    stage_frame(fb, sFrame565, width, height);
    const int64_t t1 = esp_timer_get_time();
    push_pixels(sFrame565, out_w, out_h);
    const int64_t t2 = esp_timer_get_time();
    esp_display_conv_us += (uint32_t) (t1 - t0);
    esp_display_push_us += (uint32_t) (t2 - t1);
    esp_display_us += (uint32_t) (t2 - t0);
}

void esp_display_wait_idle(void) {
    if (sPushTask == NULL) {
        return;
    }
    // Nothing queued, nothing in flight. Used before reading GRAM back for the
    // verification pass, so it has to cover the SPI transfer and not just the
    // staging copy.
#if DISPLAY_DIRECT_PUSH
    // The transfer holds the framebuffer's semaphore, so both empty means both
    // transfers are done.
    for (int i = 0; i < 2; i++) {
        xSemaphoreTake(sFreeSem[i], portMAX_DELAY);
    }
    for (int i = 0; i < 2; i++) {
        xSemaphoreGive(sFreeSem[i]);
    }
#else
    // The transfer reads the staging buffer, so the staging semaphore is the
    // one that reports the panel quiet.
    for (int i = 0; i < STAGING_BUFFERS; i++) {
        xSemaphoreTake(sPushDoneSem, portMAX_DELAY);
    }
    for (int i = 0; i < STAGING_BUFFERS; i++) {
        xSemaphoreGive(sPushDoneSem);
    }
#endif
}

int esp_display_verify(const soft_pixel_t *fb, int width, int height) {
    if (fb == NULL || width <= 0 || height <= 0) {
        return -1;
    }
    // The panel must be quiet and showing the frame we are about to compare.
    esp_display_wait_idle();

    const int out_w = width * ESP_DISPLAY_SCALE;
    const int out_h = height * ESP_DISPLAY_SCALE;
    const uint32_t pixels = (uint32_t) out_w * (uint32_t) out_h;
    if (alloc_psram(pixels, &sFrame565, &sFrame565_pixels) == NULL ||
        alloc_psram(pixels, &sReadback, &sReadback_pixels) == NULL) {
        return -1;
    }

    stage_frame(fb, sFrame565, width, height);
    sDisplay.readRect(0, 0, out_w, out_h, sReadback);

    uint32_t bad = 0;
    uint32_t first_bad = 0;
    uint32_t first_sent = 0;
    uint32_t first_got = 0;
    for (uint32_t i = 0; i < pixels; i++) {
        uint16_t sent = sFrame565[i];
#if STAGING_PRE_SWAPPED
        sent = __builtin_bswap16(sent);
#endif
        if (sent != sReadback[i]) {
            if (bad == 0) {
                first_bad = i;
                first_sent = sent;
                first_got = sReadback[i];
            }
            bad++;
        }
    }
    if (bad == 0) {
        ESP_LOG("[disp] full-frame readback ok (%u pixels)\n", (unsigned) pixels);
    } else {
        ESP_LOG("[disp] full-frame readback %u/%u wrong, first at (%u,%u) "
                "sent %04x got %04x\n",
                (unsigned) bad, (unsigned) pixels,
                (unsigned) (first_bad % (uint32_t) out_w),
                (unsigned) (first_bad / (uint32_t) out_w),
                (unsigned) first_sent, (unsigned) first_got);
    }
    return (int) bad;
}

#endif  // ENABLE_DISPLAY
