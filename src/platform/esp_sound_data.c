/*
 * Sound data blobs.
 *
 * Upstream declares these arrays as plain `unsigned char []`, so they land in
 * .data: 2.4 MB of writable data that would have to live in the 342 KB of
 * internal DRAM, which does not fit. On the N64 that is fine (4 MB RDRAM).
 *
 * They have to be writable: src/audio/load.c's patch_audio_bank()/alBnkfNew()
 * patch instrument and wavetable pointers in place. Putting them in flash (the
 * first attempt at experimental audio, 2026-11-30) faults on the first
 * load_banks_immediate() with a LoadProhibited at the gSoundDataRaw address.
 * So the arrays stay in `.psram_bss` (NOLOAD, writable, claimed from the PSRAM
 * heap at boot), and a byte-identical copy is linked in flash by
 * esp_sound_rom.c. sm64_sound_data_load() copies it into the PSRAM arrays once
 * at boot, before audio_init().
 *
 * The flash copy is `.incbin` of the same generated binary that produced the
 * .inc.c initialisers below (tools/assemble_sound.py writes both). Verified
 * byte-identical: ctl 134,592 / tbl 2,217,024 / sequences 114,432 /
 * bank_sets 160. The initialisers here are therefore only a way to get the
 * array sizes right; the linker discards them because the output section is
 * NOLOAD.
 *
 * IMPORTANT: this must stay in sync with sound/sound_data.c upstream and with
 * esp_sound_rom.c. If upstream adds a blob, add it in both places.
 */

#include <string.h>

#include <esp_timer.h>

#include "macros.h"
#include "sm64_log.h"
#include "esp_sound_data.h"

#define SOUND_PSRAM __attribute__((section(".psram_bss.sound")))

SOUND_PSRAM unsigned char gSoundDataADSR[] = {
#include "sound/sound_data.ctl.inc.c"
};

SOUND_PSRAM unsigned char gSoundDataRaw[] = {
#include "sound/sound_data.tbl.inc.c"
};

SOUND_PSRAM unsigned char gMusicData[] = {
#include "sound/sequences.bin.inc.c"
};

#ifndef VERSION_SH
SOUND_PSRAM unsigned char gBankSetsData[] = {
#include "sound/bank_sets.inc.c"
};
#endif

#ifdef ESP_AUDIO
// Start/end symbols from the .incbin copy in esp_sound_rom.c.
extern const unsigned char gSoundDataADSR_rom[];
extern const unsigned char gSoundDataADSR_rom_end[];
extern const unsigned char gSoundDataRaw_rom[];
extern const unsigned char gSoundDataRaw_rom_end[];
extern const unsigned char gMusicData_rom[];
extern const unsigned char gMusicData_rom_end[];
extern const unsigned char gBankSetsData_rom[];
extern const unsigned char gBankSetsData_rom_end[];

static void copy_blob(void *dst, size_t dst_size, const unsigned char *rom,
                      const unsigned char *rom_end, const char *name) {
    size_t n = (size_t) (rom_end - rom);
    if (n != dst_size) {
        // A mismatch means the generated .bin and .inc.c disagree. Do not
        // overrun either side; the sound data will be partially stale and the
        // engine's own checks may fail, but the board stays up.
        ESP_LOG("[audio] %s size mismatch: rom %u, ram %u\n", name,
                (unsigned) n, (unsigned) dst_size);
        if (n > dst_size) {
            n = dst_size;
        }
    }
    memcpy(dst, rom, n);
}

void sm64_sound_data_load(void) {
    const int64_t t0 = esp_timer_get_time();
    copy_blob(gSoundDataADSR, sizeof(gSoundDataADSR), gSoundDataADSR_rom,
              gSoundDataADSR_rom_end, "ctl");
    copy_blob(gSoundDataRaw, sizeof(gSoundDataRaw), gSoundDataRaw_rom,
              gSoundDataRaw_rom_end, "tbl");
    copy_blob(gMusicData, sizeof(gMusicData), gMusicData_rom,
              gMusicData_rom_end, "seq");
    copy_blob(gBankSetsData, sizeof(gBankSetsData), gBankSetsData_rom,
              gBankSetsData_rom_end, "bank_sets");
    const uint32_t us = (uint32_t) (esp_timer_get_time() - t0);
    ESP_LOG("[audio] sound data %u KB loaded into PSRAM in %u.%03u ms\n",
            (unsigned) ((sizeof(gSoundDataADSR) + sizeof(gSoundDataRaw)
                         + sizeof(gMusicData) + sizeof(gBankSetsData)) / 1024),
            (unsigned) (us / 1000), (unsigned) (us % 1000));
}
#else
void sm64_sound_data_load(void) {
    // Silent build: the blobs stay zero-filled, exactly as before.
}
#endif
