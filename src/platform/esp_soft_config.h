/*
 * Platform-side configuration the engine reads.
 *
 * The softrast copy of the DOS port (src/softrast/gfx_pc.c) has its own minimal
 * pc/configfile.h with configEnableFog / configFiltering. The engine itself
 * (sm64/src/game) must not pull that header in, so anything the decomp needs to
 * know about lives here instead.
 */
#ifndef ESP_SOFT_CONFIG_H
#define ESP_SOFT_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

// Draw the per-level skybox (00-decisions.md D10 / 04-platform-spec.md
// draw_sky). Default true, so an ordinary build is unchanged; the temporary
// -DESP_NO_SKY A/B build sets it false at compile time. Kept as a variable
// rather than a macro so a config-file front end can set it later.
extern bool configDrawSky;

// RGBA5551 background fill used in place of the skybox when configDrawSky is
// false. Indexed by the level's BACKGROUND_* id (geo_commands.h) because the
// skybox is what carries the level's colour; the values are eyeballed, the
// point of the switch is the fill cost.
uint16_t configSkyColorForBackground(uint16_t background);

// Maximum view distance in world units, or 0 for the level's own value (the
// GEO_CAMERA_FRUSTUM far plane, up to 30000 in the outdoor courses). When
// positive, geo_process_perspective() clamps the projection far plane and
// obj_is_in_view() stops drawing objects past it, so distant geometry is
// rejected before it costs any raster time. -DESP_DRAW_DIST=<units> sets it.
extern int configDrawDistance;

#endif
