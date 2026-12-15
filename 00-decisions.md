
# 00 — Open decisions and their current answers

Questions that need a decision, with the current recommendation and what would
change it. Update this as you learn things; it is the fastest way to onboard
someone (or yourself in three months).

---

## D1 — Base repo: DOS fork or PC port?

**Recommendation: the PC port** (`sm64-port` with `TARGET_DOS=0`, or upstream
`n64decomp/sm64` plus the PC layer).

The DOS fork adds Allegro, DJGPP-specific memory handling, VGA palettes,
FXMesa/OSMesa, and a `NO_SEGMENTED_MEMORY` level-loading path that differs from
the well-tested PC one. None of it helps. The PC port's `gfx_pc.c` is the same
code and its `ENABLE_SOFTRAST` path is what the feasibility study built and ran.

**Would change if:** the DOS fork turns out to have a materially faster
software renderer (it did not, per profiling — it is ~130 instr/fragment).

---

## D2 — Build system: PlatformIO/Arduino or ESP-IDF?

**Recommendation: PlatformIO for phases 0–2, migrate to ESP-IDF from phase 3.**

The benchmark harness wants to be quick to iterate and reuse `tdeck-3d`'s
LovyanGFX setup. The rasteriser wants precise IRAM placement, linker fragments
and `esp_partition` control, where IDF is cleaner and has no Arduino task
quirks.

**Would change if:** Arduino's task priorities cause audio starvation (they
can, because `loopTask` runs at prio 1). If so, migrate earlier.

---

## D3 — Target resolution?

**Recommendation: decided (2026-11-29). Ship at 240×180; 160×120 is the
fallback, 320×240 stays an aspiration.**

Measured on the T-Deck with the DOS rasteriser and the panel. **Latest**
(tier 2 items 5 and 6 done, `bench/RESULTS.md`): 320×240 15.0 fps, 240×180
22.0 fps, 160×120 33.5 fps.

| Res | frame | raster | SPI (hidden) | clear+fill | fps |
|---|---|---|---|---|---|
| 320×240 | 66.7 ms | 41.7 | 15.5 | 10.3 | 15.0 |
| 240×180 | 45.5 ms | 25.5 | 9.2 | 5.9 | 22.0 |
| 160×120 | 29.9 ms | 13.4 | 4.3 | 2.4 | 33.5 |

For comparison, the same table at the point this decision was first written
(after tier 1 + RGB565, before de-indirection): 90.6 / 59.0 / 35.6 ms, and the
first pre-optimisation figures were 143.4 / 88.6 / 49.0.

The rasteriser is **63 % of the frame at 320×240** and there is no conversion
pass at all: the framebuffer is RGB565 and is pushed directly.

Two corrections to the original estimate below:

- **The display cost is not a constant offset.** The panel receives 320×240
  worth of pixels once a lower-res framebuffer is scaled for the screen, so
  240×180 and 160×120 win on raster and clear traffic, not on SPI
  (`04-platform-spec.md` §1.3).
- **The scanout is entirely off the critical path.** Its size matters less
  than the `clear+fill` column, which is PSRAM the main thread competes with.
  RGB565 cut that column in half (21.4 → 10.3 ms at 320×240).

> **2026-11-30: 160×120 is now a full-panel mode.** `tdeck-soft-160x2` renders
> 160×120 and repeats each pixel into a 2×2 block, so the whole panel is used
> (integer scale, unlike 240×180's 4:3). In BOB it runs at 10.9 fps against 4.7
> at 320×240, with 52 ms of the 92 ms frame in the rasteriser; the game logic
> outside the rasteriser is 40 ms at either resolution, which is why the frame
> ratio is 2.3× and not 4×. `bench/RESULTS.md`, same date.

**Would change if:** item 8 (fixed point) or item 9 (dual-core band split)
lands where `optimization_plan.md` predicts. 240×180 is at 22 fps now; 30 fps
needs about another 40 % off the raster, which one of those two should give.
Note also that frame 30 is the cheapest scene in the game — the title screen
is 1.8× the raster — so this table is a lower bound and the decision should be
re-taken on that scene before it is frozen.

---

## D4 — Fixed point or float in the rasteriser?

**Recommendation (revised 2026-11-30): float for all per-pixel work. Q16.16 is
implemented behind `-DESP_SOFT_FIXED`, but measured 23 % slower on the S3.**

The original case was that the S3 has an FPU, so float is not catastrophic, but
fixed point would give deterministic comparisons, use the 32-bit MACs better,
and avoid `__divsf3`/`__eqsf2` calls. It was built and measured on the board;
the FPU wins. The paragraphs below are the original rationale, kept because
they describe a target without an FPU; the measurement is at the end of this
section.

**Measured support for this (2026-11-29), and a correction.** The inner loop
did call `1.f / p[3]` per fragment, and replacing it with `recip0.s` + two
Newton steps cut the 320×240 raster from **75.9 to 65.2 ms** — so the float
divide really was 10.7 ms, 14 % of the raster. But it was **not** the ~255-cycle
`__divsf3` of the earlier estimate: 10.7 ms over 88,796 fragments is ~29
cycles/fragment, which is libgcc's software divsf3 being far better than that.
The earlier "~255 cycles" figure came from the emulator and is wrong by an
order of magnitude; discount D4's motivation accordingly.

What remains is still a strong case, but for different reasons: measured **178
cycles per fragment tested** with only 22 % of fragments sampling a texture, so
the cost is z-test, colour combine and stores, not divides. Float compares
already compile to `__eqsf2`-free inline code in the hot loop, so the win has
to come from the 32-bit MACs and from getting the interpolants into registers —
i.e. from structure, not from removing library calls. Fixed point is still the
recommended end state, but it is a tier-2 item now, not the headline one.

**Updated after RGB565 (2026-11-29).** The RGB565 store did not change the
cycles/fragment (179 → 178) and cost the raster 1.5 ms, because a blend has to
unpack the stored 565 destination. So the store is now three shifts and a
16-bit write, and the remaining cost is unchanged in character: two indirect
calls (`draw_fn`, `cur_shader->combine`) and float interpolant updates. That
makes item 6 the prerequisite — folding the combiner into the `rast_fn_N`
variants is what lets a fixed-point loop keep its interpolants in registers
instead of a `float p[nprops]` array in PSRAM-backed stack.

**Built and measured (2026-11-30), and rejected.** `-DESP_SOFT_FIXED` holds a
complete Q16.16 fragment loop (integer interpolants, Q8.24 depth, integer
combiner and sampler). At 320×240 in BOB it measures **209.8 ms / 228 cycles
per fragment against 169.9 ms / 185 for float**. Removing the texture path
accounts for +27.7 ms of the +39.6 ms: a Q16.16 multiply is four instructions
(`mull`+`mulsh`+`ssai`+`src`) where the FPU does `mul.s`, `add.s` and
`trunc.s` in one cycle each. The loop has no float compares to remove — its
z-test and clamps are already integer — so the predicted win does not exist on
this core. `bench/RESULTS.md` has the full table (including `-O2` and the
constant-index variant). The switch stays for a target without a 1-cycle FPU.

**Would change if:** the target CPU loses its FPU (or gets a multi-cycle float
multiply), or the loop is restructured so the interpolants live in registers
rather than a `p[]` array whose address is passed to the combiner. It is not
bug-prone and it is easy to gate: `tools/compare_frames.py` compares two builds'
pixels exactly (0/76,800 after RGB565), so a future fixed-point build can be
held to the same standard rather than to "looks about right".

---

## D5 — Audio on its own core, or folded in?

**Recommendation: own core (core 0) at top priority, until measured.**

Correctness first: a missed audio deadline is audible, a missed frame is not.
Fold it into core 1 only if the phase-2 benchmark shows it is < 2 ms/frame,
in which case the whole second core becomes available for rasterisation.

---

## D6 — Keep `gfx_pc.c` or rewrite the display-list interpreter too?

**Recommendation: keep it.**

It is 1 865 lines, handles matrix stacks, lighting, near-plane clipping, the
combiner selection and the VBO assembly. It measured ~0.66 M instructions/frame
(0.7 % of the raster cost). Rewriting it would be weeks of work for < 1 % of
frame time and a large correctness risk.

**Would change if:** its float transform becomes a measurable cost on Xtensa
(it should not at ~1 000 verts/frame). Measure in phase 3 before touching it.

---

## D7 — Assets linked into the app, or a separate flash partition?

**Recommendation: separate `.assets` output section placed at the partition
offset, flashed separately, read through the flash cache.**

Avoids `esp_partition_mmap` plumbing, avoids OTA bloat, keeps the app image
~1.2 MB. See `05-memory-and-flash.md` §3.2.

**Would change if:** you want OTA updates, in which case the assets belong in
the app image (and the image is 8 MB, which is fine for a 16 MB part with one
OTA slot).

---

## D8 — Save to NVS, LittleFS, or SD?

**Original recommendation here: LittleFS, on the grounds that NVS is
wear-unfriendly for frequent writes. Implemented instead: NVS.**

Reality turned out to differ from the estimate, and NVS is the better fit for
this size of data:

- The whole save is **512 bytes**, one blob. LittleFS on a 1 MB partition
  spends a filesystem's worth of code and mount time to store half a kilobyte.
- Wear is not actually a problem at this size. The game writes on a star or a
  door, not per frame, and NVS's page-level wear levelling across a 16 KB
  partition is far more than enough for a handheld's lifetime.
- NVS needs no filesystem, so it cannot fail to mount, which removes the
  failure mode the SD option was rejected for.

Measured: the image loads with one `nvs_get_blob` at boot (before the first
frame, so it does not appear in the benchmark) and the 30-frame checksum is
unchanged. See `esp_save.c` and `08-testing-and-debug.md` §5.ab.

Note this is the *save* decision. If a config file arrives later
(`04-platform-spec.md`), that is still an open question — it is larger, edited
by hand, and a different access pattern.

---

## D9 — Bilinear texture filtering?

**Recommendation: no. Nearest only.**

4× the texture fetches for a look SM64 never had (the N64 had only a 3-point
filter on some textures). The DOS port already recommends disabling it.

---

## D10 — Disable the skybox?

**Recommendation: yes by default, with a solid or gradient background.**

It is a large fill cost, and its visual contribution at 240×180 is small. The
car demo's cyclorama gradient is the model. Make it configurable so you can see
what you are losing.

---

## D11 — Frameskip strategy?

**Recommendation: skip the *render*, never the *logic*.**

SM64's physics and animation are tied to a 30 Hz tick; skipping logic changes
gameplay (and breaks the determinism test). Render every other frame if needed.
The port's `configFrameskip` already exists; on this hardware it should also
skip the scanout, i.e. don't push a frame you didn't render.

**Measured consequence (2026-11-29).** Rendering every other frame does *not*
halve the frame time, because the 30 Hz logic tick still has to run: at 320×240
the floor is the 26.4 ms engine + 31.3 ms SPI = 57.7 ms even if the rasteriser
were free and the push still happened. Skipping the scanout too is what makes
frameskip work, and only if the panel keeps the last frame (ST7789 does).

---

## D12 — Which device drives the stick, and which drives the camera?

**Decision: keyboard drives buttons *and* the stick (WASD); the trackball
drives the four C buttons.**

This is the reverse of the original plan, which followed the console mental
model (trackball = analog stick). The console model is wrong here for a
physical reason: a trackball emits an **impulse** — a flick and then nothing —
while SM64's movement wants a **sustained deflection**, so a trackball stick
means the player must keep flicking to keep walking. WASD held down *is* a
sustained deflection, and it is exactly a D-pad with working diagonals, which
SM64 plays fine on.

SM64's camera, meanwhile, already consumes four discrete C-button presses with
its own hold-and-repeat logic in `camera.c`. A trackball pulse maps onto that
directly, so the camera benefits from the impulse input instead of fighting it.

**Cost:** 0.5 ms of a 90.8 ms frame (0.6 %), measured A/B, checksum unchanged.
Polling runs at 50 Hz on core 0 *below* the scanout task: on core 1 it cost
2.1 ms/frame by stealing CPU from the rasteriser (`bench/RESULTS.md`).

**Would change if:** a proportional camera turns out to matter more than
discrete steps. The change is local to `s_c_hold_frames` in
`src/platform/esp_input.c` — scale the hold by recent pulse rate.

---

## D13 — Ship without audio if needed?

**Recommendation: yes, that is a legitimate shipped state.**

`enable_sound=false` works in the port today. The game is fully playable
silent. Do not let audio block a graphics milestone.

---

## D14 — Use the ESP32 emulator (esp-emu)?

**Recommendation: yes, for functional work only — never for timings.**

It boots the real `merged.bin` through the real ROM, renders the actual ST7789
stream to a PNG on the host, captures I2S to a WAV, and gives working GDB on
both cores with symbolised crash backtraces. That makes phases 4, 5a and 6
(display, audio plumbing, storage) developable without a board, and turns the
visual-regression loop into a file diff.

It is **not** a performance model. Measured: it charges a float divide ~36
cycles against a real ~255 (a 7× understatement of the project's single most
important optimisation), integer divide 3 cycles against a real 4–8, models
PSRAM reads as exactly as fast as internal SRAM, and executes the two cores in
series so parallel work takes 2× as long rather than 0.5×. Every *direction*
is right and every *magnitude* is wrong, so phase 2 and every number in
`bench/RESULTS.md` must come from the board.

The one exception found later (2026-11-29): **SPI scanout** is within ~20 % of
the board, because the hardware is wire-bound at `pixels × 16 / clock` and the
emulator models the clock proportionally. Treat its push times as a rough
budget; everything compute-bound is still unusable.

**Would change if:** a future release models per-instruction timing, cache
hierarchy and parallel harts. Watch the release notes; the emulator is
actively developed and this verdict is version-specific (tested on 1.3.0).

---

## D15 — Skip the intro cutscene with a pre-seeded save file, not a code patch?

**Decision: yes. `esp_save.c` plants a minimal valid file A at first boot, and
the game skips the intro on its own.**

The intro is not a skippable script. It is a Mario action (`ACT_INTRO_CUTSCENE`)
selected in `init_level()` by exactly one condition — whether save file A
exists. So "the intro plays" and "file A is empty" are the same fact in this
codebase. Writing a valid file A therefore skips it with **no change to the
decompilation at all**, which keeps the "decomp stays unmodified" rule intact
and survives upstream merges.

The seam is a deliberate one in the game's design, too: the intro is the
"first time on this cartridge" sequence, and the game already has a concept of
a file that exists but has never been played.

**What is planted:** the file-exists flag and the four cap flags, nothing else.
No stars, no coin scores, no unlocked doors — so the castle is closed and the
first star is genuinely the first star. Files B/C/D are left empty and still
show "NEW".

**Implementation constraints** (each one cost time when missed; see
`08-testing-and-debug.md` §5.ab):

- The block must carry the game's signature, or `save_file_load_all()` erases
  it at boot. The game sums `size - 2` bytes *including* the magic, so the
  magic must be written before the sum.
- EEPROM addressing is in 8-byte units with partial transfers. Supporting only
  whole-image reads/writes makes every save return -1 while boot reads work.
- Seed only when the image is blank, or a real save is overwritten each boot.

**Also in this change:** saves now persist. The backend moved from a static
array (lost on reset) to NVS, which this partition table already reserves
(0x9000, 16 KB) — the image is 512 bytes, so size was never the issue.

**Cost:** none measurable. NVS reads are one 512-byte blob read at boot, before
the first frame; the 30-frame checksum is unchanged at `23795095`.

**Would change if:** the intro turns out to matter for testing it. It is one
`-D` away — remove `-DSM64_FAKE_SAVE_FILE` and erase NVS, and the intro is
back. That also makes the flag reversible for the case where a future change
needs to exercise the intro path.

---

## D16 — How to skip the intro, title and file select for development?

**Decided (2026-11-30): a compile-time level id, `-DSM64_BOOT_LEVEL=LEVEL_*`,
implemented by replacing the entry script in the platform layer.**

The file select is the slowest part of the edit/test cycle: every run costs the
splash, the Mario head and several button presses before a frame can be looked
at. The flag replaces `levels/entry.c` with a script that jumps to
`level_main_scripts_entry` (the shared preload) with the level register set,
and uses the game's debug level-select state so the menu script exits
immediately. It is the route the debug stage-select screen already takes, so no
new game-side mechanism is invented.

Measured: Bob-omb Battlefield at 239.0 ms engine / 195.8 ms raster per frame
over 30 frames; the flag-off build still reproduces the title-screen checksum
`23795095` exactly.

**Alternatives rejected:**
- **Patch `levels/entry.c`** — the decomp tree stays unmodified; that is a
  standing rule, and rebasing on upstream has to stay clean.
- **Copy the 45-model preload into the platform file** — it works, but it is 50
  lines of upstream data that would silently rot when the model set changes.
  Jumping into the existing script avoids that.
- **Synthetic controller input through the title/file select** — timing-
  dependent, and it would still cost the splash screen's fixed frames.
- **A runtime setting / NVS key** — the point is a build you can flash without
  touching storage; a compile-time value is also the only thing that can select
  a level before the first frame.

**Caveats recorded:** debug level-select mode stays on (pause → exit goes to
stage select), act 1 only, `LEVEL_UNKNOWN_*` are stubs, and it pairs with
`SM64_FAKE_SAVE_FILE` for a valid file. Implementation and usage are in
`src/platform/esp_boot_level.c` and `08-testing-and-debug.md` §5.ad.

**Would change if:** level work turns into a workflow that needs a different
act or a checkpoint. Then the flag grows an act number (or a spawn node), not a
new mechanism.

---

## D17 — Audio output, and where the synthesis runs?

**Decided (2026-11-30): MAX98357A over I2S at 32 kHz stereo; synthesis on a
core-0 task kicked inside `exec_display_list()` and joined after `gfx_run()`;
writable sound data in PSRAM, filled from a flash copy at boot.**

This is the experimental first sound build, enabled only on
`env:tdeck-soft-160x2` (`-DESP_AUDIO`).

- **Hardware:** the Plus board's MAX98357A is on `BCLK`=GPIO7, `WS`=GPIO5,
  `DOUT`=GPIO6, with the peripheral rail on GPIO10. `SimpleTone` in
  `~/docs/T-deck/examples/` is the reference.
- **Why the synthesis task is not independent:** the US audio path reads
  sequence-player state that `level_script_execute()` has just written, so it
  must not overlap game logic. It *can* overlap the raster, and the raster is
  inside `game_loop_one_iteration()`: `display_and_vsync()` calls
  `exec_display_list()`, which calls `gfx_run()`. Kicking the task there and
  joining after `gfx_run()` makes the join **6–13 µs**; the first version kicked
  after `game_loop_one_iteration()`, which is *after* the raster, and paid the
  full synthesis time (join 24.8 ms).
- **Measured cost, 160×2 BOB:** silent 87–90 ms/frame; audio ~105 ms (+17 ms,
  ~19 %). Synthesis is 43–46 ms and hidden under the 50–65 ms raster; the cost
  is PSRAM contention (the 2.37 MB sound data and 201 KB audio heap share the
  bus with the framebuffer). Reverb costs 10 ms of synthesis but 0 ms of frame
  there, so it stays on; `-DESP_AUDIO_NO_REVERB` is available.
- **Volume:** software shift, boot value 1/8 (-18 dB), adjustable at runtime
  from the keyboard (`I` = quieter, `O` = louder, one step per press); the amp
  gain is resistor-set.
- **Sound data:** the arrays are patched in place, so they are writable PSRAM;
  a byte-identical flash copy (`.incbin`) is copied in at boot (2,371 KB,
  224 ms). The generated headers must be `--bitwidth 32` for this target.

**Alternatives rejected:**
- **Synthesise on core 0 during game logic** — races the sequence players.
- **Keep the PC-port call after `game_loop_one_iteration()`** — that is after
  the raster, so synthesis is serial; measured 24.8 ms join versus 7 µs.
- **Put the sound blobs in flash** — `patch_audio_bank()` writes them; first
  attempt faulted with `LoadProhibited` at the `gSoundDataRaw` address.
- **Use the host's 64-bit sound data** — `ALSeqData` embeds a pointer; the
  32-bit loader reads the 16-byte entries as 8-byte ones and computes a garbage
  offset (`EXCVADDR 0xf9501eb1`). Regenerated with `--bitwidth 32`.
- **A fixed ring target** — 100 ms underran once the frame was 114 ms; the
  target is now previous frame + 20 ms, clamped to 60–400 ms.

**Would change if:** the frame budget needs the last 17 ms back (then 22.05 kHz
output, a lower polyphony cap, or `esp-dsp` — see `04-platform-spec.md` §3.6),
or a non-US audio version is added (the kick/join placement assumes the US
synchronous path).

---

## D18 — Audio overload policy: cap polyphony, and never starve IDLE0

**Decided (2026-12-01): clamp `maxSimultaneousNotes` to 10 in every audio
preset before `audio_init()`, and yield one tick after 20 ms of synthesis in
the audio task.**

The free-running title screen crashed every ~25 s with a task-watchdog abort
(`bench/RESULTS.md`, 2026-12-01). It was not memory corruption: the core dump
shows the synthesis task in a normal ADPCM frame, and both IDLE0 and the
monitor task were healthy. The title theme layers voices in to 15-16; a
544-sample block costs about **2.3 ms fixed + 1.0 ms per voice**, while the
block is 17.0 ms of audio, so the stock 16-voice preset crosses real time at
~14-15 voices. Past that the ring can never refill, the top-up loop runs its
16-block maximum forever, the 400 ms target cap is reached, the frame follows
synthesised audio time, IDLE0 never runs, and the watchdog aborts.

> Since D22 the synthesis rate is 22.05 kHz: the block is 374 samples for the
> same 17 ms and costs 31 % less, so the 10-voice cap now has more margin.

- **Why cap instead of tuning the ring:** the ring target is only a cushion.
  If production is below consumption, no target can help; the work per second
  has to come down. Polyphony is the cheapest, most predictable lever (cost is
  linear in voices), and the presets are already writable globals. The cap is
  applied before `audio_reset_session()` because that also sizes the note
  pools and `gMaxAudioCmds`.
- **Why the yield:** it is the safety net. It costs at most 5 % (1 ms per
  20 ms at the 1 kHz tick) and guarantees IDLE0 can feed the 5 s watchdog, so
  any future overload becomes a slow frame instead of a panic. The synthesis
  task is priority 4 on core 0; without a block it can own the core for as
  long as the mixer takes.
- **Default 10:** 0.62-0.72x real time, ~30 % headroom for PSRAM contention.
  12 is the documented step up (0.82x) via `-DESP_AUDIO_MAX_NOTES=12`, for
  builds that want the extra voices more than the margin.

**Measured after:** title screen free-run for 100 s, one boot, zero watchdog
resets, frame 78-138 ms (~10.5 fps), synth 56 ms/frame (flat), join ~6 ms,
notes <=10, 0 dropped bytes. The 30-frame build is unchanged (36.1 ms engine,
16.2 ms raster, checksum `08e53f8f`).

**Alternatives rejected:**
- **Smaller/larger ring target** — does not change the production rate.
- **`-DESP_AUDIO_NO_REVERB` alone** — ~13 % of a block; 15-16 voices still
  cross real time at ~0.9x, and the title raster is too short for reverb to be
  free there.
- **22 050 Hz output** — would cut ~30 %, but the engine's buffer parameters,
  resampler and the platform's block size all have to agree; a larger change
  than this fix, and still not enough for 16 voices with reverb.
- **Letting the join time out and carrying on** — game logic would race the
  sequence-player state that `create_next_audio_buffer()` reads.
- **Dropping the audio task's priority below IDLE0** — at the same priority
  IDLE0 and the synthesiser would time-slice 50/50, doubling synthesis time.

**Would change if:** the mixer gets cheaper (esp-dsp, a lower output rate, a
faster sample path), in which case the cap can go back up and the yield
threshold can be relaxed.

---

## D19 — Every long-running core-0 task must block; the scanout yields too

**Decided (2026-12-01): `push_task()` calls `vTaskDelay(1)` after every pushed
frame, and the I2S feeder yields a tick if a write makes no progress.**

The file-select screen rebooted on the task watchdog (`bench/RESULTS.md`,
2026-12-01). It was the same failure shape as D18 on a different task: IDLE0
on core 0 did not run for 5 s. `disp_push` (priority 2) always had a queued
frame because that screen renders faster than the panel can be fed, and
LovyanGFX's 512-byte DMA chunk loop busy-waits on `SPI_USR` with no blocking
point. The task therefore stayed runnable for the whole screen.

- **Why yield rather than reprioritise:** putting `disp_push` below IDLE0 would
  time-slice it against the idle task and halve the panel rate; putting the
  game or input above it would preempt the transfer. The transfer itself has no
  useful blocking point inside LovyanGFX, so the task must yield between jobs.
- **Cost:** <=1 ms per displayed frame, <=6 % of the 15.5 ms 320x240 push. The
  30-frame title build is unchanged within noise (36.1 -> 36.2 ms engine) and
  the checksum is identical.
- **Switch:** `ESP_DISPLAY_PUSH_YIELD_MS` (default 1, 0 reproduces the old
  behaviour) in `esp_display.cpp`.
- **Feeder:** the `vTaskDelay(1)` on a zero-progress `i2s_channel_write` is a
  safety net, not the observed cause; without it a stopped channel would be a
  tight priority-3 retry loop.

**Not the audio synth.** On that screen the mixer was at <=10 voices,
10-20 ms per kick, `slow 0`, and the core dump showed `audio_synth` blocked on
its kick semaphore. The sample rate was not lowered; 22.05 kHz remains a
future cost lever, not a watchdog fix.

**Would change if:** LovyanGFX gains a blocking DMA path, or the scanout moves
to a dedicated SPI/DMA engine that sleeps on completion.

---

## D20 — Held inputs come from the live matrix; the accumulator only catches taps

**Decided (2026-12-01): `esp_input_read()` ORs the last polled key matrix into
the frame's key word, and keeps the 20 ms accumulator only for taps that begin
and end between polls.**

A held jump key bounced (release+press every frame) in areas whose frame time
was shorter than the 20 ms input poll. The accumulator was cleared by one
frame's read and not re-filled until the next poll, so the following frame saw
the key up and the one after that saw it down again.

- The live matrix is two aligned 32-bit loads (the 5×7 matrix is 35 bits) and
  is already the level state the engine wants; the accumulator still catches a
  tap that is gone before the next poll.
- The volume-key edge detection uses the same ORed words, so a held key still
  steps volume once (`s_action_prev_lo/hi` remember it).
- **Rejected:** polling faster (more I2C bus time on core 0 for the same
  level information), and latching the last state in the engine (an engine
  change, and it loses short taps).
- The user confirmed holding jump is now one jump after the change.

---

## D21 — Report the frame in four buckets; the display-list walk is renderer work

**Decided (2026-12-01): frame-time reports use `-DESP_FRAME_PROFILE` to split
engine time into raster / display-list walk / clear+fill / game logic, and the
walk is treated as a renderer target rather than "engine overhead".**

On BOB 320x240 the split is **170.0 / 26.5 / 5.5 / 12.0 ms**. The walk times
`gfx_sp_vertex` (8.3 ms) and `gfx_sp_tri1` (15.0 ms) separately; the rest is
command decode. The instrumented run is ~5 ms slower than the default build,
mostly from the per-triangle timer, so treat the split as indicative; the
walk total (26.5 ms) is the solid number. Per-triangle setup alone is ~7 % of
the frame and is invisible in `esp_soft_raster_us`. At 160x2 (audio on) the same walk is **37.2 ms of a
119.8 ms frame (31 %)**: the raster scales with pixels, the front end does not.
That makes the front end the first target for the play mode, not the band
split.

- **Why:** the previous "engine outside the raster = 43 ms" lumped 26.5 ms of
  renderer front-end work with 12 ms of game logic. That pointed optimisation
  at objects/physics instead of the renderer.
- **Cost:** the switch adds ~2 timer reads per vertex and per triangle
  (+2.7 % frame time), so it is for attribution, not absolute timing. The
  default build is unchanged and still checksums `5b1965b5`.
- **Superseded in part (D23):** those hooks were `esp_timer_get_time()`, which
  costs ~2 µs per call here; with two calls per G_TRI1 that is ~10 ms/frame
  charged to "tri setup". The hooks now read CCOUNT and the buckets add up to
  the frame. Corrected 160×2 split: raster 62.8, walk 28.9 (vertex 9.3, tri
  setup 13.1, decode 6.5), logic 13.1 - the walk is ~29 ms (27 %), not 37 ms
  (31 %). The ratio is still the point: the front end does not scale with
  pixels.
- **Opaque blend read fast path rejected:** `-DESP_SOFT_OPAQUE_FASTPATH` is
  bit-identical (checksum `5b1965b5`) but measures 169.8 ms against 170.0 ms
  raster. The 47.3 ms plotter cost is the store/traffic, so the next attack is
  banded internal-RAM rendering, not read elimination.

**Would change if:** the band split or internal-RAM banding moves work off the
raster, in which case the walk becomes a larger share and gets the next slot.

---

## D22 — Synthesis and I2S run at 22.05 kHz; the block size scales with the rate

**Decided (2026-12-01): the synthesiser and the I2S clock run at 22 050 Hz, not
32 kHz. `gAudioSessionPresets[].frequency` is overridden to the same value
before `audio_init()`, so the engine resamples its 32 kHz assets and pitch is
unchanged. The PCM block size is a duration (17 ms), which is 544 samples at
32 kHz and 374 at 22.05 kHz.**

Measured A/B, BOB 160×2 free-run, 90 s each: synthesis **51.7 → 37.7 ms/frame
(-27 %)**, frame mean **111.1 → 105.6 ms**, std-dev 15.4 → 7.2 ms, max
162 → 128 ms. The median is within noise because the 66.9 ms raster already
hides the synthesis; the win is less PSRAM contention and less preemption of
the 80 ms-wall scanout. Ring drops and slow kicks stay at 0.

- **Why it is safe:** `heap.c` derives `resampleRate = 32000/frequency` and
  `playback.c` scales note frequency by `32000/gAiFrequency`, so the output
  pitch does not change. The 11 kHz Nyquist limit is above what the T-Deck's
  small speaker reproduces.
- **Why the block size must scale (this bootlooped the first attempt):** the
  engine splits a block into `gAudioUpdatesPerFrame` chunks, and each chunk
  must fit `DEFAULT_LEN_1CH` (0x140 bytes = 160 mono samples). At 22.05 kHz
  the engine's frame target is 368 and `updatesPerFrame` is 3, so a 544-sample
  block makes 181-sample chunks, overruns the staging buffer and corrupts
  static data. It surfaced as `gfx_rapi == 0` in `gfx_flush`, not as an audio
  symptom. Keep the duration, not the count.
- **Cap unchanged:** polyphony stays at 10. At 22.05 kHz the same 17 ms block
  carries fewer samples, so the real-time margin improves; there is no reason
  to raise the cap for this speaker.

**Would change if:** a listening test finds the resampling audible on the
speaker (it should not), or if a future renderer change makes the synth the
critical path (then `-DESP_AUDIO_NO_REVERB` has the next 13 %).

---

## D23 — The front end caches 1/w per vertex, and the profiler counts cycles

**Decided (2026-12-01): `LoadedVertex` stores `w_inv`; the texture-size and
aspect divides are hoisted or replaced by exact reciprocals; and the
`-DESP_FRAME_PROFILE` per-command hooks read CCOUNT, not `esp_timer_get_time()`.**

The renderer front end (transform + cull + per-triangle setup) was the first
target for the 160×2 play mode. Profiling it properly showed two things:

- **The work was divides.** Per BOB frame the path transformed 4034 vertices,
  took ~2450 G_TRI1 commands and pushed ~1060 triangles, spending ~33 000 float
  divides: 19.6k in the space-screen cull (`x/w`, `y/w` for three vertices),
  6.4k on `u/tex_width`, 3.2k on `1/w` in the VBO pack, 4.0k on the aspect
  ratio. `__divsf3` is a ROM call at ~30 cycles, so the cull alone was 2.5 ms.
  The cull is now eight multiplies against the cached 1/w (only the sign of the
  cross product is used, so its 1-ulp rounding cannot change a pixel), and the
  other divides are gone or replaced by exact reciprocals.
- **The profiler was lying.** `esp_timer_get_time()` costs ~2 µs per call on
  this part; two calls per triangle over ~2450 triangles is ~10 ms/frame that
  the "tri setup" bucket blamed on the renderer. The hooks now read CCOUNT
  (~2 cycles) and convert to µs, and the free-run report prints the same
  buckets as the 30-frame summary.

Measured A/B on the board (free-run BOB, no input): **320×240 202.85 →
198.93 ms (−1.9 %)**, 160×2 silent 87.86 → 85.48 ms, 160×2 with audio 105.76 →
104.34 ms (−1.3 %). Checksums unchanged at both resolutions
(`5b1965b5`, `16dc3537`), so the change is bit-identical.

- **Why the exact reciprocals are safe:** a tile size that is a power of two
  has an exact reciprocal, so `u * (1/2^k)` is bit-identical to `u / 2^k`; the
  code only takes that path when `(w & (w-1)) == 0` and divides otherwise. At
  4:3 the aspect scale is exactly 1.0, so that one changes nothing at all in
  the shipping resolutions.
- **Why the play build gains least (1.4 ms vs 3.9 ms at 320×240):** it is the
  only configuration running the synthesiser on core 0, and the front end is
  the part that streams the vertex array out of PSRAM. The CPU-bound saving is
  partly absorbed there. Not separated into its own experiment yet; the three
  configurations also cover different numbers of game frames, so only each
  pair is comparable.
- **What is left:** the front end is ~22 ms of a 104 ms frame at 160×2. It is
  now dominated by loads/stores, PSRAM latency and FPU dependency chains around
  a 12-multiply transform, not arithmetic. Software-pipelining the vertex loads
  is the only remaining idea of size, and it is unmeasured.

**Would change if:** a change to `LoadedVertex` (it grew by 4 bytes) becomes
awkward for a future geometry path, or if a resolution with a non-4:3 aspect
becomes a shipping target - that is the one place where the cached scale is not
bit-identical, so re-check the checksum there.

---

## D24 — Do not move the z buffer to internal SRAM at 160x2

**Decided (2026-12-01): the depth buffer stays in PSRAM at every resolution.
The internal-RAM z buffer was built, measured and reverted.**

At 160x120 the z buffer is 38,400 bytes and internal DRAM looked like an easy
win for the depth clear. Measured on the board (free-run BOB, silent, two builds
in one session): **frame 87.59 -> 87.58 ms** - nothing - while the clear bucket
went from ~1.9 ms to **59 us** (-1.8 ms). The saving exists but does not reach
the frame; the clear is not on the critical path, and the double-buffered
scanout on core 0 overlaps it.

- **It does not fit easily.** A static `.bss` array overflows `dram0_0_seg` by
  34 KB, and the internal heap's largest block is 30 KB, so the buffer has to be
  two 19,200-byte chunks with a per-access `idx < 9600` compare. That works, but
  it drops the largest internal free block from 30 KB to 11 KB.
- **The cost is the risk.** 38 KB of internal RAM is the only headroom the
  display and audio tasks have; spending all of it for 0.0 ms measurably invites
  an allocation failure that only shows up on a different build flag
  combination (for example enabling `-DESP_FRAME_PROFILE` or a bigger staging
  buffer).
- **The fragment traffic was already the small half.** The 320x240 raster split
  has framebuffer RMW at 47.3 ms and z mixed into a 71.8 ms bucket, and 160x2
  fragments are the cheapest in the project. If internal RAM is spent on the
  rasteriser, the 320x240 banded framebuffer (plan item 3) attacks a measured
  store cost instead.

**Would change if:** z traffic ever becomes the dominant raster bucket at a
shipping resolution, or if internal RAM stops being the binding constraint
(for example a board revision with more DRAM available to the app). The full
number set is in `bench/RESULTS.md` 2026-12-01.

---

## D25 — Dual-core band split on at every resolution; worker priority 3

**Decided (2026-12-10): the rasteriser splits each flush by screen band
between the calling core (1) and a worker task pinned to core 0 at
priority 3, with a per-flush adaptive split row. On by default
(`-DESP_SOFT_DUALCORE`, header default in `gfx_soft.h`).**

Measured on the board (BOB, 30 frames from boot, default builds, this
session's final code): **320x240 engine 205.80 -> 169.57 ms (-17.6 %),
raster 167.81 -> 130.63 ms**; **160x2+audio engine 100.87 -> 100.81 ms**
(neutral). Checksums identical to single-core at both resolutions
(`5b1965b5`, `16dc3537`); free-run 160x2 stable with 0 dropped audio bytes.

- **Bit-identical is a design constraint, not luck.** The split only skips
  *shading* for out-of-band rows; the float edge/prop accumulation runs
  row-by-row exactly as single-core. The first version clamped the band
  into the triangle setup and extrapolated props in one shot — 504 pixels
  off by 1-2 LSB below the split. Also, the in-place VBO viewport
  transform happens once, on the calling core, before the worker is
  released; both cores then only read the buffer.
- **The split row is adaptive per flush** (row weights from tri bboxes,
  accumulated during the transform pass). Most of the 81 flushes/frame
  carry a handful of triangles; a fixed midpoint left join-wait at
  60 ms/frame. Adaptive: 1.5-2 ms. A minimum-tri threshold was tried and
  removed — 1-2 tri flushes include sky quads worth 55 ms/frame.
- **Priority 3, not above the synth.** Prio 5 cut 160x2 raster wall to
  53.5 ms but inflated walk+logic by 22 ms through PSRAM contention
  (engine 114.2 vs 102.7 ms), so the worker stays below the synth (4) and
  level with the feeder (3). At 160x2 core 0 is synth-saturated and the
  split is neutral; at 320x240 (silent) it is worth 36 ms/frame.
- **Known costs:** own-time sums are ~233 CPU-ms vs 169 single-core at
  320x240 (shared PSRAM port contention); the frag/pass/texel stat
  counters race between cores and under-report by a few percent in dual
  mode (pixels unaffected). Worker stack 2K words, HWM ~1K words measured.

**Would change if:** the play build moves to a resolution where core 0
has slack (the split should start paying there too), or if stat counts
become load-bearing again (make them per-core then).

---

## Open questions I could not answer offline

1. **Does an ESP32-S3 SM64 port already exist?** A forum post claims an
   "ESP32 S3 port by Vegueta1". GitHub search returns zero results for
   `sm64 esp32` and user `Vegueta1` has no public SM64 repo. **Unverified.**
   If it exists it is the single most valuable reference; worth another look
   before starting phase 3.
2. ~~What drives the speaker on this T-Deck revision?~~ **Resolved 2026-11-30:
   a MAX98357A I2S amplifier** on BCLK=7/WS=5/DOUT=6. The Plus docs list only
   the ES7210 microphone ADC; the amp is on the same bus. See D17.
3. **Actual `create_next_audio_buffer` cost on the S3.** **Measured
   2026-11-30:** 43–46 ms per 160×2 BOB frame when overlapped with the raster
   (33–36 ms with reverb off); it was ~25 ms when run serially after the raster.
   The overlap is worth ~12 ms/frame. See D17 and `bench/RESULTS.md`.
4. **Whether `gfx_pc.c`'s near-plane clip path or the rasteriser's is the slow
   one.** Your DOS-port note about 95 ms/frame for a floor quad may be the
   *fan generation* in `gfx_pc.c` or the rasteriser's own clipping. Phase 3
   profiling distinguishes them, and the fix differs.
5. **Per-level peak memory.** Only measurable once levels load on-device
   (phase 8), but instrument from phase 7.
