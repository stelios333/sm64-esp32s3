/*
 * Sound data blobs - flash-resident.
 *
 * Upstream declares these arrays as plain `unsigned char []`, so they land in
 * .data and therefore in internal DRAM: 2.4 MB of it, which does not fit in
 * the 342 KB the S3 has. On the N64 that is fine (4 MB RDRAM); here it is the
 * single biggest cause of the link overflow.
 *
 * The blobs are read exactly once by src/audio/load.c and copied into the
 * audio heap; nothing writes to them (verified: no assignment to any element
 * anywhere in the tree). So the section attribute is enough to move them into
 * flash - no `const` qualifier, because src/audio/load.c declares them
 * non-const and C would reject the type mismatch.
 *
 * IMPORTANT: this must stay in sync with sound/sound_data.c upstream. If that
 * file gains a new blob, add it here too.
 */

#include "macros.h"

// Flash-mapped read-only data (drom0_0_seg). Physically the same bytes that
// would have been copied to DRAM; the MMU maps them in place.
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
