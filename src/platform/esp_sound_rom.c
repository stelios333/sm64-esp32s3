/*
 * Flash-resident copy of the sound data, for experimental audio.
 *
 * The runtime arrays in esp_sound_data.c have to be writable (the audio loader
 * patches them in place), so they live in PSRAM. This file links the same
 * bytes into flash with `.incbin`; sm64_sound_data_load() memcpy's them into
 * PSRAM once at boot. The 2.35 MB is in flash only when -DESP_AUDIO is set.
 *
 * The .incbin paths are relative to the project root, which is the working
 * directory PlatformIO invokes the compiler from. They are the exact binaries
 * tools/assemble_sound.py generated alongside the .inc.c initialisers (verified
 * byte-identical; see esp_sound_data.c).
 *
 * Section name starts with `.rodata.` so the IDF linker script places this
 * orphan in the flash rodata (DROM) segment, the same way it places the other
 * generated asset tables.
 */

#include "sdkconfig.h"

#ifdef ESP_AUDIO

__asm__(
    ".section .rodata.sm64_sound_rom,\"a\"\n"
    ".balign 16\n"
    ".global gSoundDataADSR_rom\n"
    "gSoundDataADSR_rom:\n"
    ".incbin \"gen/sound/sound_data.ctl\"\n"
    ".global gSoundDataADSR_rom_end\n"
    "gSoundDataADSR_rom_end:\n"
    ".balign 16\n"
    ".global gSoundDataRaw_rom\n"
    "gSoundDataRaw_rom:\n"
    ".incbin \"gen/sound/sound_data.tbl\"\n"
    ".global gSoundDataRaw_rom_end\n"
    "gSoundDataRaw_rom_end:\n"
    ".balign 16\n"
    ".global gMusicData_rom\n"
    "gMusicData_rom:\n"
    ".incbin \"gen/sound/sequences.bin\"\n"
    ".global gMusicData_rom_end\n"
    "gMusicData_rom_end:\n"
    ".balign 16\n"
    ".global gBankSetsData_rom\n"
    "gBankSetsData_rom:\n"
    ".incbin \"gen/sound/bank_sets\"\n"
    ".global gBankSetsData_rom_end\n"
    "gBankSetsData_rom_end:\n"
    ".text\n"
);

#endif /* ESP_AUDIO */
