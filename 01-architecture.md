
# 01 — Architecture

## Cores and tasks

The ESP32-S3 has two LX7 cores. The split is the single most important
architectural decision, because the renderer must never be preempted by the
game loop and the audio callback must never be starved.

```
CORE 1 (APP_CPU)                       CORE 0 (PRO_CPU)
================                       ================
game task                              audio task      (prio 6)
  level_script_execute()                 create_next_audio_buffer()
  behaviours, collision                  -> I2S DMA ring
  builds display list
    |
    v
gfx_run() -> gfx_pc.c
  parse DL, transform verts,
  clip, build triangle buffer
    |
    v
raster band 0  (prio 5)              raster band 1   (prio 5)
  0 .. splitY                           splitY .. H
    |                                    |
    +--------------+---------------------+
                   v
            framedone semaphore
                   |
                   v
            scanout task (prio 2, core 0 preferred)
```

- **Core 1** runs everything that is "one thread" in the original game:
  game logic, display-list building, then half the rasterisation.
- **Core 0** runs audio and the other half of the rasterisation, plus the
  SPI scanout. These are time-sliced but audio has higher priority.
- The split line `splitY` is **adaptive**, exactly like `RasterWorker.hpp`
  does it: measure both band times, damped proportional correction every N
  frames, clamped to 20–80 % of the height.
- **No WiFi, no Bluetooth.** They steal internal SRAM and add latency spikes.
  Build with `CONFIG_ESP_WIFI_ENABLED=n`, `CONFIG_BT_ENABLED=n`.

> **Reality check from phase 1/2 (2026-11-29).** All of the above runs on core 1
> today, in one task, synchronously: engine, rasteriser, ARGB->RGB565 conversion
> and the blocking SPI push, 143 ms per frame at 320x240. The measured split is
> 75.6 ms raster + 10.1 ms conversion + 31.3 ms SPI + 26.4 ms engine, so the
> dual-core/async design is not an optimisation on top of a working baseline —
> it is where roughly 60 % of the 320x240 frame time has to come from. Note the
> SPI number is wire-bound (98 % of the bus's theoretical time), so the scanout
> task can only be *hidden* behind rasterisation, never made faster.

### Why not run audio on core 1?

Because audio is a hard real-time deadline (a missed I2S buffer is an audible
click) while the frame rate is soft. Giving audio its own core with the highest
priority means a slow frame delays a frame, not the sound. If audio turns out
to be cheap (see `06-benchmarks.md`), it can be folded into core 1 to free the
whole second core for rasterisation — that decision is data-driven, not
architectural.

## Data flow per frame

```
    level_script (flash, XIP)
         |
         v
  behaviours update objects        (PSRAM object pool)
         |
         v
  make display list               (gGfxPool, PSRAM)
         |
         v  send_display_list()
  gfx_run():                      (gfx_pc.c, unchanged)
    - matrix stack
    - per-vertex transform (float, acceptable: ~1k verts/frame)
    - lighting (float, acceptable)
    - near-plane clip -> triangle fan
    - push to buf_vbo[]           (this is the seam)
         |
         v  draw_triangles()
  YOUR rasteriser:                (replaces gfx_soft.c)
    - convert float verts -> Q16.16 once per triangle
    - setup: edges, gradients, 1/w
    - band split
    - scanline fill -> RGB565 + 16-bit z
         |
         v
  framebuffer (internal SRAM) -> staging (PSRAM) -> SPI DMA -> ST7789
```

The critical insight is **where fixed point enters**. Doing everything in
fixed point from the display list down would mean rewriting `gfx_pc.c`'s
transform and lighting, which is not worth it — those run on ~1 000 vertices
per frame, so even 2 000 cycles/vertex is only 2 M cycles, ~8 ms of a 33 ms
budget at worst and realistically far less. **Per-vertex float is fine.
Per-fragment float is not.** So `draw_triangles()` is the seam: floats come in,
and everything after the setup conversion is integer.

## Module layout

```
sm64-esp32s3/
├─ platformio.ini
├─ partitions.csv
├─ sdkconfig.defaults
├─ src/
│  ├─ main.cpp                    app_main: init order, task creation
│  ├─ platform/
│  │  ├─ display.cpp/.h           LovyanGFX panel, scanout task, fb/staging
│  │  ├─ input.cpp/.h             keyboard I2C + trackball -> OSContPad
│  │  ├─ audio.cpp/.h             I2S out, AudioAPI implementation
│  │  ├─ storage.cpp/.h           NVS save, SD config
│  │  ├─ timing.cpp/.h            esp_timer wrapper for gfx get_time
│  │  └─ memory.cpp/.h            heap_caps wrappers, pool placement
│  ├─ gfx/
│  │  ├─ rast_esp32.c/.h          GfxRenderingAPI implementation  <-- the work
│  │  ├─ rast_inner.c             IRAM_ATTR scanline loops, specialised
│  │  ├─ rast_setup.c             triangle setup, clipping consumer
│  │  ├─ rast_combine.c           colour combiner specialisations
│  │  ├─ rast_tex.c               texcache, samplers, formats
│  │  └─ rast_config.h            compile-time feature switches
│  └─ sm64/                       git submodule: the decomp repo
│     └─ (upstream tree, plus a thin src/esp32/ dir for glue)
└─ tools/
   ├─ perf_harness/               on-device benchmark firmware
   └─ capture/                    reference frame capture + diff
```

`src/sm64` is the upstream `n64decomp/sm64` tree (or your `sm64-port` fork) as
a submodule so you can rebase on upstream refreshes. Changes to it should be
**minimal and additive**: a new `src/esp32/` directory holding the platform
implementations of the existing `*_api.h` interfaces, plus a handful of
`#ifdef TARGET_ESP32` guards in `pc_main.c`-equivalent glue.

> **What phase 1/2 actually produced (2026-11-29).** The tree is the PC port,
> not a submodule (`sm64/`, `.git` removed), and the platform layer sits in
> `src/platform/` — `esp_pc_main.c` replaces `pc_main.c`, `esp_gfx_dummy.c` is
> the window manager, `esp_memory.c` owns the PSRAM region, and
> `esp_display.cpp` is the T-Deck panel. The rasteriser is `src/softrast/`,
> a straight copy of the DOS port's `gfx_soft.c` + `gfx_pc.c` behind
> `ENABLE_SOFTRAST`. Nothing upstream was modified except the four
> `#ifdef`-guarded texture-import buffers that used the stack. Keep that shape:
> `src/gfx/` above is the target module layout for phase 3, not something that
> exists yet.
>
> Phase 4's input half is now in the same place: `src/platform/esp_input.c`
> owns the keyboard (I²C, raw-matrix mode) and the trackball (GPIO interrupts,
> debounced) and exposes them as `OSContPad` through `esp_controller.c`, which
> replaces `src/pc/controller/controller_entry_point.c`. The mapping is
> keyboard → buttons **and** WASD-stick, trackball → C buttons; the reasoning
> is in `04-platform-spec.md` §2. It costs 0.5 ms of a 66.7 ms frame.
>
> The `rast_inner.c` / `rast_combine.c` split above is realised inside
> `gfx_soft.c` rather than as separate files: the scanline loop is an X-macro
> instantiated per (property count, combiner, plotter), 36 variants in one
> table, selected once per draw call. The combiner list is a single X-macro so
> the enum, the function table and the instantiations cannot disagree. That is
> where the per-fragment indirect calls went (`bench/RESULTS.md`).
>
> Storage is `src/platform/esp_save.c`: the 512-byte EEPROM image lives in NVS,
> so saves survive a reset. It also seeds save file A on a blank device, which
> is how the intro cutscene is skipped without touching the decompilation — the
> game chooses `ACT_INTRO_CUTSCENE` purely on `save_file_exists()`
> (`00-decisions.md` D15).

## Interfaces you implement (they already exist)

The port's abstraction boundaries are clean — this is why the port is
tractable. Four small structs:

```c
struct GfxRenderingAPI {          // src/pc/gfx/gfx_rendering_api.h
    bool (*z_is_from_0_to_1)(void);
    void (*unload_shader)(struct ShaderProgram *);
    void (*load_shader)(struct ShaderProgram *);
    struct ShaderProgram *(*create_and_load_new_shader)(uint32_t shader_id);
    struct ShaderProgram *(*lookup_shader)(uint32_t shader_id);
    void (*shader_get_info)(struct ShaderProgram *, uint8_t *num_inputs,
                            bool used_textures[2]);
    uint32_t (*new_texture)(void);
    void (*select_texture)(int tile, uint32_t texture_id);
    void (*upload_texture)(const uint8_t *rgba32, int w, int h);
    void (*set_sampler_parameters)(int sampler, bool linear, uint32_t cms, uint32_t cmt);
    void (*set_depth_test)(bool);
    void (*set_depth_mask)(bool);
    void (*set_zmode_decal)(bool);
    void (*set_viewport)(int x, int y, int w, int h);
    void (*set_scissor)(int x, int y, int w, int h);
    void (*set_use_alpha)(bool);
    void (*draw_triangles)(float *vbo, size_t len, size_t ntris);
    void (*init)(void);
    void (*on_resize)(void);
    void (*start_frame)(void);
    void (*end_frame)(void);
    void (*finish_render)(void);
    void (*fill_rect)(int,int,int,int,const uint8_t*);
    void (*tex_rect)(int,int,int,int,float,float,float,float,const uint8_t*);
    void (*set_fog_color)(const uint8_t*);
    void (*shutdown)(void);
};

struct GfxWindowManagerAPI { ... };   // display + timing + main loop
struct AudioAPI          { ... };     // init/buffered/desired/play
struct ControllerAPI     { void (*init)(void); void (*read)(OSContPad*); };
```

`GfxRenderingAPI` is the one that matters. If your implementation is correct,
the game above it is unmodified.

> **`tex_rect`'s four floats are in texture *texels*, not normalised.** They come
> straight from the RDP fields: `u0 = uls/32`, `v0 = ult/32`, `dudx = dsdx/1024`,
> `dvdy = dtdy/1024`, i.e. texels and texels-per-pixel. A sampler that
> multiplies by the texture's `fw`/`fh` has to divide by them on entry — that is
> what `gfx_soft_tex_rect()` does. Getting it wrong does not crash: each pixel
> steps a whole texture width and wraps, so every glyph becomes a solid block.
> `draw_triangles` is the opposite — it passes `u / tex_width`, already
> normalised. See `08-testing-and-debug.md` §5.z.

## What gets deleted from the port

| File | Why |
|---|---|
| `src/pc/gfx/gfx_sdl2.c`, `gfx_sdl.h` | host windowing |
| `src/pc/gfx/gfx_glx.c/.h` | X11 |
| `src/pc/gfx/gfx_dos_api.c/.h` | DOS/VGA/Allegro |
| `src/pc/gfx/gfx_opengl*.c`, `gfx_direct3d*` | no GPU backends |
| `src/pc/audio/audio_{pulse,alsa,sdl,sb16,wasapi}.c` | replaced by I2S |
| `src/pc/controller/controller_{sdl,xinput,wup,dos_keyboard}` | replaced |
| `lib/allegro`, `lib/osmesa`, `lib/dmesa`, `lib/glide3` | ~90 MB of dead weight |
| `src/pc/configfile.c` (partially) | stdio replaced by NVS/SD |

**Keep** `src/pc/gfx/gfx_pc.c`, `gfx_cc.c`, `mixer.c`,
`ultra_reimplementation.c` (rewrite its file I/O), and the entire
`src/game`, `src/engine`, `src/audio`, `actors`, `levels`, `bin`, `text`.

## Build system

Two options:

1. **PlatformIO + Arduino** (matches `tdeck-3d`) — fastest to get running,
   LovyanGFX comes free, `ESP32`-define quirks already understood.
2. **ESP-IDF + CMake** — more control over linker fragments, IRAM placement,
   and `esp_partition_mmap`, and no Arduino task-priority weirdness.

**Recommendation: start with PlatformIO/Arduino for the bring-up and the
benchmark harness (phases 0–2), then migrate to ESP-IDF once the rasteriser
exists and you need precise IRAM/linker control (phase 3+).** Moving is mostly
mechanical; the platform layer is isolated for exactly this reason.

The sm64 code builds with a plain GNU Makefile that compiles a list of `.c`
files. Two integration choices:

- **(a) Port the Makefile** to emit `.o` files with the Xtensa compiler, then
  link with the IDF/Arduino build. Keeps upstream's file list authoritative.
- **(b) Generate a CMake source list** from the Makefile once and commit it.

Recommendation: **(a)**, driven by a small `CMakeLists.txt` that shells out to
`make -f Makefile.objects` (a stripped variant that only compiles and archives,
no MIPS linker script, no ROM generation) and links the resulting
`libsm64.a`. Regenerating on upstream rebase stays easy. Note the existing
`Makefile` already has exactly this shape for non-N64 targets: `TARGET_N64=0`
plus a `PLATFORM_CFLAGS`/`PLATFORM_LDFLAGS` pair, which is the hook to use.

Watch out for the asset pipeline: `extract_assets.py` needs the base ROM and
runs at build time, and the generated `.inc.c` files are enormous. Run it
**once**, keep the generated assets out of the source tree (they are ignored
and recreated with `tools/gen_assets.sh` from the user-provided ROM), build the
separate `assets` partition image from them (see `05-memory-and-flash.md`), and
never regenerate during the device build.
