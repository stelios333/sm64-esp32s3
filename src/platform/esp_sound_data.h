#ifndef ESP_SOUND_DATA_H
#define ESP_SOUND_DATA_H

#ifdef __cplusplus
extern "C" {
#endif

// Copy the flash-resident sound blobs (linked by esp_sound_rom.c) into the
// writable PSRAM arrays in esp_sound_data.c. Must run after sm64_psram_init()
// and before audio_init(). Without -DESP_AUDIO this is a no-op: the arrays stay
// zero-filled and the engine loads nothing, as it did before experimental
// audio.
void sm64_sound_data_load(void);

#ifdef __cplusplus
}
#endif

#endif /* ESP_SOUND_DATA_H */
