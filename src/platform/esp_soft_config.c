/*
 * Flags read by the DOS port's gfx_pc.c copy (src/softrast/gfx_pc.c).
 *
 * That file includes "pc/configfile.h", which resolves to
 * src/softrast/pc/configfile.h - a minimal header declaring just these two.
 * The engine's own configfile.c (from the PC port) does not define them, so
 * they live here with the PC port's defaults.
 */

#include <stdbool.h>

bool configEnableFog = true;
bool configFiltering = true;
