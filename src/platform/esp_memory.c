/*
 * PSRAM-resident engine buffers.
 *
 * The PC port inherits the N64's memory map: every big static buffer is a
 * plain global, so it lands in .bss - which on this chip means the 342 KB of
 * internal DRAM. Measured, the first full link overflowed dram0_0_seg by
 * 3.65 MB. These definitions replace src/buffers/{buffers,zbuffer,
 * framebuffers,gfx_output_buffer}.c and put the same arrays in PSRAM instead.
 * Sizes and types are upstream's; only the section attribute is ours.
 *
 * Two things have to be true for this to work, and both were learned the hard
 * way:
 *
 *  1. It must be zeroed explicitly. .psram_bss is NOLOAD, so nothing does this
 *     at boot the way it does for .bss, and the engine expects its statics
 *     zeroed (Goddard walks linked lists inside gZBuffer/gFrameBuffers).
 *
 *  2. It must be taken away from the PSRAM heap, which is registered over the
 *     same addresses: the linker places .psram_bss right after the flash
 *     rodata reservation, and that is exactly where IDF's PSRAM heap starts.
 *     Without the claim in sm64_psram_init(), heap_caps_malloc() hands out
 *     pointers inside gFrameBuffers and the engine corrupts itself; zeroing
 *     before claiming wipes the heap's control block and faults in
 *     tlsf_walk_pool. Both were observed. See 05-memory-and-flash.md §4.1.
 *
 * What stays in internal RAM is what the rasteriser will touch per pixel:
 * gfx_pc.c's buf_vbo and texture cache. Nothing here is per-pixel.
 */

#include <string.h>

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_psram.h>

#include "heap_memory_layout.h"

#include "macros.h"
#include "config.h"
#include "sm64_log.h"
#include "buffers/buffers.h"
#include "buffers/framebuffers.h"
#include "buffers/gfx_output_buffer.h"
#include "buffers/zbuffer.h"

#define PSRAM_BSS __attribute__((section(".psram_bss")))

// --- src/buffers/buffers.c --------------------------------------------------

PSRAM_BSS ALIGNED8 u8 gDecompressionHeap[0xD000];

#if defined(VERSION_EU)
PSRAM_BSS ALIGNED16 u8 gAudioHeap[DOUBLE_SIZE_ON_64_BIT(0x31200) - 0x3800];
#elif defined(VERSION_SH)
PSRAM_BSS ALIGNED16 u8 gAudioHeap[DOUBLE_SIZE_ON_64_BIT(0x31200) - 0x4800];
#else
PSRAM_BSS ALIGNED16 u8 gAudioHeap[DOUBLE_SIZE_ON_64_BIT(0x31200)];
#endif

// Stack arrays for the N64 thread system. This port runs one game loop, but
// the OS shims still reference the symbols.
PSRAM_BSS ALIGNED8 u8 gIdleThreadStack[0x800];
PSRAM_BSS ALIGNED8 u8 gThread3Stack[0x2000];
PSRAM_BSS ALIGNED8 u8 gThread4Stack[0x2000];
PSRAM_BSS ALIGNED8 u8 gThread5Stack[0x2000];

PSRAM_BSS ALIGNED8 u8 gGfxSPTaskStack[SP_DRAM_STACK_SIZE8];
PSRAM_BSS ALIGNED8 u8 gGfxSPTaskYieldBuffer[OS_YIELD_DATA_SIZE];
PSRAM_BSS ALIGNED8 struct SaveBuffer gSaveBuffer;
PSRAM_BSS struct GfxPool gGfxPools[GFX_NUM_POOLS];

// --- src/buffers/zbuffer.c --------------------------------------------------

// The N64 z-buffer. gfx_pc.c keeps its own depth data, so this is dead weight
// for rendering - but the level script hands it to Goddard as heap, so it has
// to exist and be addressable.
PSRAM_BSS ALIGNED8 u16 gZBuffer[SCREEN_WIDTH * SCREEN_HEIGHT];

// --- src/buffers/framebuffers.c ---------------------------------------------

PSRAM_BSS u16 gFrameBuffers[3][SCREEN_WIDTH * SCREEN_HEIGHT];

// --- src/buffers/gfx_output_buffer.c ----------------------------------------

PSRAM_BSS u64 gGfxSPTaskOutputBuffer[0x3e00];

// ---------------------------------------------------------------------------
// Region bookkeeping.
// ---------------------------------------------------------------------------

extern u8 __psram_bss_start[] __attribute__((weak));
extern u8 __psram_bss_end[] __attribute__((weak));

static bool sPsramReady;
static bool sPsramClaimed;

// Zero the region and take it away from the PSRAM heap.
//
// .psram_bss is NOLOAD, so nothing zeroes it at boot the way the startup code
// zeroes .bss, and the engine expects its statics zeroed (Goddard walks linked
// lists inside gZBuffer/gFrameBuffers).
//
// It also has to be claimed, because it is laid out inside the address range
// IDF registers as the PSRAM heap. IDF describes the external-memory window
// (0x3c000000-0x3e000000) as a single SoC memory region and aborts on any
// SOC_RESERVE_MEMORY_REGION inside it, so the reservation macro is not usable
// here. Instead: allocate one block large enough to cover the region and never
// free it. TLSF hands out lowest-first, so the block starts at the heap's first
// free byte, which is at or below __psram_bss_start (sm64_psram.ld leaves 8 KB
// of slack so the heap's own control block, 0xeec bytes, is outside our data).
//
// Order matters: claim first, zero second. Measured the other way round, the
// zero-fill wipes the TLSF control block that shares the first page with us,
// and every later heap query or allocation faults inside tlsf_walk_pool - which
// looks nothing like the actual bug.
bool sm64_psram_init(void) {
    if (sPsramReady) {
        return sPsramClaimed;
    }
    sPsramReady = true;

    if (!__psram_bss_start || !__psram_bss_end) {
        return false;
    }

    size_t len = (size_t) (__psram_bss_end - __psram_bss_start);
    // Ask for enough to also cover the slack between the heap's base and our
    // first byte, so a single block contains the whole region.
    void *claimed = heap_caps_malloc(len + 0x2000, MALLOC_CAP_SPIRAM);
    bool contains = claimed != NULL && claimed <= (void *) __psram_bss_start &&
                    (u8 *) claimed + len + 0x2000 >= __psram_bss_end;

    if (claimed != NULL && !contains) {
        // The heap owns part of our data; zeroing now would corrupt it. This
        // must never happen: sm64_psram_init() is called before any PSRAM
        // allocation in setup(). If it does, the engine runs on whatever the
        // PSRAM happens to contain, so make the failure impossible to miss.
        ESP_LOG("[psram] claim FAILED: got %p, need %p..%p (heap already owns "
                "part of .psram_bss)\n",
                claimed, (void *) __psram_bss_start, (void *) __psram_bss_end);
        return false;
    }
    if (claimed == NULL) {
        ESP_LOG("[psram] claim FAILED: no %u KB contiguous PSRAM; zeroing anyway\n",
                (unsigned) (len / 1024));
    }

    memset(__psram_bss_start, 0, len);
    sPsramClaimed = contains;
    ESP_LOG("[psram] .psram_bss %u KB %s\n", (unsigned) (len / 1024),
            contains ? "claimed and zeroed" : "NOT claimed");
    return true;
}

void *sm64_psram_bss_start(void) {
    return __psram_bss_start;
}

void *sm64_psram_bss_end(void) {
    return __psram_bss_end;
}

bool sm64_psram_claimed(void) {
    return sPsramClaimed;
}
