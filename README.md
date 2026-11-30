# SM64 on ESP32-S3 (N16R8) — engineering plan

A working roadmap for porting the Super Mario 64 decompilation to a
LilyGo T-Deck (ESP32-S3FN16R8, dual-core LX7 @ 240 MHz, 16 MB flash,
8 MB PSRAM, 320×240 ST7789).

This folder is the plan, not the code. It is derived from the feasibility
evaluation in `~/docs/sm64_esp32s3_feasibility.md`, which contains the raw
measurements. Read that first if you want the evidence; read this if you want
to build the thing.

## Verdict, up front

| | |
|---|---|
| **Target** | 160×120 to 240×180, 20–40 fps, with audio. 320×240 possible but tight. |
| **Approach** | Reuse sm64-port's engine + `gfx_pc.c` display-list interpreter. **Replace** `gfx_soft.c` with a fixed-point, IRAM-resident rasteriser. |
| **Not viable** | Recompiling `gfx_soft.c` unchanged and expecting 30 fps. It will run at ~6 fps. |
| **Effort** | ~2.5–4 months of solo part-time to a playable port; ~6–10 weeks to a "it renders and you can walk around" demo. |
| **Biggest risks** | Per-pixel cost in the software rasteriser; audio synthesis cost; internal SRAM budget. |

Everything below is written so that you can stop at any phase and still have
something that boots and does something.

## Where it actually is (2026-11-30)

Phases 0 and 1 are done; phase 2 was replaced by measuring the real rasteriser.

```
                        engine only     + software rasteriser
bare ESP32-S3 N16R8     9.17 ms/frame   320x240 101.0 ms/frame   9.8 fps
T-Deck, with the panel  -               320x240  64.3 ms/frame  15.6 fps
                                        240x180  44.4 ms/frame  22.5 fps
                                        160x120  29.5 ms/frame  33.9 fps
```

The engine boots both on the emulator and on the board, the DOS port's
software rasteriser (`gfx_soft.c`, float, unmodified algorithm) draws the
game, and on the T-Deck the frame reaches the ST7789 over SPI. The
first panel measurement was **6.9 fps** at 320x240. Tier 1 (per-fragment
reciprocal instead of a float divide, colour tables as arithmetic, async
double-buffered scanout on core 0, SPI at 80 MHz) brought that to 9.7 fps;
tier 2 item 5 (RGB565 framebuffer pushed straight from the rasteriser) to
10.9; and item 6 (the scanline loop instantiated per combiner and plotter, with
the texture sampler inlined too, so no per-fragment indirect calls are left) to
**15.6 fps** with a bit-identical image. The measured budget is now **39.3 ms
raster + 10.3 ms of PSRAM streaming for the clear and sky fill**, with the
15.5 ms SPI transfer entirely hidden on core 0 and no conversion pass at all.
Details and the A/Bs in [`bench/RESULTS.md`](bench/RESULTS.md), and
[`optimization_plan.md`](optimization_plan.md) has what is left: the
rasteriser is still 61 % of the frame, at 106 cycles/fragment, so fixed point
is next.

Bob-omb Battlefield is now the reference for level work, because
`-DSM64_BOOT_LEVEL` boots straight into it. There item 6 gives 196.0 ms raster
per frame (from 240.5 ms generic, checksum unchanged), and inlining the last
per-fragment call — the texture sampler — takes it to **170.3 ms raster /
213.4 ms engine**, 185 cycles/fragment. BOB is 93 % textured fragments against
the title screen's 22 %, which is why the sampler mattered there.

The emulator doc now also has board-measured SPI numbers: the transfer is
98 % of the bus's wire time, so scanout cost is set by pixels × 16 / clock and
nothing else. That is the one hardware figure the emulator gets about right.

Input is in as of the same day: the T-Deck keyboard (I²C) drives the buttons
and a WASD stick, and the trackball drives the camera's C buttons. It costs
**0.5 ms of a 90.8 ms frame** and leaves the reference checksum untouched
(`04-platform-spec.md` §2, `bench/RESULTS.md`). That makes the game playable
past the attract mode, which is what the next round of testing needs.

Saves now persist in NVS, and a blank device is seeded with a minimal save
file A. That skips the intro cutscene through the game's own logic — it plays
the intro only when file A does not exist — so the decompilation is still
untouched (`00-decisions.md` D15, `08-testing-and-debug.md` §5.ab).

## The ESP32 emulator, briefly

`esp-emu` (`~/esp-emulator`, Espressif's own) boots this firmware unmodified
and is a genuine development accelerator: PNG frames out of an ST7789 stream,
WAV audio out of I2S, working GDB on both cores, symbolised crash backtraces,
deterministic runs, and save-state across reboots.

Two caveats, both measured here. Its frame capture needs the driver's chip
select to be a real controller CS; LovyanGFX drives it as a plain GPIO, so this
project gets no PNGs from it (use the UART frame dump in
`08-testing-and-debug.md` §5.x instead). And the emulator's push times are only
usable as a rough budget (~20 %).

It is **not** a performance model, and the failure is selective rather than
obvious: it gets every cost *direction* right but every *magnitude* wrong (a
float divide is 36 cycles here against a real ~255), PSRAM is exactly as fast as
internal SRAM, and the two cores run in series rather than in parallel. Each of
those is precisely an assumption the renderer design depends on.

So: develop phases 4, 5a and 6 in it, use it for every correctness check and
the determinism test, and **never take a performance number from it** —
especially not the phase 2 gate. Details and measurements in
[`09-emulator.md`](09-emulator.md). One exception now measured on the board:
SPI scanout is within ~20 % of real (the hardware is wire-bound at
`pixels × 16 / clock`), so the emulator's push times are usable as a rough
budget — everything compute-bound is not.

## Documents

| File | What it covers |
|---|---|
| [`01-architecture.md`](01-architecture.md) | System design: cores, tasks, data flow, module boundaries |
| [`02-roadmap.md`](02-roadmap.md) | Phase-by-phase plan with gates and deliverables |
| [`03-renderer-spec.md`](03-renderer-spec.md) | **The main event.** Fixed-point rasteriser design |
| [`04-platform-spec.md`](04-platform-spec.md) | Display, input, audio, storage, config |
| [`05-memory-and-flash.md`](05-memory-and-flash.md) | Budgets, linker placement, partition table |
| [`06-benchmarks.md`](06-benchmarks.md) | Go/no-go experiments and the on-device perf harness |
| [`07-risk-register.md`](07-risk-register.md) | Every known hazard, with mitigation and trigger |
| [`08-testing-and-debug.md`](08-testing-and-debug.md) | Correctness testing, reference captures, debugging tooling |
| [`09-emulator.md`](09-emulator.md) | Using esp-emu for development (and what it cannot measure) |
| [`bench/RESULTS.md`](bench/RESULTS.md) | Every measured number, with the build and scene that produced it |

## Build and flash

```
pio run -e tdeck-soft             # T-Deck + software rasteriser + panel, 320x240
pio run -e tdeck-soft-run         #   ... no frame limit: play until reset
pio run -e tdeck-soft-240         #   ... 240x180
pio run -e tdeck-soft-160         #   ... 160x120 (corner of the panel)
pio run -e tdeck-soft-160x2       #   ... 160x120 nearest-neighbour 2x, full panel
pio run -e tdeck-soft-dump        #   ... plus a full-frame hex dump for compare_frames.py
pio run -e tdeck                 # same board, dummy renderer (no pixels)

pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
```

Each measuring env runs 30 frames, prints its timing breakdown over UART at
115200 and ends with `[sm64] PHASE1 DONE`. `tdeck-soft-run` is the exception:
it never stops, prints one progress line every 30 frames, and exists for
actually playing — the 30-frame window only covers the castle-grounds attract
mode, and the title screen is 2–3× more expensive
(`bench/RESULTS.md`). The `T-Deck` board manifest is not part of the espressif32
platform, so `boards/T-Deck.json` is a copy of LilyGo's (copied from
`~/docs/T-deck/boards/`).

The A/B envs (float divide, 40 MHz SPI, ARGB8888 framebuffer, staging copy) and
the bare-ESP32-S3 `devkit*` envs have been removed now that their measurements
are recorded; the `-DESP_*` switches behind them are still in the sources, so
any comparison can be recreated by adding one `-D` to a temporary env. The
emulator profile is commented out at the bottom of `platformio.ini`.


## Measured facts this plan rests on

These were measured, not estimated (details in the feasibility doc):

- **99 of 100** core engine/audio/renderer source files compile clean for
  Xtensa with PlatformIO's ESP32-S3 GCC 14.2 toolchain, unmodified except for
  `gfx_sdl2.c` (host windowing, which gets replaced anyway).
- Engine code size on Xtensa: **≈688 KB `.text`**, 51 KB `.data`,
  1.67 MB `.bss` — before asset data.
- The renderer is **~96 %** of frame cost. Game logic + audio mixing is
  ~0.5 M x86 instructions/frame; the rasteriser is ~14 M.
- SM64 renders **400–1 600 triangles and ~107 k fragments per frame** at
  320×240, with **~1.35× overdraw**.
- That is almost exactly your car demo's workload (**1 622 triangles**), which
  you already run at **53.8 ms / 16.9 fps** on this board.
- Per-fragment cost of the DOS port's rasteriser: **~130 x86 instructions**.
- Texture cache in use: **114–196 KB** — small enough to manage.
- The 197 KB of lookup tables in `gfx_soft.c` will not fit in internal SRAM
  alongside the framebuffer.

## What you already have that makes this tractable

From `~/tdeck-3d/firmware`:

- A working **dual-core banded rasteriser** (`RasterWorker.hpp` +
  `Jet/src/Renderer.cpp::rasterizeBand`) with an adaptive split controller.
- A working **async SPI scanout** path (render to internal RAM → memcpy to
  PSRAM staging → DMA from a helper task), which hides the 15–16 ms push.
- Measured **float-divide, memcpy, PSRAM, and SPI** costs.
- Working **keyboard (I2C 0x55) and trackball** polling.
- Working **LovyanGFX** panel setup and a fixed-point 3D pipeline.

The plan deliberately reuses all of it.

## One-paragraph summary of the strategy

Keep SM64's game code, level scripts, behaviours, collision, audio and the
`gfx_pc.c` display-list interpreter exactly as they are — they already compile
and they are cheap. Throw away every host-specific file (`gfx_sdl2.c`,
`gfx_glx.c`, `gfx_dos_api.c`, `audio_pulse/alsa/sdl/sb16`, `configfile.c`'s
stdio, `ultra_reimplementation.c`'s fopen). Write one new platform layer
(display/input/audio/storage as ESP-IDF) and one new rasteriser that takes the
same `GfxRenderingAPI` interface, so nothing above it changes. Convert the
per-pixel path to Q16.16 fixed point, hoist the perspective divide out of the
pixel loop, put the hot loop in IRAM, output RGB565, and split the frame into
two horizontal bands across the two cores. Then turn the resolution down until
it is fast enough.
