/*
 * Save data.
 *
 * The backend is NVS: the 512-byte EEPROM image the game expects is stored as
 * one blob, so stars and cap switches survive a reboot. esp_save.c has the
 * details, including how a pre-seeded file A skips the intro cutscene.
 */
#ifndef ESP_SAVE_H
#define ESP_SAVE_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Load the EEPROM image from NVS and, if SM64_FAKE_SAVE_FILE is defined and
// storage is still blank, write the minimal saved game that skips the intro.
// Call once before the engine loads its saves.
void esp_save_init(void);

#ifdef __cplusplus
}
#endif

#endif
