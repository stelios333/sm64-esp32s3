
# 04 — Platform specification

Display, input, audio, storage, config. This is the layer that turns the
engine into a program that runs on your desk. Most of it exists in
`~/tdeck-3d/firmware` and should be lifted rather than rewritten.

---

## 1. Display

### 1.1 Panel

ST7789, 320×240, SPI. From your `tdeck-3d` setup:

| Signal | GPIO |
|---|---|
| CS | 12 |
| DC | 11 |
| SCK | 40 |
| MOSI | 41 |
| MISO | 38 (shared; GRAM readback works but is lossy at the LSB level) |
| Backlight | 42 |

**Gotcha (already known to you):** the panel's native orientation is portrait;
the car demo sets `memory_width=240, memory_height=320, panel_width=240,
panel_height=320` and rotates. For SM64 you want landscape 320×240 on screen,
so configure the panel the same way and rotate 90° in the scanout address
window, or use `setRotation`.

### 1.2 Frame buffer architecture

The intended scheme (three buffers, all internal) is the car demo's:

```
framebuffer  (internal SRAM, RGB565, W*H*2)   <- renderer writes
z-buffer     (internal SRAM, uint16, W*H*2)   <- renderer writes
staging      (PSRAM, W*H*2)                   <- memcpy target for scanout
```

**What is actually implemented (2026-11-29)** is two buffers, both in PSRAM,
with no staging buffer at all — the rasteriser writes RGB565 straight into a
double-buffered framebuffer and the push task DMAs that framebuffer to the
panel. Internal RAM cannot hold them yet (§`05-memory-and-flash.md`).

Rationale, from your measurements:

| Operation | Internal | PSRAM |
|---|---|---|
| memcpy | 372 MB/s | 22.2 MB/s (measured) |
| memset | 746 MB/s | 34.9 MB/s (measured) |
| GDMA copy | — | 39.5 MB/s (measured) |

The renderer's random-access z-buffer traffic and the per-frame clear are
**10–20× faster in internal RAM**. The PSRAM copy is sequential (fast) and
happens once per frame while the SPI transfer runs.

The PSRAM figures are board measurements (`[mem]` lines at boot,
`bench/RESULTS.md`). `memcpy` is *slower* than `memset` for the obvious reason:
it reads and writes. That matters for the DMA-clear idea — GDMA is only 14 %
faster than CPU stores, and an async memcpy has no memset form, so clearing
through DMA is 2× the traffic. Measured and rejected.

Framebuffer at target resolutions:

| Resolution | fb + z (internal) | framebuffer (565, PSRAM, ×2) |
|---|---|---|
| 320×240 | 150 + 150 KB | 150 KB each |
| 240×180 | 84 + 84 KB | 84 KB each |
| 160×120 | 38 + 38 KB | 38 KB each |

At 320×240 the 300 KB of internal buffers is most of the ~350 KB that is usable
after the IDF and driver overhead — this is the main argument for the lower
resolutions.

> **As measured (2026-11-29).** The implementation keeps the framebuffer (now
> RGB565, so 16-bit) and the z-buffer in PSRAM, because internal RAM has only
> ~70 KB free once the engine is up. There is no staging buffer any more: the
> panel receives the framebuffer directly. Moving the framebuffer and z-buffer
> into internal RAM is part of phase 3/4, and is what makes the scheme above
> affordable; at 320×240 the z-buffer alone (150 KB) does not fit, which is
> why item 10 in `optimization_plan.md` is tied to the resolution decision.

### 1.3 Scanout

```cpp
void pushTask(void*) {
    for (;;) {
        xSemaphoreTake(pushRequest, portMAX_DELAY);
        const uint32_t t0 = micros();
        tft.startWrite();
        tft.setAddrWindow(0, 0, W, H);
        tft.writePixels(pushBuffer, W*H, true);
        tft.endWrite();
        pushUs = micros() - t0;
        xSemaphoreGive(pushDone);
    }
}
```
Pinned to core 0, priority 2. Measured on the board (2026-11-29,
`bench/RESULTS.md`): **31.3 ms/frame at 40 MHz** and **16.1 ms/frame at
80 MHz** for 320×240 — 98 % and 95 % of the theoretical wire time
respectively. The transfer is wire-bound, so there is nothing to optimise below
`pixels * 16 / clock`; the only lever is hiding it.

**Implemented (2026-11-29).** `src/platform/esp_display.cpp` runs the whole
scanout on a core-0 task and double-buffers the framebuffer:

```
rasteriser                 push task (core 0)
----------                 ------------------
frame N: draw into fb[N&1]
  swap_buffers_end(): queue fb[N&1]
  frame N+1: draw into fb[~N&1]
                            writePixels(fb[N&1])    (15.5 ms @ 80 MHz)
```

Each framebuffer has a busy/free semaphore. The rasteriser marks a buffer busy
when it queues it and waits for the buffer it is about to reuse, which was
queued **two** frames earlier; measured wait is **11 µs**. The earlier design
that converted inline and only pushed asynchronously was worse: it measured
104 ms against 102 ms, because the conversion still sat in the frame.

Cost: one extra 300 KB framebuffer in PSRAM (`gfx_soft.c` allocates two, and
only allocates the second when `ENABLE_DISPLAY` is set). Nothing else — the
staging buffers are gone, see below.

**The push task must yield (2026-12-01).** On the file-select screen the game
renders faster than the panel is fed, so `disp_push` always has a queued frame.
LovyanGFX's 512-byte DMA chunks busy-wait on the SPI register inside one push,
so the task had no blocking point and IDLE0 on core 0 starved for 5 s: task
watchdog (`bench/RESULTS.md`, D19). `push_task()` now does `vTaskDelay(1)` at
the end of every job (`ESP_DISPLAY_PUSH_YIELD_MS`, default 1; 0 reproduces the
old behaviour). The cost is <=1 ms per displayed frame and the 30-frame image
is unchanged. The same rule applies to any future long-running core-0 task.

**RGB565 removed both halves of the scanout's memory traffic (2026-11-29).**
Writing RGB565 from the rasteriser deleted the conversion pass, and then the
staging copy that remained was moving exactly the bytes it was about to send,
so the push task now DMAs the framebuffer itself. Consequences, all measured:

- `conv` is **0 µs**; the frame at 320×240 went 102.0 → 90.6 ms.
- **300 KB of PSRAM staging is freed** (two 150 KB buffers).
- The buffer is busy for the whole *transfer* now, not just a copy, so the
  overlap window is narrower. At 320×240 that is 15.5 ms of a 41.7 ms raster
  after tier 2 item 6 (it was 15.5 of 66.1); at 160×120 it is 4.3 ms of
  13.4 ms. Both still fit, but this is the number to watch as the rasteriser
  gets faster (R10) — it is why a very fast rasteriser eventually needs a third
  buffer or a band split.

The intermediate design — 565 framebuffer with a staging copy — measured
96.9 ms, i.e. the copy alone cost 6.3 ms. That A/B env has been removed;
`-DESP_DISPLAY_STAGE` in `esp_display.cpp` still restores the staging path if
the comparison is ever needed again.

Other levers, in order:
1. `SPI` at 80 MHz (measured 15.5 ms; over the ST7789 spec, but confirmed
   artefact-free on this panel, and now the default). There is no useful
   in-between setting: the peripheral does not honour 53 or 60 MHz (they run at
   40), and requests below 40 drop to ~21.7 MHz. **With the async scanout this
   is now worth only 1.5 ms at 320×240** (103.6 ms at 40 MHz against 102.0 at
   80) because the transfer is hidden — keep 80 MHz as headroom for a faster
   rasteriser, not as a target.
2. RGB565 end to end — **done**, see above (102.0 → 90.6 ms). The next
   renderer step, de-indirection of the per-fragment combiner and plotter calls,
   is also done and took the frame to 66.7 ms at 320x240; it is not a display
   change, see `bench/RESULTS.md` and `optimization_plan.md`.
3. Render at 240×180 and scale into the panel's address window. Scaling costs
   no extra SPI time, but it does **not** save any either: the panel still
   receives 76,800 pixels. 160×120/240×180 push only their corner by default,
   so their 15.5 ms figure is not what a full-screen mode would cost.
   **Done for 160×120 (2026-11-30):** `-DESP_DISPLAY_SCALE=2` repeats each
   pixel into a 2×2 block and fills the panel; the doubling pass is 10.5 ms on
   core 0 and the full-panel transfer 18.5 ms, both hidden. 240×180 has no
   integer scale to 320×240 (4:3), so it has no equivalent mode — that is an
   argument for 160×120 when a full-panel image matters. `bench/RESULTS.md`,
   2026-11-30.
4. Use the ST7789's own `MADCTL`/partial display if the panel supports
   windowed scrolling.
5. The T-Deck's SPI bus is shared with SD and LoRa CS lines — **hold those CS
   lines high** or you will corrupt scans. The car demo already does this
   correctly; copy it.

---

## 2. Input

### 2.1 Hardware

From the T-Deck Plus documentation and your notes:

| Input | Interface | Pins |
|---|---|---|
| Keyboard | I²C slave, addr `0x55`, INT on GPIO46 (input-only!) | SDA 18, SCL 8 |
| Trackball | 4 GPIO | 1, 2, 3, 15 |
| Touch | GT911 I²C, INT GPIO16 | — |

Peripheral power (GPIO10) must be high before either device answers. The
display init already asserts it; `esp_input_init()` does too, so the input
module works in a build without a panel.

### 2.2 Mapping to `OSContPad` (implemented 2026-11-29)

The split is **keyboard = buttons + stick, trackball = C buttons**, which is
the opposite of what this section originally guessed. The reason is in §2.4:
a trackball is a bad analog stick and a good camera spinner, and SM64's camera
is built around four discrete C-button presses.

| N64 | T-Deck | Notes |
|---|---|---|
| Stick | `W` `A` `S` `D` | digital, full deflection; diagonals work |
| A | `L` or `Space` | jump |
| B | `J` | punch / kick / grab |
| Z | `K` | crouch / ground pound |
| Start | `Enter` | |
| L | `Q` | camera centre / R mode |
| R | `E` | rarely used by SM64 |
| C up/down/left/right | trackball up/down/left/right | 6 frames of hold per pulse |
| volume down/up | `I` / `O` | keys printed `-` / `+`; audio build only |

The table lives in `s_bindings[]` in `src/platform/esp_input.c` — there is no
config file yet, so that array *is* the keymap. It is resolved to matrix bit
positions once at init, and printed at boot, so a key that is not on the
keyboard shows up as `(KEY NOT FOUND - THIS BINDING IS DEAD)` instead of
silently doing nothing.

The volume keys are not N64 buttons: they are edge-triggered actions in
`esp_input_read()` (`s_actions[]`) that call `esp_audio_volume_down/up()`.
Tap `I` to go one step quieter, `O` to go one step louder; the steps are
1/2, 1/4, 1/8, ... 1/64 and the boot value is 1/8. They exist only when
`-DESP_AUDIO` is compiled in.

Deliberately unmapped: the symbol/ALT/Shift keys, and the trackball *click*.
The keyboard's `main_hud_lut` text entry and the SFX/backlight keys are
future work.

### 2.3 How it is read

Three constraints from the hardware, all of them measured on the board:

1. **The keyboard's key mode is edge triggered.** The ESP32-C3 sends each
   character once and then `0x00`, which is useless for a button you hold.
   So the slave is switched to its **raw mode** (command `0x03`) and the
   5-byte matrix is polled instead: 5 columns × 7 rows, one bit per key.
2. **A frame is 100–300 ms and a poll is 20 ms**, so a tap can start and end
   entirely between two frames. The input task therefore `OR`s every key it
   sees into one accumulator word, and the frame's read *exchanges* it to
   zero. A key pressed and released inside one frame is still caught.
   The frame's key word is the accumulator **OR the live polled matrix**: when
   a frame is shorter than the 20 ms poll, the accumulator alone made a held
   key look released for one frame and pressed again on the next (a held jump
   bounced). The accumulator is now only for taps shorter than a poll. D20.
3. **The trackball's contacts bounce and a frame is far apart.** Pulses are
   counted in GPIO interrupts (not sampled), debounced at 4 ms per direction,
   and turned into a decaying **hold of the C button**, because
   `find_c_buttons_pressed()` in `camera.c` only latches a C button while it
   is down. One flick = one camera step; a spin = repeated steps, capped.

### 2.4 Analog stick feel — and why the stick is on the keys

SM64's movement is tuned for an analog stick, and the original plan here was
to drive `stick_x/stick_y` from the trackball. It is the wrong way round:
a trackball gives **impulse** (a flick, then nothing), while SM64 wants
**sustained deflection** (hold a direction and keep walking). Driving the
stick from a trackball means the player has to keep flicking to keep walking.

WASD as a digital stick is the honest version of that trade: it is exactly a
D-pad with diagonals, and SM64 plays fine on one. The trackball then goes to
the camera, where discrete steps are what the game already asks for.

What is still open is a *response curve* for the camera: `C_HOLD_FRAMES = 6`
means a gentle roll and a hard spin move the camera the same amount per pulse.
Giving each pulse a hold proportional to recent pulse rate would make the
camera feel proportional. That is a tuning change in one constant plus a
small filter, and it needs play-testing, not measurement.

### 2.5 Cost

Measured on the board, 2026-11-29:

| | Frame time | Checksum |
|---|---|---|
| `-DESP_INPUT_DISABLED` | 90.81 / 90.88 ms | `23795095` |
| input on, core 1, 10 ms, 100 kHz | 92.66 ms | `23795095` |
| input on, **core 0, 20 ms, 400 kHz** | 91.27 / 91.42 ms | `23795095` |

The final configuration costs **0.5 ms of a 90.8 ms frame (0.6 %)**. The
remaining cost is the I²C transaction itself: 384 µs per 5-byte read at
400 kHz, i.e. ~1.9 % of core 0, which shares with the display push. The task
is pinned **below** the push task's priority so a read can never preempt the
15.5 ms DMA that has to overlap with rasterisation.

Nothing in the input path changes the image: the checksum is
`23795095` with input enabled and disabled, so the harness's 30 frames are
deterministic.

### 2.6 Debugging the keymap

Two build switches in `src/platform/esp_input.c`, neither of which changes
runtime behaviour:

- `-DESP_INPUT_SELFTEST` prints every binding decoded from a synthetic
  matrix at boot. This is how the mapping was checked without pressing
  anything: it prints `l -> btn=8000`, `space -> btn=8000`, `w+d -> stick=127,127` and so on.
- `-DESP_INPUT_TRACE` logs the key mask and decoded buttons on every change,
  plus the average I²C read time.

With `TRACE` on, pressing each key in turn produced exactly one line per key
with the expected bit set, and rolling the trackball produced the four C bits
in `btn`. That is the on-board proof that the hardware path works; the
selftest only proves the decode.

---

## 3. Audio

### 3.1 Hardware — implemented 2026-11-30

The T-Deck Plus has a **MAX98357A** I2S class-D amplifier (the base-board
schematic shows the same part; the Plus documentation only mentions the ES7210
microphone ADC). It is on the I2S bus:

| signal | GPIO |
|---|---|
| BCLK | 7 |
| WS / LRCK | 5 |
| DOUT | 6 |
| peripheral rail enable | 10 (must be high) |

`~/docs/T-deck/examples/SimpleTone/` is the reference example; the display
driver also raises GPIO10, but the audio path does it independently.

### 3.2 Format and buffering — implemented

**22.05 kHz** stereo s16 (D22). The synthesiser is told the same rate through
`gAudioSessionPresets[].frequency`, so the engine resamples its 32 kHz assets
and pitch is unchanged. The game produces **17 ms blocks**: 376 samples
(1,504 bytes) at 22.05 kHz (374 rounded up to a multiple of 4 samples so the
PIE copy/volume paths stay 16-byte aligned), 544 samples (2,176 bytes) at the
old 32 kHz. The
count scales with the rate on purpose — see the `DEFAULT_LEN_1CH` note below.
The I2S driver is the IDF `i2s_std` API (Arduino core 3.x deprecated the old
`driver/i2s.h`):

```
sample_rate   = 22050
bits          = 16
slots         = stereo (Philips / standard I2S)
dma_desc_num  = 8
dma_frame_num = 240         (~10.9 ms per descriptor at 22.05 kHz)
auto_clear    = true        (zeros on underrun, not stale audio)
```

A 64 KB PSRAM ring (743 ms at 22.05 kHz) sits between synthesis and the
driver. The synthesis target is **not** a fixed depth: it is the previous
frame's wall time plus 20 ms, clamped to 60–400 ms, converted to bytes with
`ESP_AUDIO_BYTES_PER_MS` (88 at 22.05 kHz, 128 at 32 kHz). A fixed 100 ms
target underran in BOB at 160×2, where a frame is ~114 ms; one frame of audio
is the minimum.

**Do not keep the sample count when changing the rate.** The US synth splits
a block into `gAudioUpdatesPerFrame` chunks and each chunk must fit
`DEFAULT_LEN_1CH` (0x140 bytes = 160 mono samples). At 22.05 kHz the engine
target is 368 and `updatesPerFrame` is 3, so 544 samples make 181-sample
chunks, overrun the staging buffer and corrupt static data (it showed up as
`gfx_rapi == 0` in `gfx_flush`). `SAMPLES_HIGH/LOW` are therefore durations
(17 ms / 16.5 ms), not constants. D22 and `bench/RESULTS.md` 2026-12-01.

Volume is a software right-shift of the samples, `ESP_AUDIO_VOLUME_SHIFT`
default 3 (1/8 = -18 dB). The MAX98357A's gain is set by its SD_MODE resistor;
there is no software gain control. The default was quiet on the board.

### 3.3 `AudioAPI` — implemented

`src/platform/esp_audio.c` implements the four calls over the ring:

- `init()` — GPIO10, I2S channel, ring, feeder task. Returns false on failure;
  the platform then keeps `audio_null` and the game is silent.
- `buffered()` — bytes queued in the ring (not yet handed to the driver).
- `get_desired_buffered()` — 100 ms fallback; the frame loop overrides it with
  the adaptive target above.
- `play()` — scales and copies into the ring, wakes the feeder. Never blocks
  on the I2S DMA.

A core-0 feeder task (priority 3) blocks in `i2s_channel_write()` and drains
the ring in 512-byte chunks.

### 3.4 Where the synthesis runs — implemented, and why it is there

A core-0 task at priority 4, but it is **not** independent of the game loop:
the US audio path reads sequence-player state that `level_script_execute()` has
just written, so it cannot overlap game logic. It can overlap the raster.

The raster runs inside `game_loop_one_iteration()`: `display_and_vsync()` calls
`exec_display_list()` after game logic, and `gfx_run()` rasterises there.
`exec_display_list()` therefore kicks the synthesis task before `gfx_run()` and
joins after it. Measured join: **6–13 µs**. Kicking after
`game_loop_one_iteration()` (the first attempt) is after the raster and costs
the full synthesis time (join 24.8 ms).

`exec_display_list()` is called once per frame on this build. If the engine
grows another call site, the kick/join placement has to be revisited.

The synthesis task yields one tick after 20 ms of work. At the 1 kHz tick that
costs at most 5 % and guarantees IDLE0 runs, so a mixer overload slows the
frame instead of tripping the 5 s task watchdog (D18).

### 3.5 Sound data

The runtime arrays must be **writable**: `patch_audio_bank()` and
`alBnkfNew()` patch instrument/wavetable pointers in place. They live in
`.psram_bss`; a byte-identical flash copy (`esp_sound_rom.c`, `.incbin`) is
copied in at boot: **2,371 KB in 224 ms**. The generated binaries must be
`--bitwidth 32` for this 32-bit target — the host's 64-bit headers crash the
loader (`bench/RESULTS.md`, 2026-11-30). The app partition is 14 MB to hold the
flash copy.

### 3.6 Cost, and the levers if it needs to be cheaper

At 160×2 in BOB the audio build averages **105.6 ms/frame** against 87–90 ms
silent (measured 2026-11-30), so audio still adds ~16 ms. The synthesis itself
is **37.7 ms/frame at 22.05 kHz** (51.7 ms at 32 kHz) and is hidden under the
66.9 ms raster; the cost is PSRAM contention, because the 2.37 MB sound data
and the 201 KB audio heap share the bus with the framebuffer. Lowering the
rate cut the synthesis 27 % and the frame mean 5 % (111.1 → 105.6 ms), with a
much tighter worst case (max 162 → 128 ms).

**The number that decides whether audio is stable:** a 17 ms block costs about
**2.3 ms fixed + 1.0 ms per active voice** at 32 kHz (title screen, measured);
at 22.05 kHz the same block has 31 % fewer samples, so the real-time margin is
better. At 32 kHz the stock preset's 16 voices crossed real time at ~14-15
voices; past that the ring can never refill and the frame follows synthesised
audio time until the watchdog aborts. Polyphony is capped at **10** before
`audio_init()`, and the task yields as above. Both are D18; the crash and the
measurements are in `bench/RESULTS.md` 2026-12-01.

Levers, in measured order:
1. **`-DESP_AUDIO_NO_REVERB`** — cuts synthesis from ~45 to ~35 ms by zeroing
   `reverbWindowSize` in all 18 presets. It did **not** change the 160×2 BOB
   frame (still hidden under the raster), but it helps when the raster is
   short (title screen, 16 ms). About 13 % of a block.
2. **`-DESP_AUDIO_MAX_NOTES=n`** — default 10; 12 is ~0.82x real time with
   less margin. Voices above the cap are not played.
3. ~~22 050 Hz output~~ — **done and default (D22).** Cuts synthesis 27 %
   (51.7 → 37.7 ms/frame) and the frame mean 5 %; the block size had to scale
   with the rate or the synth's staging buffer overruns.
4. **`esp-dsp`** (v1.8.0 is already linked by the Arduino core) — checked
   2026-12-15 against the measured op split: **no drop-in fit**. The envelope
   mixer is 40 % of synth (6.3 of 15.8 ms/frame at 160×2 BOB, reverb off),
   ADPCM 13 %, the 4-tap polyphase resampler 13 %, copies 4 %; esp-dsp has no
   envelope mixer, no ADPCM decoder, and its fixed-decimation FIR / float
   resamplers do not match the N64 fixed-point polyphase path. Only
   `dsps_memcpy_aes3`/`memset_aes3` map (ceiling <0.7 ms). Speeding the synth
   means bespoke S3 PIE code for `aEnvMixerImpl`/`aResampleImpl`, not esp-dsp.
   Full split: `bench/RESULTS.md` 2026-12-15 (later still).
5. **Drop the SFX player**, keep music, as a last resort.

**Implemented audio pass (2026-12-15).** Synthesis is now **7.97 ms/frame**
(was 15.13 ms, -47.3 %) on 160×2 BOB with reverb off; engine 63.55 → 57.65 ms,
raster 29.13 → 23.16 ms (less core-0/PSRAM contention), wall 64.03 → 58.11 ms,
checksum `13a47a70` unchanged, **0 dropped audio**. The pass uses Xtensa `clamps`
for `clamp16`, `mulsh`/`mull` for the envelope ramp, a PIE 8-lane vector
envelope recurrence with a saturated fast path and PIE `qacc` dry mix, inlined
US command setters, PIE `mixer_copy16`/interleave, a direct PSRAM sample DMA
bypass, 16-byte-aligned ring/synth buffers with PIE volume scaling, and
internal-DRAM note/synthesis storage (up to 20 notes, heap fallback kept).
Host mixer harness bit-exact; temporary randomized board selftest `fails=0`
(removed from shipping source). 320×240 silent checksum `4e7549fe` unchanged;
free-run 510+ frames with `slow 0`, `dropped 0`. Scalar ADPCM/resampler
unrolling was slower and reverted; PIE ADPCM remains unshipped pending
overflow-equivalence proof. Full table: `bench/RESULTS.md` 2026-12-15 (audio
pass).

---

## 4. Storage

### 4.1 Save file (implemented 2026-11-29: NVS)

The PC port's `src/pc/ultra_reimplementation.c` stores the save with
`fopen("sm64_save_file.bin")`. On this target that cannot work: there is no
filesystem mounted when `save_file_load_all()` runs.

**Implemented: NVS, one blob.** The image the game expects is 512 bytes
(`EEPROM_SIZE`), stored and loaded with `nvs_get_blob`/`nvs_set_blob` in the
stock `nvs` partition at `0x9000` (16 KB, already in `partitions.csv`).
`src/platform/esp_save.c`.

The original recommendation in this section was LittleFS, on the grounds that
NVS blobs rewrite a whole entry per write and SM64 saves often. That concern
did not survive contact with the size: the save is **one 512-byte blob written
on a star or a door**, not per frame, and NVS's page-level wear levelling over
16 KB is ample. LittleFS would add a filesystem and a mount failure mode to
store half a kilobyte. Reasons and the reversal are in `00-decisions.md` D8.

**Two details that are easy to get wrong** (both cost time; see
`08-testing-and-debug.md` §5.ab):

- **EEPROM addresses are in 8-byte units and transfers are partial.** The game
  writes one 56-byte save block at a time, addressing it as
  `((u8 *)block - (u8 *)&gSaveBuffer) / 8`. An implementation that accepts only
  whole-image transfers returns -1 for every save while boot reads still
  succeed — progress is lost with no error.
- **Save blocks are signed.** `save_file_load_all()` erases any block whose
  magic or checksum fails, so anything written outside `save_file.c` must
  reproduce `add_save_block_signature()` exactly.

**First boot seeds file A** so the intro cutscene is skipped on a blank device
(`-DSM64_FAKE_SAVE_FILE`, on by default; `00-decisions.md` D15).

### 4.2 Config

Mirror `configfile.c`'s option list into a struct persisted with the same
LittleFS shim. Keep the `key = value` text format — it is human-editable on
the SD card, which is genuinely useful for tuning `screen_width` etc. on
device.

Options that matter on this port:

| Option | Default | Note |
|---|---|---|
| `screen_width` / `screen_height` | 240/180 | **must** match a compiled-in resolution set |
| `draw_sky` | false | big fill win |
| `draw_distance` | 6000 | view-space far plane in world units, 0 = level's own (up to 30000); measured −21 % engine at 320×240, see `bench/RESULTS.md` 2026-12-15 |
| `texture_filtering` | false | must be false, no bilinear |
| `enable_fog` | true | cheap; but configurable |
| `enable_sound` | true | |
| `frameskip` | 30 | |

### 4.3 Assets

See `05-memory-and-flash.md`. Short version: a read-only partition containing
the extracted assets, `mmap`ed through the flash cache, with `const` pointers
so nothing is copied to RAM.

---

## 5. Timing

**Measured frame budget** (`-DESP_FRAME_PROFILE`, BOB, free-run medians,
2026-12-01 after the front-end change of D23):

| bucket | 320×240, silent | 160×2, audio 22.05 kHz |
|---|---|---|
| scanline raster | 161.3 ms | 62.8 ms |
| depth clear + sky fill | 5.1 ms | 1.9 ms |
| display-list walk | 25.9 ms | 28.9 ms |
| - vertex transform/lighting | 8.4 | 9.3 |
| - triangle setup (cull + VBO pack + clip) | 10.7 | 13.1 |
| - command decode | 6.8 | 6.5 |
| game logic | 10.3 ms | 13.1 ms |
| **frame** | **202.9 ms** | **107.2 ms** |

The instrumented builds are ~1-3 % slower than the default ones (code layout
plus the per-command counters), and a 30-frame run from boot is ~4 % slower
again because it charges the texture-cache warm-up to the frame (`170.0` was
the old 30-frame raster figure at 320×240). Use free-run medians for renderer
A/Bs and 30-frame runs for checksums (`5b1965b5` at 320×240, `16dc3537` at
160×2). The 15.9 ms SPI push is fully hidden behind the frame. See
`bench/RESULTS.md` and D21/D23.

> Before D23 these hooks used `esp_timer_get_time()`, ~2 µs per call, which put
> ~10 ms/frame of hook cost into "triangle setup" and made the walk look a
> quarter larger than it is. The buckets are CCOUNT-based now and add up to the
> reported frame, which is the check to make before trusting a split.

`GfxWindowManagerAPI.get_time()` returns seconds as `double`. Implement as:

```c
static double esp_get_time(void) {
    return esp_timer_get_time() * 1e-6;
}
```
`esp_timer_get_time()` is a 64-bit microsecond counter with 1 µs resolution —
plenty. **Note:** the SDL backend prints frame stats using `double`; that code
can be dropped, but be aware `double` maths on the S3 is software-emulated and
slow (~100+ cycles). Keep it out of anything per-frame. The rasteriser must not
use `double` at all.

---

## 6. Task and priority table

| Task | Core | Priority | Stack | Notes |
|---|---|---|---|---|
| audio synth | 0 | 4 | 6 KB | `create_next_audio_buffer`, kicked/joined in `exec_display_list` |
| audio out | 0 | 3 | 2 KB | ring -> I2S DMA; yields on a zero-progress write |
| input | 0 | 1 | 3 KB | polls at 50 Hz; below scanout on purpose |
| game + raster | 1 | 1 | 8 KB | Arduino `loopTask`; no helper band |
| scanout | 0 | 2 | 3 KB | SPI DMA; yields one tick per pushed frame (D19) |

Input is on **core 0 and below scanout**, which is the opposite of the
original plan (*core 1, priority 3, 500 Hz*) and was changed because it was
measured:

- On core 1 it competes with the rasteriser for the CPU. At 10 ms/100 kHz it
  cost **2.1 ms of a 90.5 ms frame** (90.5 → 92.7 ms).
- On core 0 it only competes with the scanout push, whose 15.5 ms of DMA has
  to overlap with rasterisation or the frame grows. Putting input *below* the
  push in priority means a 384 µs I²C read can never preempt that DMA; being
  occasionally late costs nothing because the frame only samples the pad once.
- 500 Hz was also unnecessary. The engine reads the pad once per frame
  (100–300 ms here), and the accumulator catches taps between polls, so 50 Hz
  catches any human press. Halving the rate and going to 400 kHz I²C brought
  the whole cost to **0.5 ms/frame (0.6 %)**, checksum unchanged.

What is *not* changed: the trackball is still read by interrupt and drained
per poll, not sampled, so a 300 ms frame cannot drop its pulses.

Stack sizes are guesses from the car demo; **measure high-water marks**
(`uxTaskGetStackHighWaterMark`) and adjust. The game's own stack usage is
inside the memory pool, not the FreeRTOS task stack, so the task stacks only
need to hold the platform layer and the rasteriser's locals (`buf_vbo` is
static, not stack).
