/*
 * T-Deck input: the I2C keyboard and the 4-line trackball.
 *
 * Split as the plan in 04-platform-spec.md §2 asked for:
 *
 *   keyboard  -> buttons and the analog stick (WASD is the stick)
 *   trackball -> the four C buttons (the camera)
 *
 * The keyboard is read in the ESP32-C3 firmware's *raw* mode (command 0x03),
 * which reports every key's current level instead of a one-shot character.
 * That is the only way to get a held key, which is what a button needs.
 *
 * There is no config file yet, so the mapping is a table at the top of
 * esp_input.c. Every press is latched until the next game frame, so a tap
 * shorter than a frame is not lost.
 */
#ifndef ESP_INPUT_H
#define ESP_INPUT_H

#include <stdbool.h>
#include <stdint.h>

// N64 button bits (CONT_*), duplicated here so the controller shim does not
// have to pull in ultra64.h. esp_controller.c includes ultra64.h too and the
// values are asserted equal at compile time there.
#define ESP_INPUT_A      0x8000
#define ESP_INPUT_B      0x4000
#define ESP_INPUT_Z      0x2000
#define ESP_INPUT_START  0x1000
#define ESP_INPUT_CUP    0x0008
#define ESP_INPUT_CDOWN  0x0004
#define ESP_INPUT_CLEFT  0x0002
#define ESP_INPUT_CRIGHT 0x0001
#define ESP_INPUT_L      0x0020
#define ESP_INPUT_R      0x0010

// Start the 10 ms input task. Idempotent: the game calls osContInit() twice
// (game_init and the Goddard renderer), and this must survive that.
// Returns true if the keyboard answered on the I2C bus; the trackball works
// regardless, so a false return is a warning, not a failure.
bool esp_input_init(void);

// Everything pressed since the last call, including taps that started and
// ended between frames. Also returns the digital stick, -128..127.
// Clears the press latch, so call it exactly once per frame.
void esp_input_read(uint16_t *buttons, int8_t *stick_x, int8_t *stick_y);

// Bitmask of keyboard keys currently down, 5 bytes of columns x 7 rows of
// bits (35 bits, returned in the low bits of the uint64_t). Exposed for the
// boot log and for a future config screen.
uint64_t esp_input_key_mask(void);

// Sets ESP_INPUT_TRACE to log key/button changes, and ESP_INPUT_SELFTEST to
// print every binding decoded at boot. Both are debugging aids for the keymap,
// not build modes: neither changes runtime behaviour.
void esp_input_selftest(void);

// True if the keyboard was detected at init.
bool esp_input_keyboard_present(void);

#endif
