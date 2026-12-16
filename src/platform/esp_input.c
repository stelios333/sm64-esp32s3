/*
 * T-Deck input: keyboard over I2C, trackball over four GPIOs.
 *
 * See esp_input.h for why the keyboard drives the buttons and stick and the
 * trackball drives the C buttons. This file is written against the vendor
 * sources in ~/docs/T-deck/examples:
 *
 *   Keyboard_ESP32C3/Keyboard_ESP32C3.ino      the slave firmware: address,
 *                                              commands, key matrix
 *   LvglArduinoVNC_VGA/LvglArduinoVNC_VGA.ino  the trackball GPIOs and the
 *                                              pulse counting
 *
 * Three things there decided the design:
 *
 * 1. The keyboard's key-character mode is edge triggered: it returns each key
 *    once, then 0x00 until the next press. Buttons need level, so the keyboard
 *    is put into the firmware's raw mode (command 0x03) and the 5-byte key
 *    matrix is polled. Command 0x04 goes back to key mode if this ever has to
 *    share the keyboard with a text UI.
 *
 * 2. A frame here is 100-300 ms and a poll is 10 ms, so a tap can start and
 *    end entirely between two frames. The task therefore *accumulates* every
 *    key it sees and only clears the accumulator when the frame takes it. A
 *    held key is re-added on every poll, so level behaviour is unchanged.
 *
 * 3. A rolling trackball produces several pulses between frames, and the
 *    camera's C-button latch only latches on a press edge, so pulses are
 *    counted in the ISR and turned into a decaying *hold* of the C button.
 *    This is the same compromise the vendor demo makes by shifting its pulse
 *    counter.
 */

#include <string.h>

#include <Arduino.h>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "esp_input.h"
#include "sm64_log.h"
#ifdef ESP_AUDIO
#include "esp_audio.h"
#endif

// esp_timer_get_time() is used from the trackball ISRs for debounce. It reads
// a hardware counter, so it is safe there; but it must not be pulled in by a
// translation unit that never installs the ISRs.
#include "esp_attr.h"

// --- T-Deck pin map (04-platform-spec.md §2.1) -----------------------------

#define PIN_I2C_SDA 18
#define PIN_I2C_SCL 8
#define PIN_PERI_POWER 10

#define PIN_TB_UP 3
#define PIN_TB_DOWN 15
#define PIN_TB_LEFT 1
#define PIN_TB_RIGHT 2

// --- keyboard ---------------------------------------------------------------

#define KB_ADDR 0x55
#define KB_MODE_RAW 0x03
// The vendor demo runs the slave's own I2C bus at 100 kHz, but that is the
// ESP32-C3's *internal* matrix bus; the master side here talks to the slave's
// register interface. 5 bytes at 100 kHz cost ~540 us of bus time per poll,
// and each poll preempts the rasteriser on this core. 400 kHz is what the
// keyboard is documented to accept and cuts that to ~140 us.
#ifndef KB_I2C_HZ
#define KB_I2C_HZ 400000
#endif

#define KB_COLS 5
#define KB_ROWS 7

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_kb;
static bool s_kb_present;

// Current matrix, bit (col * KB_ROWS + row). The firmware's raw mode sends one
// byte per column with one bit per row: 5 * 7 = 35 bits, so the mask is split
// into two 32-bit words (32-bit CPU; no 64-bit atomics needed). Bits 0..31 are
// in _lo, bits 32..34 in _hi.
static volatile uint32_t s_key_mask_lo;
static volatile uint32_t s_key_mask_hi;

// Every key seen down since the last esp_input_read(). Split like the live
// mask, so the handover between the input task and the frame loop needs no
// lock: the worst case is a key arriving one frame late, never a torn value.
static volatile uint32_t s_accum_mask_lo;
static volatile uint32_t s_accum_mask_hi;

// Test one matrix bit in the split mask. Returns false for an unmapped key
// (bit < 0).
static inline bool key_bit_is_set(uint32_t lo, uint32_t hi, int8_t bit) {
    if (bit < 0) {
        return false;
    }
    if (bit < 32) {
        return (lo & (1u << bit)) != 0;
    }
    return (hi & (1u << (bit - 32))) != 0;
}

// --- trackball --------------------------------------------------------------

static TaskHandle_t s_task;

// ISR counters, one nibble each, so a single add from four ISRs stays
// independent as long as no direction exceeds 255 pulses between drains.
// Each ISR adds a distinct byte; the count per direction is that byte.
#define TB_PACK(shift) ((int32_t) 1 << (shift))
static volatile int32_t s_tb_pulses;
_Static_assert(PIN_TB_UP < 32 && PIN_TB_DOWN < 32 && PIN_TB_LEFT < 32 &&
                   PIN_TB_RIGHT < 32,
               "trackball pins are masked to 32 bits");

// Decaying hold of the C buttons, counted in *game frames* rather than
// microseconds: a frame here is 100-300 ms, so a time-based hold can expire
// before a single frame ever reads it. Each pulse holds the C button for
// C_HOLD_FRAMES frames of the game.
//
// Two threads touch this: the input task adds pulses, the frame loop spends
// them. Single 32-bit words are used with atomic read-modify-write instead of
// a mutex, because the frame loop is real-time and must never block on a task
// that is mid-I2C-transaction (that would be a 400 us stall inside a frame).
#define C_HOLD_FRAMES 6
static int32_t s_c_hold_frames[4];  // up, down, left, right

// Trackball pulse counting.
//
// A mechanical trackball's contacts bounce: one physical click arrives as
// several falling edges a few microseconds apart, and the bounce bursts of two
// phases can land in different "directions". Counting raw edges therefore both
// over-counts a single gesture and mixes directions. The ISRs below ignore an
// edge on the same pin that arrives within TB_DEBOUNCE_US of the last one;
// 4 ms is well below the shortest real gesture and well above contact bounce.
//
// The ISRs run on the core the GPIO interrupt was allocated on and only add to
// one word, so the frame loop never has to lock against them.
#define TB_DEBOUNCE_US 4000

static volatile int32_t s_tb_last_us[4];  // up, down, left, right
static volatile int32_t s_tb_pulses;

static inline bool IRAM_ATTR tb_accept(int dir) {
    const int64_t now = esp_timer_get_time();
    if (now - s_tb_last_us[dir] < TB_DEBOUNCE_US) {
        return false;
    }
    s_tb_last_us[dir] = (int32_t) now;
    return true;
}

static void IRAM_ATTR tb_isr_up(void *arg) {
    (void) arg;
    if (tb_accept(0)) {
        __atomic_fetch_add(&s_tb_pulses, TB_PACK(16), __ATOMIC_RELAXED);
    }
}
static void IRAM_ATTR tb_isr_down(void *arg) {
    (void) arg;
    if (tb_accept(1)) {
        __atomic_fetch_add(&s_tb_pulses, TB_PACK(8), __ATOMIC_RELAXED);
    }
}
static void IRAM_ATTR tb_isr_left(void *arg) {
    (void) arg;
    if (tb_accept(2)) {
        __atomic_fetch_add(&s_tb_pulses, TB_PACK(0), __ATOMIC_RELAXED);
    }
}
static void IRAM_ATTR tb_isr_right(void *arg) {
    (void) arg;
    if (tb_accept(3)) {
        __atomic_fetch_add(&s_tb_pulses, TB_PACK(24), __ATOMIC_RELAXED);
    }
}

static void trackball_init(void) {
    const gpio_num_t pins[4] = {PIN_TB_UP, PIN_TB_DOWN, PIN_TB_LEFT, PIN_TB_RIGHT};
    for (int i = 0; i < 4; i++) {
        gpio_config_t cfg = {
            .pin_bit_mask = 1ull << pins[i],
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_NEGEDGE,
        };
        gpio_config(&cfg);
    }
    gpio_install_isr_service(0);
    gpio_isr_handler_add(PIN_TB_UP, tb_isr_up, NULL);
    gpio_isr_handler_add(PIN_TB_DOWN, tb_isr_down, NULL);
    gpio_isr_handler_add(PIN_TB_LEFT, tb_isr_left, NULL);
    gpio_isr_handler_add(PIN_TB_RIGHT, tb_isr_right, NULL);
}

// Turn the pulses counted since the last call into C-button hold frames.
static void trackball_drain(void) {
    const int32_t packed = __atomic_exchange_n(&s_tb_pulses, 0, __ATOMIC_SEQ_CST);
    if (packed == 0) {
        return;
    }

    const int counts[4] = {
        (packed >> 16) & 0xFF,  // up
        (packed >> 8) & 0xFF,   // down
        (packed >> 0) & 0xFF,   // left
        (packed >> 24) & 0xFF,  // right
    };

    // Opposing directions on one axis cancel: a fast spin can register either
    // edge if the ball wobbles, and up+down at once is what that looks like.
    // The dominant direction wins so the camera does not twitch both ways.
    const int ver = counts[0] - counts[1];
    const int hor = counts[3] - counts[2];
    int32_t step[4] = {ver > 0 ? ver : 0, ver < 0 ? -ver : 0, hor < 0 ? -hor : 0,
                       hor > 0 ? hor : 0};

    // ... but if the ball was rolled on both axes in the same poll, it was a
    // diagonal gesture. Keep only the axis with more pulses, so one flick is
    // one camera movement rather than a diagonal lurch.
    if (step[0] + step[1] > 0 && step[2] + step[3] > 0) {
        const int32_t v = step[0] + step[1];
        const int32_t h = step[2] + step[3];
        if (v >= h) {
            step[2] = step[3] = 0;
        } else {
            step[0] = step[1] = 0;
        }
    }

    for (int i = 0; i < 4; i++) {
        if (step[i] == 0) {
            continue;
        }
        // Add, then clamp. Both halves are atomic: the frame loop may be
        // decrementing this word at the same moment.
        int32_t held =
            __atomic_fetch_add(&s_c_hold_frames[i], step[i] * C_HOLD_FRAMES,
                               __ATOMIC_SEQ_CST) +
            step[i] * C_HOLD_FRAMES;
        const int32_t cap = 2 * C_HOLD_FRAMES;
        if (held > cap) {
            __atomic_store_n(&s_c_hold_frames[i], cap, __ATOMIC_SEQ_CST);
        }
    }
}

// --- keyboard matrix --------------------------------------------------------

// The row/column -> key table, taken from the keyboard firmware's
// keyboard[col][row] and keyboard_symbol[col][row]. Only keys this port uses
// are named; the rest are NULL. There is no config file yet, so this table is
// the keymap (04-platform-spec.md §2.2).
static const char *const s_keymap[KB_COLS][KB_ROWS] = {
    // col 0
    {"q", "w", NULL, "a", NULL, "space", NULL},
    // col 1
    {"e", "s", "d", "p", "x", "z", NULL},
    // col 2
    {"r", "g", "t", NULL, "v", "c", "f"},
    // col 3
    {"u", "h", "y", "enter", "b", "n", "j"},
    // col 4
    {"o", "l", "i", NULL, NULL, "m", "k"},
};

static int key_index(const char *name) {
    for (int c = 0; c < KB_COLS; c++) {
        for (int r = 0; r < KB_ROWS; r++) {
            const char *n = s_keymap[c][r];
            if (n != NULL && strcmp(n, name) == 0) {
                return c * KB_ROWS + r;
            }
        }
    }
    return -1;
}

// The keymap as the port uses it. Resolved to matrix bit positions once, at
// init, so the per-frame path is a handful of mask tests rather than 35
// strcmp() calls on a 240 MHz core with a 90 ms frame to protect.
//
// This *is* the keymap: there is no config file yet. 04-platform-spec.md §2.2
// is the reference; adjust here and both the mapping and its log line change.
struct key_binding {
    const char *key;
    uint16_t button;  // 0 for the stick keys, which set an axis instead
    int8_t axis_x;
    int8_t axis_y;
    const char *what;
};

static const struct key_binding s_bindings[] = {
    {"l", ESP_INPUT_A, 0, 0, "A jump"},
    {"space", ESP_INPUT_A, 0, 0, "A jump (alternate)"},
    {"j", ESP_INPUT_B, 0, 0, "B punch/grab"},
    {"k", ESP_INPUT_Z, 0, 0, "Z crouch/pound"},
    {"enter", ESP_INPUT_START, 0, 0, "Start"},
    {"q", ESP_INPUT_L, 0, 0, "L camera centre"},
    {"e", ESP_INPUT_R, 0, 0, "R"},
    {"d", 0, 127, 0, "stick right"},
    {"a", 0, -128, 0, "stick left"},
    {"w", 0, 0, 127, "stick up"},
    {"s", 0, 0, -128, "stick down"},
};

#define N_BINDINGS (sizeof(s_bindings) / sizeof(s_bindings[0]))

// Matrix bit for each binding, -1 if the key is not on this keyboard.
static int8_t s_binding_bit[N_BINDINGS];

#ifdef ESP_AUDIO
// Non-game keys. These are actions, not N64 buttons: the key actions are
// edge-triggered so a held key steps the volume once, not once per frame.
// The T-Deck prints - and + on the symbol layer of these two keys.
struct key_action {
    const char *key;
    void (*action)(void);
    const char *what;
};

static const struct key_action s_actions[] = {
    {"i", esp_audio_volume_down, "volume down (-)"},
    {"o", esp_audio_volume_up, "volume up (+)"},
};

#define N_ACTIONS (sizeof(s_actions) / sizeof(s_actions[0]))
static int8_t s_action_bit[N_ACTIONS] = {-1, -1};
static uint32_t s_action_prev_lo;
static uint32_t s_action_prev_hi;
#endif

// --- main task --------------------------------------------------------------

// Task period. A game frame here is 100-300 ms and the engine only samples the
// pad once per frame, so this is not a latency budget: it only has to be
// shorter than the shortest tap worth catching. 20 ms catches any human press
// and halves the bus time against 10 ms. Measured cost at 400 kHz: 384 us per
// poll, i.e. ~1.9 % of one core.
#define INPUT_POLL_MS 20

// Priority 1, *below* the display push task (2). Both are on core 0, and the
// push is a 15.8 ms DMA that has to overlap with the raster or the frame gets
// longer; a 384 us I2C read must never preempt it. Being below it only makes
// the poll occasionally late, which the 20 ms period absorbs.
#define INPUT_TASK_PRIO 1

// Core 0, not core 1. Core 1 is the frame loop and the rasteriser, and every
// poll there is CPU the raster loses (measured: 10 ms/100 kHz polling cost
// 2.1 ms of a 90.5 ms frame). Core 0 only runs the display push and is
// otherwise idle.
#define INPUT_TASK_CORE 0

static void input_task(void *arg) {
    (void) arg;
#ifdef ESP_INPUT_TRACE
    int traced = 0;
    uint32_t read_us = 0;
    uint32_t polls = 0;
#endif
    while (true) {
        if (s_kb_present) {
            uint8_t raw[KB_COLS];
#ifdef ESP_INPUT_TRACE
            const int64_t t0 = esp_timer_get_time();
#endif
            const esp_err_t err = i2c_master_receive(s_kb, raw, sizeof(raw), 20);
#ifdef ESP_INPUT_TRACE
            read_us += (uint32_t) (esp_timer_get_time() - t0);
            if (++polls == 200) {
                // Per-mille, not %f: ets_printf has no floating point
                // (08-testing-and-debug.md §5.z).
                const uint32_t avg = read_us / polls;
                ESP_LOG("[inp] i2c read %u us avg over %u polls, %u.%u%% of %ums\n",
                        (unsigned) avg, (unsigned) polls, (unsigned) (avg / 100),
                        (unsigned) ((avg % 100) / 10), (unsigned) INPUT_POLL_MS);
                read_us = 0;
                polls = 0;
            }
            if (traced < 3) {
                ESP_LOG("[inp] read err=%d raw=%02x %02x %02x %02x %02x\n", (int) err,
                        raw[0], raw[1], raw[2], raw[3], raw[4]);
                traced++;
            }
#endif
            if (err == ESP_OK) {
                uint32_t mask_lo = 0;
                uint32_t mask_hi = 0;
                for (int c = 0; c < KB_COLS; c++) {
                    const uint32_t col = raw[c];
                    const int shift = c * KB_ROWS;
                    if (shift < 32) {
                        mask_lo |= col << shift;
                        if (shift + KB_ROWS > 32) {
                            mask_hi |= col >> (32 - shift);
                        }
                    } else {
                        mask_hi |= col << (shift - 32);
                    }
                }
                __atomic_store_n(&s_key_mask_lo, mask_lo, __ATOMIC_SEQ_CST);
                __atomic_store_n(&s_key_mask_hi, mask_hi, __ATOMIC_SEQ_CST);
                // OR with an atomic read-modify-write: the frame loop clears
                // this word at an arbitrary moment, and a plain |= would drop
                // the key that arrived between its read and its store.
                __atomic_fetch_or(&s_accum_mask_lo, mask_lo, __ATOMIC_SEQ_CST);
                __atomic_fetch_or(&s_accum_mask_hi, mask_hi, __ATOMIC_SEQ_CST);
            }
        }
        trackball_drain();
        vTaskDelay(pdMS_TO_TICKS(INPUT_POLL_MS));
    }
}

// --- public API -------------------------------------------------------------

bool esp_input_init(void) {
#ifdef ESP_INPUT_DISABLED
    return false;
#endif
    if (s_task != NULL) {
        return s_kb_present;
    }

    // Resolve the keymap to matrix bit positions once. Doing this here rather
    // than per frame is what keeps esp_input_read() to a few mask tests.
    for (size_t i = 0; i < N_BINDINGS; i++) {
        s_binding_bit[i] = (int8_t) key_index(s_bindings[i].key);
    }
#ifdef ESP_AUDIO
    for (size_t i = 0; i < N_ACTIONS; i++) {
        s_action_bit[i] = (int8_t) key_index(s_actions[i].key);
    }
#endif

    // Peripheral power is already high from the display init, but this module
    // must work without the display, so it asserts it itself.
    gpio_set_direction(PIN_PERI_POWER, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_PERI_POWER, 1);
    vTaskDelay(pdMS_TO_TICKS(600));  // the keyboard firmware needs boot time

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags = {.enable_internal_pullup = 1},
    };
    if (i2c_new_master_bus(&bus_cfg, &s_bus) == ESP_OK) {
        i2c_device_config_t dev_cfg = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = KB_ADDR,
            .scl_speed_hz = KB_I2C_HZ,
            .scl_wait_us = 0,
            .flags = {.disable_ack_check = 0},
        };
        if (i2c_master_bus_add_device(s_bus, &dev_cfg, &s_kb) == ESP_OK) {
            s_kb_present = i2c_master_probe(s_bus, KB_ADDR, 50) == ESP_OK;
            if (s_kb_present) {
                const uint8_t cmd = KB_MODE_RAW;
                i2c_master_transmit(s_kb, &cmd, 1, 50);
            }
        }
    }

    trackball_init();

    // Print the mapping once. With no config file, this log line is the only
    // way to know which physical key became which button.
    for (size_t i = 0; i < N_BINDINGS; i++) {
        ESP_LOG("[input] %-8s -> %s%s\n", s_bindings[i].key, s_bindings[i].what,
                s_binding_bit[i] < 0 ? "  (KEY NOT FOUND - THIS BINDING IS DEAD)" : "");
    }
#ifdef ESP_AUDIO
    for (size_t i = 0; i < N_ACTIONS; i++) {
        ESP_LOG("[input] %-8s -> %s%s\n", s_actions[i].key, s_actions[i].what,
                s_action_bit[i] < 0 ? "  (KEY NOT FOUND)" : "");
    }
#endif
    ESP_LOG("[input] C buttons <- trackball up/down/left/right, %d frames per pulse\n",
            C_HOLD_FRAMES);
#ifdef ESP_INPUT_SELFTEST
    esp_input_selftest();
#endif

    // 3 KB is the vendor demo's stack order of magnitude; this task only does
    // an I2C read and some integer maths.
    xTaskCreatePinnedToCore(input_task, "input", 3072, NULL, INPUT_TASK_PRIO,
                            &s_task, INPUT_TASK_CORE);
    return s_kb_present;
}

bool esp_input_keyboard_present(void) {
    return s_kb_present;
}

#ifdef ESP_INPUT_SELFTEST
static void selftest_add_bit(uint32_t *lo, uint32_t *hi, int8_t bit) {
    if (bit < 0) {
        return;
    }
    if (bit < 32) {
        *lo |= 1u << bit;
    } else {
        *hi |= 1u << (bit - 32);
    }
}

// Decode one matrix word and print it. Uses the same s_bindings table the
// frame path uses, so a wrong keymap shows up here rather than in-game.
static void selftest_bit(const char *label, uint32_t keys_lo, uint32_t keys_hi) {
    uint16_t b = 0;
    int8_t sx = 0;
    int8_t sy = 0;
    for (size_t i = 0; i < N_BINDINGS; i++) {
        if (!key_bit_is_set(keys_lo, keys_hi, s_binding_bit[i])) {
            continue;
        }
        b |= s_bindings[i].button;
        if (s_bindings[i].axis_x != 0) {
            sx = s_bindings[i].axis_x;
        }
        if (s_bindings[i].axis_y != 0) {
            sy = s_bindings[i].axis_y;
        }
    }
    ESP_LOG("[input] selftest %-12s keys=%x%08x btn=%04x stick=%d,%d\n", label,
            (unsigned) keys_hi, (unsigned) keys_lo, (unsigned) b, (int) sx, (int) sy);
}

static void selftest_combination(const char *label, const char *key_a,
                                 const char *key_b) {
    uint32_t lo = 0;
    uint32_t hi = 0;
    for (size_t i = 0; i < N_BINDINGS; i++) {
        if (strcmp(s_bindings[i].key, key_a) == 0 ||
            strcmp(s_bindings[i].key, key_b) == 0) {
            selftest_add_bit(&lo, &hi, s_binding_bit[i]);
        }
    }
    selftest_bit(label, lo, hi);
}

void esp_input_selftest(void) {
    ESP_LOG("[input] selftest: expect A=8000 B=4000 Z=2000 START=1000 L=20 R=10\n");
    for (size_t i = 0; i < N_BINDINGS; i++) {
        if (s_binding_bit[i] >= 0) {
            uint32_t lo = 0;
            uint32_t hi = 0;
            selftest_add_bit(&lo, &hi, s_binding_bit[i]);
            selftest_bit(s_bindings[i].key, lo, hi);
        }
    }
    selftest_combination("l+j", "l", "j");
    selftest_combination("w+d", "w", "d");
}
#endif

uint64_t esp_input_key_mask(void) {
    const uint32_t lo = __atomic_load_n(&s_key_mask_lo, __ATOMIC_SEQ_CST);
    const uint32_t hi = __atomic_load_n(&s_key_mask_hi, __ATOMIC_SEQ_CST);
    return ((uint64_t) hi << 32) | lo;
}

void esp_input_read(uint16_t *buttons, int8_t *stick_x, int8_t *stick_y) {
    // Take everything the task has seen since the last frame, including keys
    // that were pressed and released between two polls. The exchange is
    // atomic against the task's fetch_or.
    //
    // The accumulator alone is not enough for a held key: the task only
    // re-adds it on each poll, so if the game runs faster than the 20 ms poll
    // the frame between "accumulator cleared" and "next poll" sees the key up.
    // That is a release+press to the engine, and a held jump key bounces.
    // OR in the live matrix (two aligned 32-bit loads) so a held key is always
    // down; the accumulator then only supplies taps shorter than a poll.
    const uint32_t held_lo = __atomic_load_n(&s_key_mask_lo, __ATOMIC_SEQ_CST);
    const uint32_t held_hi = __atomic_load_n(&s_key_mask_hi, __ATOMIC_SEQ_CST);
    const uint32_t keys_lo =
        __atomic_exchange_n(&s_accum_mask_lo, 0, __ATOMIC_SEQ_CST) | held_lo;
    const uint32_t keys_hi =
        __atomic_exchange_n(&s_accum_mask_hi, 0, __ATOMIC_SEQ_CST) | held_hi;

#ifdef ESP_AUDIO
    // A press edge is one step. keys is the accumulated mask since the last
    // frame, so a tap that started and ended between polls is still seen once.
    const uint32_t presses_lo = keys_lo & ~s_action_prev_lo;
    const uint32_t presses_hi = keys_hi & ~s_action_prev_hi;
    s_action_prev_lo = keys_lo;
    s_action_prev_hi = keys_hi;
    for (size_t i = 0; i < N_ACTIONS; i++) {
        if (key_bit_is_set(presses_lo, presses_hi, s_action_bit[i])) {
            s_actions[i].action();
        }
    }
#endif

    uint16_t b = 0;
    int8_t sx = 0;
    int8_t sy = 0;
    for (size_t i = 0; i < N_BINDINGS; i++) {
        if (!key_bit_is_set(keys_lo, keys_hi, s_binding_bit[i])) {
            continue;
        }
        b |= s_bindings[i].button;
        if (s_bindings[i].axis_x != 0) {
            sx = s_bindings[i].axis_x;
        }
        if (s_bindings[i].axis_y != 0) {
            sy = s_bindings[i].axis_y;
        }
    }

    // WASD is the analog stick as a digital one: full deflection, which the
    // engine's own 6-unit deadzone subtraction turns into a clean 121 and its
    // clamp in adjust_analog_stick() brings back to a magnitude of 64.

    // Trackball -> C buttons. find_c_buttons_pressed() in camera.c keeps a C
    // button latched while it is down, so the pulses become a hold of a few
    // frames: one flick turns the camera once, a spin turns it repeatedly.
    // The read-and-decrement has to be one atomic step, because the input task
    // adds to these words between frames.
    const uint16_t cbit[4] = {ESP_INPUT_CUP, ESP_INPUT_CDOWN, ESP_INPUT_CLEFT,
                              ESP_INPUT_CRIGHT};
    for (int i = 0; i < 4; i++) {
        if (__atomic_load_n(&s_c_hold_frames[i], __ATOMIC_SEQ_CST) > 0) {
            b |= cbit[i];
            __atomic_fetch_sub(&s_c_hold_frames[i], 1, __ATOMIC_SEQ_CST);
        }
    }

    *buttons = b;
    *stick_x = sx;
    *stick_y = sy;

#ifdef ESP_INPUT_TRACE
    // Board-newline only; ets_printf has no %f and this has no floats anyway.
    {
        static uint16_t s_last_b;
        static int8_t s_last_x, s_last_y;
        if (b != s_last_b || sx != s_last_x || sy != s_last_y) {
            ESP_LOG("[inp] keys=%x%08x btn=%04x stick=%d,%d\n", (unsigned) keys_hi,
                    (unsigned) keys_lo, (unsigned) b, (int) sx, (int) sy);
            s_last_b = b;
            s_last_x = sx;
            s_last_y = sy;
        }
    }
#endif
}
