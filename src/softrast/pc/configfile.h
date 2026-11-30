#ifndef CONFIGFILE_H
#define CONFIGFILE_H

/*
 * Minimal stand-in for sm64/src/pc/configfile.h, used only by the DOS port's
 * gfx_pc.c copy in this directory (it includes "pc/configfile.h", and quoted
 * includes resolve here first). The two flags below are the only ones that
 * file reads; the definitions live in src/platform/esp_soft_config.c.
 */
#include <stdbool.h>

extern bool configEnableFog;
extern bool configFiltering;

#endif
