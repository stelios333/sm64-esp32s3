/*
 * Direct boot into a level, for development builds.
 *
 * With -DSM64_BOOT_LEVEL=<LEVEL_*> defined, the game skips the intro, title
 * screen and file select and starts in that level. With the flag off,
 * esp_boot_level_init() does nothing and the normal power-on path is used.
 */
#ifndef ESP_BOOT_LEVEL_H
#define ESP_BOOT_LEVEL_H

#ifdef __cplusplus
extern "C" {
#endif

// Prepare whatever state the direct-boot entry script needs. Call once before
// the game loop starts; a no-op unless SM64_BOOT_LEVEL is defined.
void esp_boot_level_init(void);

#ifdef __cplusplus
}
#endif

#endif
