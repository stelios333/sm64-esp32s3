/*
 * Controller entry point.
 *
 * Replaces src/pc/controller/controller_entry_point.c, which pulls in SDL or
 * the WUP USB adapter. Bytes come from the T-Deck keyboard and trackball
 * through src/platform/esp_input.c; this file only adapts them to libultra's
 * OSContPad.
 *
 * The engine calls osContInit() twice - once from game_init.c and once from
 * the Goddard renderer on the title screen - so the hardware init has to be
 * idempotent.
 */

#include <ultra64.h>

#include "macros.h"

#include "esp_input.h"
#include "sm64_log.h"

// The bit values are duplicated in esp_input.h so that the input module does
// not have to include ultra64.h; make sure they have not drifted.
_Static_assert(ESP_INPUT_A == CONT_A, "CONT_A");
_Static_assert(ESP_INPUT_B == CONT_B, "CONT_B");
_Static_assert(ESP_INPUT_Z == CONT_G, "CONT_G");
_Static_assert(ESP_INPUT_START == CONT_START, "CONT_START");
_Static_assert(ESP_INPUT_CUP == CONT_E, "CONT_E");
_Static_assert(ESP_INPUT_CDOWN == CONT_D, "CONT_D");
_Static_assert(ESP_INPUT_CLEFT == CONT_C, "CONT_C");
_Static_assert(ESP_INPUT_CRIGHT == CONT_F, "CONT_F");
_Static_assert(ESP_INPUT_L == CONT_L, "CONT_L");
_Static_assert(ESP_INPUT_R == CONT_R, "CONT_R");

s32 osContInit(UNUSED OSMesgQueue *mq, u8 *controllerBits, UNUSED OSContStatus *status) {
    const bool kb = esp_input_init();
    *controllerBits = 1;  // one controller in port 0
    ESP_LOG("[input] keyboard %s, buttons on keyboard, C buttons on trackball\n",
            kb ? "present" : "NOT FOUND");
    return 0;
}

s32 osContStartReadData(UNUSED OSMesgQueue *mesg) {
    return 0;
}

void osContGetReadData(OSContPad *pad) {
    uint16_t buttons = 0;
    int8_t sx = 0;
    int8_t sy = 0;
    esp_input_read(&buttons, &sx, &sy);

    pad->button = buttons;
    pad->stick_x = sx;
    pad->stick_y = sy;
    pad->errnum = 0;
}
