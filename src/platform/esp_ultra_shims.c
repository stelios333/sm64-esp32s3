/*
 * libultra shims for the ESP32-S3.
 *
 * The PC port implements these in src/pc/ultra_reimplementation.c. That file
 * also contains the EEPROM calls, which it implements with fopen() - and this
 * target has no filesystem at that point, so it cannot be used as-is. Rather
 * than fork it, the OS half is reimplemented here (it is ~200 lines of stubs
 * and one memcpy) and the save half lives in esp_save.c.
 *
 * Keep this in step with upstream if the libultra surface grows.
 */

#include <stdio.h>
#include <string.h>

#include <Arduino.h>

#include "lib/src/libultra_internal.h"
#include "macros.h"

u64 osClockRate = 62500000;

// --- ROM/DMA ---------------------------------------------------------------
//
// On the N64 these are asynchronous copies from cartridge ROM. Here "ROM" is
// ordinary memory (the asset blobs are linked in), so a memcpy is the whole
// operation - which is also what the PC port does.

s32 osPiStartDma(UNUSED OSIoMesg *mb, UNUSED s32 priority, UNUSED s32 direction,
                 uintptr_t devAddr, void *vAddr, size_t nbytes,
                 UNUSED OSMesgQueue *mq) {
    memcpy(vAddr, (const void *) devAddr, nbytes);
    return 0;
}

// --- Message queues --------------------------------------------------------

void osCreateMesgQueue(OSMesgQueue *mq, OSMesg *msgBuf, s32 count) {
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = count;
    mq->msg = msgBuf;
}

void osSetEventMesg(UNUSED OSEvent e, UNUSED OSMesgQueue *mq, UNUSED OSMesg msg) {
}

s32 osJamMesg(UNUSED OSMesgQueue *mq, UNUSED OSMesg msg, UNUSED s32 flag) {
    return 0;
}

s32 osSendMesg(UNUSED OSMesgQueue *mq, UNUSED OSMesg msg, UNUSED s32 flag) {
    return 0;
}

s32 osRecvMesg(UNUSED OSMesgQueue *mq, UNUSED OSMesg *msg, UNUSED s32 flag) {
    return 0;
}

// --- Address translation ---------------------------------------------------

uintptr_t osVirtualToPhysical(void *addr) {
    return (uintptr_t) addr;
}

// --- Video interface -------------------------------------------------------
//
// gfx_pc.c does the actual presentation; these only exist because the engine
// calls them.

void osCreateViManager(UNUSED OSPri pri) {
}
void osViSetMode(UNUSED OSViMode *mode) {
}
void osViSetEvent(UNUSED OSMesgQueue *mq, UNUSED OSMesg msg, UNUSED u32 retraceCount) {
}
void osViBlack(UNUSED u8 active) {
}
void osViSetSpecialFeatures(UNUSED u32 func) {
}
void osViSwapBuffer(UNUSED void *vaddr) {
}

// --- Time ------------------------------------------------------------------

OSTime osGetTime(void) {
    return 0;
}

u32 osGetCount(void) {
    static u32 counter;
    return counter++;
}

// --- Cache maintenance -----------------------------------------------------
//
// The Xtensa cores have caches, but the asset data and the game's buffers are
// never DMA'd from a device that would leave them stale, so these are no-ops
// for now. Phase 4 (display scanout over SPI DMA) must revisit the writeback
// direction; see 05-memory-and-flash.md.

void osWritebackDCacheAll(void) {
}
void osWritebackDCache(UNUSED void *a, UNUSED size_t b) {
}
void osInvalDCache(UNUSED void *a, UNUSED size_t b) {
}

// --- Audio interface -------------------------------------------------------

s32 osAiSetFrequency(u32 freq) {
    // The port's mixer runs at the rate the audio backend wants; report the
    // closest divide of the sample clock, like the N64 does.
    return (s32) freq;
}

// --- Motors (rumble pak) ---------------------------------------------------

s32 osMotorInit(UNUSED OSMesgQueue *mq, UNUSED void *pfs, UNUSED int channel) {
    return -1;
}
s32 osMotorStart(UNUSED void *pfs) {
    return -1;
}
s32 osMotorStop(UNUSED void *pfs) {
    return -1;
}

// --- Cartridge/disk handles ------------------------------------------------

OSPiHandle *osCartRomInit(void) {
    return NULL;
}
OSPiHandle *osDriveRomInit(void) {
    return NULL;
}
s32 osEPiStartDma(UNUSED OSPiHandle *pihandle, OSIoMesg *mb, UNUSED s32 direction) {
    memcpy(mb->dramAddr, (const void *) mb->devAddr, mb->size);
    return 0;
}
