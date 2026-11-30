/*
 * Dummy GfxWindowManagerAPI + GfxRenderingAPI.
 *
 * This is the "platform layer stub" phase 1 is about: the game runs, builds
 * display lists and hands triangles to a renderer that counts them but does
 * not draw. That is enough to prove the engine compiles for Xtensa, links, and
 * executes without touching hardware - and it gives a triangle/frame figure
 * from a real level, which the phase-2 benchmark needs anyway.
 *
 * No time.h / clock_gettime / nanosleep: the device has esp_timer, and the
 * engine only uses get_time() for a debug print.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <Arduino.h>
#include <esp_timer.h>

#include "macros.h"

#include "gfx/gfx_window_manager_api.h"
#include "gfx/gfx_rendering_api.h"

#include "esp_platform.h"

#ifdef ENABLE_SOFTRAST
#include "softrast/gfx_soft.h"
#endif
#ifdef ENABLE_DISPLAY
#include "esp_display.h"
#endif

struct esp_gfx_stats esp_gfx_stats;

#ifndef ESP_SCREEN_W
#define ESP_SCREEN_W 320
#endif
#ifndef ESP_SCREEN_H
#define ESP_SCREEN_H 240
#endif

// ---------------------------------------------------------------------------
// Window manager
// ---------------------------------------------------------------------------

static void esp_wm_init(UNUSED const char *game_name, UNUSED bool start_in_fullscreen) {
    memset(&esp_gfx_stats, 0, sizeof(esp_gfx_stats));
}

static void esp_wm_set_keyboard_callbacks(UNUSED bool (*on_key_down)(int scancode),
                                          UNUSED bool (*on_key_up)(int scancode),
                                          UNUSED void (*on_all_keys_up)(void)) {
}

static void esp_wm_set_fullscreen_changed_callback(UNUSED void (*cb)(bool)) {
}

static void esp_wm_set_fullscreen(UNUSED bool enable) {
}

// The engine calls this only on the N64 path; the port drives frames from
// sm64_produce_one_frame() instead.
static void esp_wm_main_loop(void (*run_one_game_iter)(void)) {
    while (1) {
        run_one_game_iter();
    }
}

static void esp_wm_get_dimensions(uint32_t *width, uint32_t *height) {
    *width = ESP_SCREEN_W;
    *height = ESP_SCREEN_H;
}

static void esp_wm_handle_events(void) {
}

static bool esp_wm_start_frame(void) {
    return true;  // never drop a frame yet
}

static void esp_wm_swap_buffers_begin(void) {
}

static void esp_wm_swap_buffers_end(void) {
    esp_gfx_stats.frames++;
#if defined(ENABLE_DISPLAY) && defined(ENABLE_SOFTRAST)
    // The rasteriser has finished the frame at this point; hand it to the panel.
    // The hand-off is cheap (the push task on core 0 does the conversion and
    // transfer), but waiting for the *previous* push if it has not finished is
    // charged here, so it lands in engine_us and is reported separately.
    esp_soft_present_hook();
    esp_display_present(gfx_output, ESP_SCREEN_W, ESP_SCREEN_H);
#endif
}

static double esp_wm_get_time(void) {
    // Seconds since boot, for gfx_pc's debug timing print only.
    return (double) esp_timer_get_time() / 1e6;
}

struct GfxWindowManagerAPI esp_window_api = {
    esp_wm_init,
    esp_wm_set_keyboard_callbacks,
    esp_wm_set_fullscreen_changed_callback,
    esp_wm_set_fullscreen,
    esp_wm_main_loop,
    esp_wm_get_dimensions,
    esp_wm_handle_events,
    esp_wm_start_frame,
    esp_wm_swap_buffers_begin,
    esp_wm_swap_buffers_end,
    esp_wm_get_time,
};

// ---------------------------------------------------------------------------
// Rendering API - counts, draws nothing
// ---------------------------------------------------------------------------

// gfx_pc.c keeps ShaderProgram pointers opaque; a dummy needs no state, but it
// must return something non-NULL so lookup_shader()/create() logic behaves.
static uint8_t sShaderDummy;

static bool esp_rapi_z_is_from_0_to_1(void) {
    return false;
}

static void esp_rapi_unload_shader(UNUSED struct ShaderProgram *old_prg) {
}

static void esp_rapi_load_shader(UNUSED struct ShaderProgram *new_prg) {
}

static struct ShaderProgram *esp_rapi_create_and_load_new_shader(UNUSED uint32_t shader_id) {
    return (struct ShaderProgram *) &sShaderDummy;
}

static struct ShaderProgram *esp_rapi_lookup_shader(UNUSED uint32_t shader_id) {
    return NULL;
}

static void esp_rapi_shader_get_info(UNUSED struct ShaderProgram *prg,
                                     uint8_t *num_inputs, bool used_textures[2]) {
    // Declare one texture input so gfx_pc.c exercises the texture path.
    *num_inputs = 0;
    used_textures[0] = false;
    used_textures[1] = false;
}

static uint32_t sNextTexture;

static uint32_t esp_rapi_new_texture(void) {
    return sNextTexture++;
}

static void esp_rapi_select_texture(UNUSED int tile, UNUSED uint32_t texture_id) {
}

static void esp_rapi_upload_texture(UNUSED const uint8_t *rgba32_buf,
                                    UNUSED int width, UNUSED int height) {
    esp_gfx_stats.textures_uploaded++;
}

static void esp_rapi_set_sampler_parameters(UNUSED int tile, UNUSED bool linear_filter,
                                            UNUSED uint32_t cms, UNUSED uint32_t cmt) {
}

static void esp_rapi_set_depth_test(UNUSED bool depth_test) {
}

static void esp_rapi_set_depth_mask(UNUSED bool z_upd) {
}

static void esp_rapi_set_zmode_decal(UNUSED bool zmode_decal) {
}

static void esp_rapi_set_viewport(UNUSED int x, UNUSED int y,
                                  UNUSED int width, UNUSED int height) {
}

static void esp_rapi_set_scissor(UNUSED int x, UNUSED int y,
                                 UNUSED int width, UNUSED int height) {
}

static void esp_rapi_set_use_alpha(UNUSED bool use_alpha) {
}

static void esp_rapi_draw_triangles(UNUSED float buf_vbo[], UNUSED size_t buf_vbo_len,
                                    size_t buf_vbo_num_tris) {
    esp_gfx_stats.draw_calls++;
    esp_gfx_stats.triangles += buf_vbo_num_tris;
}

static void esp_rapi_init(void) {
    sNextTexture = 1;
}

static void esp_rapi_on_resize(void) {
}

static void esp_rapi_start_frame(void) {
}

static void esp_rapi_end_frame(void) {
}

static void esp_rapi_finish_render(void) {
}

struct GfxRenderingAPI esp_rendering_api = {
    esp_rapi_z_is_from_0_to_1,
    esp_rapi_unload_shader,
    esp_rapi_load_shader,
    esp_rapi_create_and_load_new_shader,
    esp_rapi_lookup_shader,
    esp_rapi_shader_get_info,
    esp_rapi_new_texture,
    esp_rapi_select_texture,
    esp_rapi_upload_texture,
    esp_rapi_set_sampler_parameters,
    esp_rapi_set_depth_test,
    esp_rapi_set_depth_mask,
    esp_rapi_set_zmode_decal,
    esp_rapi_set_viewport,
    esp_rapi_set_scissor,
    esp_rapi_set_use_alpha,
    esp_rapi_draw_triangles,
    esp_rapi_init,
    esp_rapi_on_resize,
    esp_rapi_start_frame,
    esp_rapi_end_frame,
    esp_rapi_finish_render,
};
