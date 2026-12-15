/*
 * Flags read by the DOS port's gfx_pc.c copy (src/softrast/gfx_pc.c).
 *
 * That file includes "pc/configfile.h", which resolves to
 * src/softrast/pc/configfile.h - a minimal header declaring just these two.
 * The engine's own configfile.c (from the PC port) does not define them, so
 * they live here with the PC port's defaults.
 */

#include <stdbool.h>
#include <stdint.h>

#include "esp_soft_config.h"

#ifdef ESP_NO_FOG
// -DESP_NO_FOG: the nosky A/B build. configEnableFog drops the per-vertex fog
// factor (gfx_sp_vertex) and the SHADER_OPT_FOG combiners (gfx_pick_combiner),
// so it also removes one interpolated property. The image changes by design.
bool configEnableFog = false;
#else
bool configEnableFog = true;
#endif
bool configFiltering = true;

// 00-decisions.md D10: the skybox is a large fill cost and its visual
// contribution is small at these resolutions. On by default so the build is
// unchanged; -DESP_NO_SKY is the temporary A/B that trades it for a solid
// background (geo_skybox_main() in sm64/src/game/level_geo.c).
#ifdef ESP_NO_SKY
bool configDrawSky = false;
#else
bool configDrawSky = true;
#endif

// Maximum view distance in world units, 0 = the level's own far plane.
// -DESP_DRAW_DIST=<units>: clamp the projection far plane (geo_process_perspective)
// and the object far cull (obj_is_in_view). Smaller far only saves raster work
// on geometry that would have been clipped anyway, so the win is the fragments
// that sit beyond the limit; the image changes by design (pop-in at the limit,
// more visible than usual because these builds also have fog off).
#ifdef ESP_DRAW_DIST
int configDrawDistance = ESP_DRAW_DIST;
#else
int configDrawDistance = 0;
#endif

// RGBA5551, the format gDPSetFillColor() wants:
// RRRRR GGGGG BBBBB A (bits 15..11, 10..6, 5..1, 0).
uint16_t configSkyColorForBackground(uint16_t background) {
    // One colour per BACKGROUND_* id (sm64/include/geo_commands.h), chosen
    // from each background's dominant sky colour. Stand-ins, not the art.
    static const uint16_t colors[] = {
        0x5C39, // BACKGROUND_OCEAN_SKY        blue
        0xE2C9, // BACKGROUND_FLAMING_SKY      orange/red
        0x2463, // BACKGROUND_UNDERWATER_CITY  teal
        0x8CA7, // BACKGROUND_BELOW_CLOUDS     grey-blue
        0xCEFD, // BACKGROUND_SNOW_MOUNTAINS   pale blue
        0xE65F, // BACKGROUND_DESERT           sand
        0x3151, // BACKGROUND_HAUNTED          dark purple
        0x3595, // BACKGROUND_GREEN_SKY        green
        0x95FB, // BACKGROUND_ABOVE_CLOUDS     light blue
        0x79E9, // BACKGROUND_PURPLE_SKY       purple
    };

    if (background < sizeof(colors) / sizeof(colors[0])) {
        return colors[background];
    }
    return colors[0];
}
