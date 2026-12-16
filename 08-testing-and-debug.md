
# 08 — Testing and debugging

The failure mode of this kind of port is *silent wrongness*: it runs, it looks
almost right, and a texture is subtly mis-sampled or a behaviour never fires.
You need reference captures and determinism tests before you need them.

---

## 1. The reference capture tool (build in phase 0)

### 1.1 Purpose

Produce, from the **host** build of the PC port with `ENABLE_SOFTRAST=1`, a
golden frame for a given game state. Then compare the device's frame against it.

### 1.2 How

The feasibility study already did this accidentally — two small patches to
`gfx_soft.c` were enough:

```c
/* dump the framebuffer after N frames */
{ static int shot;
  char fn[64]; snprintf(fn, sizeof fn, "shot_%03d.rgba", shot++);
  FILE *f = fopen(fn, "wb");
  if (f) { fwrite(gfx_output, 4, scr_width * scr_height, f); fclose(f); } }
```

Plus a way to drive the game deterministically (the study used a scripted
controller injected in `osContGetReadData`, gated on `gGlobalTimer`):

```c
if (bot) {
    unsigned t = gGlobalTimer;
    if (t > 700 && t < 706) pad->button |= START_BUTTON;
    if (t > 760 && t < 766) pad->button |= A_BUTTON;
    ...
}
```

Turn both into a proper tool:
- `tools/capture/` — a patched host build with:
  - `SM64_CAPTURE_EVERY=n` — dump a frame every n frames
  - `SM64_SCRIPT=path` — a text file of `frame:button/stick` input events
  - `SM64_WARP=level` — jump directly to a level/area/position for testing
- Output: raw RGBA32 + a sidecar JSON with the frame's tris/frags/drawcalls.

### 1.3 Warping to a specific state

The study found `initiate_warp(level, area, node, arg)` works if called after
`save_file_load_all()` in `thread5_game_loop`, and that booting *directly* into
a level requires the level's MIO0 segment to be decompressed first (that is
what `level_cmd_load_mio0` does). Easiest reliable approach for captures:

- Boot normally (intro → title), then inject a scripted START/A press to reach
  file select, then a scripted menu navigation to a star.
- For faster iteration, add a debug hook that calls
  `level_script_execute`-equivalent with a level entry **after** running the
  intro's segment loads. The study's attempt to shortcut this crashed in
  `init_mario` because the level pool was not initialised — so the reliable
  path is through the normal script execution with a warp, not a hand-rolled
  jump.

### 1.4 Comparison

Before the device is involved at all, the same frame can be compared **on the
host** by rendering the device build in `esp-emu` and capturing the ST7789
stream as a PNG (`09-emulator.md` §2.4). That catches a whole class of bugs —
wrong texture, missing object, flipped z-order — in seconds per iteration,
without a camera or a flash cycle. Reserve the physical comparison below for
what it is uniquely good at: verifying the real panel's colour, timing and
scanout.

```python
# tools/capture/compare.py
host = Image.frombytes('RGBA', (320,240), open(args.host, 'rb').read())
dev  = load_rgb565_device_frame(args.dev, w, h).resize((320,240), NEAREST)
diff = ImageChops.difference(host.convert('RGB'), dev.convert('RGB'))
# report: mean |diff|, % pixels over threshold, and a side-by-side PNG
```
Expect **non-zero** difference from:
- RGB565 quantisation (5-6-5 vs 8-8-8) — allow ±4 per channel.
- Resolution difference (if rendering below 320×240).
- Nearest vs any filtering differences.

Look for: structured differences (a whole texture wrong, an object missing,
z-order flipped). Those are bugs. Per-pixel noise is quantisation.

---

## 2. Determinism test

### 2.1 Why

The game's physics is fixed-point (N64 had no FPU for gameplay) but the PC port
uses floats for transforms and some maths. If the S3 build diverges from the
host build, you have a compiler or UB problem (R9), and it will manifest as
Mario falling through floors at random.

### 2.1a Run the first pass in `esp-emu`

Emulated time is deterministic — three runs of the same firmware produced
byte-identical `ccount` values and identical fixed-point physics state. So the
first comparison (does the Xtensa build match the host build?) can run entirely
in the emulator, before any hardware is involved, and it will catch compiler
divergence in seconds. Only if that passes is a hardware run worth doing.

### 2.2 How

Add a trace hook (host and device) that logs, every frame:

```
frame, mario_x, mario_y, mario_z, mario_angle, camera_x, camera_y, camera_z,
       num_objects, gGlobalTimer
```

Run the **same scripted input** for 2 000 frames on both, and diff the traces.

Tolerance: positions should match to within a small epsilon for the first few
hundred frames; any structural divergence (different object count, a teleport)
is a bug.

**Do this in phase 1, before the rasteriser exists** — it isolates compiler
problems from renderer problems. If it fails then, you know it is not your
renderer.

---

## 3. Renderer unit tests

Write these as host-side tests (the rasteriser is plain C, so it builds on the
host too — build `rast_*.c` for both targets and test on the host).

| Test | Checks |
|---|---|
| Solid triangle, known coords | Pixel-exact vs reference |
| Gradient triangle | Interpolation precision, edge off-by-one |
| Textured quad, wrap modes | UV wrap/clamp/mirror correctness |
| Z-order, two triangles both ways | Depth test and write |
| Z-equal (decal) | `zmode_decal` bias behaviour |
| Alpha blend | `mul8` exactness, edge test at 0x80 |
| Scissor | Clipping at viewport edges |
| Degenerate triangles | No crash, no NaN |
| Off-screen triangles | Early reject, no writes |
| Very large triangle (ground plane) | The R4 slow path |
| RGB565 pack | Rounding at channel boundaries |

Making the rasteriser host-buildable is itself a design constraint worth
respecting: keep it free of IDF/Arduino headers, taking a small
`rast_platform.h` that abstracts IRAM attributes and allocation.

---

## 4. On-device debugging

### 4.1 Crash diagnosis

- **Enable the core dump to flash** (`CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH`),
  then `esptool.py read_flash` + `idf.py coredump-info`.
- The game crashes inside its own memory pool with no bounds checking; a
  corrupted pool manifests as a wild pointer deep in a behaviour. Coredumps are
  the only practical way to see it.
- **Add a guard pattern** around the main pool in debug builds and check it at
  level transitions.

### 4.2 Watchdog

The task watchdog will fire if a frame takes > 5 s (a level load, or an infinite
loop in the renderer). Either feed it from the game loop or disable it for the
game task and add your own timeout.

**Do not use `disableCore0WDT()` / `disableLoopWDT()` to get round this.**
Measured in phase 1: Arduino subscribes only the idle tasks to the WDT, and once
`disableCore0WDT()` removes them IDF's idle hook keeps calling
`esp_task_wdt_reset()`, so the UART fills with `task not found` at the tick rate
and buries the real output. The frame loop's `vTaskDelay(1)` keeps the watchdog
happy as it is.

### 4.2a Flash and serial on the T-Deck

- Upload over the CH343-style USB port at 921600 (~75 s for the 10 MB app). The
  T-Deck's own `T-Deck.json` is not in the platform's board database, so the
  repo carries a copy in `boards/` (`boards_dir` in `platformio.ini`).
- `board_upload.offset_address = 0x20000` is required: the `[env]` board
  manifest assumes `0x10000`.
- To capture the boot log, reset the board by toggling RTS (`dtr=False;
  rts=True; sleep(0.15); rts=False`) and read at 115200. A plain serial open
  without the reset misses everything before the log starts. The port is
  whichever `/dev/ttyACM*` appears on plug-in — it has been ACM0 and ACM1 on
  this machine, so check rather than assume.
- `ets_printf` has no `%f`, so all logging is integer `%u`/`%04x`.
  `Serial.printf` deadlocks once the frame loop owns the CPU.
- Expect one `E (1922) esp_core_dump_flash: Core dump data check failed:` line at
  boot. It is the core-dump partition being read after an unclean reset, not a
  fault from this firmware; the boot output after it is valid.


### 4.3 Panic handler

The IDF's panic handler prints a backtrace over serial. Keep the symbol table
(`addr2line` needs `build/sm64.elf`); the addresses are absolute so
`xtensa-esp32s3-elf-addr2line -e build/sm64.elf <addr>` resolves them.

### 4.4 Serial console

Add a tiny command shell on serial in debug builds:

```
fps            print stats
lvl <n>        warp to level n
pos            print mario position
mem            print heap/pool free
rast on|off    toggle the renderer (to isolate logic bugs)
tex              print texcache usage
```

This turns a 30-second flash cycle into a 2-second investigation. **Worth the
half-day it costs.**

### 4.5 The single most useful debug feature

A **runtime toggle to freeze the game state**. Pass `gGlobalTimer` a hold value,
or gate `game_loop_one_iteration` on a flag, so the display keeps refreshing the
same frame while you attach, dump memory, or take a photo of the screen. Debugging
a moving target on a device with no debugger is miserable without it.

---

## 5. Visual debugging aids

- **Wireframe mode.** Add a debug path that draws triangle edges instead of
  filled spans. Reveals culling and clipping issues instantly. The car demo may
  already have something similar.
- **Colour-by-shader-id.** Fill each triangle with a colour derived from
  `shader_id`. Reveals which combiners are in use where, and whether
  specialisation covers the right cases.
- **Colour-by-cost.** Fill each triangle with a colour proportional to its
  cycle count. Reveals the expensive geometry immediately.
- **Overdraw heat map.** Increment a counter per pixel instead of writing colour,
  then map to a gradient. Confirms the 1.35× figure in-game and finds the
  pathological views.
- **Z-buffer visualisation.** Draw `z >> 8` as greyscale. Catches depth range
  and precision bugs.
- **Texture atlas view.** Draw the whole texcache. Catches upload bugs.

Make them compile-time switchable (`RAST_DEBUG_MODE` enum) so they cost nothing
in release.

**Already available (phase 1/2).** With `ENABLE_SOFTRAST`, `src/main.cpp` prints
a 40x20 ASCII luminance map of the finished frame plus how many pixels are
non-black and a 32-bit checksum of the whole framebuffer. That checksum is
bit-identical across runs and across build variants of the same rasteriser, so
it is a ready-made determinism trace. On the T-Deck, `esp_display_verify()` pushes the
final frame and reads it back from panel GRAM; the 16x16 solid-block test at
init is reliable, the full-frame readback is not (see `bench/RESULTS.md`), so
use the framebuffer checksum for correctness and the panel for "is anything
actually on the screen".

**These checksums changed twice on 2026-11-29 and the latest values are the
reference.** Both changes are expected, and in both cases each build stayed
bit-identical across runs.

The checksum sums `soft_pixel_to_565()` of every pixel, so it is in the panel's
domain and survives a framebuffer format change. That is deliberate: a 565 build
and the ARGB8888 A/B build then report the *same* number, which is a much
stronger statement than either agreeing with itself.

- Tier 1: replacing the per-fragment `1/w` divide with `recip0.s` + two Newton
  steps changed every fragment's last few colour bits, so the pre-tier-1 values
  (`06ccc568` / …) no longer apply.
- RGB565 + direct push: the checksum did not change again, because 565 storage
  loses exactly the bits the display layer's conversion pass already threw away.
  The *value* moved only because the checksum's definition moved to the panel
  domain (the tier-1 numbers above were 32-bit framebuffer sums).

Current values:

```
320x240   23795095
240x180   1411a231
160x120   08e53f8f
```

Both changes were verified when they landed, with temporary A/B envs that have
since been removed (the `-DESP_*` switches they used are still in the sources):

- `-DESP_SOFT_NO_RECIP` (the float divide put back) reproduced the pre-tier-1
  checksum, confining the reciprocal change.
- `-DESP_SOFT_ARGB8888` (32-bit framebuffer, conversion pass) produced the same
  `23795095` at 320x240.
- The two `-dump` builds compared with `tools/compare_frames.py` gave
  **0 of 76,800 pixels differing** for the RGB565 change.

Also available now (tier 1): `[soft] cycles: 179/frag, 228/pass, 798 per texel`
and `[soft] clear`/`[soft] fill` timings, plus a boot `[mem]` benchmark of PSRAM
`write32`/`memset`/`memcpy`. Those are the numbers to compare when changing the
rasteriser — raw frame time alone hides whether the pixel loop or the memory
system moved.

### 5.x Comparing two builds' frames

`-e tdeck-soft-dump` builds the normal rasteriser with
`-DESP_SOFT_DUMP_FRAME`, which prints the finished frame as RGB565 hex at the
end of the run. Capture that UART log, do the same for the build you are
comparing against (anything that can be given the same flag), and diff them
with `tools/compare_frames.py`:

```
pio run -e tdeck-soft-dump -t upload
#   capture the serial log to dump_a.txt
tools/compare_frames.py dump_a.txt dump_b.txt --png diff.png
```

The dump is 64 pixels of hex per line (`y x0 hex...`), ~307 KB of text for
320x240, about 30 s at 115200 — so it is a gate behind a flag, never a timing
run. A pixel-exact result is the expected one after a refactor that should not
change the image; anything else means something real changed, and `--png` marks
the offending pixels.

### 5.y Running past frame 30: `tdeck-soft-run`

The 30-frame harness only ever sees the castle-grounds attract mode. Two
classes of bug are invisible in that window and both have bitten already:

- **Delayed crashes.** A writable variable moved into flash
  (`tools/sm64_ld.py`) does not fault until the code that writes it runs. The
  Goddard renderer only runs in the intro, so a store to `sMtxParamType` crashed
  and reboot-looped on the title screen while all of tier 1 and tier 2 measured
  clean. See `05-memory-and-flash.md` §4 and `07-risk-register.md` R14.
- **Scene-dependent cost.** The title screen is 2–3× the attract mode, and even
  the attract mode drifts upward after frame 30
  (`bench/RESULTS.md`, `07-risk-register.md` R16).

So `-e tdeck-soft-run` is the smoke test: no frame limit, a progress line every
30 frames, and `PHASE1 DONE` never printed. Flash it, let it reach the title
screen and past it (a couple of minutes is enough to pass frame 900), and check
the log for `Guru Meditation`, `Cache error` or a `Rebooting...` line. Absence of
a reboot is the pass condition.

It is **not** a timing env: the progress line itself perturbs the frame, and
there is no summary at the end. Use it to prove a change does not crash, then
measure with `tdeck-soft`.

### 5.z The title screen's "PRESS START" drew as a bar: two G_TEXRECT bugs

Two independent bugs in the 2D text path, found only by looking at a frame past
frame 900. Neither touches the rasteriser, so every frame-time number in
`bench/RESULTS.md` was unaffected — which is exactly why the 30-frame benchmark
never noticed.

**Symptom.** On the title screen the "PRESS START" text did not blink in the
bottom-left corner. Instead a 52×202 px block of cyan / white / pale-yellow
stripes ran down the left of the screen from y=0.

**Bug 1 — wrong word is decoded (written as a copyable line).**
`src/softrast/gfx_pc.c` decodes `G_TEXRECT` inline. This GBI
(`F3DEX_GBI_2E`) emits **three** words per rectangle, with `G_RDPHALF_1` /
`G_RDPHALF_2` headers between them:

```
w0.w0 = xh (U10.2)      w0.w1 = tile, yh (U10.2)
w1.w0 = xl (U10.2)      w1.w1 = s (S10.5), t (S10.5)
w2.w0 = yl (U10.2)      w2.w1 = dsdx, dtdy (S5.10)
```

The decoder read `yl` out of `w1.w1` and `s`/`t` out of `w2.w0` — i.e. it
substituted the texture origin for the rectangle's top edge and the RDPHALF_2
header for the texel window. All four are small numbers, so nothing faulted: the
glyph grew from `y=0` down to its real bottom edge instead of from its top.
Fixed by taking every field from its own word.

**Bug 2 — texel units passed where normalised were wanted.**
`gfx_dp_texture_rectangle()` hands `tex_rect` `u0 = uls/32` and
`dudx = dsdx/1024`, i.e. **texels**. `tex_sample_nearest()` does
`x = u * tex->fw`, i.e. it wants **normalised** coordinates. With a 16 px glyph,
`u` stepping 1.0 per pixel made `x` step 16 and `iwrap0w(x, 15)` (`& 15`) fold
every column back to texel 0 — a solid block of one colour. Fixed by dividing
`u0/v0/dudx/dvdy` by `fw/fh` in `gfx_soft_tex_rect()`.

**How it was found.** `-DESP_SOFT_TRACE_TEXRECT` prints every `tex_rect` call.
It showed `rect 30 186 46 202` (right after bug 1 was fixed) but `u 0 m,
d 1.0 u` next to `tex 16x16`, which is one whole glyph per pixel.

> `ets_printf` has no `%f`. The first version of that trace printed
> `uv %f0 %f00`, and the variadic argument walk produced garbage from the first
> float onward — the rectangle coordinates (integers, before it) were still
> readable. Fractional values in board logging have to be printed as scaled
> integers.

**Verification.** `-e tdeck-soft-dump` at `SM64_FRAMES=140`, converted to a PNG:
"PRESS START" renders in the bottom-left in the correct colours, and the bar is
gone. The attract-mode baseline is unchanged (90.52 ms, checksum `23795095`)
because no `tex_rect` is drawn in the first 30 frames. A 1440-frame free run
shows no crash.

**Lesson.** Text, the HUD, the pause menu and dialogue boxes all go through
`tex_rect`, and none of them appear in the 30-frame window. The frame dump plus
`--png` is the cheapest way to see this class of bug; a perf regression test
would never catch it.

**The emulator cannot do this for this build.** `lcd-view` never sees a
transfer: LovyanGFX adds its SPI device with `spics_io_num = -1` and drives
chip select as a plain GPIO, so the emulator reports "no single chip select went
to no part" and captures nothing. That was measured while doing this change —
zero windows, zero transfers — so the older note that "the capture still works
as long as the SPI controller drives the real CS pin" holds only for the
`esp_lcd` driver it was tested with, not for LovyanGFX.

### 5.aa Input: proving keys and trackball actually arrive

Input has the same problem as text did: nothing about it is visible in a
checksum. Three layers can be wrong independently, and each has its own check.

**1. Does the decode work?** Build with `-DESP_INPUT_SELFTEST`. At boot it
runs the real `s_bindings[]` table over a synthetic matrix and prints one line
per binding:

```
[input] selftest l            keys=020000000 btn=8000 stick=0,0
[input] selftest w+d          keys=000000202 btn=0000 stick=127,127
```

If the boot mapping prints `(KEY NOT FOUND - THIS BINDING IS DEAD)` for a key,
the name in `s_bindings[]` does not exist in the vendor keyboard firmware's
table (`~/docs/T-deck/examples/Keyboard_ESP32C3`). This catches a keymap typo
without touching the hardware.

**2. Does the keyboard report it?** Build with `-DESP_INPUT_TRACE` and watch
the UART while pressing keys. Every change prints the raw matrix word, the
decoded buttons and the stick:

```
[inp] keys=008000000 btn=4000 stick=0,0
[inp] keys=000000202 btn=0000 stick=127,127
```

`keys=` is the 5×7 matrix (bit `col * 7 + row`, printed as 9 hex digits since
it needs 35 bits), so a key that appears here but not in `btn` is a keymap bug,
and a key that never appears here is an I2C or firmware-mode bug. The same
switch prints the average I²C read time (expect ~380 µs at 400 kHz).

**3. Does the game act on it?** Watch the screen. The attract mode ends when
Start is pressed; in-game, L (`l`) or Space should jump. If the decode is right but the
game ignores it, the suspect is `gControllerBits` — if `osContInit()` never set
it, `read_controller_inputs()` skips the pad and `run_demo_inputs()` keeps
overriding it.

**Two traps worth knowing:**

- **The keyboard's default mode is edge triggered.** It sends each character
  once and then `0x00`, so a held key lasts a single frame. The port puts it in
  raw mode (`0x03`) at init. If the log says `keyboard present` but every
  `keys=` line is `00000000` while you type, the mode command did not land.
- **`ets_printf` has no `%f`** (§5.z). Both input debug switches print integers
  only for this reason.

### 5.ab Saves, and the fake file that skips the intro

The boot log now says what the game will do before it does it:

```
[save] loaded 512-byte image from NVS
[save] storage has data, leaving it alone
[save] file A flags=0000000f exists=1 stars-free=intro skipped
```

`exists=0` (and `INTRO WILL PLAY`) means storage is blank and the fake file was
not planted — check that `-DSM64_FAKE_SAVE_FILE` is on for that env.

**How the skip works.** There is no "skip intro" option in the game. The intro
cutscene is a Mario action chosen by one condition in `init_level()`:

```c
if (save_file_exists(gCurrSaveFileNum - 1)) set_mario_action(..., ACT_IDLE, 0);
else                                        set_mario_action(..., ACT_INTRO_CUTSCENE, 0);
```

So a pre-seeded file A makes the game skip it through its own logic, with no
patch to the decompilation. `esp_save.c` writes the minimum valid saved game:
the file-exists flag and the four cap flags, no stars, no doors unlocked.

**Three things that silently break this, all hit during development:**

1. **The block must be signed the way the game signs it.** `save_file_load_all()`
   erases any block whose signature does not verify. The game writes the magic
   *first* and then sums `size - 2` bytes, which **includes the magic** and
   excludes only the checksum. Summing before writing the magic rejects every
   block and the intro comes back with no error anywhere. The check is to run
   the game's own `verify_save_block_signature` over the bytes you wrote.
2. **EEPROM addresses are in 8-byte units and transfers are partial.** The game
   writes a 56-byte save block at a time, at
   `offset = ((u8 *)block - (u8 *)&gSaveBuffer) / 8`. An implementation that
   accepts only whole-image reads and writes returns -1 for every save while
   boot reads still work, so progress is lost silently.
3. **Only seed when storage is blank.** Re-planting on every boot would discard
   real progress; `esp_save_init()` checks that the image is all zeros first.

**Verifying it on the board.** Flash, let it reach frame 30, reset, and watch
the log: the second boot must say `loaded ... from NVS` and `storage has data`,
not `planted fake file A`. To force the first-boot path, build with
`-DESP_SAVE_WIPE`, which erases NVS before loading (debug only — it discards
saves).

**To get the intro back:** remove `-DSM64_FAKE_SAVE_FILE` from
`platformio.ini` *and* erase NVS, because an existing file A keeps skipping it
regardless of the flag.

### 5.ac The rasteriser's shader census, and the free-run gate

The rasteriser instantiates its scanline loop once per (property count,
combiner, plotter) triple — 36 of them, in a table in `gfx_soft.c`. Two things
below follow from that design.

**1. The instantiation set is measured, not guessed.** Those triples are
compile-time, so you need the *complete* set the game can create, not the set
one scene happens to use. `-DESP_SOFT_CENSUS` prints both:

```
[census] shaders=26 (per-frame average over 30)
[census] 00000200 props= 3 cid= 0 draw=0 inputs=1 tex=00 smp=11/11 tris=206 frag=66489 pass=49708
...
[created] 01a00a6f props= 6 cid=15 draw=2 in=1 tex=11 fog=0 a=1
[census] binds: specialised=196 generic=0
```

`[census]` lines are programs that drew, with fragments per frame. `[created]`
lines are every program in the pool — that is the list to instantiate from.
`binds` must say `generic=0`: if it does not, a triple is missing from the table
and that program is falling back to the slower generic rasteriser (correct, but
not fast). Re-run after adding a shader, or after reaching a part of the game
the previous census never visited.

It is not an env in `platformio.ini` (kept trimmed); pass it for one build:

```
PLATFORMIO_BUILD_FLAGS="-DESP_SOFT_CENSUS" pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
```

**2. Always free-run before believing a renderer change.** The 30-frame
benchmark is five shader programs short of the title screen, and a wrong
combiner in the table can pass it with a bit-identical image while panicking as
soon as that shader is reached. That happened: `CID_TEX_RGB_RGB` was mapped to
`combine_tex_tex_rgba`, which samples a second texture unit that the shader
never selects, and `tdeck-soft-run` panicked at the title screen while the
benchmark and the pixel comparison were both clean.

```
pio run -e tdeck-soft-run -t upload --upload-port /dev/ttyACM0
# then watch for [sm64] frame 900 and no Guru/panic
```

Grep for `Guru`, `panic`, `Rebooting`. A clean run reaches frame 900 in about
100 s. The panic's `PC` plus `xtensa-esp32s3-elf-nm -n` on the `.elf` names the
function; the `.map`/`.o` disassembly then shows the faulting load.

**3. `-DESP_SOFT_NO_SPEC` is the A/B switch.** It forces the generic rasterisers
for every program, from the same source tree, so a timing difference cannot be
confused with an unrelated build change.

**4. The census also counts wrap modes.** Each `[census]` line carries
`smp=x/y`, the texture unit's per-axis wrap mode (repeat, clamp, mirror), and a
summary is printed per mode:

```
[census] sample rr-* frag=95267 binds=891
[census] sample cc-* frag=79040 binds=1335
[census] sample none-* frag=15605 binds=130
```

`none` is the untextured programs. Use this before specialising the sampler or
anything else that depends on a texture property: in BOB three modes (rr, cc,
mm) cover 92 % of the 204 k textured fragments, so a nine-way table would have
been wasted. The counters are fragment-weighted, not draw-call-weighted.

**5. `-DESP_SOFT_NO_INLINE_SAMPLER` is the sampler A/B switch.** It restores the
old `tex->sample` call inside the combiners, from the same tree. Use it with
`-DSM64_BOOT_LEVEL=LEVEL_BOB`, where 93 % of fragments are textured. It only
measures anything with the specialised loops (the default); combined with
`-DESP_SOFT_NO_SPEC` it changes nothing (240.5 vs 241.0 ms), because the outer
combiner call still forces the register spill. Take timing runs without
touching the keyboard: a keypress starts a jump, which changes the submitted
triangle count and therefore the checksum.

---

### 5.ad Boot straight into a level, without the intro or file select

For renderer, memory and physics work, waiting through the splash, the Mario
head and the file select before every run is most of the test cycle. One flag
skips all of it:

```
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
```

The value is a `LEVEL_*` enum from `sm64/include/level_table.h`, which is
generated from `levels/level_defines.h` (`LEVEL_BOB`, `LEVEL_CASTLE_GROUNDS`,
`LEVEL_CCM`, ...). It is inherited by every softrast env, so
`tdeck-soft-run` works the same way and is the useful combination for a long
look at a level.

Measured on the board (30 frames, 320×240):

| build | scene | engine/frame | raster/frame | checksum |
|---|---|---|---|---|
| no flag | title screen at frame 30 | 64.3 ms | 39.3 ms | `23795095` |
| `LEVEL_BOB` | Bob-omb Battlefield | **213.3 ms** | **170.3 ms** | `5b1965b5` |

Both rows are 30-frame averages from boot, which is what the checksum needs;
they include the texture-cache warm-up and run ~4 % slower than a free-run
median of the same build (320×240 raster: 170.3 here, 161.3 free-running). Use
these rows for scene identity, not as the frame budget - that lives in
`bench/RESULTS.md` and `04-platform-spec.md` §5.

The flag-off row reproduces the existing reference checksum exactly, so the
replacement entry script is faithful. Bob-omb Battlefield is a real level — 1047
triangles and 220 k fragments per frame, 93 % of them textured — and costs about
4.3× the title screen's raster time. That is the number to use for level work
instead of the attract-mode benchmark.

**How it works, and why it is not a decomp patch.** `levels/entry.c` is
excluded by `tools/sm64_sources.py` and replaced by
`src/platform/esp_boot_level.c` (the same pattern as `esp_memory.c`). With the
flag off, that file is the upstream entry script unchanged. With the flag on it
sets the level register and jumps to `level_main_scripts_entry`, which is the
script that loads the shared segments and the ~45 models every level relies on.
That jump is deliberate: copying the preload into the platform file would have
duplicated 50 lines that upstream can change.

The level is entered through the game's own debug level-select path:
`gDebugLevelSelect` makes the menu script's first `lvl_set_current_level()`
return 0, so it exits immediately and the level table runs the level matching
`gCurrLevelNum`. Act 1 is selected the way the title screen does it
(`gCurrActNum = 1`).

**Caveats:**
- The game stays in debug level-select mode. Pausing and choosing "exit course"
  returns to the stage-select screen instead of the castle, and Mario does not
  lose a cap on damage. That is fine for a development build; leave the flag
  out for anything that represents the shipping game.
- `LEVEL_UNKNOWN_1..3` are stubs with no level script: `script_exec_level_table`
  matches nothing and the loop sleeps forever. Use a real level.
- The fake save (`-DSM64_FAKE_SAVE_FILE`) is what gives you a valid file A and
  an idle Mario. Without it the level still loads, but the save looks empty.

---

### 5.ae Splitting the rasteriser cost: what is arithmetic, what is texture, what is the store

Three switches exist only to attribute in-loop time; they change the image and
must never be left on. All are `#ifdef`s in `src/softrast/gfx_soft.c`, none has
an env, and all are compiled out of the default build.

```
# texture path off (constant texel; also drops the coordinate math it feeds)
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_SOFT_TEX_DUMMY=1" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0

# coordinate math kept, cache read off
... -DESP_SOFT_TEX_DUMMY=2 ...

# framebuffer read/blend/pack/store off, z-test and z-writes untouched
... -DESP_SOFT_NO_PLOT ...

# Q16.16 per-fragment loop instead of float (opt-in; measured slower here)
... -DESP_SOFT_FIXED ...
```

- `-DESP_SOFT_TEX_DUMMY` makes `tex_get()` return a constant. Because it is
  always inlined, the compiler then deletes the `u/v` scaling and wrap switches
  that only fed it — so value 1 removes the whole texture path, and value 2
  (texel derived from the wrapped coordinates) removes only the cache read.
- `-DESP_SOFT_NO_PLOT` drops the colour store but keeps the z-test and every
  z-write, so `tris`, `frag`, `pass` and the geometry stay identical and the
  only difference is the framebuffer traffic. An asm barrier keeps the combiner
  result live, so shading is still measured.
- `-DESP_SOFT_FIXED` switches the whole fragment loop to Q16.16 (integer
  interpolants, Q8.24 depth, integer combiner and sampler). It is opt-in
  because it measured **23 % slower** on this chip (209.8 vs 169.9 ms at
  320×240/BOB, 228 vs 185 cycles/fragment): the FPU multiplies in one cycle,
  a Q16.16 multiply takes four instructions. Use it to re-take the comparison
  on another target, not to make this build faster. `bench/RESULTS.md`,
  2026-11-30.
- `pass` and `texel` come out 401 lower in every texture-dummy run. That is not
  noise: the dummy's opaque alpha makes `draw_pixel_blend_edge_zwrite` write z
  more often than real cut-outs do, so 0.2 % of later fragments stop passing.
  Do not compare `pass` across dummy builds; do compare `frag` and `tris`.

Measured result (BOB, 30 frames, hands-off) — table and derivation in
`bench/RESULTS.md`, 2026-11-30:

| bucket | ms | share |
|---|---|---|
| interpolation + combiner + z-test | 71.8 | 42 % |
| texture (coords 34.4, texel arithmetic 12.3, load 9.5) | 56.2 | 33 % |
| framebuffer store | 47.3 | 28 % |

The default build after adding these switches was re-run and is bit-identical
(170.373 ms, `5b1965b5`, `pass 198326`, `texel 186048`), so the macros expand
to the original statements when the flags are absent.
- The act selector is skipped, so only act 1 objects and stars exist. If a bug
  is act-specific, use a warp or the normal route.
- `esp_boot_level_init()` is called from `sm64_main()` in `esp_pc_main.c`; the
  flag itself is documented (commented out) in `platformio.ini`.

---

### 5.ag Experimental audio: switches, A/B, and the sound-data trap

Audio is on in `env:tdeck-soft-160x2` behind `-DESP_AUDIO`. It is the only env
with it; every other env stays silent, so the renderer benchmarks are unchanged.

```
# the env default: audio on, 22.05 kHz stereo, software volume 1/8 (-18 dB)
pio run -e tdeck-soft-160x2

# silent A/B in the same tree (PLATFORMIO flags come after the env's)
PLATFORMIO_BUILD_FLAGS="-UESP_AUDIO" pio run -e tdeck-soft-160x2

# sample-rate A/B: 32000 is the old default (D22); 22050 is the default now
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN \
    -DESP_AUDIO_SAMPLE_RATE=32000" pio run -e tdeck-soft-160x2 -t upload

# quieter / louder: 4 = 1/16, 2 = 1/4
PLATFORMIO_BUILD_FLAGS="-DESP_AUDIO_VOLUME_SHIFT=2" pio run -e tdeck-soft-160x2

# reverb off: synthesis ~45 -> ~35 ms at 32 kHz (frame at 160x2 BOB is unchanged)
PLATFORMIO_BUILD_FLAGS="-DESP_AUDIO_NO_REVERB" pio run -e tdeck-soft-160x2

# more voices (default 10; 12 is ~0.82x real time at 32 kHz, less margin)
PLATFORMIO_BUILD_FLAGS="-DESP_AUDIO_MAX_NOTES=12" pio run -e tdeck-soft-160x2
```

**Sample rate (D22).** Changing `ESP_AUDIO_SAMPLE_RATE` changes both the I2S
clock and `gAudioSessionPresets[].frequency`, so the engine resamples and the
pitch stays correct. It does **not** change the block duration:
`SAMPLES_HIGH/LOW` are 17 ms / 16.5 ms, so they are 544/528 samples at 32 kHz
and 374/363 at 22.05 kHz. Keeping 544 samples at 22.05 kHz makes the synth's
per-update chunk exceed `DEFAULT_LEN_1CH` (160 samples), overruns a staging
buffer, and corrupts statics - the symptom was a `gfx_rapi == 0` panic in
`gfx_flush`, not anything audio-shaped. If you change the rate, check the block
count in `[audio] last kick` is ~frame/17 ms, and that `dropped` stays 0.

**Volume keys.** With `-DESP_AUDIO` the keyboard has runtime volume: `I` (the
key printed `-`) is one step quieter, `O` (printed `+`) one step louder. Each
press steps 1/2, 1/4, 1/8, ... 1/64; the boot value is 1/8
(`-DESP_AUDIO_VOLUME_SHIFT`). They are edge-triggered in `esp_input_read()`,
so holding one is one step, and every change logs `[audio] volume 1/N`. The
boot log also prints `[input] i -> volume down (-)` / `o -> volume up (+)`;
`(KEY NOT FOUND)` there means the keymap and this keyboard disagree.

`-UESP_AUDIO` really does remove the code: check with
`xtensa-esp32s3-elf-nm firmware.elf | grep audio_i2s` (no symbols). The env
keeps the 2.35 MB flash copy only when the flag survives, so the silent build is
also smaller.

**Reading the report.** The 30-frame run prints:

```
[audio] synth 10543 us/frame (2 blocks), dropped 0 bytes,
        start 25 us, end 10580 us, core 0, game 36296 us, join 13 us
```

- `start` is kick-to-task-start. It must be tens of microseconds; a value near
  the raster time means the task is not being scheduled.
- `end` is kick-to-synthesis-done.
- `join` must be near zero when `end` is below the raster (`[soft] raster`).
  A join close to `synth` means synthesis is serialised after the raster; the
  kick is in the wrong place (see `04-platform-spec.md` §3.4).
- `dropped` counts ring bytes discarded because the producer outran the
  consumer. Non-zero means the target or the ring needs attention; the target
  already tracks the previous frame.

For steady state, run free (`-DSM64_FREE_RUN`) and read the per-30-frame
`[sm64] frame` / `[audio] avg` lines. The first window includes the level's
bank load; use the second and later windows. Take timing runs with no keyboard
input (a keypress starts a jump and changes the scene).

**Overload, and the watchdog.** The synthesis task runs at priority 4 on
core 0, above IDLE0, so it must not run flat out: the 5 s task watchdog aborts
with `CPU 0: audio_synth` and `IDLE0 did not reset the watchdog`, even though
the backtrace looks like ordinary mixer code. This is what a 16-voice title
screen did every ~25 s. The boot line `[audio] polyphony capped at N voices`
says which cap is compiled in (default 10, D18); the free-run report adds

```
[audio] last kick 82766 us, 8 blocks, max 151403 us, slow 0, notes 10, dropped 0
```

- `notes n/N` above N would mean the preset clamp did not run.
- `slow` counts kicks over 250 ms; it should stay 0 at 10 voices. A stream of
  `[audio] SLOW kick` lines means the scene needs more synthesis than this
  core has, and the frame will stretch even though the watchdog is now safe.

To reproduce the old crash deliberately, build with
`-DSM64_FREE_RUN -DESP_AUDIO_MAX_NOTES=16` on the title screen.

**The sound data is generated, and its bit width matters.** `tools/gen_assets.sh`
pre-seeds `gen/endian-and-bitwidth` with `--endian little --bitwidth 32` and
keeps it there so the device build can verify the blobs are 32-bit, even when
generation runs on a 64-bit host. `ALSeqData` embeds a pointer, so a 32-bit
target must use `--bitwidth 32`; with 64-bit data the loader reads the header
with the wrong stride and faults in `patch_audio_bank()` (`EXCVADDR` is a garbage
offset, not the blob address). If you regenerate the sound by hand, use
`--endian little --bitwidth 32`:

```
cd sm64
python3 tools/assemble_sound.py ../gen/sound/samples/ sound/sound_banks/     ../gen/sound/sound_data.ctl ../gen/sound/ctl_header     ../gen/sound/sound_data.tbl ../gen/sound/tbl_header     -DVERSION_US --endian little --bitwidth 32
python3 tools/assemble_sound.py --sequences ../gen/sound/sequences.bin     ../gen/sound/sequences_header ../gen/sound/bank_sets sound/sound_banks/     sound/sequences.json ../gen/sound/sequences/00_sound_player.m64     sound/sequences/us/*.m64 -DVERSION_US --endian little --bitwidth 32
```

Then regenerate the `.inc.c` wrappers (`hexdump -v -e '1/1 "0x%X,"' <bin>`).
`esp_sound_rom.c` pulls the binaries in with `.incbin`, which SCons cannot see;
`tools/sm64_build.py` declares the dependency now, but if an object ever looks
stale, delete `esp_sound_rom.c.o` and rebuild.

**Do not put the sound blobs in flash.** They are patched in place; the first
attempt produced `LoadProhibited` at the `gSoundDataRaw` address. They stay
writable in `.psram_bss`, with the flash copy only as a boot-time source.

**The amp is loud.** The default is -18 dB. If a test is unexpectedly silent,
check the `[audio] MAX98357A up` line first, then GPIO10 (`BOARD_POWERON`),
then `start`/`join` for a stalled task; the I2S init failure path logs and falls
back to `audio_null` rather than hanging.

---

## 6. Regression checklist (run before every milestone)

- [ ] Host build still matches the reference ROM hash / renders correctly
- [ ] Determinism trace matches host for 2 000 frames
- [ ] Renderer unit tests pass on host
- [ ] Bob-omb Battlefield: 30 s of walking, camera correct, no z-fighting
- [ ] Input: every binding in `s_bindings[]` reaches the game
      (`08-testing-and-debug.md` §5.aa)
- [ ] Save survives a reset: second boot logs `loaded ... from NVS`, not
      `planted fake file A` (`08-testing-and-debug.md` §5.ab)
- [ ] After a renderer change: `tdeck-soft-run` reaches frame 900 with no panic,
      and `[census] binds: ... generic=0` (`08-testing-and-debug.md` §5.ac)
- [ ] Boot-time changes: build with `-DSM64_BOOT_LEVEL=LEVEL_BOB` and confirm
      the panel shows Bob-omb Battlefield, not the title screen
      (`08-testing-and-debug.md` §5.ad)
- [ ] Castle grounds: decals and stonework correct, water blend correct
- [ ] Save, reboot, load: stars and cap switches preserved
- [ ] 10 minutes of play: no heap leak (pool free stable), no watchdog
- [ ] File select (press START, leave it 2 minutes): no watchdog. Holding
      jump gives one jump, not a bounce (`08-testing-and-debug.md` §5.ah)
- [ ] Audio: `[audio] ... dropped 0`, `slow 0`, no panic; the rate is
      22.05 kHz and a block still covers ~17 ms (D22)
- [ ] After a renderer change: BOB frame budget recorded with
      `-DESP_FRAME_PROFILE` (raster / walk / clear / logic), not just raster
      (`08-testing-and-debug.md` §5.ai)
- [ ] Frame rate within 10 % of the recorded benchmark
- [ ] Frame dump at a frame count past the title screen looked at, not just
      checksummed — text/HUD/pause menu have no automated test
      (`08-testing-and-debug.md` §5.x, §5.z)
- [ ] Free internal RAM > 20 KB at all times
- [ ] Free PSRAM > 500 KB on the heaviest level

---

## 7. Known-good reference points

From the feasibility study, these are verified behaviours of the host build —
use them as anchors:

- Title screen: star field, then Mario face, then the "SUPER MARIO 64" logo
  with the letters animating in.
- Title screen text: "PRESS" / "START" blinks at the bottom left (x 30–94,
  y 186–220 at 320×240), in multi-coloured glyphs. A solid block or a vertical
  bar there means the `G_TEXRECT` path is broken — see §5.z.
- Peach's letter renders on white parchment with correct text.
- Castle grounds render with the moat, bridge, trees, and the castle facade;
  Mario is visible walking.
- HUD: 3 lives, 0 coins, star count, power meter.
- Dialog box renders with correct font and the "Press B to read sign" prompt.
- The game reaches Bob-omb Battlefield and Mario stands on the ground.
- Title screen: pressing **Start** (`Enter`) ends the attract demo and starts
  a new file; in-game, **`L`** or **`Space`** jumps and **`WASD`** walks. If the screen moves
  but Mario does not, input is not reaching `OSContPad` (§5.aa).

If any of those fail, the bug is upstream of the rasteriser (game logic, assets,
memory), not in your optimisations.

---

## 8. When to stop debugging and redesign

If you find yourself:

- chasing a z-fighting bug that only appears at certain camera angles, **and**
- it is a decal on a coplanar surface, **and**
- changing the bias per object rather than globally,

then the design is wrong. The RDP had a per-primitive depth bias for exactly
this reason; if SM64's display lists rely on RDP-specific behaviour, implement
that behaviour, do not paper over it.

Similarly, if the near-plane clip path (R4) is eating > 25 % of frame time, stop
optimising it and **design the clipped-geometry path properly** — it is a core
feature of the renderer, not an edge case, because SM64's camera is always
inside something.

---

### 5.af Bootloops: decode the panic first, then check the PSRAM claim

A bootloop looks like a game problem but is almost always decided before the
first frame. The useful sequence is:

```
# capture a few boots without touching the board
python3 - <<'PY'   # DTR/RTS pulse, read 20-30 s, print the panic block
...
PY
```

1. **Decode every backtrace address against the exact image on the board.**
   `pio run` leaves the ELF in `.pio/build/<env>/firmware.elf`; the panic's
   `ELF file SHA256` prefix must match `sha256sum` of that file or the symbol
   names are fiction.

   ```
   ~/.platformio/packages/toolchain-xtensa-esp-elf/bin/xtensa-esp32s3-elf-addr2line \
       -pfiaC -e .pio/build/tdeck-soft-160x2/firmware.elf 0x420a09aa ...
   ```

2. **Read the arguments, not just the function name.** `StoreProhibited` with
   `EXCVADDR: 0x00000000` inside `memcpy`/`memset` means a NULL destination;
   the other register arguments give the size. On 2026-11-30 the size was
   `0x2aab0`, which inverted exactly to `seqCount = 0x5555` and identified the
   bootloader's PSRAM test pattern as the input (`bench/RESULTS.md`).

3. **Check the first PSRAM line of every boot.** `sm64_psram_init()` prints
   `[psram] .psram_bss N KB claimed and zeroed` or a `claim FAILED` line with
   both pointer ranges. If it says FAILED, the engine is running on whatever
   PSRAM held: that is the bug, and no amount of renderer debugging will help.
   The cause is always an allocation that happened before the claim (the 160×2
   display staging buffers were the first), because TLSF hands out the heap's
   lowest block, which is `.psram_bss`.

4. To prove what the engine actually reads, add a temporary probe (that is what
   `esp_psram_probe()` did) printing the first words of the suspect array after
   the zero-fill and again before the consumer. Identical garbage at both
   points means the zero-fill did not run, not that something overwrote it.

The standing free-run gate (§5.ac) catches this class: any build that boots but
has uninitialised statics tends to survive for a while and then die at a random
consumer. Run `-e tdeck-soft-run` past frame ~900 after touching `setup()`
ordering, `esp_memory.c`, or the display staging path.


---

### 5.ah File select, the scanout task, and held keys (2026-12-01)

**Symptom.** Free-run + press START, then the file-select screen reboots after
about 5 s:

```
E (...) task_wdt: Task watchdog got triggered.
E (...) task_wdt:  - IDLE0 (CPU 0)
E (...) task_wdt: CPU 0: disp_push        <- or audio_out
```

Do not chase the task named on the `CPU 0:` line. It is only whichever task
was running when the 5 s timer expired: one capture caught `disp_push` in
`Bus_SPI::writePixels`, another caught `audio_out` at the end of an
`i2s_channel_write`. The invariant is that IDLE0 never ran. On this screen the
game renders faster than the panel can be fed, so `disp_push` always has a
queued job, and LovyanGFX's 512-byte DMA chunks busy-wait on `SPI_USR` with no
blocking point. D19.

**Reproduce and A/B.**

```
# old behaviour: no yield in push_task, file select reboots in ~5 s
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN -DESP_DISPLAY_PUSH_YIELD_MS=0" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0

# fixed (default): leave file select for 80 s, 0 watchdog resets
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0
```

`ESP_DISPLAY_PUSH_YIELD_MS` lives in `esp_display.cpp`; default 1 ms. The
audio feeder has its own `vTaskDelay(1)` on a zero-progress write. If the
watchdog returns, check the core dump: `audio_synth` blocked at
`esp_pc_main.c` (the kick semaphore) with notes <=10 and `slow 0` means the
mixer is not the problem, even if the WDT line names `audio_out`.

**Held keys.** If holding `l` or `Space` makes Mario jump repeatedly, the frame is
shorter than the 20 ms input poll and the accumulator-only path is back. The
frame's key state must be `accumulator | live matrix` (both the live and
accumulator masks are split into low/high 32-bit words because the 5×7 matrix
is 35 bits); the accumulator is only for taps. D20. Holding a key should
produce exactly one `buttonPressed` edge.


---

### 5.ai Frame budget profiling (`-DESP_FRAME_PROFILE`)

`-DESP_FRAME_PROFILE` (off by default; the code is in `esp_pc_main.c`,
`gfx_pc.c` and `main.cpp`) prints one line per 30-frame run:

```
[prof] gfx_run 201680 us: raster 170311, clear 5037, fill 322,
       walk 26010; game logic 11952 us/frame
[prof] walk ... (vertex 8284, tri setup 15005, decode 7815)
[prof] cmds 3275, flushes 81, ops: 01=300 06=1042 ...
```

- `walk` is `gfx_run` minus the raster/clear/fill counters.
- `tri setup` and `vertex` are timed inside `gfx_sp_tri1` / `gfx_sp_vertex`,
  with any raster flushed from `gfx_push_triangle` subtracted, so the three
  parts add up to `walk`.
- `ops` is the per-frame display-list opcode histogram (`G_VTX=0x01`,
  `G_TRI1=0x05`, `G_TRI2=0x06`, `G_MTX=0xda`, ...).

**The hooks read CCOUNT, not the microsecond timer.** They run once per
command, so their own cost lands in the number they report.
`esp_timer_get_time()` takes a lock and costs ~2 µs here; two calls per
triangle over ~2450 G_TRI1 commands is ~10 ms/frame of pure hook, which used
to be charged to `tri setup` (the bucket read 15-19 ms when the work was ~8 ms).
`esp_cpu_get_cycle_count()` is a register read, and cycles are converted with
round-to-nearest so thousands of hooks do not bias the bucket. With this, the
four buckets add up to the reported frame, which is the sanity check to run:

```
160x2, audio, BOB free-run:
[sm64] frame 780 us=107203 rast=...
[prof] raster 62781, clear 1895, fill 0, walk 28934 (vertex 9314, tri 13084,
       decode 6544), logic 13119          -> sums to 107203
```

The instrumentation is still not free - the profiled build is ~3 ms (~3 %)
slower than the default one from code layout and the per-command counters - so
use the default build for absolute timing and this switch for attribution. It
does not change the image; the checksums stay `5b1965b5` / `16dc3537`.

**Free-run reports carry the same split.** When `SM64_FRAMES == 0` the report
prints a `[prof]` line every `SM64_REPORT_EVERY` frames, as a per-frame average
over the window (cumulative counters, deltas taken in `main.cpp`). That is the
way to A/B the walk without ending the run after 30 frames: 30-frame averages
include the startup transients, free-run medians spread over 40+ windows do not.

```
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
```

Related measurement switches: `-DESP_SOFT_TEX_DUMMY` and
`-DESP_SOFT_NO_PLOT` split the raster (`08-testing-and-debug.md` §5.ae), and
`-DESP_SOFT_OPAQUE_FASTPATH` is the rejected alpha-255 read fast path from
D21.
