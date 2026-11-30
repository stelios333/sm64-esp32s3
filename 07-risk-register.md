
# 07 — Risk register

Every risk with a **trigger** (how you know it happened) and a **mitigation**
(what you do). Ordered by expected impact.

Severity: 🔴 kills the project · 🟠 costs weeks · 🟡 costs days · 🟢 annoyance.

---

## R1 🔴 Software fill rate inadequate even after optimisation

**What:** Even a hand-written fixed-point rasteriser cannot hit 20 fps at any
usable resolution on 240 MHz × 2 with no GPU.

**Evidence for:** DOS port's renderer is ~130 x86 instr/fragment; your car demo
runs 1 622 textured z-buffered triangles at 16.9 fps. SM64 needs ~800 triangles
and ~1.35× overdraw at 320×240.

**Evidence against:** The DSi port does full-speed SM64 on **two 134 MHz ARM
cores with no 3D hardware**, at lower resolution. The S3 is 1.8× the clock with
a better FPU and 32/64-bit MACs. That is the strongest signal in favour.

**Trigger:** Phase 2 benchmark shows > 70 ms at 320×240 fixed point, *or*
phase 3's rewrite lands above 60 ms at 240×180.

**Mitigation, in order:**
1. Drop resolution (160×120 is 1/4 the fragments of 320×240).
2. Half-width / interlaced buffers (`HALF_WIDTH_BUFFERS`, `FIELD_BUFFERS` —
   Jet already supports both; your notes say they roughly halve raster cost).
3. Specialise more combiners; measure which remain.
4. If still failing: **stop and reassess**. A tile-based deferred renderer
   changes the cost model but is a 2× larger project.

**Probability:** Medium. **Impact:** Project-ending.

---

## R2 🔴 Audio synthesis far too expensive

**What:** `create_next_audio_buffer` takes > 15 ms/frame on one core, making
30 fps impossible with sound.

**Why plausible:** The N64 offloaded this to the RSP (a vector DSP). The
port's C implementation is written for a desktop. The S3 has no SIMD and a
scalar FPU.

**Trigger:** Phase 2 audio benchmark, or audible dropouts in phase 5.

**Mitigation:** disable reverb → 22 050 Hz → esp-dsp FIRs → reduce polyphony →
**ship silent** (`enable_sound=false`; the game is fully playable and the DOS
port already supports it). Silent is an acceptable shipped state, not a failure.

**Probability:** Medium. **Impact:** Loses audio, not the port.

---

## R3 🔴 Internal SRAM exhaustion

**What:** After the framebuffer, z-buffer, IRAM span code, task stacks and
driver buffers, there is not enough left for the renderer's scratch or the
game's small allocations to internal RAM.

**Why plausible:** 512 KB total, and the feasibility measurement found **197 KB
of LUTs** alone in `gfx_soft.c`. At 320×240, fb+z is 300 KB.

**Trigger:** `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` under 20 KB, or
allocation failures during level load.

**Mitigation (all mandatory, not optional):**
1. Delete the LUTs → arithmetic `mul8()`. **−197 KB. Done 2026-11-29.**
2. RGB565 framebuffer. **−150 KB at 320×240.** **Done 2026-11-29**, and it
   took the 300 KB of staging buffers with it — 600 KB freed in total.
3. Move game pool / audio heap / object pool to PSRAM.
4. WiFi + BT off.
5. Lower resolution.
6. Reduce `MAX_BUFFERED`.

**Probability:** High if you skip step 1. Low if you do it.
**Impact:** Blocks boot.

---

## R4 🟠 Near-plane clipping is the dominant cost

**What:** Your notes recorded: *"geometry crossing the camera near plane falls
into a very slow clip path. A large floor quad cost ~95 ms/frame."* In the car
demo the camera never intersects the floor. **In SM64 the camera is constantly
inside walls and above/below floors.**

**Trigger:** Bob-omb Battlefield's ground plane at low camera angles; any
level where the camera clips terrain (most of them).

**Mitigation:**
1. Profile it in **phase 3**, not phase 7 — it will reshape the renderer.
2. `gfx_pc.c` does manual clipping already (`GFX_MANUAL_CLIPPING`); check the
   slow path is the *fan generation*, not the clipping itself.
3. Pre-clip against the near plane in the rasteriser's setup with integer
   maths, avoiding the generic path.
4. Worst case: cull the offending large polygons and replace with a coarser
   near-plane-safe mesh (a content fix, but SM64 geometry is not yours to
   change — so this becomes "accept the cost", which makes it R1).

**Probability:** High. **Impact:** Weeks, possibly fatal. **This is the
second-largest unknown after R1.**

---

## R5 🟠 Texture cache misses dominate

**What:** With textures in PSRAM at 36–57 MB/s and random access per pixel,
each miss costs real time. SM64's levels use many distinct textures.

**Trigger:** Per-pixel cycle count far above the modelled 40–60 when the scene
has varied textures.

**Mitigation:**
1. Store texcache as **RGBA5551 (`uint16`)** — halves size and bandwidth.
2. **Hot-texture window** in internal RAM (the 4–8 most-used textures).
3. Increase texcache and prefetch on level load.
4. Measure: `06-benchmarks.md` includes the internal-vs-PSRAM sample pair.

**Probability:** Medium-high. **Impact:** Days–weeks.

---

## R6 🟠 Alpha-blended geometry breaks dual-core banding

**What:** A blended surface crossing the split line composites against
different backgrounds in each band → visible seam.

**Trigger:** Water, shadows, particles, the HUD crossing mid-screen.

**Mitigation:** draw blended geometry single-threaded after both bands finish
(preferred), or a two-pass opaque-then-blended schedule
(`03-renderer-spec.md` §7). The HUD is 2D and drawn last anyway.

**Probability:** Certain if unaddressed. **Impact:** Days. **Easy to fix, easy
to forget.**

---

## R7 🟡 Flash cache thrash on the asset partition

**What:** Level data in flash is read through a 32/64 KB cache; a level's
working set (collision, display lists, textures) exceeds it.

**Trigger:** Per-level frame rate varies wildly; hitching during movement.

**Mitigation:** prefetch hot level data to PSRAM on load; keep the biggest
read-often structures (collision) in RAM. SM64's segmentation already loads
level segments into the pool on transition — **that is the fix, and it is
already in the code**: verify `LOAD_MIO0` actually copies rather than
referencing flash.

**Probability:** Medium. **Impact:** Days.

---

## R8 🟡 The port's `NO_SEGMENTED_MEMORY` path differs from the PC port

**What:** `sm64-port` (DOS fork) and `n64decomp/sm64` differ in how level data
is referenced. The DOS fork has `NO_SEGMENTED_MEMORY` variants of the load
macros that store NULL and skip loading.

**Trigger:** Phase 1 — level data not found, or levels render black.

**Mitigation:** Start from the **PC port** (`sm64-port` without `TARGET_DOS`,
or upstream + the PC layer), where `NO_SEGMENTED_MEMORY` behaviour is
well-tested on Linux/Windows. Do not start from the DOS tree. Confirm by
running the host build first (phase 0).

**Probability:** Medium. **Impact:** Days, but could mislead you badly.

---

## R9 🟡 Xtensa compiler miscompiles something in the game logic

**What:** The engine was written for MIPS with IDO's quirks; the port already
deals with GCC, but Xtensa is a third target. Aliasing, alignment, `-ffast-math`
assumptions, and the `AVOID_UB` patches may not cover everything.

**Trigger:** Crashes, physics diverging from reference, save corruption.

**Mitigation:**
1. The port already builds with `NON_MATCHING=1 AVOID_UB` — keep those.
2. `-fno-strict-aliasing -fwrapv` as the PC build does.
3. Run the **determinism test** (`08-testing-and-debug.md` §3): same inputs
   should produce the same positions as the host build.
4. `-ffast-math` only on the renderer files, never on game logic.

**Probability:** Medium. **Impact:** Days–weeks, hard to debug.

---

## R10 🟢 Display scanout — mitigated and then closed

**What:** 31.3 ms/frame at 320×240 / 40 MHz and 16.1 ms at 80 MHz (measured,
`bench/RESULTS.md`). Both are ~98 % / 95 % of the SPI wire time, so this is the
bus, not the driver.

**Trigger (original):** the push blocked the frame; it no longer does.

**Mitigated 2026-11-29.** The scanout runs on a core-0 task over a double
buffered framebuffer. The push disappeared from the frame — the end-of-frame
hand-off measures **11 µs**. SPI runs at 80 MHz, confirmed artefact-free on
this panel. Frame time at 320×240 fell 143.4 → 102.0 ms from tier 1 alone.

Because the transfer is now hidden, **the SPI clock stopped being a lever**: the
same build at the in-spec 40 MHz measures 103.6 ms, 1.5 ms slower. 80 MHz is
kept as headroom for when the rasteriser gets faster, not for its own sake.

**Closed further by RGB565 (2026-11-29).** The contention this risk was watching
is gone with the traffic that caused it. Writing RGB565 from the rasteriser
deleted the conversion pass, and the staging copy that remained was then just
moving the bytes it was about to send, so the push task DMAs the framebuffer
itself. Depth clear + sky fill went **21.4 → 10.2 ms**, `conv` to 0, and the
frame to 90.6 ms. There is nothing left in the scanout to optimise.

**What to watch now:** the buffer is busy for the whole *transfer* instead of
just a copy, so the overlap window is narrower than it was. At 320×240 that is
15.5 ms of a **41.7 ms** raster after tier 2 item 6 (it was 15.5 of 66.1), and
at 160×120 4.3 ms of 13.4 ms. Both still comfortable, but the margin really is
shrinking now, at about the rate the plan predicted. If the raster ever drops
below the transfer time, the hand-off starts to block and the fix is a third
framebuffer (150 KB) or the dual-core band split, not another SPI clock change.
The fixed-point work (item 8) is the change most likely to cross that line at
320×240.

**Still true:** rendering at 240×180 does not help the SPI side unless the
scanout upscales, because the panel then still receives 76,800 pixels.

**Probability:** Low (was Medium). **Impact:** Days.

---

## R11 🟡 Trackball as an analog stick feels bad — resolved by not doing it

**What:** SM64's movement and camera need proportional input; a trackball gives
discrete flicks.

**Resolved (2026-11-29) by swapping the roles.** The original plan drove
`stick_x/stick_y` from the trackball. That is backwards: a trackball gives an
*impulse*, while SM64's movement wants a *sustained deflection* — you would
have to keep flicking to keep walking. The stick is now **WASD** (a digital
D-pad with proper diagonals) and the **trackball drives the C buttons**, where
the game already expects four discrete steps. Implementation and the measured
cost are in `04-platform-spec.md` §2.2–§2.5 and `bench/RESULTS.md`.

**What is still open:** the camera does not respond proportionally yet — one
pulse holds for a fixed `C_HOLD_FRAMES`. Scaling the hold with recent pulse
rate would make a gentle roll and a fast spin feel different, and it needs
play-testing rather than measurement.

**Probability:** Certain. **Impact:** 🟢 quality, not feasibility.

---

## R12 🟡 SD card / filesystem instability

**What:** If saves go to SD and the card is absent or slow, the game hangs or
loses saves.

**Mitigation:** LittleFS on flash partition (recommended), SD optional. Never
block the game loop on I/O; write saves from a low-priority task.

**Probability:** Low if LittleFS. **Impact:** Days.

---

## R13 🟢 Individual levels OOM

**What:** Rainbow Ride, TTC, Bowser stages load more segments than the pool
holds.

**Trigger:** Phase 8 per-level memory table shows free pool → 0.

**Mitigation:** the pool is PSRAM-backed with 3–5 MB headroom; if a level
overflows, increase the PSRAM pool, not the internal buffers. Keep the table.

**Probability:** Medium. **Impact:** Days.

---

## R14 🟢 Goddard intro is a second renderer

**What:** The intro (the Mario face) uses `src/goddard/`, a separate miniature
renderer with its own display lists.

**Mitigation:** It goes through the same `GfxRenderingAPI`, so it should just
work. If it does not, **skip it** — boot straight to the file select. Nobody
will mind.

**Probability:** Low. **Impact:** 🟢

> **It did not "just work" — but not for a renderer reason.** The first time the
> game was left free-running past frame ~900 (the castle-grounds attract mode),
> it crashed and reboot-looped on the title screen with
>
> ```
> Guru Meditation Error: Core 1 panic'ed (Cache error).
> Dbus write to cache rejected, error address: 0x3c799970
> ```
>
> The address is `sMtxParamType`, a 4-byte writable flag in `renderer.c` that
> `tools/sm64_ld.py` had moved into flash with the rest of Goddard's tables.
> Goddard is the only thing that writes it, and Goddard only runs in the intro,
> so the bug hid behind the 30-frame benchmark run for the whole of tier 1 and
> tier 2. Fixed by listing the three writable symbols in `WRITABLE_EXCEPTIONS`;
> details in `05-memory-and-flash.md` §4. Cost: 16 bytes of DRAM.
>
> The general lesson is in that section: **a store to flash-mapped rodata is a
> cache fault, so a misplaced variable is a delayed reboot loop, not silent
> corruption.** Any change to the move list needs the free-running env to be
> exercised past the title screen before it is called done.

---

## R15 🟠 Trusting the emulator's timings

**What:** A number measured in `esp-emu` is taken as a performance result and
used in a design decision. The emulator reproduces the *direction* of every
cost difference but not the *magnitude*: float divide ~36 cycles against a real
~255, integer divide 3 against 4–8, PSRAM reads identical to internal SRAM, and
the two harts executed in series.

**Why it is dangerous:** The errors are not random noise — they are biased
*against this project's core design*. The float÷255-to-recip÷5 rewrite is the
single largest win available (`03-renderer-spec.md` §4) and the emulator shows
it as a modest improvement; the internal-RAM texture window shows zero gain;
the dual-core band split shows a 2× *loss*. A team trusting those numbers would
under-invest in exactly the optimisations that decide the port.

**Trigger:** Any timing in `bench/RESULTS.md`, the phase-2 table, or a design
decision that was produced by `esp-emu` rather than the board.

**Mitigation:**
1. `09-emulator.md` §3 lists exactly what it cannot measure; keep it current
   per emulator release.
2. Phase 2 gate is board-only — written into `02-roadmap.md` and
   `06-benchmarks.md` at the point of use.
3. Use it for what it is good at: PNG frames, WAV audio, GDB, crash
   backtraces, determinism, capacity-will-it-fit, and save/persist tests.

**Probability:** High if unmanaged, because the emulator is *pleasant* to use
and gives plausible-looking numbers. **Impact:** Days to weeks of wrong
decisions; in the worst case, abandoning the port for a false reason.

---

## R16 🟡 Long runs are a different workload from the 30-frame benchmark

**What:** Every number in `bench/RESULTS.md` comes from 30 frames of the
castle-grounds attract mode, because that is what the timing harness runs. A
free run shows the frame cost *climbing and varying* well outside that window:
measured on the board with `-e tdeck-soft-run`, raster time went from ~66 ms at
frame 30 to 90–102 ms around frames 120–480, and 180–280 ms once the title
screen with the Mario head took over (frame ~930 onward). Engine time tracked it,
98 ms → 130–160 ms → 230–310 ms per frame. (Those were taken before tier 2 item
6; after it the same scenes measure ~42, ~74 and ~150–200 ms of raster. The
*shape* is unchanged — frame 30 is still the cheapest scene by roughly 2× —
which is the point of this risk.)

**Why it matters:** optimisation choices validated only against the first 30
frames are validated against the *cheapest* scene in the game. Ratio-based
arguments (e.g. "raster is 73 % of the frame") can shift when the Mario head and
title screen dominate, since those add Goddard work on top of the same
rasteriser. It does not invalidate tier 1/2 (the wins are in the rasteriser and
the scanout, which every scene pays for), but the 240×180 vs 320×240 decision
(D3) should be re-taken against a heavier scene than the attract mode.

**Mitigation:** `-e tdeck-soft-run` exists for exactly this: no frame limit,
progress lines every 30 frames. Re-take headline numbers on it when a decision
depends on the mix, and say which frame range produced them.

**Probability:** Certain (already measured). **Impact:** 🟡 Days, if a decision
is anchored to the wrong scene.

> **It is not only a cost problem: the 30-frame window hides whole code paths.**
> The window contains no `tex_rect` at all, so the entire 2D text path (title
> screen, HUD, pause menu, dialogue boxes) is untested by every benchmark run.
> Two bugs in `G_TEXRECT` decoding lived there — a 3-word GBI read out of the
> wrong words, and texel units passed to a sampler that wants normalised ones —
> and together they drew "PRESS START" as a striped bar down the left edge.
> Neither crashed, so both survived the crash fix above.
>
> The free run only catches the crash class. For the image class, dump a frame
> with `-e tdeck-soft-dump` at a frame count that reaches the screen you care
> about and look at it (`08-testing-and-debug.md` §5.x, §5.z). Text has no
> automated test and is not in the reference checksum.

---

## Decision gates (summary)

| Gate | Pass condition | If it fails |
|---|---|---|
| Phase 1 | Links, `.text` < 900 KB | Find what's dragging in OpenGL/DOS files |
| **Phase 2** | **Fixed-point SM64-shaped scene ≤ 40 ms @ 240×180** | Drop to 160×120, or stop |
| Phase 2 audio | ≤ 8 ms/frame | Plan silent-first |
| Phase 3 | Level playable at target fps, frame-diff clean | R1 / R4 mitigation |
| Phase 5 | No audio dropouts | Silent build |
| Phase 7 | Course completable, saves work | Fix or document |

**Write the phase-2 numbers into `02-roadmap.md` before continuing.** If you
skip that, you will spend three months on a memory of a measurement.
