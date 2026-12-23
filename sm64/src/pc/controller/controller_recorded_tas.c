#include <stdio.h>
#include <ultra64.h>

#include "controller_api.h"

#ifdef SM64_DEMO_TAS
#include "esp_demo_tas.h"

static uint32_t tas_frame;

static void tas_init(void) {
    tas_frame = 0;
}

static void tas_read(OSContPad *pad) {
    if (gEspDemoTasFrameCount == 0) {
        return;
    }
    if (tas_frame >= gEspDemoTasFrameCount) {
        tas_frame = gEspDemoTasLoopFrame;
    }
    const uint8_t *bytes = &gEspDemoTasFrames[tas_frame * 4];
    pad->button = (uint16_t) ((bytes[0] << 8) | bytes[1]);
    pad->stick_x = (int8_t) bytes[2];
    pad->stick_y = (int8_t) bytes[3];
    tas_frame++;
}
#else
static FILE *fp;

static void tas_init(void) {
    fp = fopen("cont.m64", "rb");
    if (fp != NULL) {
        uint8_t buf[0x400];
        fread(buf, 1, sizeof(buf), fp);
    }
}

static void tas_read(OSContPad *pad) {
    if (fp != NULL) {
        uint8_t bytes[4] = {0};
        fread(bytes, 1, 4, fp);
        pad->button = (bytes[0] << 8) | bytes[1];
        pad->stick_x = bytes[2];
        pad->stick_y = bytes[3];
    }
}
#endif

struct ControllerAPI controller_recorded_tas = {
    tas_init,
    tas_read
};
