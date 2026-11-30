
# 02 — Roadmap

Nine phases. Each has a **gate**: a concrete, measurable exit criterion. Do not
start phase N+1 until phase N's gate passes. Phases 0–2 are cheap and de-risk
everything; phase 3 is where the schedule lives.

Effort estimates assume one person, part-time, already familiar with the sm64
port, Jet, and this board (i.e. you).

---

## Phase 0 — Environment and baseline build  ·  ~2 days

**Goal:** prove the toolchain pipeline end-to-end on the host before touching
the device.

Tasks:

1. Clone `n64decomp/sm64` (or keep your `sm64-port` fork) as a submodule at
   `src/sm64`. Note the DOS port is a fork of the PC port; the PC port's
   `gfx_pc.c` is the thing you want, and it is less tangled than the DOS one.
   **Use the PC port, not the DOS port, as the base** — the DOS layer adds
   Allegro/DJGPP baggage with no benefit.
2. Build the PC port natively with `ENABLE_SOFTRAST=1` on Linux. Record the
   exact command line (the one used for the feasibility study needed four small
   shims for modern glibc/SDL3: an `rsqrtf` rename collision, a stub
   `audio_pulse`, and forcing the SDL2 window backend to compile).
3. Commit a `tools/hostbuild/` script reproducing that build.
4. Get assets extracted from a `baserom.us.z64` and confirm the softrast binary
   renders.

**Gate:** `make host` on a clean checkout produces a binary that shows the
title screen. Asset extraction is scripted and reproducible.

---

## Phase 1 — Cross-compile the engine for Xtensa  ·  ~3 days

**Goal:** prove the whole game compiles for the target with no source edits
beyond a new platform directory.

Tasks:

1. Set up `platformio.ini` with `board_build.mcu = esp32s3`,
   `memory_type = qio_opi`, `-Ofast -mlongcalls`, `-DNO_SEGMENTED_MEMORY`,
   `-DF3DEX_GBI_2E`, `-DTARGET_ESP32`.
2. Port the Makefile to emit Xtensa objects (option (a) in
   `01-architecture.md`). Expect to fight: assembler `.s` files (there are none
   in non-N64 builds — good), the `armips` tool dependency (only needed for N64
   RSP microcode; skip it), and `textconv`/`n64graphics` (host tools, run once).
3. Stub out the platform layer with empty implementations so it links.
4. Confirm **link** succeeds and record the section sizes.

**Gate:** `xtensa-esp32s3-elf-size` reports a linked `libsm64.a` with
`.text < 900 KB` and no undefined symbols other than the platform stubs. The
feasibility study measured 688 KB for the core, so anything far above that
means something is being pulled in that shouldn't be (usually the
OpenGL/DOS backends still being in the source list).

**Status — passed 2026-11-29 (measured).** Links and boots; runs the intro
level script. `.flash.text` 782,048 B (764 KB, gate was < 900 KB), no undefined
symbols, static DRAM 278,812 B of 327,680 (85.1%), `.psram_bss` 3.34 MiB.
Firmware is 9.92 MB, 78.8% of the 12 MiB app partition — almost all of it
`.flash.rodata` (8.56 MiB) because assets are linked directly. The engine ran
60 frames on `esp-emu` (350 draw calls, 48,386 triangles, bit-identical across
three runs); that fps figure is **not** a performance number. It was then
flashed to a bare ESP32-S3 N16R8 and ran the same 60 frames with an identical
triangle count, at **9.17 ms/frame of engine time** (wall 10.0 ms because of the
10 ms tick delay). Sizes and both runs in `bench/RESULTS.md`.

Two things phase 1 taught us, both now carried into later phases:

1. `.psram_bss` is laid out inside the address range IDF registers as the
   PSRAM heap (the heap starts right after the flash-rodata reservation, and so
   does our section). The platform layer now claims the region from the heap at
   boot — see `05-memory-and-flash.md` §4.1. Without it the first
   `heap_caps_malloc(MALLOC_CAP_SPIRAM)` hands out memory inside
   `gFrameBuffers` and the engine corrupts itself.
2. 8.56 MiB of linked assets push the PSRAM mapping base to `0x3c960000` and
   leave only 4.7 MB of heap. This is the argument for §3.2's asset partition,
   not just an OTA nicety.

**Expected friction:** `sscanf`/`printf` bloat in `newlib` (link with
`-Wl,--gc-sections`, and prefer `esp_rom_printf` in the platform layer);
`double` creeping in via literals; `-mlongcalls` needed for the large address
space. (Measured: `Serial.printf` deadlocks against its own mutex once the
frame loop owns the CPU, and `ets_printf` has no `%f` — log integers.)

---

## Phase 2 — The go/no-go benchmark  ·  ~3 days  ← **most important phase**

> **Skipped by decision, 2026-11-29.** The synthetic Jet scene was not built;
> the DOS port's real software rasteriser was run on the board instead
> (`bench/RESULTS.md`, `src/softrast/`). Measured on the intro castle grounds,
> 780 triangles/frame, float maths, single core, no optimisations:
>
> ```
> 320x240   101.0 ms/frame   74.5 ms raster    9.8 fps
> 240x180    64.8 ms/frame   44.1 ms raster   15.2 fps
> 160x120    38.2 ms/frame   21.8 ms raster   25.6 fps
> ```
>
> This replaces the synthetic gate with a real one. To reach 30 fps it needs
> ~1.2x at 160x120 (already 25.6), ~2x at 240x180 and ~3x at 320x240; fixed
> point and the second core are the planned levers and are not in these
> numbers. Two things to keep in view: the rasteriser is fill-bound (time
> tracks pixels), and the non-raster path is 26.5 ms/frame at 320x240 — 17 ms
> more than the dummy renderer — so optimising only the pixel loop caps out at
> ~38 fps there. The gate below is kept for reference.
>
> **End-to-end on the T-Deck (2026-11-29).** With the ST7789 push included at
> 320x240 and 40 MHz SPI, the same scene is 143.4 ms/frame (6.92 fps):
> 75.6 ms raster + 41.4 ms display (10.1 convert + 31.3 SPI) + 26.4 ms engine.
> The SPI transfer is 98 % of its theoretical wire time, and it was blocking.
> 80 MHz halves the transfer (128.2 ms, 7.74 fps) but is above the panel's
> spec; confirmed visually clean, and now the default.
>
> **Tier 1 (2026-11-29).** The four cheap items from
> `optimization_plan.md` are in and measured, each with a board A/B:
> per-fragment `recip0.s` reciprocal (raster 75.9 → 65.2 ms), colour LUTs
> replaced by exact 8-bit multiply (no time, but −192 KB `.psram_bss`), async
> double-buffered scanout on core 0 (push no longer in the frame), and 80 MHz
> SPI. Net **143.4 → 102.0 ms/frame at 320x240 (9.71 fps)**, 240x180 65.0 ms
> (15.2 fps), 160x120 38.1 ms (25.6 fps). A DMA depth clear was measured and
> rejected: GDMA copies are 39.5 MB/s against 34.9 for CPU stores and there is
> no memset form, so it is 2× the traffic for 14 % more bandwidth.
>
> New measured load, which is what the next tier has to move: 88,796
> fragments tested / 69,642 passing per frame (1.28× overdraw), 19,934 texels,
> 780 triangles — **179 cycles per fragment tested, 228 per shaded fragment**.
> 21.4 ms/frame of the 320x240 budget is PSRAM streaming for the depth clear
> and sky fill at the measured 34.9 MB/s. Details in `bench/RESULTS.md`.
>
> **Tier 2 started (2026-11-29).** RGB565 end to end: the framebuffer is in the
> panel's own format and is pushed straight from the rasteriser, with no
> conversion pass and no staging copy. **320x240 102.0 → 90.6 ms (10.9 fps)**,
> 240x180 65.0 → 59.0 (16.7), 160x120 38.1 → 35.6 (27.3). Output is
> pixel-identical to the old path (0/76,800 pixels differ), and 300 KB of PSRAM
> staging is gone. The rasteriser is now 73 % of the frame at 320x240.
>

**Goal:** answer "is this worth the next three months?" with a number from the
real silicon, not a model.

> **This phase cannot be done in `esp-emu`.** The emulator models a float
> divide as ~36 cycles against a real ~255, charges integer divide 3 cycles
> against a real 4–8, models PSRAM as fast as internal SRAM, and runs the two
> cores in series. It gets every *direction* right and every *magnitude*
> wrong, which is worse than useless for a go/no-go decision. A fixed-point
> rewrite would appear to gain far less than it does, and the dual-core band
> split would appear to *cost* 2×. Use the board. See
> [`09-emulator.md`](09-emulator.md) §3.

Do **not** port the renderer first. Build a synthetic scene in the existing Jet
`RasterWorker` that matches SM64's measured load, and measure it.

> **Measured baseline (2026-11-29, board).** With a dummy renderer that draws
> nothing, the engine costs **9.17 ms/frame** (60 frames, 3 identical runs) —
> game logic, display-list interpretation, vertex transform and audio synthesis.
> That is already 28 % of a 33 ms budget before a single pixel is shaded, and it
> is well above the feasibility study's ~0.5 M instr/frame estimate for logic +
> audio. Treat 9.17 ms as a fixed cost the phase-2 scene must be added to, and
> keep the tick-delay caveat in mind: the phase-1 wall time (10.0 ms/frame) is
> dominated by `vTaskDelay(1)`, so the benchmark must time the rasteriser itself,
> not the frame loop. Numbers in `bench/RESULTS.md`.

Tasks (detailed in `06-benchmarks.md`):

1. Build a test scene: **800 triangles, ~107 000 visible fragments, 1.35×
   overdraw, textured, perspective-correct, z-buffered, ~15 % alpha-blended**,
   at each of 320×240, 240×180, 160×120.
2. Make a variant with (a) float maths and (b) Q16.16 fixed point.
3. Measure: total frame time, per-band time, IRAM vs flash placement.
4. Measure audio: run `create_next_audio_buffer` for 544 samples on core 0 and
   time it.

**Gate:**

| Measured frame time @ 320×240, fixed point, dual core | Decision |
|---|---|
| ≤ 33 ms | Target full resolution. Ship 320×240. |
| 33–70 ms | Target 240×180 (upscale to panel). |
| 70–120 ms | Target 160×120. Accept 20–30 fps. |
| > 120 ms | Stop. Either a fundamentally different renderer (tile-based, heavily specialised) or a different device. |

Also gate on audio: if synthesis for one frame exceeds ~8 ms on one core,
schedule audio as a separate work package and be prepared to ship silent first.

**This phase is the go/no-go. Write the decision down in this file before
proceeding.** Fill in:

```
Phase 2 result:  ____ ms @ 320x240 (fixed point, 2 cores)
                 ____ ms @ 240x180
                 ____ ms @ 160x120
Audio:           ____ ms/frame for 2x544 samples
Chosen target:   ____ x ____  /  ____ fps
Date / commit:   ____
```

---

## Phase 3 — The rasteriser  ·  ~4–6 weeks  ← **the project**

This is the bulk. Spec in `03-renderer-spec.md`; summary:

> **Week 1 is already done (2026-11-29).** `gfx_soft.c` is ported and drawing
> real geometry on the board, and its cost is measured
> (`bench/RESULTS.md`). What it also showed is that the frame budget is no
> longer rasteriser-only: at 320x240 with the panel, 41.4 ms of the 143 ms is
> display (10.1 conversion + 31.3 SPI) and 26.4 ms is engine. Even an infinitely
> fast rasteriser would only reach ~14 fps at 320x240 with the current
> synchronous scanout and 8-bit-per-channel framebuffer, so the week-2 items
> below (RGB565 output) and phase 4 (async scanout) are on the critical path,
> not after it.

1. **Week 1 — bring-up.** Implement `GfxRenderingAPI` with a correct,
   slow, float version (essentially `gfx_soft.c` ported and fixing the LUT
   memory problem). Get the title screen and the first level rendering on the
   panel. *Correctness before speed.*
2. **Week 2 — pipeline conversion.** Convert vertex output to Q16.16 at
   triangle setup. Hoist `1/w` to per-triangle (`recip0.s`). Output RGB565
   instead of RGBA8888. This alone should be most of the speed win.
3. **Week 3 — specialisation.** The profile says two combiners are ~26 % of
   raster time. Generate specialised scanline functions for the top 6–8
   `shader_id`s and dispatch once per triangle instead of per pixel. Replace
   the per-pixel function pointer with a compile-time-specialised template
   (in C: macro-generated variants).

> **Week 2 done 2026-11-29** (RGB565 + reciprocal, `bench/RESULTS.md`):
> 143.4 → 90.6 ms at 320x240. **Week 3 done 2026-11-29**: the scanline loop is
> instantiated per (property count, combiner, plotter) triple — 36 variants from
> a measured census, selected once per draw call — and 90.6 → **66.7 ms**
> at 320x240 (raster 66.5 → 41.7 ms, −37 %), bit-identical image. The estimate
> in this bullet ("two combiners, ~26 % of raster") was low: the two hot
> combiners were **98 %** of fragments, and removing their indirect calls plus
> the float register spills around them took a third of the raster. The `Week 2`
> note above that says "most of the speed win" is still not reached — fixed
> point is next.
>
> Not done in week 3, and moved to week 4: the texture sampler is still an
> indirect call per textured fragment (22 % of fragments).
>
> **Sampler done 2026-11-30**, measured in BOB after the direct-boot flag made
> a real level cheap to run: BOB is 93 % textured fragments, item 6 gives
> 240.5 → 196.0 ms raster there, and inlining the sampler (coordinate scale,
> wrap switch, texel load) takes it to **170.3 ms** (−13 %, 213 → 185
> cycles/fragment), same checksum. `bench/RESULTS.md` and
> `08-testing-and-debug.md` §5.ac.
>
> **Before fixed point, the 170 ms was split by measurement** (`bench/RESULTS.md`,
> same date): 71.8 ms interpolation + combiner + z-test, 56.2 ms texture (of
> which the texel load is only 9.5 ms), 47.3 ms framebuffer read-modify-write.
> Fixed point can address 69 % of it, so it stays next, but its floor is ≈57 ms
> raster — the pixel store has to be its own item. A 16-bit texel cache is not:
> the load is 5.6 % of the frame.
4. **Week 4 — memory and cores.** `IRAM_ATTR` on the inner loops; move
   texcache to PSRAM with a hot-texture window in internal RAM; implement the
   dual-core band split with the adaptive controller.
5. **Week 5–6 — correctness pass.** Near-plane clipping (the known slow path),
   decals, alpha edges, fog, the specific SM64 effects that break.

**Gate:** Bob-omb Battlefield runs at the phase-2 target frame rate, with the
HUD, Mario, textures and z-order correct when compared frame-by-frame against a
reference capture from the host build (see `08-testing-and-debug.md`).

---

## Phase 4 — Platform: display and input  ·  ~1 week

**Develop this in `esp-emu` first.** The display and input paths are not
performance-critical in a way the emulator distorts. The keyboard ACKs with
`--i2c-dev 0:0x55` and the `press` device scripts button edges, and crashes
come back symbolised. Only the final frame-rate check needs the board. See
[`09-emulator.md`](09-emulator.md) §2.4.

One caveat measured 2026-11-29: the emulator's `lcd-view` PNG capture only
works when the driver's chip select is a real controller CS. LovyanGFX drives
it as a plain GPIO, so this project gets no PNGs — use the UART `[frame]` dump
instead (`08-testing-and-debug.md` §5.x).

Mostly copy-paste from `tdeck-3d/firmware`.

> **Measured (2026-11-29), and since done.** `src/platform/esp_display.cpp`
> drives the panel (LovyanGFX, ST7789, SPI2) and now does everything this phase
> asked for: the scanout is asynchronous on core 0 (the push no longer appears
> in the frame, hand-off 11 µs), the rasteriser writes RGB565, and there is **no
> conversion pass and no staging buffer** — the push task DMAs the framebuffer
> directly. At 320x240 the transfer is 15.5 ms at 80 MHz, entirely hidden. See
> `bench/RESULTS.md`. What remains for this phase is input, audio and storage.
> Scaling 240x180 up to 320x240 does **not** reduce the SPI cost: the panel's
> 76,800 pixels are what the bus has to carry, whatever the render resolution.

1. `display.cpp`: LovyanGFX panel init, framebuffer in internal RAM, PSRAM
   staging, async scanout task. Handle the resolution change: the renderer
   writes a small framebuffer (e.g. 240×180) which the scanout path **scales**
   to 320×240. Nearest-neighbour by integer row/column replication is cheapest
   (240→320 is not integer; use 160×120→320×240 with 2× or implement a
   fixed-point bilinear only if it fits).
2. `input.cpp`: keyboard I2C slave at 0x55, trackball on the 4 GPIOs, both
   polled from a task at ≫ frame rate (your notes: slow polling
   drops trackball pulses). Map to `OSContPad`: trackball → `stick_x/stick_y`,
   keys → A/B/Z/C/Start.

> **Done 2026-11-29, with the mapping inverted.** `src/platform/esp_input.c`
> polls the keyboard over I²C (raw matrix mode — the default key mode is
> edge-triggered and useless for held buttons) and counts trackball pulses in
> GPIO interrupts. Keyboard drives buttons **and** the WASD stick; the
> trackball drives the **C buttons**, because a trackball is an impulse device
> and SM64's camera is built around discrete C-button steps while movement
> wants sustained deflection. Costs 0.5 ms of a 90.8 ms frame. Details,
> the keymap table, and the on-hardware key-by-key verification are in
> `04-platform-spec.md` §2 and `bench/RESULTS.md`.
3. Implement `GfxWindowManagerAPI`: `main_loop` runs the game iteration;
   `swap_buffers_begin` hands the framebuffer to the scanout task;
   `get_time` returns `esp_timer_get_time()/1e6`.

**Gate:** a static test pattern and a moving quad render at full frame rate
with input responsive; keyboard and trackball both reach the game.

> **Met 2026-11-29 for input.** All eleven key bindings and all four trackball
> directions were confirmed on the board, key by key, with `-DESP_INPUT_TRACE`.
> The stick follows WASD, A/B/Z/Start/L/R follow their keys, and rolling the
> trackball moves the camera. What is *not* yet met for this phase: audio.

---

## Phase 5 — Platform: audio  ·  ~1–2 weeks

**Develop the plumbing in `esp-emu`, measure the cost on the board.** I2S
output is captured to a WAV with `--i2s-wav out.wav`, so rate, channels,
amplitude and an audible tone can all be verified on the host — the audio path
can be built and listened to before it ever runs on hardware. What the emulator
cannot answer is whether synthesis fits the frame budget, because it charges
every instruction the same. Step 3 needs silicon; step 1 does not.

1. `audio.cpp`: I2S output on DOUT=6/BCK=7/WS=5, 32 kHz or 22.05 kHz stereo
   s16, DMA ring of 4–8 buffers.
2. Implement `AudioAPI` over that ring.
3. Verify `create_next_audio_buffer` cost on-device (phase 2 measured it).
4. If too slow: profile `synthesis.c` → `resample.c` → `seqplayer.c`; apply
   `esp-dsp` for the FIR/resample inner loops; consider disabling reverb
   (biggest single cost, smallest perceptual loss at these speaker sizes);
   consider 22.05 kHz output.

**Gate:** music and SFX play without dropouts during a full frame-rate
render. If the gate fails after tuning, ship with `enable_sound=false` and
leave this as a stretch goal — the game is fully playable silent.

---

## Phase 6 — Platform: storage and config  ·  ~2 days

**Do this in `esp-emu`.** Custom partition tables, `esp_partition_mmap` and
LittleFS all work, and `--save-state` persists flash across runs — so a full
save → reboot → load cycle is testable without a board. Two gotchas found while
verifying: the LittleFS partition's subtype must be `littlefs` (not `spiffs`),
and Arduino's `LittleFS.begin(true)` looks for a partition labelled `spiffs`, so
call `LittleFS.begin(true, "/littlefs", 10, "littlefs")`.

1. Save file: current PC port uses `fopen("sm64_save_file.bin")` in
   `ultra_reimplementation.c`. Redirect to NVS (small) or the SD card (safer
   against flash wear; the save is rewritten often).
2. Config: replace `configfile.c`'s stdio with NVS-backed key/value or a file
   on SD. Keep the same option names so the host build's config file still
   works for reference.
3. Asset loading from the flash-mapped partition (`05-memory-and-flash.md`).

> **Item 1 done 2026-11-29 (NVS).** `src/platform/esp_save.c` stores the
> 512-byte image as one NVS blob, so saves survive a reset. The "rewritten
> often" worry did not materialise: it is one blob written on a star or a door,
> not per frame. Two bugs found and fixed on the way: the old shim accepted only
> whole-image transfers (the game writes 56-byte blocks at 8-byte-unit
> addresses, so every save silently failed), and save blocks must be signed the
> way `save_file.c` signs them or they are erased at boot. The same file seeds
> save file A on a blank device, which is how the intro cutscene is skipped —
> see `00-decisions.md` D15 and `08-testing-and-debug.md` §5.ab. Items 2 (config)
> and 3 (assets from partition) remain.

**Gate:** saving/loading a file works across reboots; config persists;
assets load from the partition.

> Save half met 2026-11-29: verified across resets on the board (second boot
> logs `loaded ... from NVS`, not `planted fake file A`).

---

## Phase 7 — Integrate and tune  ·  ~2 weeks

1. Full game boot: intro → Peach letter → castle grounds → enter a course.
2. Profile **in-game** (not synthetic) with the harness. Expect surprises:
   - the near-plane clip path on ground planes (your notes: 95 ms/frame for a
     big floor quad; SM64 hits this constantly),
   - texture cache thrash between large level textures,
   - alpha-heavy effects (water, shadows, particles, the HUD).
3. Apply the overdraw and culling wins your car work already identified:
   hidden-face culling gave <0.5 % there, but SM64 has far more geometry — it
   may matter more. Measure, don't assume.
4. Frameskip: the port already has `configFrameskip`; on this hardware **skip
   the render, never the logic**, so physics stays 30 Hz.

**Gate:** a complete course (Bob-omb Battlefield) is playable start to finish
at the target frame rate, with sound, saving, and no visual regressions versus
reference captures.

---

## Phase 8 — Breadth and polish  ·  ~2–4 weeks

1. **Memory pressure per level.** Each level loads different segments; the
   biggest (Rainbow Ride, Bowser stages, TTC) will stress the pool. Verify no
   level OOMs. This is where the 8 MB PSRAM gets tight.
2. Menu, file select, star select, pause screen, dialog, the Goddard intro
   (the intro is a separate miniature renderer — consider skipping it).
3. Camera/C-button comfort with a keyboard; stick deadzone tuning.
4. Optional: 3D on/off; widescreen off (save cycles); `draw_sky=false` off
   (the sky is a big fill cost — measure; the DOS port recommends disabling it).
5. Remaining levels; the ones with unusual rendering (RR's carpets, the
   mirror room, Bowser's lava).

**Gate:** the majority of levels run; documented list of known-broken content.

---

## Phase 9 — Ship  ·  ~3 days

- Firmware binary + flashing instructions + partition table.
- A `README` documenting the built-in limitations (resolution, fps, no wifi).
- Optional: release the platform layer and rasteriser as a patch series
  against upstream so it doesn't rot.

---

## Schedule summary

Phases 0–2 are serial and cheap. Phase 2 needs the board. **Phases 4, 5a and 6
(display/input, audio plumbing, storage) can be developed in `esp-emu` and
therefore overlap phase 3** — they do not depend on the rasteriser existing,
and they are the fiddliest, least rewarding work on real hardware.

| Phase | Effort | Cumulative (part-time) |
|---|---|---|
| 0 Environment | 2 d | 2 d |
| 1 Cross-compile | 3 d | 1 wk |
| 2 **Benchmark / go-no-go** (board only) | 3 d | 1.5 wk |
| 3 **Rasteriser** | 4–6 wk | 6–8 wk |
| 4 Display + input (emulator-first) | 1 wk | 7–9 wk |
| 5 Audio (plumbing emulator-first) | 1–2 wk | 8–11 wk |
| 6 Storage/config (emulator-first) | 2 d | 8.5–11.5 wk |
| 7 Integrate + tune | 2 wk | 10.5–13.5 wk |
| 8 Breadth + polish | 2–4 wk | 12.5–17.5 wk |
| 9 Ship | 3 d | 13–18 wk |

≈ **3–4 months** to a solid port, with a credible **6–10 week** "renders and
plays one level" milestone at the end of phase 7.

## Things to do early because they're cheap and save pain

- Write the **host reference capture** tool in phase 0 (`08-testing-and-debug.md`).
  Without it, visual regressions are invisible.
- Decide the **target resolution in phase 2** and never revisit it. Resolution
  changes ripple through the scanout, HUD layout, and input mapping.
- Put `IRAM_ATTR` on the inner loop **before** optimising it. It changes the
  profile enough to redirect effort.
- Keep a running **per-level memory table** from phase 1 onwards. OOM in
  phase 8 is the classic way these ports overrun.
- **Stand up `esp-emu` in phase 0** and wire the PNG capture to the same frame
  the host reference tool dumps. It costs an afternoon and turns every later
  visual check from a flash-and-squint loop into a diff
  ([`09-emulator.md`](09-emulator.md)).
- Do not let the emulator's numbers leak into `bench/RESULTS.md`. It charges a
  wrong magnitudes and runs the cores in series; its timings are not
  just imprecise, they point the wrong way.
