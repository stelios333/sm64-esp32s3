/*
 * Direct boot into a level.
 *
 * Normally the power-on path is: level_script_entry -> intro splash -> Mario
 * head title screen -> file select -> castle grounds -> the level you walk to.
 * That is several minutes of interaction before a renderer or physics change
 * can be looked at on the panel.
 *
 * -DSM64_BOOT_LEVEL=<LEVEL_*> replaces the tiny entry script (levels/entry.c)
 * with one that goes to the shared level-script entry point directly. That
 * script is the one that loads the segments and the ~45 models every level
 * depends on; jumping there instead of copying it keeps this flag from
 * drifting when upstream changes that list.
 *
 * The level itself is chosen through the game's own debug level-select path,
 * not a private hook:
 *
 *   - SET_REG(SM64_BOOT_LEVEL) is the value level_main_scripts_entry hands to
 *     lvl_init_from_save_file(), which stores it in gCurrLevelNum.
 *   - gDebugLevelSelect makes level_main_menu_entry_2's first
 *     lvl_set_current_level() call return 0, so the menu exits immediately and
 *     script_exec_level_table() runs the level matching gCurrLevelNum. This is
 *     the same route the debug stage-select screen takes; without it the game
 *     would draw the act selector instead of the level.
 *
 * The compile-time value is an enum name from level_table.h (LEVEL_BOB,
 * LEVEL_CASTLE_GROUNDS, ...). The three LEVEL_UNKNOWN_* entries are stubs with
 * no level script and will hang the script loop; do not use them.
 *
 * ---- Why this file exists instead of a patch to levels/entry.c ------------
 *
 * The decomp tree stays unmodified. tools/sm64_sources.py lists levels/entry.c
 * in ENGINE_DENYLIST and this file supplies the same symbol, the same way
 * esp_memory.c replaces the engine's buffer files. With the flag off the
 * script below is the upstream one, byte for byte.
 */

#include <ultra64.h>

#include "sm64.h"
#include "game/area.h"
#include "level_commands.h"

#include "levels/intro/header.h"
#include "levels/scripts.h"

#include "make_const_nonconst.h"

#include "esp_boot_level.h"

#ifdef SM64_BOOT_LEVEL

// Defined in src/platform/esp_pc_main.c, like on the PC port.
extern s8 gDebugLevelSelect;

void esp_boot_level_init(void) {
    // Take the debug level-select route so the act-select menu is skipped and
    // the level table is entered directly. This also suppresses the intro
    // cutscene action, which is what we want for a developer boot.
    gDebugLevelSelect = TRUE;

    // The title screen's demo path and the act selector normally set this.
    // Both are skipped here, so default to act 1.
    gCurrActNum = 1;

    // gCurrSaveFileNum already defaults to 1 (area.c), and esp_save.c has
    // planted a valid file A if SM64_FAKE_SAVE_FILE is on.
}

#else

void esp_boot_level_init(void) {
}

#endif

const LevelScript level_script_entry[] = {
#ifdef SM64_BOOT_LEVEL
    INIT_LEVEL(),
    SLEEP(/*frames*/ 2),
    BLACKOUT(/*active*/ FALSE),
    SET_REG(/*value*/ SM64_BOOT_LEVEL),
    JUMP(/*target*/ level_main_scripts_entry),
#else
    INIT_LEVEL(),
    SLEEP(/*frames*/ 2),
    BLACKOUT(/*active*/ FALSE),
    SET_REG(/*value*/ 0),
    EXECUTE(/*seg*/ 0x14, /*script*/ _introSegmentRomStart, /*scriptEnd*/ _introSegmentRomEnd,
            /*entry*/ level_intro_splash_screen),
    JUMP(/*target*/ level_script_entry),
#endif
};
