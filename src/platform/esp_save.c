/*
 * Saves that survive a reboot, and an optional fake file so the game starts
 * in the castle grounds instead of running its intro cutscene.
 *
 * The game's save data is a 512-byte EEPROM image. This file used to keep it
 * in a static array, which worked but lost everything on reset. It now lives
 * in NVS, so stars and cap switches persist.
 *
 * --- Why a fake file skips the intro ---------------------------------------
 *
 * The intro cutscene is not a separate script that can be skipped. It is a
 * Mario *action* (ACT_INTRO_CUTSCENE), chosen in init_level() (game source
 * src/game/level_update.c) by one condition:
 *
 *     if (save_file_exists(gCurrSaveFileNum - 1)) {
 *         set_mario_action(gMarioState, ACT_IDLE, 0);
 *     } else {
 *         set_mario_action(gMarioState, ACT_INTRO_CUTSCENE, 0);
 *     }
 *
 * So "the intro plays" and "file A is empty" are the same fact. Pre-seeding
 * file A with the minimum valid saved game makes the game skip the cutscene
 * through its own logic, with no patch to the decompilation at all — see
 * 00-decisions.md D15.
 *
 * The seed is deliberately minimal: file-exists flag, all four caps in
 * Mario's hands, no stars, no doors unlocked. That is a fresh file that has
 * never been played, so the castle is closed and the first star is the first
 * star. Nothing is fabricated except the flag the intro keys off.
 *
 * The block carries the game's own signature (SAVE_FILE_MAGIC + byte sum),
 * because save_file_load_all() erases any block that does not verify. Writing
 * an unsigned block would be silently wiped at boot and the cutscene would
 * come back.
 *
 * --- Enable / disable ------------------------------------------------------
 *
 *   -DSM64_FAKE_SAVE_FILE   on:  default builds (see platformio.ini)
 *
 * Turn it off for a build that must show the intro, and to check the intro
 * path still works after a compiler or decomp change.
 */

#include <stdio.h>
#include <string.h>

#include <Arduino.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "lib/src/libultra_internal.h"
#include "macros.h"

#include "esp_save.h"
#include "sm64_log.h"

// The save image is a raw copy of struct SaveBuffer. Included rather than
// duplicated so the layout cannot drift: if the game's struct changes, this
// file stops compiling instead of writing a block the game cannot read.
#include "game/save_file.h"

// NVS layout: one blob holding the whole 512-byte EEPROM image.
#define NVS_NAMESPACE "sm64"
#define NVS_KEY_EEPROM "eeprom"

static u8 sEeprom[EEPROM_SIZE];
static bool sLoaded;

static nvs_handle_t sNvs;
static bool sNvsReady;

static void nvs_open_once(void) {
    if (sNvsReady) {
        return;
    }
    esp_err_t err = nvs_flash_init();
#ifdef ESP_SAVE_WIPE
    // Temporary debugging switch: force a blank NVS to exercise the first-boot
    // path. Not for shipped builds.
    nvs_flash_erase();
    err = nvs_flash_init();
    ESP_LOG("[save] ESP_SAVE_WIPE: erased NVS\n");
#endif
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // The partition was reformatted or comes from an older layout. Either
        // way the save data in it is unusable; a fresh partition loses the
        // saves but keeps the device booting.
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return;
    }
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &sNvs) != ESP_OK) {
        return;
    }
    sNvsReady = true;
}

static void load_from_flash(void) {
    if (sLoaded) {
        return;
    }
    sLoaded = true;

    nvs_open_once();
    if (!sNvsReady) {
        memset(sEeprom, 0, sizeof(sEeprom));
        ESP_LOG("[save] NVS unavailable, saves will not persist\n");
        return;
    }

    size_t len = sizeof(sEeprom);
    if (nvs_get_blob(sNvs, NVS_KEY_EEPROM, sEeprom, &len) != ESP_OK || len != sizeof(sEeprom)) {
        memset(sEeprom, 0, sizeof(sEeprom));
        ESP_LOG("[save] no stored image (first boot)\n");
    } else {
        ESP_LOG("[save] loaded %u-byte image from NVS\n", (unsigned) len);
    }
}

// The game's signature: a 16-bit magic in the last 4 bytes of the block, plus
// a sum. Kept in step with save_file.c's add_save_block_signature(); a
// mismatch makes the game erase the block at boot.
//
// ORDER MATTERS: the game writes the magic first and then sums `size - 2`
// bytes, which *includes* the magic and excludes only the checksum field.
// Signing from a temporary struct that is not yet in the buffer sums the
// wrong bytes and the block is silently wiped.
#define SAVE_FILE_MAGIC 0x4441
#define MENU_DATA_MAGIC 0x4849

static void sign_block(u8 *block, size_t size, u16 magic) {
    struct SaveBlockSignature *sig =
        (struct SaveBlockSignature *) (block + size - sizeof(struct SaveBlockSignature));

    sig->magic = magic;

    u16 sum = 0;
    size_t n = size;
    const u8 *p = block;
    while (n-- > 2) {
        sum += *p++;
    }
    sig->chksum = sum;
}

#ifdef SM64_FAKE_SAVE_FILE
/**
 * Write the minimal valid saved game that makes the game skip the intro.
 *
 * file A gets SAVE_FLAG_FILE_EXISTS with all four caps, which is what
 * init_mario() reads to decide whether Mario starts with a cap on his head.
 * No stars, no coin scores, no unlocked doors: a file that exists but has
 * never been played.
 */
static void plant_fake_save(void) {
    struct SaveBuffer *buf = (struct SaveBuffer *) sEeprom;

    memset(sEeprom, 0, sizeof(sEeprom));

    // Only file A. gCurrSaveFileNum is 1 on boot, which is file A, so that is
    // the only slot the game looks at. Leaving B/C/D empty keeps them showing
    // "NEW" in the file-select menu and behaving like normal free slots.
    struct SaveFile *file = &buf->files[SAVE_FILE_A][0];
    file->flags = SAVE_FLAG_FILE_EXISTS | SAVE_FLAG_HAVE_WING_CAP |
                  SAVE_FLAG_HAVE_METAL_CAP | SAVE_FLAG_HAVE_VANISH_CAP;

    // Both copies are written, so the block verifies whichever one the game
    // picks after a partial write.
    memcpy(&buf->files[SAVE_FILE_A][1], file, sizeof(*file));
    sign_block((u8 *) file, sizeof(*file), SAVE_FILE_MAGIC);
    sign_block((u8 *) &buf->files[SAVE_FILE_A][1], sizeof(buf->files[SAVE_FILE_A][1]),
               SAVE_FILE_MAGIC);

    // The main menu block also has to verify, or save_file_load_all() wipes
    // it and resets the sound mode; that is harmless but noisy.
    for (int slot = 0; slot < 2; slot++) {
        buf->menuData[slot].soundMode = 0;
        sign_block((u8 *) &buf->menuData[slot], sizeof(buf->menuData[slot]),
                   MENU_DATA_MAGIC);
    }
}
#endif

// --- libultra EEPROM API ----------------------------------------------------
//
// The game does NOT read or write the 512-byte image in one go. save_file.c
// writes individual blocks (56-byte save files, 32-byte menu slots) and its
// read helper turns the destination's byte offset into an *8-byte* EEPROM
// address:
//
//     offset = (u8 *) buffer - (u8 *) &gSaveBuffer;   // / 8 -> address
//
// That is the N64's EEPROM addressing, and src/pc/ultra_reimplementation.c
// implements it the same way: `content + address * 8`. Rejecting partial
// accesses (as the previous version of this file did) makes every save fail
// with -1 while the reads at boot still succeed, so progress is silently lost.
//
// So: address is in 8-byte units, and a transfer may cover any subrange.
// Writes go through a read-modify-write of the whole image, because NVS stores
// the image as one blob.

s32 osEepromProbe(UNUSED OSMesgQueue *mq) {
    return EEPROM_TYPE_4K;
}

s32 osEepromLongRead(UNUSED OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    const u32 offset = (u32) address * 8;
    if (offset > EEPROM_SIZE || (u32) nbytes > EEPROM_SIZE - offset) {
        return -1;
    }
    load_from_flash();
    memcpy(buffer, sEeprom + offset, nbytes);
    return 0;
}

s32 osEepromLongWrite(UNUSED OSMesgQueue *mq, u8 address, u8 *buffer, int nbytes) {
    const u32 offset = (u32) address * 8;
    if (offset > EEPROM_SIZE || (u32) nbytes > EEPROM_SIZE - offset) {
        return -1;
    }
    load_from_flash();
    memcpy(sEeprom + offset, buffer, nbytes);

    if (sNvsReady) {
        nvs_set_blob(sNvs, NVS_KEY_EEPROM, sEeprom, sizeof(sEeprom));
        nvs_commit(sNvs);
    }
    return 0;
}

// --- platform entry point ---------------------------------------------------

void esp_save_init(void) {
    load_from_flash();

#ifdef SM64_FAKE_SAVE_FILE
    // Only plant the file when nothing is stored yet. Once the player saves,
    // their progress must win: re-planting on every boot would erase it.
    bool blank = true;
    for (size_t i = 0; i < sizeof(sEeprom); i++) {
        if (sEeprom[i] != 0) {
            blank = false;
            break;
        }
    }
    if (blank) {
        plant_fake_save();
        if (sNvsReady) {
            nvs_set_blob(sNvs, NVS_KEY_EEPROM, sEeprom, sizeof(sEeprom));
            nvs_commit(sNvs);
        }
        ESP_LOG("[save] planted fake file A (skips the intro cutscene)\n");
    } else {
        ESP_LOG("[save] storage has data, leaving it alone\n");
    }
#endif

    // Report what the game will actually see. This is the only place outside
    // the game that can say whether "skip the intro" is in effect: the intro
    // runs iff file A does not exist (esp_save.c, top comment).
    {
        const struct SaveBuffer *buf = (const struct SaveBuffer *) sEeprom;
        const u32 flags = buf->files[SAVE_FILE_A][0].flags;
        ESP_LOG("[save] file A flags=%08x exists=%d stars-free=%s\n", (unsigned) flags,
                (flags & SAVE_FLAG_FILE_EXISTS) != 0,
                (flags & SAVE_FLAG_FILE_EXISTS) ? "intro skipped" : "INTRO WILL PLAY");
    }
}
