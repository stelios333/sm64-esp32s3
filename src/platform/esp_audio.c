/*
 * I2S output for the T-Deck Plus MAX98357A amplifier.
 *
 * Pinout from the LilyGo example and schematic (the same one
 * ~/docs/T-deck/examples/SimpleTone uses):
 *
 *   BCLK = GPIO7   WS/LRCK = GPIO5   DOUT = GPIO6
 *   peripheral rail enable = GPIO10 (must be high; the display driver already
 *   raises it, but this path does not depend on the display being enabled)
 *
 * Why a ring and two tasks instead of i2s_channel_write() from the frame loop:
 * the engine synthesises one frame of audio at a time, and i2s_channel_write()
 * blocks until the DMA has room. Doing that on the frame thread would stretch a
 * frame by up to the DMA buffer length. Here the synthesis task fills a PSRAM
 * ring without blocking, and a second task on core 0 blocks in the I2S driver
 * instead. The raster, display push and synthesis all overlap.
 *
 * Volume: the MAX98357A has a fixed +9 dB class-D gain, which is loud on this
 * speaker. Samples are shifted right by ESP_AUDIO_VOLUME_SHIFT (default 3 =
 * -18 dB) on the way into the ring. Raise it if it is still too loud; lower it
 * if it is inaudible. This is the only volume control there is - the amp gain
 * is set by the SD_MODE resistor on the board.
 */

#include "sdkconfig.h"

#ifdef ESP_AUDIO

#include <stdint.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/i2s_std.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "esp_audio.h"
#include "sm64_log.h"

// ESP_AUDIO_SAMPLE_RATE and ESP_AUDIO_BYTES_PER_MS come from esp_audio.h.
#define ESP_AUDIO_RING_BYTES    (64 * 1024)   // 743 ms at 22.05 kHz stereo s16
#define ESP_AUDIO_CHUNK_BYTES   512           // ~6 ms; feeder <-> driver unit
#define ESP_AUDIO_TARGET_BYTES  (100 * ESP_AUDIO_BYTES_PER_MS)   // ~100 ms lead

#ifndef ESP_AUDIO_VOLUME_SHIFT
#define ESP_AUDIO_VOLUME_SHIFT 3              // 1/8 = -18 dB
#endif
// Runtime range: 1/1 (0) to 1/64 (6). The build-time shift is only the
// initial value; the keyboard can move it after boot.
#define ESP_AUDIO_VOLUME_MIN_SHIFT 0
#define ESP_AUDIO_VOLUME_MAX_SHIFT 6

#ifndef ESP_AUDIO_TASK_PRIO
#define ESP_AUDIO_TASK_PRIO 3                 // above the display push (2)
#endif

#define ESP_AUDIO_BCLK_PIN GPIO_NUM_7
#define ESP_AUDIO_WS_PIN   GPIO_NUM_5
#define ESP_AUDIO_DOUT_PIN GPIO_NUM_6
#define ESP_AUDIO_PWR_PIN  GPIO_NUM_10

static i2s_chan_handle_t s_tx;
static uint8_t *s_ring;
static size_t s_head;        // next write position, bytes
static size_t s_used;        // bytes queued
static uint32_t s_dropped;   // bytes discarded because the ring was full
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_signal;
static bool s_started;
static volatile int s_volume_shift = ESP_AUDIO_VOLUME_SHIFT;

// Copy interleaved s16 samples with the software volume applied. `n` is a
// multiple of 4 bytes (one stereo frame).
static void ring_copy_in(uint8_t *dst, const uint8_t *src, size_t n) {
    const int16_t *s = (const int16_t *) src;
    int16_t *d = (int16_t *) dst;
    // Read once: a keypress in the middle of a block must not shift the first
    // half by one amount and the second half by another.
    const int shift = s_volume_shift;
    size_t samples = n / 2;
    size_t done = 0;
#if defined(__XTENSA__)
    // The synthesis buffer and the ring both advance by a multiple of 16 bytes
    // in normal operation. Volume is an arithmetic right shift of each sample,
    // which is a 16-bit multiply by 2^(15-shift) followed by SAR=15. Eight
    // samples per loop beats the scalar load/shift/store, especially with the
    // PSRAM source.
    if ((((uintptr_t) s | (uintptr_t) d) & 15) == 0 && samples >= 8) {
        size_t blocks = samples / 8;
        const int16_t *ps = s;
        int16_t *pd = d;
        uint32_t sar_save;
        if (shift == 0) {
            __asm__ __volatile__(
                "rsr.sar %[ss]\n\t"
                "1:\n\t"
                "ee.vld.128.ip q0, %[s], 16\n\t"
                "ee.vst.128.ip q0, %[d], 16\n\t"
                "addi %[n], %[n], -1\n\t"
                "bnez %[n], 1b\n\t"
                "wsr.sar %[ss]\n\t"
                : [s] "+r"(ps), [d] "+r"(pd), [n] "+r"(blocks),
                  [ss] "+r"(sar_save)
                :
                : "memory"
            );
        } else {
            int16_t factor = (int16_t) (1u << (15 - shift));
            const int16_t *pf = &factor;
            uint32_t sar15 = 15;
            __asm__ __volatile__(
                "rsr.sar %[ss]\n\t"
                "ee.vldbc.16 q2, %[f]\n\t"
                "wsr.sar %[sar]\n\t"
                "1:\n\t"
                "ee.vld.128.ip q0, %[s], 16\n\t"
                "ee.vmul.s16 q1, q0, q2\n\t"
                "ee.vst.128.ip q1, %[d], 16\n\t"
                "addi %[n], %[n], -1\n\t"
                "bnez %[n], 1b\n\t"
                "wsr.sar %[ss]\n\t"
                : [s] "+r"(ps), [d] "+r"(pd), [n] "+r"(blocks),
                  [ss] "+r"(sar_save), [sar] "+r"(sar15)
                : [f] "r"(pf)
                : "memory"
            );
        }
        done = (samples / 8) * 8;
    }
#endif
    for (size_t i = done; i < samples; i++) {
        d[i] = (int16_t) (s[i] >> shift);
    }
}

static void volume_set(int shift) {
    if (shift < ESP_AUDIO_VOLUME_MIN_SHIFT) {
        shift = ESP_AUDIO_VOLUME_MIN_SHIFT;
    } else if (shift > ESP_AUDIO_VOLUME_MAX_SHIFT) {
        shift = ESP_AUDIO_VOLUME_MAX_SHIFT;
    }
    if (shift != s_volume_shift) {
        s_volume_shift = shift;
        ESP_LOG("[audio] volume 1/%u\n", (unsigned) (1u << shift));
    }
}

void esp_audio_volume_up(void) {
    volume_set(s_volume_shift - 1);   // smaller shift = louder
}

void esp_audio_volume_down(void) {
    volume_set(s_volume_shift + 1);
}

int esp_audio_volume_shift(void) {
    return s_volume_shift;
}

// Append to the ring. Drops a partial block if it does not fit; the caller's
// synthesis loop is paced by buffered(), so this should stay rare.
static void ring_put(const uint8_t *src, size_t n) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t space = ESP_AUDIO_RING_BYTES - s_used;
    if (n > space) {
        // Keep the write position 16-byte aligned even after a partial drop.
        size_t accepted = space & ~(size_t) 15;
        s_dropped += n - accepted;
        n = accepted;
    }
    if (n != 0) {
        size_t first = ESP_AUDIO_RING_BYTES - s_head;
        if (first > n) {
            first = n;
        }
        ring_copy_in(s_ring + s_head, src, first);
        if (n > first) {
            ring_copy_in(s_ring, src + first, n - first);
        }
        s_head = (s_head + n) % ESP_AUDIO_RING_BYTES;
        s_used += n;
    }
    xSemaphoreGive(s_lock);
}

// Take up to `max` bytes. Always returns a multiple of 4.
static size_t ring_take(uint8_t *dst, size_t max) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_used < max ? s_used : max;
    n &= ~(size_t) 3;
    if (n != 0) {
        size_t tail = (s_head + ESP_AUDIO_RING_BYTES - s_used) % ESP_AUDIO_RING_BYTES;
        size_t first = ESP_AUDIO_RING_BYTES - tail;
        if (first > n) {
            first = n;
        }
        memcpy(dst, s_ring + tail, first);
        if (n > first) {
            memcpy(dst + first, s_ring, n - first);
        }
        s_used -= n;
    }
    xSemaphoreGive(s_lock);
    return n;
}

static void audio_feed_task(void *) {
    static uint8_t chunk[ESP_AUDIO_CHUNK_BYTES];
    for (;;) {
        xSemaphoreTake(s_signal, portMAX_DELAY);
        for (;;) {
            size_t n = ring_take(chunk, sizeof(chunk));
            if (n == 0) {
                break;
            }
            size_t done = 0;
            while (done < n) {
                size_t written = 0;
                esp_err_t err = i2s_channel_write(s_tx, chunk + done, n - done,
                                                  &written, 1000);
                done += written;
                if (err != ESP_OK && written == 0) {
                    // Never retry in a tight loop: a stopped channel would
                    // otherwise keep this priority-3 task runnable on core 0
                    // and starve IDLE0 into a task-watchdog abort.
                    vTaskDelay(1);
                    break;   // channel stopped; drop the rest of this chunk
                }
            }
        }
    }
}

// --- AudioAPI --------------------------------------------------------------

static bool audio_i2s_init(void) {
    return s_started;
}

static int audio_i2s_buffered(void) {
    if (!s_started) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int used = (int) s_used;
    xSemaphoreGive(s_lock);
    return used;
}

static int audio_i2s_get_desired_buffered(void) {
    return ESP_AUDIO_TARGET_BYTES;
}

uint32_t esp_audio_dropped_bytes(void) {
    return s_dropped;
}

static void audio_i2s_play(const uint8_t *buf, size_t len) {
    if (!s_started || len < 4) {
        return;
    }
    ring_put(buf, len & ~(size_t) 3);
    xSemaphoreGive(s_signal);
}

struct AudioAPI audio_i2s = {
    audio_i2s_init,
    audio_i2s_buffered,
    audio_i2s_get_desired_buffered,
    audio_i2s_play,
};

// --- Bring-up --------------------------------------------------------------

bool esp_audio_i2s_init(void) {
    if (s_started) {
        return true;
    }

    // The MAX98357A sits on the switched peripheral rail. The display driver
    // raises this too; doing it here keeps audio independent of it.
    gpio_config_t pwr = {
        .pin_bit_mask = 1ULL << ESP_AUDIO_PWR_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pwr);
    gpio_set_level(ESP_AUDIO_PWR_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(10));   // let the amp settle before the clock starts

    uint8_t *ring_raw = (uint8_t *) heap_caps_malloc(ESP_AUDIO_RING_BYTES + 16,
                                                     MALLOC_CAP_SPIRAM);
    if (ring_raw == NULL) {
        ESP_LOG("[audio] no PSRAM for the %u KB ring; staying silent\n",
                (unsigned) (ESP_AUDIO_RING_BYTES / 1024));
        return false;
    }
    // The SIMD copy path needs the ring 16-byte aligned. Block sizes and the
    // ring length are multiples of 16, and ring_put() rounds a partial drop
    // down to 16 bytes, so the write position stays aligned.
    s_ring = (uint8_t *) (((uintptr_t) ring_raw + 15) & ~(uintptr_t) 15);
    s_lock = xSemaphoreCreateMutex();
    s_signal = xSemaphoreCreateBinary();
    if (s_lock == NULL || s_signal == NULL) {
        ESP_LOG("[audio] no semaphore; staying silent\n");
        return false;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 8;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear_after_cb = true;   // send zeros on underrun, not stale audio
    if (i2s_new_channel(&chan_cfg, &s_tx, NULL) != ESP_OK) {
        ESP_LOG("[audio] i2s_new_channel failed; staying silent\n");
        return false;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(ESP_AUDIO_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                        I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = ESP_AUDIO_BCLK_PIN,
            .ws = ESP_AUDIO_WS_PIN,
            .dout = ESP_AUDIO_DOUT_PIN,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    if (i2s_channel_init_std_mode(s_tx, &std_cfg) != ESP_OK) {
        ESP_LOG("[audio] i2s_channel_init_std_mode failed; staying silent\n");
        return false;
    }
    if (i2s_channel_enable(s_tx) != ESP_OK) {
        ESP_LOG("[audio] i2s_channel_enable failed; staying silent\n");
        return false;
    }

    if (xTaskCreatePinnedToCore(audio_feed_task, "audio_out", 2048, NULL,
                                ESP_AUDIO_TASK_PRIO, NULL, 0) != pdPASS) {
        ESP_LOG("[audio] audio_out task failed; staying silent\n");
        return false;
    }

    if (s_volume_shift < ESP_AUDIO_VOLUME_MIN_SHIFT) {
        s_volume_shift = ESP_AUDIO_VOLUME_MIN_SHIFT;
    } else if (s_volume_shift > ESP_AUDIO_VOLUME_MAX_SHIFT) {
        s_volume_shift = ESP_AUDIO_VOLUME_MAX_SHIFT;
    }
    s_started = true;
    ESP_LOG("[audio] MAX98357A up: %u Hz stereo, ring %u KB, volume 1/%u\n",
            (unsigned) ESP_AUDIO_SAMPLE_RATE,
            (unsigned) (ESP_AUDIO_RING_BYTES / 1024),
            (unsigned) (1u << s_volume_shift));
    return true;
}

#endif /* ESP_AUDIO */
