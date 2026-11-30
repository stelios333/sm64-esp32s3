/*
 * Sound data blobs.
 *
 * Upstream declares these arrays as plain `unsigned char []`, so they land in
 * .data and therefore in internal DRAM: 2.4 MB of it, which does not fit in
 * the 342 KB the S3 has. On the N64 that is fine (4 MB RDRAM); here it is the
 * single biggest cause of the link overflow.
 *
 * IMPORTANT — these are NOT flash-resident today, despite the attribute name.
 * The section is `.psram_bss.sound`, which sm64_psram.ld matches with
 * `*(.psram_bss .psram_bss.*)`, so the arrays go into the NOLOAD .psram_bss
 * output section. The initialiser bytes below are therefore discarded and the
 * region is zero-filled at boot (see esp_memory.c), which means audio_init()
 * reads a sequence count of 0 and loads nothing. With the audio API set to
 * audio_null that is inaudible; it must be fixed before real audio is enabled.
 *
 * They are kept here rather than moved to real flash because the blobs are
 * 2.4 MB and the current 10.36 MB image would no longer fit the 12 MB factory
 * partition. See bench/RESULTS.md, 2026-11-30, for the measurement that
 * exposed this (a bootloop that was blamed on this section but was actually
 * the PSRAM claim ordering).
 *
 * The blobs are read exactly once by src/audio/load.c; nothing writes to them,
 * so the section attribute is the only thing needed - no `const` qualifier,
 * because src/audio/load.c declares them non-const and C would reject the
 * type mismatch.
 *
 * IMPORTANT: this must stay in sync with sound/sound_data.c upstream. If that
 * file gains a new blob, add it here too.
 */

#include "macros.h"

// Goes into .psram_bss via the `.psram_bss.*` glob in sm64_psram.ld; see the
// file comment - this is NOLOAD BSS today, not flash. Do not rename this
// without checking the app partition size and audio_init()'s heap arithmetic.
#define FLASH_RODATA __attribute__((section(".psram_bss.sound")))

FLASH_RODATA unsigned char gSoundDataADSR[] = {
#include "sound/sound_data.ctl.inc.c"
};

FLASH_RODATA unsigned char gSoundDataRaw[] = {
#include "sound/sound_data.tbl.inc.c"
};

FLASH_RODATA unsigned char gMusicData[] = {
#include "sound/sequences.bin.inc.c"
};

#ifndef VERSION_SH
FLASH_RODATA unsigned char gBankSetsData[] = {
#include "sound/bank_sets.inc.c"
};
#endif
