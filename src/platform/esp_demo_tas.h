#ifndef ESP_DEMO_TAS_H
#define ESP_DEMO_TAS_H

#include <stdint.h>

// Embedded .m64 input body for -DSM64_DEMO_TAS, played by
// sm64/src/pc/controller/controller_recorded_tas.c.
extern const uint8_t gEspDemoTasFrames[];
extern const uint32_t gEspDemoTasFrameCount;
extern const uint32_t gEspDemoTasLoopFrame;

#endif
