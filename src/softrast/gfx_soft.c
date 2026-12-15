#ifdef ENABLE_SOFTRAST

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <assert.h>

#ifndef _LANGUAGE_C
# define _LANGUAGE_C
#endif
#include <PR/gbi.h>

#include "gfx_pc.h"
#include "gfx_soft.h"
#include "soft_pixel.h"
#include "gfx_cc.h"
#include "macros.h"

// --- ESP32-S3 port ----------------------------------------------------------
// The DOS renderer assumes a PC: ~320 KB of tables and texture headers in
// .bss, and malloc() for the framebuffer (300 KB at 320x240), z-buffer and
// texture cache. Internal DRAM has ~90 KB free here, so all of it goes to
// PSRAM. That is also the interesting part of the measurement: those tables
// are read per fragment, and PSRAM is not cache-friendly.
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include "sm64_log.h"   // ESP_LOG: polled UART, safe inside the frame loop

// Dual-core band split: gfx_soft_draw_triangles() hands the bottom half of
// the frame to a worker task pinned to core 0 and rasterises the top half
// itself, joining per flush. The split is by screen row inside
// R_RASTERIZE (see ESP_BAND_Y* below); everything the two cores read during
// a flush (cur_shader, cur_tex, draw_fn, z_test, fog_color, texcache,
// r_clip's x range) is written between flushes on the calling core and is
// read-only while both halves run, and the halves write disjoint fb/z rows.
// The one in-place mutation in the path, viewport_transform() on the VBO,
// is done exactly once by the calling core before the worker is released.
// Stat counters (ESP_STAT_*, texels) are plain increments and can lose
// updates between the cores in this mode: the counts are approximate, the
// pixels are not. -DESP_SOFT_DUALCORE=0 restores the single-core loop.
#ifndef ESP_SOFT_DUALCORE
#define ESP_SOFT_DUALCORE 1
#endif
#if ESP_SOFT_DUALCORE
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#endif

#define SOFT_PSRAM_BSS __attribute__((section(".psram_bss")))

static void *soft_alloc(size_t size) {
    return heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM);
}

static void *soft_realloc(void *ptr, size_t size) {
    return heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM);
}

static void soft_free(void *ptr) {
    heap_caps_free(ptr);
}

// Rasteriser time only, accumulated across draw_triangles() calls. The frame
// loop times the whole frame; this separates shading from everything else.
uint32_t esp_soft_raster_us;
// Size the texture cache has grown to, for the report.
uint32_t esp_soft_texcache_bytes;
// Triangles handed to the rasteriser, so the report has the scene's load.
uint32_t esp_soft_triangles;
// Load counters, so raster cost can be turned into cycles/fragment instead of
// guessed at. A fragment is one pixel covered by one triangle (before the
// depth test); a texel is one texture read.
uint32_t esp_soft_fragments;
uint32_t esp_soft_fragments_passed;
uint32_t esp_soft_texels;
// Time in the frame's depth clear and in solid rectangles (the sky fill), both
// of which are PSRAM streaming writes rather than shading.
uint32_t esp_soft_clear_us;
uint32_t esp_soft_fill_us;
// Set to 0 to compile the counters out. Default off: the increments sit inside
// the per-fragment loop and cost ~6 ms/frame at 320x240 on the board
// (bench/RESULTS.md). Pass -DESP_SOFT_STATS=1 for a report with fragment counts.
#ifndef ESP_SOFT_STATS
#define ESP_SOFT_STATS 0
#endif

#if ESP_SOFT_STATS
#define ESP_STAT_FRAG(n) do { esp_soft_fragments += (uint32_t) (n); } while (0)
#define ESP_STAT_PASS() do { ++esp_soft_fragments_passed; } while (0)
#else
#define ESP_STAT_FRAG(n) do { } while (0)
#define ESP_STAT_PASS() do { } while (0)
#endif

#define ALIGN(x, a) (((x) + (a - 1)) & ~(a - 1))

#define MAX_TEXTURES 3072
#define TEXCACHE_STEP 0x10000

enum WrapType {
    WRAP_REPEAT = 0,
    WRAP_CLAMP  = 1,
    WRAP_MIRROR = 2,
};

enum DrawFlags {
    DRAW_ZWRITE = 1,
    DRAW_BLEND = 2,
    DRAW_BLEND_EDGE = 4,
};

enum MixType {
    SH_MT_NONE            = 0,
    SH_MT_COLOR           = 1 << 0,
    SH_MT_COLOR_COLOR     = 1 << 1,
    SH_MT_TEXTURE         = 1 << 2,
    SH_MT_TEXTURE_COLOR   = 1 << 3,
    SH_MT_TEXTURE_TEXTURE = 1 << 4,
};

typedef union Vector2 { 
    struct { float x, y; };
    struct { float u, v; };
} Vector2;

typedef union Vector3 {
    struct { float r, g, b; };
    struct { float x, y, z; };
    Vector2 xy;
    float v[3];
} Vector3;

typedef union Vector4 {
    struct { float r, g, b, a; };
    struct { float x, y, z, w; };
    Vector2 xy;
    Vector3 xyz;
    float v[4];
} Vector4;

typedef union Color4 {
    struct { uint8_t r, g, b, a; };
    uint32_t c;
} Color4;

struct Tri {
    float *v0;
    float *v1;
    float *v2;
};

struct Texture;
struct TexState;

// texture sampling function: takes integer u,v and wraps/clamps it, samples texture, returns color
typedef Color4 (*sample_fn_t)(const struct Texture * const, const int, const int);
// pixel drawing function: does blending, zwriting, alpha edge checking or whatever else, then plots pixel
typedef void (*draw_fn_t)(const int idx, uint16_t uz, const Color4 src);
// color combiner: takes vertex properties and obtains the fragment colour.
// The type of the interpolants is the item-8 fixed-point switch. Float is the
// default because it is faster on this chip: the ESP32-S3 has a single-precision
// FPU where mul.s/add.s/trunc.s are single instructions, while a Q16.16 multiply
// is mull+mulsh+ssai+src. Measured 2026-11-30 at 320x240/BOB: float 169.9 ms,
// Q16.16 209.8 ms. -DESP_SOFT_FIXED builds the fixed path for a non-FPU target
// or for re-measuring; it is not the shipping configuration.
#ifdef ESP_SOFT_FIXED
typedef Color4 (*combine_fn_t)(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1);
#else
typedef Color4 (*combine_fn_t)(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1);
#endif
// rasterizer: walks the triangle and interpolates a fixed amount of vertex properties
typedef void (*rast_fn_t)(const struct Tri tri);

// The combiner is identified by an index as well as by pointer: the specialised
// rasterisers (item 6) are instantiated per combiner, so the program has to
// carry the identity in a form a table can be indexed with.
// One list, three uses: the CombineId enum, the combine_by_id() table, and the
// specialised rasteriser instantiations. Keeping them as one X-macro means a
// combiner cannot be enumerated in one place and mis-mapped in another - a
// transcription error there (CID_TEX_RGB_RGB instantiated as
// combine_tex_tex_rgba) read cur_tex[1] when only tile 0 was selected and
// crashed the free-run build at the title screen while the 30-frame
// benchmark still passed.
#define COMBINE_LIST(X) \
    X(CID_RGB,           combine_rgb) \
    X(CID_RGBA,          combine_rgba) \
    X(CID_FOG_RGB,       combine_fog_rgb) \
    X(CID_FOG_RGBA,      combine_fog_rgba) \
    X(CID_RGBA_RGBA,     combine_rgba_rgba) \
    X(CID_TEX,           combine_tex) \
    X(CID_TEX_FOG,       combine_tex_fog) \
    X(CID_TEX_RGB,       combine_tex_rgb) \
    X(CID_TEX_FOG_RGB,   combine_tex_fog_rgb) \
    X(CID_TEX_RGB_DECAL, combine_tex_rgb_decal) \
    X(CID_TEX_RGBA,      combine_tex_rgba) \
    X(CID_TEX_RGBA_TEXA, combine_tex_rgba_texa) \
    X(CID_TEX_FOG_RGBA,  combine_tex_fog_rgba) \
    X(CID_TEX_RGBA_DECAL, combine_tex_rgba_decal) \
    X(CID_TEX_RGB_RGB,   combine_tex_rgb_rgb) \
    X(CID_TEX_TEX_RGBA,  combine_tex_tex_rgba)

enum CombineId {
#define COMBINE_ENUM(id, fn) id,
    COMBINE_LIST(COMBINE_ENUM)
#undef COMBINE_ENUM
    CID_COUNT
};

struct ShaderProgram {
    uint32_t shader_id;
    struct CCFeatures cc;
    enum MixType mix;
    uint32_t draw_flags;
    int num_props;
    uint8_t combine_id;
    combine_fn_t combine;
    rast_fn_t rast;         // bound for this draw call (specialised if available)
    rast_fn_t rast_generic; // the per-nprops one, always valid
#ifdef ESP_SOFT_CENSUS
    // Census: how much of the scene actually goes through this program, so the
    // specialisation work is aimed at paths that are used rather than at ones
    // that exist. Compiled out otherwise.
    uint32_t census_tris;
    uint32_t census_frags;
    uint32_t census_pass;
    int16_t census_sample0; // wrap mode of tile 0 at the last bind, 11 if none
    int16_t census_sample1;
#endif
};

struct Texture {
    int w, h;           // size
    float fw, fh;       // float size because float conversion bad
    int wrap_w, wrap_h; // size - 1 for wrapping
    bool filter;        // linear filter
    uint32_t addr;      // offset into texcache
    sample_fn_t sample; // sampling function (does wrapping/clamping)
    uint8_t sample_id;  // index into the sampler table, for the census
    uint8_t wrap_mode_x; // WRAP_* per axis, for the inline sampler
    uint8_t wrap_mode_y;
};

struct Viewport {
    int x, y, w, h; // rect
    float cx, cy;   // center
    float hw, hh;   // half size
    // float zn, zf, cz, hz; // FIXME: ztrick
};

struct ClipRect {
    int x0, y0; // top left
    int x1, y1; // bottom right
};

soft_pixel_t *gfx_output;

// this is set in the drawing functions
static draw_fn_t draw_fn;

static struct ShaderProgram shader_program_pool[64];
static uint8_t shader_program_pool_size;
static struct ShaderProgram *cur_shader = NULL;

static struct Texture *cur_tex[2]; // currently selected textures for both tiles
static SOFT_PSRAM_BSS struct Texture tex_hdr[MAX_TEXTURES];
static uint32_t tex_num = 0; // amount of textures in cache
static int cur_tmu = 0; // select tile (used only for uploading)

// texture cache: linearly stores RGBA data of every cached texture
static uint8_t *texcache;
static uint32_t texcache_addr; // current offset into cache
static uint32_t texcache_size; // cache capacity

static bool do_blend; // fragment blending toggle
static bool do_clip;  // scissor toggle

static struct ClipRect r_clip;
static struct Viewport r_view;

// Per-core y band for the dual-core split, indexed by core id. Each core
// sets only its own entry before its rasterize loop, so the read in
// R_RASTERIZE needs no locking. In the single-core build the bands are the
// whole screen and every clamp below folds back to the original r_clip
// expressions, so the codepath is bit-identical.
#if ESP_SOFT_DUALCORE
static int dual_band_y0[2] = { -0x3fffffff, -0x3fffffff };
static int dual_band_y1[2] = { 0x3fffffff, 0x3fffffff };
// Per-row work weights for the adaptive split. PSRAM: this array alone
// (4 KB) overflowed dram0_0_seg in the 160x2+audio build. Only the calling
// core touches it, serially, once per flush.
static SOFT_PSRAM_BSS int dual_row_w[1024];
#define ESP_BAND_Y0 (dual_band_y0[xPortGetCoreID() & 1])
#define ESP_BAND_Y1 (dual_band_y1[xPortGetCoreID() & 1])
#else
#define ESP_BAND_Y0 (-0x3fffffff)
#define ESP_BAND_Y1 (0x3fffffff)
#endif

static Color4 fog_color; // this is set by set_fog_color() calls from gfx_pc

static bool z_test;        // whether to perform depth testing
static bool z_write;       // whether to write into the Z buffer
static float z_offset;     // offset for decal mode
static uint16_t *z_buffer;

static int scr_width;
static int scr_height;
static int scr_size; // scr_width * scr_height

// dither kernel for unreal texture filtering
static const Vector2 dither_tab[2][2] = {
    { {{ 0.25f, 0.00f }}, {{ 0.50f, 0.75f }} },
    { {{ 0.75f, 0.50f }}, {{ 0.00f, 0.25f }} },
};

/* math shit */

// 8x8 fixed-point multiply, (x * y) / 256, exact. This used to be a 256x256
// byte table in PSRAM (`mult_tab`, 64 KB) and the same for `lerp_tab`
// (128 KB); every colour operation did four to twelve random reads into them.
// Measured on the board the tables were a large part of the raster cost, and
// they are pure arithmetic, so they are gone. `mul8` compiles to a single
// `mull` on Xtensa, so four of them cost less than one PSRAM table hit.
static inline uint8_t mul8(const uint8_t x, const uint8_t y) {
    return (uint8_t) (((uint16_t) x * (uint16_t) y) >> 8);
}

static inline uint8_t lerp8(const uint8_t x, const uint8_t y, const uint8_t t) {
    // x + (y - x) * t / 256, exact and rounding-identical to the old table.
    return (uint8_t) (x + (((int) y - (int) x) * (int) t >> 8));
}

static inline float fclamp01(const float v) {
    return (v < 0.f) ? 0.f : (v > 1.f) ? 1.f : v;
}

static inline uint16_t u16clamp(const int v) {
    return (v < 0) ? (uint16_t)0 : (v > 0xFFFF) ? (uint16_t)0xFFFF : (uint16_t)v;
}

/* Q16.16 interpolation (tier 2 item 8) */

// These implement the opt-in Q16.16 fragment loop (-DESP_SOFT_FIXED). The
// premise was that float->int conversions and float compares cost more than a
// 32-bit multiply; measured on the S3 that is false (mul.s/add.s/trunc.s are
// one cycle each, a Q16.16 multiply is four instructions), so the fixed path is
// 23 % slower and is not the default. See bench/RESULTS.md, 2026-11-30.
//
// The triangle setup stays in float (it runs once per triangle), and each
// scanline re-derives its interpolants from the float edge state, so the
// fixed-point gradient quantisation never accumulates across rows.
#define FIX16_ONE 65536

// Round to nearest rather than truncating: gradients are often tiny (a texel
// coordinate can move by 1/1000 per pixel), and a truncated gradient biases the
// whole span in one direction.
static inline int32_t fix16_from_float(const float f) {
    return (int32_t) (f * (float) FIX16_ONE + (f < 0.f ? -0.5f : 0.5f));
}

static inline int32_t fix16_mul(const int32_t a, const int32_t b) {
    return (int32_t) (((int64_t) a * (int64_t) b) >> 16);
}

// Colour properties arrive as 0..255 in the integer part (gfx_pc leaves them in
// that range), so after the two Q16.16 scalings the 8-bit value is 32 bits down.
static inline uint8_t fix16_col(const int32_t q, const int32_t w) {
    return (uint8_t) (((int64_t) q * (int64_t) w) >> 32);
}

// Q16.16 * integer -> integer, truncating toward zero to match the float path's
// `(int)` cast. The +0xFFFF on a negative product turns the arithmetic shift
// into a truncating divide.
static inline int fix16_to_int(const int32_t q, const int scale) {
    const int64_t t = (int64_t) q * (int64_t) scale;
    return (int) ((t + (t < 0 ? 0xFFFF : 0)) >> 16);
}

// Depth gets 24 fractional bits rather than 16. z/w spans 0..1, so Q8.24 has
// room, and it matters: a nearly flat floor can have dz/dx ~ 1e-5, where
// rounding the gradient to 1/65536 would be a 50 % error and drift the 16-bit
// z by more than the decal offset (-32) across a long span. Q8.24 makes the
// same rounding a 0.1 % error.
static inline int32_t fix24_from_float(const float f) {
    return (int32_t) (f * 16777216.f + (f < 0.f ? -0.5f : 0.5f));
}

static inline int iwrap0w(const int x, const int wrap) {
    return x & wrap;
}

static inline int iclamp0w(const int x, const int wrap) {
    return (x < 0) ? 0 : (x > wrap) ? wrap : x;
}

static inline int imirror0w(const int x, const int wrap) {
    return iclamp0w(abs(x), wrap); // NOTE: this is not a universal solution
}

static inline float flerp(const float v0, const float v1, const float t) {
    return v0 + t * (v1 - v0);
}

static inline bool vec2_cmp(const Vector2 v1, const Vector2 v2) {
    return (v1.y == v2.y) ? (v1.x > v2.x) : (v1.y > v2.y);
}

static inline Vector4 vec4_sub(const Vector4 *v1, const Vector4 *v2) {
    return (Vector4) {{ v1->x - v2->x, v1->y - v2->y, v1->z - v2->z, 1.f }};
}

static inline Vector4 vec4_lerp(const Vector4 *v1, const Vector4 *v2, const float t) {
    return (Vector4) {{
        flerp(v1->x, v2->x, t),
        flerp(v1->y, v2->y, t),
        flerp(v1->z, v2->z, t),
        flerp(v1->w, v2->w, t),
    }};
}

static inline Color4 rgba_modulate(const Color4 c1, const Color4 c2) {
    return (Color4) {{
        .r = mul8(c1.r, c2.r),
        .g = mul8(c1.g, c2.g),
        .b = mul8(c1.b, c2.b),
        .a = mul8(c1.a, c2.a),
    }};
}

static inline Color4 rgba_blend(const Color4 src, const Color4 dst, const uint8_t a) {
    const uint8_t ia = 0xFF - a;
    return (Color4) {{
        .r = mul8(src.r, a) + mul8(dst.r, ia),
        .g = mul8(src.g, a) + mul8(dst.g, ia),
        .b = mul8(src.b, a) + mul8(dst.b, ia),
        .a = dst.a,
    }};
}

static inline Color4 rgba_lerp(const Color4 c1, const Color4 c2, const uint8_t t) {
    return (Color4) {{
        .r = lerp8(c1.r, c2.r, t),
        .g = lerp8(c1.g, c2.g, t),
        .b = lerp8(c1.b, c2.b, t),
        .a = lerp8(c1.a, c2.a, t),
    }};
}

static inline int imin(const int a, const int b) {
    return (a < b) ? a : b;
}

static inline int imax(const int a, const int b) {
    return (a > b) ? a : b;
}

// Approximate reciprocal, 2 Newton-Raphson steps on the hardware estimate
// (~2^-8 initial -> ~2^-32 after two steps, i.e. better than single precision
// needs). `1.f / x` calls libgcc's __divsf3, which is ~20 dependent FP
// instructions including divn.s; this is div-free and the combiner only uses
// the result to un-perspective-correct interpolated props.
static inline float recip_approx(const float x) {
#ifdef ESP_SOFT_NO_RECIP
    return 1.f / x;
#else
    float r;
    __asm__ __volatile__("recip0.s %0, %1" : "=f"(r) : "f"(x));
    r = r * (2.f - x * r);
    r = r * (2.f - x * r);
    return r;
#endif
}

static inline void viewport_transform(Vector4 *v) {
    // gfx_pc.c with ENABLE_SOFTRAST defined will feed us with everything already pre-multiplied by inverse of w
    v->x = v->x * r_view.hw + r_view.cx + 0.5f;
    v->y = v->y * r_view.hh + r_view.cy + 0.5f;
    // v->w is also already 1.f / v->w
}

/* texture sampling functions */

// The texture cache stays RGBA8888 and a texel stays a Color4. Packing texels
// to RGB565 would halve their traffic, but alpha is not optional here: the
// decal combiners blend by the *texel's* alpha, so 565 would change the image.
// A 16-bit texel format is the texture path's own change (03-renderer-spec.md
// §6.1 suggests RGBA5551), not this one.
static inline Color4 tex_get(const struct Texture * const tex, const int x, const int y) {
#if ESP_SOFT_STATS
    ++esp_soft_texels;
#endif
#ifdef ESP_SOFT_TEX_DUMMY
    // Measurement switch, not a feature. Value 1 (or no value) drops the whole
    // texture path: the coordinates are not read, so the compiler also removes
    // the u/v scaling and wrap switches that only fed them, and the frame is
    // measured as interpolation + combiner arithmetic + z-test + plotter.
    // Value 2 keeps the coordinate and wrap math alive and returns a texel
    // derived from it, so the combiner arithmetic is unchanged too; only the
    // cache read goes away. That separates "texture address math" from
    // "texel load".
    // The fragment and texel counters still run in both, so they line up with
    // the normal build and prove the same fragments were shaded. The image is
    // wrong by design; do not checksum it. Note that the constant 0xFF alpha
    // makes draw_pixel_blend_edge_zwrite write z more often than real cut-out
    // texels do, which shifts ~0.2 % of fragments in later draws.
#if ESP_SOFT_TEX_DUMMY == 2
    (void) tex;
    return (Color4) {{ .r = (uint8_t) x, .g = (uint8_t) y, .b = 0x80, .a = 0xFF }};
#else
    (void)tex; (void)x; (void)y;
#endif
    return (Color4) {{ .r = 128, .g = 128, .b = 128, .a = 0xFF }};
#else
    return (Color4) { .c = ((const uint32_t *)(texcache + tex->addr))[y * tex->w + x] };
#endif
}

static Color4 tex_sample_nearest_rr(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, iwrap0w(x, tex->wrap_w), iwrap0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_rc(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, iwrap0w(x, tex->wrap_w), iclamp0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_rm(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, iwrap0w(x, tex->wrap_w), imirror0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_cc(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, iclamp0w(x, tex->wrap_w), iclamp0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_cr(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, iclamp0w(x, tex->wrap_w), iwrap0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_cm(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, iclamp0w(x, tex->wrap_w), imirror0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_mm(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, imirror0w(x, tex->wrap_w), imirror0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_mc(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, imirror0w(x, tex->wrap_w), iclamp0w(y, tex->wrap_h));
}

static Color4 tex_sample_nearest_mr(const struct Texture * const tex, const int x, const int y) {
    return tex_get(tex, imirror0w(x, tex->wrap_w), iwrap0w(y, tex->wrap_h));
}

static inline Color4 tex_sample_linear(const struct Texture * const tex, const float u, const float v, const Vector2 d) {
    const int x = d.u + u * tex->fw;
    const int y = d.v + v * tex->fh;
    return tex->sample(tex, x, y);
}

static inline Color4 tex_sample_nearest(const struct Texture * const tex, const float u, const float v) {
    // gfx_pc now hands over texel coordinates directly.
    const int x = u;
    const int y = v;
    return tex->sample(tex, x, y);
}

// Item 6 follow-on: the sampler was the last call left in the fragment loop.
// The wrap mode is fixed for the whole draw call, so the switches below predict
// perfectly; what matters is that the compiler sees the entire sampler and can
// keep the interpolated properties in registers across it (the same effect that
// made the combiner and plotter specialisation pay off). The generic path
// through tex_sample_nearest remains for the texture-unit filter path and as
// the -DESP_SOFT_NO_INLINE_SAMPLER A/B reference.
static inline __attribute__((always_inline))
Color4 tex_sample_inline(const struct Texture * const tex, const float u, const float v) {
    // u/v are in texel units (gfx_pc divides by 32 once per vertex).
    int x = u;
    int y = v;

    switch (tex->wrap_mode_x) {
        case WRAP_REPEAT: x &= tex->wrap_w; break;
        case WRAP_CLAMP:  x = iclamp0w(x, tex->wrap_w); break;
        default:          x = imirror0w(x, tex->wrap_w); break;
    }
    switch (tex->wrap_mode_y) {
        case WRAP_REPEAT: y &= tex->wrap_h; break;
        case WRAP_CLAMP:  y = iclamp0w(y, tex->wrap_h); break;
        default:          y = imirror0w(y, tex->wrap_h); break;
    }
    return tex_get(tex, x, y);
}

// Per-triangle snapshot of the texture sampler state. The Texture headers live
// in .psram_bss and, with -fno-strict-aliasing, the compiler cannot prove that
// stores to the framebuffer/z buffer do not alias them, so it reloaded the
// wrap/size/address fields every fragment. Copying the six fields once per
// triangle into a local (non-escaped) struct lets the specialised rasterisers
// keep them in registers across the fragment loop.
struct TexState {
    const uint32_t *data;
    int w;
    int wrap_w, wrap_h;
    uint8_t wrap_mode_x, wrap_mode_y;
};

static inline struct TexState tex_state_make(const struct Texture * const tex) {
    struct TexState ts;
    if (tex) {
        ts.data = (const uint32_t *) (texcache + tex->addr);
        ts.w = tex->w;
        ts.wrap_w = tex->wrap_w;
        ts.wrap_h = tex->wrap_h;
        ts.wrap_mode_x = tex->wrap_mode_x;
        ts.wrap_mode_y = tex->wrap_mode_y;
    } else {
        ts.data = NULL;
        ts.w = ts.wrap_w = ts.wrap_h = 0;
        ts.wrap_mode_x = ts.wrap_mode_y = WRAP_REPEAT;
    }
    return ts;
}

static inline __attribute__((always_inline))
Color4 tex_get_state(const struct TexState * const ts, const int x, const int y) {
#if ESP_SOFT_STATS
    ++esp_soft_texels;
#endif
#ifdef ESP_SOFT_TEX_DUMMY
#if ESP_SOFT_TEX_DUMMY == 2
    (void) ts;
    return (Color4) {{ .r = (uint8_t) x, .g = (uint8_t) y, .b = 0x80, .a = 0xFF }};
#else
    (void) ts; (void) x; (void) y;
    return (Color4) {{ .r = 128, .g = 128, .b = 128, .a = 0xFF }};
#endif
#else
    return (Color4) { .c = ts->data[y * ts->w + x] };
#endif
}

static inline __attribute__((always_inline))
Color4 tex_sample_state(const struct TexState * const ts, const float u, const float v) {
    int x = u;
    int y = v;
    switch (ts->wrap_mode_x) {
        case WRAP_REPEAT: x &= ts->wrap_w; break;
        case WRAP_CLAMP:  x = iclamp0w(x, ts->wrap_w); break;
        default:          x = imirror0w(x, ts->wrap_w); break;
    }
    switch (ts->wrap_mode_y) {
        case WRAP_REPEAT: y &= ts->wrap_h; break;
        case WRAP_CLAMP:  y = iclamp0w(y, ts->wrap_h); break;
        default:          y = imirror0w(y, ts->wrap_h); break;
    }
    return tex_get_state(ts, x, y);
}

#ifdef ESP_SOFT_NO_INLINE_SAMPLER
#define tex_sample_inline tex_sample_nearest
#endif

// Q16.16 sampler for the item-8 fragment loop. Same wrap logic as
// tex_sample_inline(); the only new piece is scaling the coordinate by the
// texture size in integers. Kept separate from the float sampler because the
// texrect path and the -DESP_SOFT_NO_INLINE_SAMPLER A/B still need that one.
static inline __attribute__((always_inline))
Color4 tex_sample_fixed(const struct Texture * const tex, const int32_t u, const int32_t v) {
#ifdef ESP_SOFT_TEX_DUMMY
#if ESP_SOFT_TEX_DUMMY == 2
    int x = fix16_to_int(u, 1);
    int y = fix16_to_int(v, 1);
    (void) x; (void) y;
    return (Color4) {{ .r = (uint8_t) x, .g = (uint8_t) y, .b = 0x80, .a = 0xFF }};
#else
    (void) tex; (void) u; (void) v;
    return (Color4) {{ .r = 128, .g = 128, .b = 128, .a = 0xFF }};
#endif
#else
    int x = fix16_to_int(u, 1);
    int y = fix16_to_int(v, 1);

    switch (tex->wrap_mode_x) {
        case WRAP_REPEAT: x &= tex->wrap_w; break;
        case WRAP_CLAMP:  x = iclamp0w(x, tex->wrap_w); break;
        default:          x = imirror0w(x, tex->wrap_w); break;
    }
    switch (tex->wrap_mode_y) {
        case WRAP_REPEAT: y &= tex->wrap_h; break;
        case WRAP_CLAMP:  y = iclamp0w(y, tex->wrap_h); break;
        default:          y = imirror0w(y, tex->wrap_h); break;
    }
    return tex_get(tex, x, y);
#endif
}

static inline __attribute__((always_inline))
Color4 tex_sample_fixed_state(const struct TexState * const ts, const int32_t u, const int32_t v) {
#ifdef ESP_SOFT_TEX_DUMMY
#if ESP_SOFT_TEX_DUMMY == 2
    int x = fix16_to_int(u, 1);
    int y = fix16_to_int(v, 1);
    (void) ts;
    return (Color4) {{ .r = (uint8_t) x, .g = (uint8_t) y, .b = 0x80, .a = 0xFF }};
#else
    (void) ts; (void) u; (void) v;
    return (Color4) {{ .r = 128, .g = 128, .b = 128, .a = 0xFF }};
#endif
#else
    int x = fix16_to_int(u, 1);
    int y = fix16_to_int(v, 1);
    switch (ts->wrap_mode_x) {
        case WRAP_REPEAT: x &= ts->wrap_w; break;
        case WRAP_CLAMP:  x = iclamp0w(x, ts->wrap_w); break;
        default:          x = imirror0w(x, ts->wrap_w); break;
    }
    switch (ts->wrap_mode_y) {
        case WRAP_REPEAT: y &= ts->wrap_h; break;
        case WRAP_CLAMP:  y = iclamp0w(y, ts->wrap_h); break;
        default:          y = imirror0w(y, ts->wrap_h); break;
    }
    return tex_get_state(ts, x, y);
#endif
}

/* color combiners */

#define tex_sample tex_sample_nearest

#ifndef ESP_SOFT_FIXED

// The combiners stay in 8-bit components and return a Color4: alpha has to
// survive to the plotter, because the alpha-blended shaders use it (and the
// decal combiners use the *texel's* alpha), and a 565 pixel has no room for it.
// Packing happens at the framebuffer store instead, which is where RGB565
// pays - see the plotters below.
static inline __attribute__((always_inline)) Color4 combine_rgb(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    return (Color4) {{ .r = props[0] * z, .g = props[1] * z, .b = props[2] * z, .a = 0xFF }};
}

static inline __attribute__((always_inline)) Color4 combine_rgba(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    return (Color4) {{ .r = props[0] * z, .g = props[1] * z, .b = props[2] * z, .a = props[3] * z }};
}

static inline __attribute__((always_inline)) Color4 combine_fog_rgb(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const uint8_t fog = props[0] * z;
    const Color4 c = (Color4) {{ .r = props[1] * z, .g = props[2] * z, .b = props[3] * z, .a = 0xFF }};
    return rgba_blend(fog_color, c, fog);
}

static inline __attribute__((always_inline)) Color4 combine_fog_rgba(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const uint8_t fog = props[0] * z;
    const Color4 c = (Color4) {{ .r = props[1] * z, .g = props[2] * z, .b = props[3] * z, .a = props[4] * z }};
    return rgba_blend(fog_color, c, fog);
}

static inline __attribute__((always_inline)) Color4 combine_rgba_rgba(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 ca = (Color4) {{ .r = props[0] * z, .g = props[1] * z, .b = props[2] * z, .a = props[3] * z }};
    const Color4 cb = (Color4) {{ .r = props[4] * z, .g = props[5] * z, .b = props[6] * z, .a = props[7] * z }};
    return rgba_modulate(ca, cb);
}

static inline __attribute__((always_inline)) Color4 combine_tex(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    return tex_sample_state(ts0, props[0] * z, props[1] * z);
}

static inline __attribute__((always_inline)) Color4 combine_tex_fog(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const uint8_t fog = props[2] * z;
    return rgba_blend(fog_color, tc, fog);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgb(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const Color4 cc = (Color4) {{ .r = props[2] * z, .g = props[3] * z, .b = props[4] * z, .a = 0xFF }};
    return rgba_modulate(tc, cc);
}

static inline __attribute__((always_inline)) Color4 combine_tex_fog_rgb(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const uint8_t fog = props[2] * z;
    const Color4 cc = (Color4) {{ .r = props[3] * z, .g = props[4] * z, .b = props[5] * z, .a = 0xFF }};
    return rgba_blend(fog_color, rgba_modulate(tc, cc), fog);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgb_decal(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const Color4 cc = (Color4) {{ .r = props[2] * z, .g = props[3] * z, .b = props[4] * z, .a = 0xFF }};
    return rgba_blend(tc, cc, tc.a);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgba(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const Color4 cc = (Color4) {{ .r = props[2] * z, .g = props[3] * z, .b = props[4] * z, .a = props[5] * z }};
    return rgba_modulate(tc, cc);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgba_texa(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const Color4 cc = (Color4) {{ .r = props[2] * z, .g = props[3] * z, .b = props[4] * z, .a = 0xFF }};
    return rgba_modulate(tc, cc);
}

static inline __attribute__((always_inline)) Color4 combine_tex_fog_rgba(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const uint8_t fog = props[2] * z;
    const Color4 cc = (Color4) {{ .r = props[3] * z, .g = props[4] * z, .b = props[5] * z, .a = props[6] * z }};
    return rgba_blend(fog_color, rgba_modulate(tc, cc), fog);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgba_decal(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const Color4 cc = (Color4) {{ .r = props[2] * z, .g = props[3] * z, .b = props[4] * z, .a = props[5] * z }};
    return rgba_blend(tc, cc, tc.a);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgb_rgb(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_state(ts0, props[0] * z, props[1] * z);
    const Color4 cc1 = (Color4) {{ .r = props[2] * z, .g = props[3] * z, .b = props[4] * z, 0xFF }};
    const Color4 cc2 = (Color4) {{ .r = props[5] * z, .g = props[6] * z, .b = props[7] * z, 0xFF }};
    return rgba_lerp(cc2, cc1, tc.r);
}

static inline __attribute__((always_inline)) Color4 combine_tex_tex_rgba(const float z, const float *props, const struct TexState *ts0, const struct TexState *ts1) {
    const float u = props[0] * z;
    const float v = props[1] * z;
    const Color4 tc1 = tex_sample_state(ts0, u, v);
    const Color4 tc2 = tex_sample_state(ts1, u, v);
    const uint8_t r = props[2] * z;
    return rgba_lerp(tc1, tc2, r);
}

#else /* ESP_SOFT_FIXED: Q16.16 combiners (tier 2 item 8, measured slower) */

// Same combiners, integer. `w` is the un-perspective factor (the reciprocal of
// the interpolated 1/w), Q16.16; props are Q16.16 too. Colour properties carry
// 0..255 in the integer part (gfx_pc leaves them in that range), so a colour
// takes two scalings (fix16_col) while a texture coordinate takes one
// (fix16_mul) before the sampler scales it by the texture size.
static inline __attribute__((always_inline)) Color4 combine_rgb(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    return (Color4) {{ .r = fix16_col(props[0], w), .g = fix16_col(props[1], w),
                       .b = fix16_col(props[2], w), .a = 0xFF }};
}

static inline __attribute__((always_inline)) Color4 combine_rgba(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    return (Color4) {{ .r = fix16_col(props[0], w), .g = fix16_col(props[1], w),
                       .b = fix16_col(props[2], w), .a = fix16_col(props[3], w) }};
}

static inline __attribute__((always_inline)) Color4 combine_fog_rgb(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const uint8_t fog = fix16_col(props[0], w);
    const Color4 c = (Color4) {{ .r = fix16_col(props[1], w), .g = fix16_col(props[2], w),
                                 .b = fix16_col(props[3], w), .a = 0xFF }};
    return rgba_blend(fog_color, c, fog);
}

static inline __attribute__((always_inline)) Color4 combine_fog_rgba(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const uint8_t fog = fix16_col(props[0], w);
    const Color4 c = (Color4) {{ .r = fix16_col(props[1], w), .g = fix16_col(props[2], w),
                                 .b = fix16_col(props[3], w), .a = fix16_col(props[4], w) }};
    return rgba_blend(fog_color, c, fog);
}

static inline __attribute__((always_inline)) Color4 combine_rgba_rgba(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 ca = (Color4) {{ .r = fix16_col(props[0], w), .g = fix16_col(props[1], w),
                                  .b = fix16_col(props[2], w), .a = fix16_col(props[3], w) }};
    const Color4 cb = (Color4) {{ .r = fix16_col(props[4], w), .g = fix16_col(props[5], w),
                                  .b = fix16_col(props[6], w), .a = fix16_col(props[7], w) }};
    return rgba_modulate(ca, cb);
}

static inline __attribute__((always_inline)) Color4 combine_tex(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    return tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
}

static inline __attribute__((always_inline)) Color4 combine_tex_fog(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const uint8_t fog = fix16_col(props[2], w);
    return rgba_blend(fog_color, tc, fog);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgb(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const Color4 cc = (Color4) {{ .r = fix16_col(props[2], w), .g = fix16_col(props[3], w),
                                  .b = fix16_col(props[4], w), .a = 0xFF }};
    return rgba_modulate(tc, cc);
}

static inline __attribute__((always_inline)) Color4 combine_tex_fog_rgb(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const uint8_t fog = fix16_col(props[2], w);
    const Color4 cc = (Color4) {{ .r = fix16_col(props[3], w), .g = fix16_col(props[4], w),
                                  .b = fix16_col(props[5], w), .a = 0xFF }};
    return rgba_blend(fog_color, rgba_modulate(tc, cc), fog);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgb_decal(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const Color4 cc = (Color4) {{ .r = fix16_col(props[2], w), .g = fix16_col(props[3], w),
                                  .b = fix16_col(props[4], w), .a = 0xFF }};
    return rgba_blend(tc, cc, tc.a);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgba(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const Color4 cc = (Color4) {{ .r = fix16_col(props[2], w), .g = fix16_col(props[3], w),
                                  .b = fix16_col(props[4], w), .a = fix16_col(props[5], w) }};
    return rgba_modulate(tc, cc);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgba_texa(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const Color4 cc = (Color4) {{ .r = fix16_col(props[2], w), .g = fix16_col(props[3], w),
                                  .b = fix16_col(props[4], w), .a = 0xFF }};
    return rgba_modulate(tc, cc);
}

static inline __attribute__((always_inline)) Color4 combine_tex_fog_rgba(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const uint8_t fog = fix16_col(props[2], w);
    const Color4 cc = (Color4) {{ .r = fix16_col(props[3], w), .g = fix16_col(props[4], w),
                                  .b = fix16_col(props[5], w), .a = fix16_col(props[6], w) }};
    return rgba_blend(fog_color, rgba_modulate(tc, cc), fog);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgba_decal(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const Color4 cc = (Color4) {{ .r = fix16_col(props[2], w), .g = fix16_col(props[3], w),
                                  .b = fix16_col(props[4], w), .a = fix16_col(props[5], w) }};
    return rgba_blend(tc, cc, tc.a);
}

static inline __attribute__((always_inline)) Color4 combine_tex_rgb_rgb(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const Color4 tc = tex_sample_fixed_state(ts0, fix16_mul(props[0], w), fix16_mul(props[1], w));
    const Color4 cc1 = (Color4) {{ .r = fix16_col(props[2], w), .g = fix16_col(props[3], w),
                                   .b = fix16_col(props[4], w), .a = 0xFF }};
    const Color4 cc2 = (Color4) {{ .r = fix16_col(props[5], w), .g = fix16_col(props[6], w),
                                   .b = fix16_col(props[7], w), .a = 0xFF }};
    return rgba_lerp(cc2, cc1, tc.r);
}

static inline __attribute__((always_inline)) Color4 combine_tex_tex_rgba(const int32_t w, const int32_t *props, const struct TexState *ts0, const struct TexState *ts1) {
    const int32_t u = fix16_mul(props[0], w);
    const int32_t v = fix16_mul(props[1], w);
    const Color4 tc1 = tex_sample_fixed_state(ts0, u, v);
    const Color4 tc2 = tex_sample_fixed_state(ts1, u, v);
    const uint8_t r = fix16_col(props[2], w);
    return rgba_lerp(tc1, tc2, r);
}

#endif /* ESP_SOFT_FIXED */

// Maps a CombineId back to the function pointer. The ID is what the
// specialised rasterisers are keyed on (item 6); the pointer stays so the
// generic path and the texrect path keep working unchanged.
static combine_fn_t combine_by_id(const uint8_t id) {
    static const combine_fn_t fns[CID_COUNT] = {
#define COMBINE_FN(id, fn) fn,
        COMBINE_LIST(COMBINE_FN)
#undef COMBINE_FN
    };
    return fns[id];
}
/* fragment plotters */// The plotters work in 8-bit components and pack on the store, because a blend
// needs the channels separately. On a 565 build the pack is three shifts and the
// blend reads the destination back as 5/6/5-expanded 8-bit; that is the only
// extra work the framebuffer format costs, and it buys a 16-bit store instead of
// a 32-bit one plus the whole conversion pass (bench/RESULTS.md).

#ifdef ESP_SOFT_NO_PLOT
// Measurement switch (not a feature), the companion to -DESP_SOFT_TEX_DUMMY:
// the framebuffer read/blend/pack/store is dropped, but the z-test and every
// z-write are left exactly as they are, so the fragment mix, the pass count
// and the geometry stay identical. The asm barrier keeps the combiner's result
// live, so shading is still measured. This measures the part of the fragment
// cost that fixed point cannot touch. The image is wrong by design.
#define ESP_FB_STORE(idx, src) \
    __asm__ __volatile__("" :: "r"(idx), "r"((unsigned) (src).r), "r"((unsigned) (src).g), \
                         "r"((unsigned) (src).b), "r"((unsigned) (src).a))
#define ESP_FB_BLEND(dst, src) do { (void) (dst); } while (0)
#else
#define ESP_FB_STORE(idx, src) \
    (gfx_output[idx] = soft_pixel_pack((src).r, (src).g, (src).b, (src).a))
#define ESP_FB_BLEND(dst, src) blend_into((dst), &(src))
#endif

static inline __attribute__((always_inline)) void draw_pixel(const int idx, UNUSED const uint16_t z, Color4 src) {
    ESP_FB_STORE(idx, src);
}

static inline __attribute__((always_inline)) void draw_pixel_zwrite(const int idx, const uint16_t z, Color4 src) {
    ESP_FB_STORE(idx, src);
    z_buffer[idx] = z;
}

static inline void blend_into(const soft_pixel_t dst, Color4 *src) {
    uint8_t dr, dg, db;
    soft_pixel_unpack(dst, &dr, &dg, &db);
    const uint8_t a = src->a;
    const uint8_t ia = 255 - a;
    src->r = mul8(src->r, a) + mul8(dr, ia);
    src->g = mul8(src->g, a) + mul8(dg, ia);
    src->b = mul8(src->b, a) + mul8(db, ia);
}

// A fully opaque source does not need the destination read: blend_into()
// computes mul8(src, a) + mul8(dst, 255 - a), so at a = 255 the second term is
// mul8(dst, 0) = 0. The remaining mul8(src, 255) is kept, so the output is
// bit-identical to the old path (mul8(x, 255) is (255x)/256, not x). In BOB
// 96 % of passing fragments use a blend plotter; most of the terrain texels are
// opaque, so this removes a PSRAM read from most fragments.
//
// On by default: measured 60.283 -> 57.852 ms raster at 320x240 (BOB, stats
// off, bench/RESULTS.md). -DESP_SOFT_OPAQUE_FASTPATH=0 restores the always-blend
// path for an A/B.
#ifndef ESP_SOFT_OPAQUE_FASTPATH
#define ESP_SOFT_OPAQUE_FASTPATH 1
#endif
#if ESP_SOFT_OPAQUE_FASTPATH
static inline __attribute__((always_inline)) void blend_or_store(const int idx, Color4 src) {
    // mul8(dst, 255 - a) is 0 for a = 254 as well as a = 255 (dst <= 255, so
    // dst * 1 >> 8 == 0). Both alphas can therefore skip the destination read
    // and the destination blend terms bit-identically; mul8(255, 255) = 254
    // in the TEXA combiner, which is why a == 255 alone misses most opaque
    // fragments.
    if (src.a < 0xFE) {
        ESP_FB_BLEND(gfx_output[idx], src);
    } else {
        const uint8_t a = src.a;
        src.r = mul8(src.r, a);
        src.g = mul8(src.g, a);
        src.b = mul8(src.b, a);
    }
    ESP_FB_STORE(idx, src);
}
#else
static inline __attribute__((always_inline)) void blend_or_store(const int idx, Color4 src) {
    ESP_FB_BLEND(gfx_output[idx], src);
    ESP_FB_STORE(idx, src);
}
#endif

static inline __attribute__((always_inline)) void draw_pixel_blend(const int idx, UNUSED const uint16_t z, Color4 src) {
    blend_or_store(idx, src);
}

static inline __attribute__((always_inline)) void draw_pixel_blend_zwrite(const int idx, const uint16_t z, Color4 src) {
    blend_or_store(idx, src);
    z_buffer[idx] = z;
}

static inline __attribute__((always_inline)) void draw_pixel_blend_edge(const int idx, UNUSED const uint16_t z, Color4 src) {
    if (src.a > 0x80) {
        blend_or_store(idx, src);
    }
}

static inline __attribute__((always_inline)) void draw_pixel_blend_edge_zwrite(const int idx, const uint16_t z, Color4 src) {
    if (src.a > 0x80) {
        blend_or_store(idx, src);
        z_buffer[idx] = z;
    }
}

/* rasterizers */

// Census (opt-in, -DESP_SOFT_CENSUS): counts fragments per shader program, so
// "de-indirect the inner loop" can be aimed at the two or three combiners the
// scene actually uses instead of specialising all fifteen. This has to be the
// program the *rasteriser* is using; cur_shader is set for the duration of the
// draw call, so it is the same one.
#ifdef ESP_SOFT_CENSUS
static struct ShaderProgram *census_prg;
static uint8_t census_cur_draw;
static uint32_t census_draw_pass[6];
static uint32_t census_draw_tris[6];
static uint32_t census_spec_calls;
static uint32_t census_generic_calls;
// Fragment-weighted wrap-mode distribution: a sampler specialisation is only
// worth instantiating for modes that textured fragments actually use. Index 11
// is "no texture" so untextured fragments show up too.
static uint32_t census_frags_by_sample[12];
static uint32_t census_binds_by_sample[12];
static uint8_t census_sample0 = 11;
static uint8_t census_sample1 = 11;
#define ESP_CENSUS_SEG_BEGIN() do { census_prg = cur_shader; ++census_prg->census_tris; \
                                    ++census_draw_tris[census_cur_draw]; } while (0)
#define ESP_CENSUS_FRAG(n)     do { census_prg->census_frags += (uint32_t) (n); \
                                    census_frags_by_sample[census_sample0 < 11 ? census_sample0 : 11] \
                                        += (uint32_t) (n); } while (0)
#define ESP_CENSUS_PASS()      do { ++census_prg->census_pass; ++census_draw_pass[census_cur_draw]; } while (0)
#else
#define ESP_CENSUS_SEG_BEGIN() do { } while (0)
#define ESP_CENSUS_FRAG(n)     do { } while (0)
#define ESP_CENSUS_PASS()      do { } while (0)
#endif

#ifndef ESP_SOFT_FIXED
#define R_RASTERIZE_TRI_SEG(y_a, y_b, nprops, COMBINE, PLOT) \
    register int y = y_a; \
    register int y_end = y_b; \
    register int x, x_end; \
    register int idx; \
    register float dx, w; \
    uint16_t uz; \
    ESP_CENSUS_SEG_BEGIN(); \
    /* draw triangle segment from y_a to y_b */ \
    while (y < y_end) { \
        /* Dual-core band split: shade only in-band rows, but always \
         * advance the edge/prop state below, so the float accumulation \
         * sequence (and therefore every in-band pixel) is identical to \
         * the single-core rasteriser. */ \
        if (y >= band_y0 && y < band_y1) { \
            /* do scissor clipping */ \
            x = imax(r_clip.x0, x_a); \
            x_end = imin(r_clip.x1, x_b); \
            /* do X subpixel prestepping */ \
            dx = 1.f - (x_a - x); \
            for (i = 2; i < nprops; ++i) p[i] = p_a[i] + dx * dp[i].x; \
            idx = scr_width * (scr_height - y - 1) + x; \
            ESP_STAT_FRAG((x_end > x) ? (x_end - x) : 0); \
            ESP_CENSUS_FRAG((x_end > x) ? (x_end - x) : 0); \
            /* draw scanline from current x_a to current x_b */ \
            while (x++ < x_end) { \
                uz = u16clamp(p[2] * 65535.f + z_offset); \
                if (!z_test || uz <= z_buffer[idx]) { \
                    ESP_STAT_PASS(); \
                    ESP_CENSUS_PASS(); \
                    w = recip_approx(p[3]); /* the combiner will multiply by w any props it needs to persp correct */ \
                    PLOT(idx, uz, COMBINE(w, p + 4, &ts0, &ts1)); \
                } \
                for (i = 2; i < nprops; ++i) p[i] += dp[i].x; \
                ++idx; \
            } \
        } \
        /* advance scanline start and end and prop starts */ \
        x_a += dxdy_a; \
        x_b += dxdy_b; \
        for (i = 2; i < nprops; ++i) p_a[i] += dpdy_a[i]; \
        ++y; \
    }

#else /* ESP_SOFT_FIXED: measured 2026-11-30 at 209.8 ms vs 169.9 ms for float */
// Q16.16 variant (tier 2 item 8). The scanline setup stays in float: it runs
// once per row and the outer rasteriser owns the edge state, but everything
// inside the per-fragment loop is integer. Each row is re-derived from the
// float edge state, so a rounded gradient cannot accumulate drift across rows,
// and depth uses Q8.24 (see fix24_from_float) so it cannot drift across a span
// either.
//
// Constant property indices in the fragment loop. A loop over `i` defeats
// scalar replacement at -Os, so p_f[]/dp_f[] stay in stack memory and every
// fragment pays a load/store pair per property - that is what made the first
// fixed-point attempt (211 ms) slower than the float rasteriser (170 ms).
// `#pragma GCC unroll` is ignored at -Os, so the properties are written out.
#define FIX_DP(k, n)      if ((n) > (k)) dp_f[k] = fix16_from_float(dp[k].x);
#define FIX_PRESTEP(k, n) if ((n) > (k)) p_f[k] = fix16_from_float(p_a[k] + dx * dp[k].x);
#define FIX_STEP(k, n)    if ((n) > (k)) p_f[k] += dp_f[k];
#define FIX_PROP_LIST(M, n) M(4, n) M(5, n) M(6, n) M(7, n) M(8, n) M(9, n) M(10, n) M(11, n)

// p_f[] holds the Q16.16 interpolants; indices 2 and 3 are unused because depth
// and 1/w live in pz and p3f. Colour properties need >>32 after the two Q16.16
// scalings (fix16_col); texture coordinates need >>16 (fix16_mul) before the
// sampler scales by the texture size.
#define R_RASTERIZE_TRI_SEG(y_a, y_b, nprops, COMBINE, PLOT) \
    register int y = y_a; \
    register int y_end = y_b; \
    register int x, x_end; \
    register int idx; \
    register float dx, w; \
    int32_t p_f[nprops]; \
    int32_t dp_f[nprops]; \
    int32_t pz, dpz; \
    float p3f; \
    uint16_t uz; \
    ESP_CENSUS_SEG_BEGIN(); \
    FIX_PROP_LIST(FIX_DP, nprops) \
    dpz = fix24_from_float(dp[2].x); \
    /* draw triangle segment from y_a to y_b */ \
    while (y < y_end) { \
        /* Band split: shade only in-band rows (see the float segment). */ \
        if (y >= band_y0 && y < band_y1) { \
            /* do scissor clipping */ \
            x = imax(r_clip.x0, (int) x_a); \
            x_end = imin(r_clip.x1, (int) x_b); \
            /* do X subpixel prestepping */ \
            dx = 1.f - (x_a - x); \
            FIX_PROP_LIST(FIX_PRESTEP, nprops) \
            pz = fix24_from_float(p_a[2] + dx * dp[2].x); \
            p3f = p_a[3] + dx * dp[3].x; \
            idx = scr_width * (scr_height - y - 1) + x; \
            ESP_STAT_FRAG((x_end > x) ? (x_end - x) : 0); \
            ESP_CENSUS_FRAG((x_end > x) ? (x_end - x) : 0); \
            /* draw scanline from current x_a to current x_b */ \
            while (x++ < x_end) { \
                uz = u16clamp((int) (((int64_t) pz * 65535) >> 24) + (int) z_offset); \
                if (!z_test || uz <= z_buffer[idx]) { \
                    ESP_STAT_PASS(); \
                    ESP_CENSUS_PASS(); \
                    w = recip_approx(p3f); /* un-perspective factor for the props */ \
                    PLOT(idx, uz, COMBINE((int32_t) (w * 65536.f), p_f + 4, &ts0, &ts1)); \
                } \
                FIX_PROP_LIST(FIX_STEP, nprops) \
                pz += dpz; \
                p3f += dp[3].x; \
                ++idx; \
            } \
        } \
        /* advance scanline start and end and prop starts */ \
        x_a += dxdy_a; \
        x_b += dxdy_b; \
        for (i = 2; i < nprops; ++i) p_a[i] += dpdy_a[i]; \
        ++y; \
    }
#endif /* ESP_SOFT_FIXED */

#define R_RASTERIZE(tri, nprops, COMBINE, PLOT) \
    const float *v0 = (float *)tri.v0; \
    const float *v1 = (float *)tri.v1; \
    const float *v2 = (float *)tri.v2; \
    const int band_y0 = ESP_BAND_Y0; \
    const int band_y1 = ESP_BAND_Y1; \
    (void) band_y0; (void) band_y1; \
    const int y0i = imax(r_clip.y0, (int)v0[1]); \
    const int y1i = imax(y0i, (int)v1[1]); \
    const int y2i = imin(r_clip.y1, (int)v2[1]); \
    /* Band split: y0i/y1i/y2i and every float accumulation below stay \
     * exactly as the single-core rasteriser computes them (p_a advanced \
     * row by row, prestepped from the same vertices). Only the shading \
     * inside R_RASTERIZE_TRI_SEG is skipped for out-of-band rows, because \
     * re-deriving p_a by one-shot extrapolation from v0 rounds \
     * differently and scored 504 pixels off by 1-2 LSB below the split \
     * (measured 2026-12-10 before this change). A triangle wholly \
     * outside the band needs no setup at all. */ \
    if (y2i <= band_y0 || y0i >= band_y1) return; \
    if ((y0i == y1i && y0i == y2i) || ((int)v0[0] == (int)v1[0] && (int)v0[0] == (int)v2[0])) \
        return; /* triangle has zero area */ \
    const Vector4 ab = (Vector4) {{ v1[0] - v0[0], v1[1] - v0[1], v1[2] - v0[2], v1[3] - v0[3] }}; \
    const Vector4 ac = (Vector4) {{ v2[0] - v0[0], v2[1] - v0[1], v2[2] - v0[2], v2[3] - v0[3] }}; \
    const Vector2 bc = (Vector2) {{ v2[0] - v1[0], v2[1] - v1[1] }}; \
    const float denom = 1.f / (ac.x * ab.y - ab.x * ac.y); \
    const float dxdy_ab = ab.x / ab.y; /* x increment along ab */ \
    const float dxdy_ac = ac.x / ac.y; /* x increment along ac */ \
    const float dxdy_bc = bc.x / bc.y; /* x increment along bc */ \
    const bool side = dxdy_ac > dxdy_ab; /* which side the longer edge (AC) is on */ \
    const float y_pre0 = 1.f - (v0[1] - y0i); /* subpixel pre-step */ \
    float dpdy_a[nprops]; /* vertex prop increments along left edge */ \
    float p_a[nprops]; /* vertex leftmost points */ \
    float p[nprops]; /* current vertex prop values */ \
    (void) p; /* unused by the fixed-point segment macro, harmless otherwise */ \
    Vector2 dp[nprops]; /* X and Y increments for vertex props */ \
    register int i; \
    /* we'll interpolate z/w (p[2]), 1/w (p[3]) and the other properties (also divided by w) */ \
    for (i = 2; i < nprops; ++i) { \
        dp[i].x = ((v2[i] - v0[i]) * ab.y - (v1[i] - v0[i]) * ac.y) * denom; \
        dp[i].y = ((v1[i] - v0[i]) * ac.x - (v2[i] - v0[i]) * ab.x) * denom; \
    } \
    const struct TexState ts0 = tex_state_make(cur_tex[0]); \
    const struct TexState ts1 = tex_state_make(cur_tex[1]); \
    if (!side) { \
        /* longer edge is on the left */ \
        const float dxdy_a = dxdy_ac; \
        /* first column of this scanline is on AC */ \
        float x_a = v0[0] + y_pre0 * dxdy_a; \
        for (i = 2; i < nprops; ++i) { \
            dpdy_a[i] = dxdy_ac * dp[i].x + dp[i].y; \
            p_a[i] = v0[i] + y_pre0 * dpdy_a[i]; \
        } \
        if (y0i < y1i) { \
            /* left is AC, right is AB */ \
            const float dxdy_b = dxdy_ab; \
            /* last column of this scanline */ \
            float x_b = v0[0] + y_pre0 * dxdy_ab; \
            R_RASTERIZE_TRI_SEG(y0i, y1i, nprops, COMBINE, PLOT); \
        } \
        if (y1i < y2i) { \
            /* left is AC, right is BC */ \
            const float dxdy_b = dxdy_bc; \
            /* calculate prestep for vertex B */ \
            const float y_pre1 = 1.f - (v1[1] - y1i); \
            float x_b = v1[0] + y_pre1 * dxdy_bc; \
            R_RASTERIZE_TRI_SEG(y1i, y2i, nprops, COMBINE, PLOT); \
        } \
    } else { \
        /* longer edge is on the right */ \
        const float dxdy_b = dxdy_ac; \
        /* last column of this scanline is on AC */ \
        float x_b = v0[0] + y_pre0 * dxdy_ac; \
        if (y0i < y1i) { \
            /* right is AC, left is AB */ \
            const float dxdy_a = dxdy_ab; \
            float x_a = v0[0] + y_pre0 * dxdy_a; \
            for (i = 2; i < nprops; ++i) { \
                dpdy_a[i] = dxdy_ab * dp[i].x + dp[i].y; \
                p_a[i] = v0[i] + y_pre0 * dpdy_a[i]; \
            } \
            R_RASTERIZE_TRI_SEG(y0i, y1i, nprops, COMBINE, PLOT); \
        } \
        if (y1i < y2i) { \
            /* right is AC, left is BC */ \
            const float y_pre1 = 1.f - (v1[1] - y1i); \
            const float dxdy_a = dxdy_bc; \
            float x_a = v1[0] + y_pre1 * dxdy_a; \
            for (i = 2; i < nprops; ++i) { \
                dpdy_a[i] = dxdy_bc * dp[i].x + dp[i].y; \
                p_a[i] = v1[i] + y_pre1 * dpdy_a[i]; \
            } \
            R_RASTERIZE_TRI_SEG(y1i, y2i, nprops, COMBINE, PLOT); \
        } \
    }

// Specialised rasterisers (tier 2 item 6).
//
// The generic rasteriser called `cur_shader->combine()` and then `draw_fn()`
// once per passing fragment. Both are pointers to small leaf functions, so each
// is a callx8 through memory - and the expensive part is not the call itself:
// the compiler has to spill and reload the live float interpolation registers
// around them, because from the outside the callee might touch any of them.
// The disassembly showed two callx8 and ~16 float spill/reload pairs per
// fragment.
//
// This instantiates the whole scanline loop once per (nprops, combiner,
// plotter) triple, so both calls disappear: the combiner becomes inlined
// arithmetic and the plotter becomes a store. The property count was already
// compile-time-specialised for the same reason; this extends that treatment to
// the two calls that were left.
//
// Which triples to instantiate is measured, not guessed. `-DESP_SOFT_CENSUS`
// lists every shader program the game creates and how many fragments each one
// draws (08-testing-and-debug.md §5.ac). The set below is that list, times the
// two z_write states - 36 instantiations. The selection happens once, when the
// program is created; the inner loop contains no dispatch at all. Anything not
// in the table falls back to the generic rasteriser, so an unknown shader still
// renders correctly, it just does not get the saving.
//
// nprops includes XYZW.

#define DEFINE_SPEC_RAST(nprops, cid, COMBINE, PLOT, flags) \
    static void rast_s ## nprops ## _c ## cid ## _f ## flags (const struct Tri tri) \
        { R_RASTERIZE(tri, nprops, COMBINE, PLOT); }

/* props/cid/flags, one line per census entry. The comment names the shader
 * program(s) that reach it. Regenerate with tools/gen_spec_rast.py if a new
 * shader appears: the fallback keeps the game correct, but the census is what
 * says whether it is worth another instantiation. */
// The instantiation list. Each row is a (property count, combiner, draw
// flags) triple the census observed, with the shader programs that reach it.
// draw flags: 0 plain, 1 plain+zwrite, 2 blend, 3 blend+zwrite, 4 blend_edge,
// 5 blend_edge+zwrite.
//
// The combiner NAME is not written here: DEFINE_SPEC_RAST expands it from the
// CombineId through COMBINE_LIST, so a row can only be wrong about *which
// triples exist*, not about which combiner a CID means. That distinction
// matters - the first version of this table was written out by hand and mapped
// CID_TEX_RGB_RGB to combine_tex_tex_rgba, which dereferenced an unselected
// texture unit and panicked at the title screen.
//
// SPEC(PROPS, NPROPS, CID, FLAGS, PLOT)
#define SPEC_LIST(X) \
    /* props 4, rgba, blend / blend_edge        01200200 05200200 */ \
    X(4, 8, CID_RGBA, 2, draw_pixel_blend) \
    X(4, 8, CID_RGBA, 3, draw_pixel_blend_zwrite) \
    X(4, 8, CID_RGBA, 4, draw_pixel_blend_edge) \
    X(4, 8, CID_RGBA, 5, draw_pixel_blend_edge_zwrite) \
    /* props 5, tex*rgb, plain                  00000045 */ \
    X(5, 9, CID_TEX_RGB, 0, draw_pixel) \
    X(5, 9, CID_TEX_RGB, 1, draw_pixel_zwrite) \
    /* props 3, rgb, plain                      00000200 */ \
    X(3, 7, CID_RGB, 0, draw_pixel) \
    X(3, 7, CID_RGB, 1, draw_pixel_zwrite) \
    /* props 6, tex*rgba decal, blend           01200a00 01045a00 0120038d */ \
    X(6, 10, CID_TEX_RGBA_DECAL, 2, draw_pixel_blend) \
    X(6, 10, CID_TEX_RGBA_DECAL, 3, draw_pixel_blend_zwrite) \
    /* props 2, tex, plain/blend/blend_edge     00000a00 01a00a00 05a00a00 */ \
    X(2, 6, CID_TEX, 0, draw_pixel) \
    X(2, 6, CID_TEX, 1, draw_pixel_zwrite) \
    X(2, 6, CID_TEX, 2, draw_pixel_blend) \
    X(2, 6, CID_TEX, 3, draw_pixel_blend_zwrite) \
    X(2, 6, CID_TEX, 4, draw_pixel_blend_edge) \
    X(2, 6, CID_TEX, 5, draw_pixel_blend_edge_zwrite) \
    /* props 6, tex_rgb (tex alpha), blend      01a00045 */ \
    X(6, 10, CID_TEX_RGBA_TEXA, 2, draw_pixel_blend) \
    X(6, 10, CID_TEX_RGBA_TEXA, 3, draw_pixel_blend_zwrite) \
    /* props 8, tex*colour lerp, plain          00000551 */ \
    X(8, 12, CID_TEX_RGB_RGB, 0, draw_pixel) \
    X(8, 12, CID_TEX_RGB_RGB, 1, draw_pixel_zwrite) \
    /* props 6, tex*rgba, blend/blend_edge      01045045 01200045 01141045 05045045 */ \
    X(6, 10, CID_TEX_RGBA, 2, draw_pixel_blend) \
    X(6, 10, CID_TEX_RGBA, 3, draw_pixel_blend_zwrite) \
    X(6, 10, CID_TEX_RGBA, 4, draw_pixel_blend_edge) \
    X(6, 10, CID_TEX_RGBA, 5, draw_pixel_blend_edge_zwrite) \
    /* props 5, tex decal plain                 0000038d */ \
    X(5, 9, CID_TEX_RGB_DECAL, 0, draw_pixel) \
    X(5, 9, CID_TEX_RGB_DECAL, 1, draw_pixel_zwrite) \
    /* props 8, rgba*rgba, blend                01081081 */ \
    X(8, 12, CID_RGBA_RGBA, 2, draw_pixel_blend) \
    X(8, 12, CID_RGBA_RGBA, 3, draw_pixel_blend_zwrite) \
    /* props 7, tex*fog_rgba, blend             03200045 03200a00 */ \
    X(7, 11, CID_TEX_FOG_RGBA, 2, draw_pixel_blend) \
    X(7, 11, CID_TEX_FOG_RGBA, 3, draw_pixel_blend_zwrite) \
    /* props 6, tex tex lerp, blend             01a00a6f */ \
    X(6, 10, CID_TEX_TEX_RGBA, 2, draw_pixel_blend) \
    X(6, 10, CID_TEX_TEX_RGBA, 3, draw_pixel_blend_zwrite) \
    /* props 3, tex+fog, blend_edge             07a00a00 */ \
    X(3, 7, CID_TEX_FOG, 4, draw_pixel_blend_edge) \
    X(3, 7, CID_TEX_FOG, 5, draw_pixel_blend_edge_zwrite) \
    /* props 5, fog_rgba, blend                 03200200 */ \
    X(5, 9, CID_FOG_RGBA, 2, draw_pixel_blend) \
    X(5, 9, CID_FOG_RGBA, 3, draw_pixel_blend_zwrite)

// Expand one row: the function name carries cid and flags so the table can be
// indexed without a second parallel list, and the combiner name comes from
// COMBINE_LIST via SPEC_COMBINE_FOR.
#define SPEC_COMBINE_FOR(cid) SPEC_COMBINE_ ## cid
#define SPEC_COMBINE_CID_RGB            combine_rgb
#define SPEC_COMBINE_CID_RGBA           combine_rgba
#define SPEC_COMBINE_CID_FOG_RGB        combine_fog_rgb
#define SPEC_COMBINE_CID_FOG_RGBA       combine_fog_rgba
#define SPEC_COMBINE_CID_RGBA_RGBA      combine_rgba_rgba
#define SPEC_COMBINE_CID_TEX            combine_tex
#define SPEC_COMBINE_CID_TEX_FOG        combine_tex_fog
#define SPEC_COMBINE_CID_TEX_RGB        combine_tex_rgb
#define SPEC_COMBINE_CID_TEX_FOG_RGB    combine_tex_fog_rgb
#define SPEC_COMBINE_CID_TEX_RGB_DECAL  combine_tex_rgb_decal
#define SPEC_COMBINE_CID_TEX_RGBA       combine_tex_rgba
#define SPEC_COMBINE_CID_TEX_RGBA_TEXA  combine_tex_rgba_texa
#define SPEC_COMBINE_CID_TEX_FOG_RGBA   combine_tex_fog_rgba
#define SPEC_COMBINE_CID_TEX_RGBA_DECAL combine_tex_rgba_decal
#define SPEC_COMBINE_CID_TEX_RGB_RGB    combine_tex_rgb_rgb
#define SPEC_COMBINE_CID_TEX_TEX_RGBA   combine_tex_tex_rgba

#define SPEC_DEFINE(props, nprops, cid, flags, plot) \
    static void rast_s ## nprops ## _c ## cid ## _f ## flags (const struct Tri tri) \
        { R_RASTERIZE(tri, nprops, SPEC_COMBINE_FOR(cid), plot); }
SPEC_LIST(SPEC_DEFINE)
#undef SPEC_DEFINE

typedef void (*spec_rast_fn_t)(const struct Tri tri);
struct SpecRast {
    int16_t nprops;
    int16_t combine_id;
    int16_t draw_flags;
    spec_rast_fn_t fn;
};

#define SPEC_ROW(props, nprops, cid, flags, plot) \
    { nprops, cid, flags, rast_s ## nprops ## _c ## cid ## _f ## flags },
static const struct SpecRast spec_rast_table[] = {
    SPEC_LIST(SPEC_ROW)
};
#undef SPEC_ROW
#undef SPEC_LIST



static spec_rast_fn_t pick_spec_rast(const int nprops, const int combine_id, const int draw_flags) {
#ifdef ESP_SOFT_NO_SPEC
    // A/B switch for tier 2 item 6: force the generic rasterisers, so the same
    // flash image reports with and without the specialisation.
    (void) nprops; (void) combine_id; (void) draw_flags;
    return NULL;
#else
    for (size_t i = 0; i < sizeof(spec_rast_table) / sizeof(spec_rast_table[0]); i++) {
        const struct SpecRast *r = &spec_rast_table[i];
        if (r->nprops == nprops && r->combine_id == combine_id && r->draw_flags == draw_flags)
            return r->fn;
    }
    return NULL;
#endif
}

#define GET_RAST_FUNC(nprops) rast_fn_ ## nprops

// The generic rasteriser for a given property count: interpolates and then
// calls the combiner and the plotter through their pointers. This is the
// fallback, and the A/B reference for the specialised versions.
#define DEFINE_RAST_FUNC(nprops) \
    static void rast_fn_ ## nprops (const struct Tri tri) \
        { R_RASTERIZE(tri, nprops, cur_shader->combine, draw_fn); }

DEFINE_RAST_FUNC(6)
DEFINE_RAST_FUNC(7)
DEFINE_RAST_FUNC(8)
DEFINE_RAST_FUNC(9)
DEFINE_RAST_FUNC(10)
DEFINE_RAST_FUNC(11)
DEFINE_RAST_FUNC(12)
DEFINE_RAST_FUNC(13)
DEFINE_RAST_FUNC(14)


// The vertices come to us in clip space, but already divided by w, and the
// transform to screen space is in place. It must happen exactly once per
// vertex, on the calling core, before either half of a dual-core flush
// touches the buffer (see ESP_SOFT_DUALCORE at the top of the file):
// rasterize_transform_vertices() does the whole buffer, then both cores
// only read it.
static void rasterize_transform_vertices(float *buf_vbo, const size_t buf_vbo_len,
                                         const size_t buf_vbo_num_tris,
                                         int *row_w, const int row_w_h) {
    const size_t num_verts = 3 * buf_vbo_num_tris;
    const size_t stride = buf_vbo_len / num_verts;
    if (row_w == NULL) {
        for (size_t i = 0; i < num_verts; ++i)
            viewport_transform((Vector4 *) (buf_vbo + i * stride));
        return;
    }
    // Dual-core path: also accumulate a per-row work estimate (tri bbox
    // width added to every covered row) so the caller can pick a split
    // row that balances this flush's fragments between the cores. The
    // estimates only have to be proportional to shading work, not exact.
    for (size_t t = 0; t < buf_vbo_num_tris; ++t) {
        Vector4 *vs[3];
        for (int k = 0; k < 3; ++k) {
            vs[k] = (Vector4 *) (buf_vbo + (3 * t + k) * stride);
            viewport_transform(vs[k]);
        }
        int y0 = (int) vs[0]->y, y1 = y0, x0 = (int) vs[0]->x, x1 = x0;
        for (int k = 1; k < 3; ++k) {
            const int yy = (int) vs[k]->y, xx = (int) vs[k]->x;
            if (yy < y0) y0 = yy;
            if (yy > y1) y1 = yy;
            if (xx < x0) x0 = xx;
            if (xx > x1) x1 = xx;
        }
        if (y0 < 0) y0 = 0;
        if (y1 >= row_w_h) y1 = row_w_h - 1;
        const int w = x1 > x0 ? x1 - x0 : 0;
        for (int r = y0; r <= y1; ++r)
            row_w[r] += w;
    }
}

static inline void pop_triangle(const float *buf, const int stride) {
    Vector4 *v0 = (Vector4 *)buf;
    Vector4 *v1 = (Vector4 *)(buf + stride);
    Vector4 *v2 = (Vector4 *)(buf + (stride << 1));
    Vector4 *vt;

    // sort in Y order
    if (v0->y > v1->y) { vt = v0; v0 = v1; v1 = vt; }
    if (v0->y > v2->y) { vt = v0; v0 = v2; v2 = vt; }
    if (v1->y > v2->y) { vt = v1; v1 = v2; v2 = vt; }

    const struct Tri out = (struct Tri) { (float *)v0, (float *)v1, (float *)v2 };
    cur_shader->rast(out);
}

static void rasterize_buffer(float *buf_vbo, const size_t buf_vbo_len,
                             const size_t buf_vbo_num_tris) {
    const size_t num_verts = 3 * buf_vbo_num_tris;
    const size_t stride = buf_vbo_len / num_verts;
    for (size_t i = 0; i < num_verts * stride; i += 3 * stride)
        pop_triangle(buf_vbo + i, stride);
}

// The depth buffer is cleared every frame with a streaming write of
// scr_size*2 bytes: 150 KB at 320x240, which measured 5.0 ms on the board.
// That is pure PSRAM bandwidth and it is not needed while the display-list
// walk is running, so it can be done by the GDMA engine while the CPU does
// triangle setup. esp_async_memcpy has no memset, so the clear is expressed as
// a copy from a small block that the DMA engine repeats over the whole buffer
// (a 4 KB scratch block of 0xFF, wrapped by issuing one job per chunk).
static inline void depth_clear(void) {
    const int64_t t0 = esp_timer_get_time();
    memset(z_buffer, 0xFF, scr_size << 1);
    esp_soft_clear_us += (uint32_t) (esp_timer_get_time() - t0);
}
static inline void color_clear(void) {
    memset(gfx_output, 0x00, (size_t) scr_size * sizeof(soft_pixel_t));
}
/* FIXME: ztrick fucks with sky blending
static inline void depth_swap(void) {
    ++z_frame;
    if (z_frame & 1) {
        r_view.zn = 0.f;
        r_view.zf = 0.4999f;
        z_reverse = false;
    } else {
        r_view.zn = 1.f;
        r_view.zf = 0.5f;
        z_reverse = true;
    }
    r_view.hz = (r_view.zf - r_view.zn) * 0.5f;
    r_view.cz = (r_view.zn + r_view.zf) * 0.5f;
}
*/

/* interface */

static bool gfx_soft_z_is_from_0_to_1(void) {
    return true;
}

static void gfx_soft_unload_shader(struct ShaderProgram *old_prg) {
    if (cur_shader && (cur_shader == old_prg || !old_prg))
        cur_shader = NULL;
}

static void gfx_soft_load_shader(struct ShaderProgram *new_prg) {
    cur_shader = new_prg;
}

static struct ShaderProgram *gfx_soft_create_and_load_new_shader(uint32_t shader_id) {
    static const rast_fn_t rast_funcs[] = {
        NULL,
        NULL,
        GET_RAST_FUNC(6),
        GET_RAST_FUNC(7),
        GET_RAST_FUNC(8),
        GET_RAST_FUNC(9),
        GET_RAST_FUNC(10),
        GET_RAST_FUNC(11),
        GET_RAST_FUNC(12),
        GET_RAST_FUNC(13),
        GET_RAST_FUNC(14),
    };

    struct CCFeatures ccf;
    gfx_cc_get_features(shader_id, &ccf);

    struct ShaderProgram *prg = &shader_program_pool[shader_program_pool_size++];

    prg->shader_id = shader_id;
    prg->cc = ccf;

    int num_props = 0;

    if (ccf.opt_fog) num_props++; // software renderer only gets fog intensity

    num_props += ccf.num_inputs * (ccf.opt_alpha ? 4 : 3);
    num_props += ccf.used_textures[0] * 2;

    if (ccf.used_textures[0] && ccf.used_textures[1]) {
        prg->mix = SH_MT_TEXTURE_TEXTURE;
        prg->combine_id = CID_TEX_TEX_RGBA; // only one such known shader
    } else if (ccf.used_textures[0] && ccf.num_inputs) {
        prg->mix = SH_MT_TEXTURE_COLOR;
        if (ccf.num_inputs > 1)
            prg->combine_id = CID_TEX_RGB_RGB; // only one such known shader
        else if (shader_id == 0x0000038D || shader_id == 0x01200A00 || shader_id == 0x01045A00 || shader_id == 0x0120038D)
            prg->combine_id = ccf.opt_alpha ? CID_TEX_RGBA_DECAL : CID_TEX_RGB_DECAL;
        else if (ccf.opt_fog)
            prg->combine_id = ccf.opt_alpha ? CID_TEX_FOG_RGBA : CID_TEX_FOG_RGB;
        else if (ccf.opt_alpha)
            prg->combine_id = shader_id == 0x01A00045 ? CID_TEX_RGBA_TEXA : CID_TEX_RGBA;
        else
            prg->combine_id = CID_TEX_RGB;
    } else if (ccf.used_textures[0]) {
        prg->mix = SH_MT_TEXTURE;
        prg->combine_id = ccf.opt_fog ? CID_TEX_FOG : CID_TEX;
    } else if (ccf.num_inputs > 1) {
        prg->mix = SH_MT_COLOR_COLOR;
        prg->combine_id = CID_RGBA_RGBA; // only one such known shader
    } else if (ccf.num_inputs) {
        prg->mix = SH_MT_COLOR;
        if (ccf.opt_fog)
            prg->combine_id = ccf.opt_alpha ? CID_FOG_RGBA : CID_FOG_RGB;
        else
            prg->combine_id = ccf.opt_alpha ? CID_RGBA : CID_RGB;
    } else {
        prg->mix = SH_MT_NONE;
        prg->combine_id = CID_RGB;
    }
    prg->combine = combine_by_id(prg->combine_id);

    if (ccf.opt_alpha) {
        if (ccf.opt_texture_edge)
            prg->draw_flags = DRAW_BLEND_EDGE;
        else
            prg->draw_flags = DRAW_BLEND;
    } else {
        prg->draw_flags = 0;
    }

    prg->num_props = num_props;
    // The generic per-nprops rasteriser is always valid; the specialised one is
    // re-picked per draw call by gfx_soft_pick_draw_func(), because z_write is
    // draw-time state and is part of the key.
    prg->rast_generic = rast_funcs[num_props];
    prg->rast = prg->rast_generic;

    gfx_soft_load_shader(prg);

    return prg;
}

static struct ShaderProgram *gfx_soft_lookup_shader(uint32_t shader_id) {
    for (size_t i = 0; i < shader_program_pool_size; i++)
        if (shader_program_pool[i].shader_id == shader_id)
            return &shader_program_pool[i];
    return NULL;
}

static void gfx_soft_shader_get_info(struct ShaderProgram *prg, uint8_t *num_inputs, bool used_textures[2]) {
    *num_inputs = prg->cc.num_inputs;
    used_textures[0] = prg->cc.used_textures[0];
    used_textures[1] = prg->cc.used_textures[1];
}

static uint32_t gfx_soft_new_texture(void) {
    const uint32_t id = tex_num++;

    if (tex_num > MAX_TEXTURES) {
        printf("gfx_soft: ran out of texture slots\n");
        abort();
    }

    tex_hdr[id].sample = tex_sample_nearest_rr;

    return id;
}

static void gfx_soft_select_texture(int tile, uint32_t texture_id) {
    cur_tex[tile] = tex_hdr + texture_id;
    cur_tmu = tile;
}

static uint32_t tex_cache_alloc(const uint32_t w, const uint32_t h) {
    const uint32_t size = w * h * 4;

    if (texcache_addr + size > texcache_size) {
        texcache_size += TEXCACHE_STEP + size;
        texcache_size = ALIGN(texcache_size, TEXCACHE_STEP);
        texcache = soft_realloc(texcache, texcache_size);
        if (!texcache) {
            printf("gfx_soft: could not alloc %u bytes for texture cache\n", (unsigned) texcache_size);
            abort();
        }
        esp_soft_texcache_bytes = texcache_size;
    }

    uint32_t ret = texcache_addr;
    texcache_addr += size;
    return ret;
}

static void gfx_soft_upload_texture(const uint8_t *rgba32_buf, int width, int height) {
    uint32_t addr = tex_cache_alloc(width, height);
    memcpy(texcache + addr, rgba32_buf, width * height * 4);
    struct Texture *tex = cur_tex[cur_tmu];
    tex->addr = addr;
    tex->w = width;
    tex->h = height;
    tex->wrap_w = width - 1;
    tex->wrap_h = height - 1;
    tex->fw = (float)tex->w;
    tex->fh = (float)tex->h;
}

static inline int gfx_cm_to_local(uint32_t val) {
    if (val & G_TX_CLAMP) return WRAP_CLAMP;
    return (val & G_TX_MIRROR) ? WRAP_MIRROR : WRAP_REPEAT;
}

static void gfx_soft_set_sampler_parameters(int tile, bool linear_filter, uint32_t cms, uint32_t cmt) {
    static const sample_fn_t samplers[] = {
        tex_sample_nearest_rr, // 0000
        tex_sample_nearest_rc, // 0001
        tex_sample_nearest_rm, // 0010
        NULL,
        tex_sample_nearest_cr, // 0100
        tex_sample_nearest_cc, // 0101
        tex_sample_nearest_cm, // 0110
        NULL,
        tex_sample_nearest_mr, // 1000
        tex_sample_nearest_mc, // 1001
        tex_sample_nearest_mm, // 1010
    };

    cms = gfx_cm_to_local(cms) << 2;
    cmt = gfx_cm_to_local(cmt);

    cur_tex[tile]->filter = linear_filter;
    cur_tex[tile]->sample = samplers[cms | cmt];
    cur_tex[tile]->sample_id = (uint8_t) (cms | cmt);
    cur_tex[tile]->wrap_mode_x = (uint8_t) (cms >> 2);
    cur_tex[tile]->wrap_mode_y = (uint8_t) cmt;
}

static void gfx_soft_set_depth_test(bool depth_test) {
    z_test = depth_test;
}

static void gfx_soft_set_depth_mask(bool z_upd) {
    z_write = z_upd;
}

static void gfx_soft_set_zmode_decal(bool zmode_decal) {
    z_offset = zmode_decal ? -32.f : 0.f;
}

static void gfx_soft_set_viewport(int x, int y, int width, int height) {
    r_view.x = x;
    r_view.y = y;
    r_view.w = width;
    r_view.h = height;
    r_view.hw = width >> 1;
    r_view.hh = height >> 1;
    r_view.cx = x + r_view.hw;
    r_view.cy = y + r_view.hh;
}

static void gfx_soft_set_scissor(int x, int y, int width, int height) {
    r_clip.x0 = x;
    r_clip.y0 = y;
    r_clip.x1 = x + width;
    r_clip.y1 = y + height;
}

static void gfx_soft_set_use_alpha(bool use_alpha) {
    do_blend = use_alpha;
}

static void gfx_soft_set_fog_color(const uint8_t *rgb) {
    fog_color.r = rgb[0];
    fog_color.g = rgb[1];
    fog_color.b = rgb[2];
    fog_color.a = 0xFF;
}

static inline void gfx_soft_pick_draw_func(void) {
    static const draw_fn_t draw_funcs[] = {
        draw_pixel,
        draw_pixel_zwrite,
        draw_pixel_blend,
        draw_pixel_blend_zwrite,
        draw_pixel_blend_edge,
        draw_pixel_blend_edge_zwrite,
    };
    const uint32_t flags = cur_shader->draw_flags | (z_write ? DRAW_ZWRITE : 0);
    draw_fn = draw_funcs[flags];
#ifdef ESP_SOFT_CENSUS
    census_cur_draw = (uint8_t) flags;
    census_sample0 = (cur_shader->cc.used_textures[0] && cur_tex[0])
                         ? cur_tex[0]->sample_id : 11;
    census_sample1 = (cur_shader->cc.used_textures[1] && cur_tex[1])
                         ? cur_tex[1]->sample_id : 11;
    cur_shader->census_sample0 = census_sample0;
    cur_shader->census_sample1 = census_sample1;
    ++census_binds_by_sample[census_sample0];
#endif
    // Bind the specialised rasteriser here rather than at program creation:
    // z_write is draw-time state, and it is part of the key. One linear scan of
    // 36 entries per draw call (a few hundred per frame), never per fragment.
    // The generic per-nprops rasteriser is always available as the fallback.
    // num_props counts the interpolated properties only; nprops adds XYZW, and
    // that is what the table (and rast_funcs) are keyed on.
    {
        const spec_rast_fn_t fn = pick_spec_rast(cur_shader->num_props + 4,
                                                 cur_shader->combine_id, (int) flags);
        cur_shader->rast = fn ? fn : cur_shader->rast_generic;
#ifdef ESP_SOFT_CENSUS
        if (fn) ++census_spec_calls; else ++census_generic_calls;
#endif
    }
}

#if ESP_SOFT_DUALCORE
// Own-core rasterize time per flush, accumulated separately so there is no
// shared counter to race on. The pair (main, worker) per frame shows the
// band balance; stack_hwm is the worker's minimum free stack in words.
uint32_t esp_soft_dual_main_us;
uint32_t esp_soft_dual_worker_us;
uint32_t esp_soft_dual_stack_hwm;
// Flush-path overhead split (diag, accumulated only under
// ESP_FRAME_PROFILE — in the shipping build the extra esp_timer calls
// would cost ~1 ms/frame): serial head before the worker is released,
// worker wake latency after the give, and main's join wait.
uint32_t esp_soft_dual_head_us;
uint32_t esp_soft_dual_wake_us;
uint32_t esp_soft_dual_wait_us;
uint32_t esp_soft_dual_pick_us;
uint32_t esp_soft_dual_single_us;
uint32_t esp_soft_dual_imb_us;
// Flush-size histogram (diag): bucket index by num_tris, and tris per bucket.
uint32_t esp_soft_flush_hist[9];
uint32_t esp_soft_flush_hist_tris[9];

static SemaphoreHandle_t dual_job_ready;
static SemaphoreHandle_t dual_job_done;
static TaskHandle_t dual_worker_handle;
static bool dual_enabled;

// Priority 3 on core 0: below the audio synth (4), level with the audio
// feeder (3), above the display push (2). At 160x2 this throttles the
// worker behind the synth (wake latency ~200 us/flush) but is still the
// best engine time there: prio 5 above the synth cut raster wall to
// 53.5 ms yet inflated walk+logic by 22 ms through PSRAM contention
// (engine 114.2 vs 102.7 ms; RESULTS 2026-12-10). 2K words (8 KB) is far
// above the rasterisers' stack use (a few hundred bytes of setup arrays)
// and small enough not to squeeze the synth task's 24 KB stack.
#define ESP_SOFT_DUAL_PRIO 3
#define ESP_SOFT_DUAL_STACK_WORDS 2048

static struct {
    float *buf_vbo;
    size_t buf_vbo_len;
    size_t buf_vbo_num_tris;
    int y0, y1;
    int64_t t_signal;
    uint32_t worker_us;
} dual_job;

static void dual_worker_task(void *arg) {
    (void) arg;
    for (;;) {
        xSemaphoreTake(dual_job_ready, portMAX_DELAY);
#ifdef ESP_FRAME_PROFILE
        esp_soft_dual_wake_us += (uint32_t) (esp_timer_get_time() - dual_job.t_signal);
#endif
        // The job fields were written before the give; the semaphore is the
        // barrier that makes them (and the draw state set before it) visible.
        const int core = xPortGetCoreID() & 1;
        dual_band_y0[core] = dual_job.y0;
        dual_band_y1[core] = dual_job.y1;
        const int64_t t0 = esp_timer_get_time();
        rasterize_buffer(dual_job.buf_vbo, dual_job.buf_vbo_len,
                         dual_job.buf_vbo_num_tris);
        dual_job.worker_us = (uint32_t) (esp_timer_get_time() - t0);
        esp_soft_dual_worker_us += dual_job.worker_us;
        xSemaphoreGive(dual_job_done);
    }
}

static bool dual_worker_start(void) {
    dual_job_ready = xSemaphoreCreateBinary();
    dual_job_done = xSemaphoreCreateBinary();
    if (dual_job_ready == NULL || dual_job_done == NULL)
        return false;
    return xTaskCreatePinnedToCore(dual_worker_task, "softrast", ESP_SOFT_DUAL_STACK_WORDS,
                                   NULL, ESP_SOFT_DUAL_PRIO, &dual_worker_handle, 0) == pdPASS;
}
#endif // ESP_SOFT_DUALCORE

static void gfx_soft_draw_triangles(float buf_vbo[], size_t buf_vbo_len, size_t buf_vbo_num_tris) {
    const int64_t t0 = esp_timer_get_time();
    gfx_soft_pick_draw_func();
    if (buf_vbo_num_tris == 0)
        return;
#if ESP_SOFT_DUALCORE && defined(ESP_FRAME_PROFILE)
    esp_soft_dual_pick_us += (uint32_t) (esp_timer_get_time() - t0);
    {
        static const uint16_t bounds[9] = { 1, 2, 4, 8, 16, 32, 64, 128, 256 };
        int b = 0;
        while (b < 8 && buf_vbo_num_tris >= bounds[b + 1]) ++b;
        ++esp_soft_flush_hist[b];
        esp_soft_flush_hist_tris[b] += (uint32_t) buf_vbo_num_tris;
    }
#endif
#ifdef ESP_FRAME_PROFILE
    const int64_t t_head0 = esp_timer_get_time();
    (void) t_head0;
#endif
#if ESP_SOFT_DUALCORE
    const int core = xPortGetCoreID() & 1;
    // Row-weight scratch for the adaptive split is dual_row_w (file scope,
    // PSRAM). Screens here are <= 240 rows; taller falls back to single-core.
    // No minimum-tri threshold: a 1-2 tri flush can be a sky quad covering
    // half the screen (55 ms/frame sat in the <4-tri fallthrough when this
    // was >= 4, measured 2026-12-10). The adaptive split handles tiny
    // flushes; the wake latency they risk is ~8 us.
    const bool weighing = dual_enabled && core != 0 && scr_height >= 2 &&
                          scr_height <= 1024 && buf_vbo_num_tris >= 1;
    if (weighing)
        memset(dual_row_w, 0, (size_t) scr_height * sizeof(int));
    rasterize_transform_vertices(buf_vbo, buf_vbo_len, buf_vbo_num_tris,
                                 weighing ? dual_row_w : NULL, scr_height);
    if (weighing) {
        // Pick the split row that halves this flush's estimated fragment
        // work. A fixed midpoint left the bottom band ~20 % heavier and,
        // worse, most flushes are small and one-sided: their wall time is
        // max(halves), so Σmax over 81 joins ate most of the gain
        // (joinwait 60 ms/frame measured 2026-12-10 before this).
        int total = 0;
        for (int r = 0; r < scr_height; ++r) total += dual_row_w[r];
        int split = scr_height / 2, cum = 0;
        for (int r = 0; r < scr_height; ++r) {
            cum += dual_row_w[r];
            if (cum * 2 >= total) { split = r + 1; break; }
        }
        if (split > 0 && split < scr_height) {
            dual_band_y0[core] = 0;
            dual_band_y1[core] = split;
            dual_job.buf_vbo = buf_vbo;
            dual_job.buf_vbo_len = buf_vbo_len;
            dual_job.buf_vbo_num_tris = buf_vbo_num_tris;
            dual_job.y0 = split;
            dual_job.y1 = scr_height;
#ifdef ESP_FRAME_PROFILE
            dual_job.t_signal = esp_timer_get_time();
            esp_soft_dual_head_us += (uint32_t) (dual_job.t_signal - t_head0);
#endif
            const int64_t tm = esp_timer_get_time();
            xSemaphoreGive(dual_job_ready);
            rasterize_buffer(buf_vbo, buf_vbo_len, buf_vbo_num_tris);
            const uint32_t main_us = (uint32_t) (esp_timer_get_time() - tm);
            esp_soft_dual_main_us += main_us;
#ifdef ESP_FRAME_PROFILE
            const int64_t tw = esp_timer_get_time();
#endif
            xSemaphoreTake(dual_job_done, portMAX_DELAY);
#ifdef ESP_FRAME_PROFILE
            esp_soft_dual_wait_us += (uint32_t) (esp_timer_get_time() - tw);
            esp_soft_dual_imb_us += main_us > dual_job.worker_us
                ? main_us - dual_job.worker_us : dual_job.worker_us - main_us;
#endif
            const UBaseType_t hwm = uxTaskGetStackHighWaterMark(dual_worker_handle);
            if (esp_soft_dual_stack_hwm == 0 || hwm < esp_soft_dual_stack_hwm)
                esp_soft_dual_stack_hwm = hwm;
            esp_soft_raster_us += (uint32_t) (esp_timer_get_time() - t0);
            esp_soft_triangles += (uint32_t) buf_vbo_num_tris;
            return;
        }
    }
#else
    rasterize_transform_vertices(buf_vbo, buf_vbo_len, buf_vbo_num_tris, NULL, scr_height);
#endif
#if ESP_SOFT_DUALCORE
    // Single-core fallthrough (tiny flush, split at a screen edge, or the
    // worker unavailable): the band must be reset to full screen, or the
    // stale band from the previous dual flush would clip this batch.
    dual_band_y0[xPortGetCoreID() & 1] = -0x3fffffff;
    dual_band_y1[xPortGetCoreID() & 1] = 0x3fffffff;
#ifdef ESP_FRAME_PROFILE
    const int64_t ts = esp_timer_get_time();
#endif
#endif
    rasterize_buffer(buf_vbo, buf_vbo_len, buf_vbo_num_tris);
#if ESP_SOFT_DUALCORE && defined(ESP_FRAME_PROFILE)
    esp_soft_dual_single_us += (uint32_t) (esp_timer_get_time() - ts);
#endif
    esp_soft_raster_us += (uint32_t) (esp_timer_get_time() - t0);
    esp_soft_triangles += (uint32_t) buf_vbo_num_tris;
}

static void gfx_soft_fill_rect(int x0, int y0, int x1, int y1, const uint8_t *rgba) {
    // HACK: these are mainly used just to clear the screen and draw simple rects, so we ignore drawmode stuff and Z
    const int64_t t0 = esp_timer_get_time();
    x0 = imax(0, x0);
    y0 = imax(0, y0);
    x1 = imin(scr_width, x1);
    y1 = imin(scr_height, y1);
    register const soft_pixel_t color = soft_pixel_pack(rgba[0], rgba[1], rgba[2], rgba[3]);
    register soft_pixel_t *base = gfx_output + y0 * scr_width + x0;
    register soft_pixel_t *p;
    register int x, y;
    const int count = x1 - x0;
    for (y = y0; y < y1; ++y, base += scr_width) {
        p = base;
        // Four stores per iteration: the loop is PSRAM-bandwidth bound, so the
        // win is fewer loop instructions and more writes in flight per branch.
        // On a 565 build four 16-bit stores are 8 bytes, so eight per branch
        // spends them on what used to be one 32-bit pair.
        for (x = 0; x + 8 <= count; x += 8) {
            p[0] = color;
            p[1] = color;
            p[2] = color;
            p[3] = color;
            p[4] = color;
            p[5] = color;
            p[6] = color;
            p[7] = color;
            p += 8;
        }
        for (; x < count; ++x)
            *p++ = color;
    }
    esp_soft_fill_us += (uint32_t) (esp_timer_get_time() - t0);
}

static inline void gfx_soft_tex_rect_replace(int x0, int y0, int x1, int y1, const float u0, const float v0, const float dudx, const float dvdy) {
    register int base = y0 * scr_width + x0;
    register int idx;
    register int x, y;
    float u;
    float v = v0;
    for (y = y0; y < y1; ++y, base += scr_width, v += dvdy) {
        idx = base;
        u = u0;
        for (x = x0; x < x1; ++x, ++idx, u += dudx)
            draw_fn(idx, 0, tex_sample_inline(cur_tex[0], u, v));
    }
}

static inline void gfx_soft_tex_rect_modulate(int x0, int y0, int x1, int y1, const float u0, const float v0, const float dudx, const float dvdy, const Color4 rgba) {
    register int base = y0 * scr_width + x0;
    register int idx;
    register int x, y;
    float u;
    float v = v0;
    for (y = y0; y < y1; ++y, base += scr_width, v += dvdy) {
        idx = base;
        u = u0;
        for (x = x0; x < x1; ++x, ++idx, u += dudx)
            draw_fn(idx, 0, rgba_modulate(tex_sample_inline(cur_tex[0], u, v), rgba));
    }
}

static void gfx_soft_tex_rect(int x0, int y0, int x1, int y1, const float u0, const float v0, const float dudx, const float dvdy, const uint8_t *rgba) {
#ifdef ESP_SOFT_TRACE_TEXRECT
    // ets_printf has no %f, so the fractional values go out as milli-units.
    // This is what identified the G_TEXRECT decode bug: the rectangles came
    // out with y0=0 and a full-height span (08-testing-and-debug.md §5.z).
    ESP_LOG("texrect %d %d %d %d  uv %d %d m  d %d %d u  tex %dx%d\n",
            x0, y0, x1, y1,
            (int) (u0 * 1000.f), (int) (v0 * 1000.f),
            (int) (dudx * 1000000.f), (int) (dvdy * 1000000.f),
            cur_tex[0]->w, cur_tex[0]->h);
#endif
    // gfx_pc hands us u/v already in texels (uls/32 etc.), which is what
    // tex_sample_inline takes now. No normalisation needed.
    const float nu0 = u0;
    const float nv0 = v0;
    const float ndu = dudx;
    const float ndv = dvdy;

    x0 = imax(0, x0);
    y0 = imax(0, y0);
    x1 = imin(scr_width, x1);
    y1 = imin(scr_height, y1);
    gfx_soft_pick_draw_func();
    if (cur_shader->cc.num_inputs)
        gfx_soft_tex_rect_modulate(x0, y0, x1, y1, nu0, nv0, ndu, ndv, *(Color4 *)rgba);
    else
        gfx_soft_tex_rect_replace(x0, y0, x1, y1, nu0, nv0, ndu, ndv);
}

static void gfx_soft_prepare_tables(void) {
    // The 64 KB `mult_tab` and 128 KB `lerp_tab` lookups are gone (see mul8()
    // and lerp8()); nothing to build. Kept as a call site so the init order
    // stays obvious.
}

// The framebuffer has to outlive the frame it was rendered in for the scanout
// to overlap with the next frame: the push task converts from it while the main
// thread is already drawing. Two buffers, alternating each frame. Each has a
// "free" semaphore that the scanout gives back when it has finished converting
// from it, so a frame only ever waits for the frame *two* frames ago - by which
// time the conversion is long done, and the wait is zero.
//
// Without ENABLE_DISPLAY there is no consumer and one buffer is enough, so the
// second 300 KB is not paid for on the devkit builds.
static soft_pixel_t *gfx_fb[2];
static int gfx_fb_index;
#ifdef ENABLE_DISPLAY
#define ESP_FB_COUNT 2
extern void esp_display_frame_begin(const soft_pixel_t *fb, int index, int width, int height);
extern void esp_display_frame_wait(int index);
#else
#define ESP_FB_COUNT 1
#endif

static void gfx_soft_set_resolution(const int width, const int height) {
    for (int i = 0; i < ESP_FB_COUNT; i++) {
        if (gfx_fb[i]) {
            soft_free(gfx_fb[i]);
            gfx_fb[i] = NULL;
        }
    }
    if (z_buffer) soft_free(z_buffer);

    scr_width = width;
    scr_height = height;
    scr_size = scr_width * scr_height;

    z_buffer = soft_alloc((size_t) scr_width * scr_height * sizeof(int16_t));
    if (!z_buffer) {
        printf("gfx_soft: could not alloc zbuffer for %dx%d\n", scr_width, scr_height);
        abort();
    }

    for (int i = 0; i < ESP_FB_COUNT; i++) {
        gfx_fb[i] = soft_alloc((size_t) scr_width * scr_height * sizeof(soft_pixel_t));
        if (!gfx_fb[i]) {
            printf("gfx_soft: could not alloc color buffer for %dx%d\n", scr_width, scr_height);
            abort();
        }
    }
    gfx_fb_index = 0;
    gfx_output = gfx_fb[0];

    depth_clear();
}

static void gfx_soft_init(void) {
    texcache = soft_alloc(TEXCACHE_STEP); // this will be realloc'd as needed
    texcache_size = TEXCACHE_STEP;
    texcache_addr = 0;
    esp_soft_texcache_bytes = texcache_size;
    if (!texcache) {
        printf("gfx_soft: could not alloc %u bytes for texture cache\n", TEXCACHE_STEP);
        abort();
    }

    z_test = true;
    z_write = true;
    do_blend = false;
    do_clip = false;

    gfx_soft_prepare_tables();

    gfx_soft_set_resolution(gfx_current_dimensions.width, gfx_current_dimensions.height);

#if ESP_SOFT_DUALCORE
    dual_enabled = dual_worker_start();
    ESP_LOG("[soft] dual-core band split %s\n", dual_enabled ? "on" : "FAILED to start, single-core");
#endif
}

static void gfx_soft_start_frame(void) {
    // depth_swap(); // FIXME: ztrick
#ifdef ENABLE_DISPLAY
    // Pick this frame's buffer, and wait only for the frame that used it two
    // frames ago to finish being converted. In steady state that wait is zero:
    // by the time a frame's shading is done, the previous frame's conversion
    // (10 ms at 320x240) has long finished on the other core.
    gfx_fb_index ^= 1;
    gfx_output = gfx_fb[gfx_fb_index];
    esp_display_frame_wait(gfx_fb_index);
#endif
    depth_clear();
}

void esp_soft_present_hook(void) {
#ifdef ENABLE_DISPLAY
    esp_display_frame_begin(gfx_output, gfx_fb_index, scr_width, scr_height);
#endif
}

static void gfx_soft_shutdown(void) {
    for (int i = 0; i < ESP_FB_COUNT; i++) {
        if (gfx_fb[i]) {
            soft_free(gfx_fb[i]);
            gfx_fb[i] = NULL;
        }
    }
    gfx_output = NULL;
    if (z_buffer) {
        soft_free(z_buffer);
        z_buffer = NULL;
    }
    if (texcache) {
        soft_free(texcache);
        texcache = NULL;
    }
}

static void gfx_soft_on_resize(void) {
}

static void gfx_soft_end_frame(void) {
}

void esp_soft_census_report(void) {
#ifdef ESP_SOFT_CENSUS
#ifndef SM64_CENSUS_FRAMES
#define SM64_CENSUS_FRAMES 30
#endif
    ESP_LOG("[census] shaders=%u (per-frame average over %d)\n",
            (unsigned) shader_program_pool_size, SM64_CENSUS_FRAMES);
    for (size_t i = 0; i < shader_program_pool_size; i++) {
        struct ShaderProgram *p = &shader_program_pool[i];
        if (!p->census_tris) continue;
        ESP_LOG("[census] %08x props=%2d cid=%2d draw=%u inputs=%d tex=%d%d "
                "smp=%d/%d tris=%u frag=%u pass=%u\n",
                (unsigned) p->shader_id, p->num_props, p->combine_id,
                (unsigned) p->draw_flags, p->cc.num_inputs,
                p->cc.used_textures[0], p->cc.used_textures[1],
                p->census_sample0, p->census_sample1,
                (unsigned) (p->census_tris / SM64_CENSUS_FRAMES),
                (unsigned) (p->census_frags / SM64_CENSUS_FRAMES),
                (unsigned) (p->census_pass / SM64_CENSUS_FRAMES));
    }
    static const char *const sample_names[] = {
        "rr", "rc", "rm", "-", "cr", "cc", "cm", "-", "mr", "mc", "mm", "none",
    };
    for (int s = 0; s < 12; s++) {
        if (!census_frags_by_sample[s]) continue;
        ESP_LOG("[census] sample %s-* frag=%u binds=%u\n", sample_names[s],
                (unsigned) (census_frags_by_sample[s] / SM64_CENSUS_FRAMES),
                (unsigned) census_binds_by_sample[s]);
    }
    static const char *const draw_names[] = {
        "plain", "zwrite", "blend", "blend+zw", "blend_edge", "blend_edge+zw",
    };
    for (int d = 0; d < 6; d++) {
        if (!census_draw_tris[d]) continue;
        ESP_LOG("[census] draw=%-13s tris=%u pass=%u\n", draw_names[d],
                (unsigned) (census_draw_tris[d] / SM64_CENSUS_FRAMES),
                (unsigned) (census_draw_pass[d] / SM64_CENSUS_FRAMES));
    }
    // Every program the game has created, drawn or not. This is the list that
    // decides which (nprops, combiner, plotter) triples item 6 must instantiate:
    // those are compile-time choices, so the full set has to be known up front.
    for (size_t i = 0; i < shader_program_pool_size; i++) {
        struct ShaderProgram *p = &shader_program_pool[i];
        ESP_LOG("[created] %08x props=%2d cid=%2d draw=%u in=%d tex=%d%d fog=%d a=%d\n",
                (unsigned) p->shader_id, p->num_props, p->combine_id,
                (unsigned) p->draw_flags, p->cc.num_inputs,
                p->cc.used_textures[0], p->cc.used_textures[1],
                p->cc.opt_fog, p->cc.opt_alpha);
    }
    ESP_LOG("[census] binds: specialised=%u generic=%u\n",
            (unsigned) census_spec_calls, (unsigned) census_generic_calls);
#endif
}

static void gfx_soft_finish_render(void) {
}

struct GfxRenderingAPI gfx_soft_api = {
    gfx_soft_z_is_from_0_to_1,
    gfx_soft_unload_shader,
    gfx_soft_load_shader,
    gfx_soft_create_and_load_new_shader,
    gfx_soft_lookup_shader,
    gfx_soft_shader_get_info,
    gfx_soft_new_texture,
    gfx_soft_select_texture,
    gfx_soft_upload_texture,
    gfx_soft_set_sampler_parameters,
    gfx_soft_set_depth_test,
    gfx_soft_set_depth_mask,
    gfx_soft_set_zmode_decal,
    gfx_soft_set_viewport,
    gfx_soft_set_scissor,
    gfx_soft_set_use_alpha,
    gfx_soft_draw_triangles,
    gfx_soft_init,
    gfx_soft_on_resize,
    gfx_soft_start_frame,
    gfx_soft_end_frame,
    gfx_soft_finish_render,
    gfx_soft_fill_rect,
    gfx_soft_tex_rect,
    gfx_soft_set_fog_color,
    gfx_soft_shutdown,
};

#endif // ENABLE_OPENGL_LEGACY
