# 09 — Using esp-emu (Espressif's ESP32 emulator) in this project

**Verdict: use it, but only for the half of the project that is not about
speed.** It is an excellent *functional* development environment and a
worthless *performance* one. That split happens to line up almost exactly with
this project's phase structure, so it is a real win — just not the win it looks
like at first glance.

Everything below was measured on `esp-emu 1.3.0` against a real PlatformIO
ESP32-S3 build, not read off the documentation.

---

## 1. What was actually tested

A stock PlatformIO `framework = arduino` project for
`board = esp32-s3-devkitc-1`, `memory_type = qio_opi`, 16 MB flash, 8 MB PSRAM,
built with the ESP32-S3 GCC 14.2 toolchain already installed, then merged with
`esptool merge-bin` and booted:

```sh
esp-emu --chip esp32s3 --firmware merged.bin --psram-size 8M \
        --elf firmware.elf --timeout 60s --exit-on "DONE"
```

It boots the **real mask ROM**, the real 2nd-stage bootloader, and the app, and
prints the usual boot log (`rst:0x1 (POWERON)`, `entry 0x403c88b8`). Every
result below is from that setup.

---

## 2. What works — and is genuinely useful here

### 2.1 It boots your firmware, unmodified

No source changes, no emulator-specific shims, no "port to the emulator" step.
The same `merged.bin` you would flash goes in. This means **it tests the actual
artifact**, which is the only kind of emulation worth having.

### 2.2 Memory *capacity* is modelled correctly

```
heap_caps_get_total_size(MALLOC_CAP_INTERNAL)  -> 393000 B
heap_caps_malloc(300 KB, MALLOC_CAP_INTERNAL)  -> NULL      (correct)
heap_caps_malloc(200 KB, MALLOC_CAP_INTERNAL)  -> succeeds  (correct)
PSRAM present, 8 MB, detected by esp_psram
```

So the **R3 (internal SRAM exhaustion)** risk can be exercised for real: if the
layers, the partition table and the allocation pattern do not fit, the emulator
will tell you, because the *sizes* are right. Only the *speeds* are wrong.

### 2.3 Partition tables, flash mapping, and LittleFS all work

A custom `partitions.csv` with a 6.6 MB `assets` partition, a 1 MB `littlefs`
partition and a coredump partition enumerated correctly, and
`esp_partition_mmap()` returned a readable mapping at the right offset.

Save files work. Two things to know:

- The partition **subtype must be `littlefs`**, not `spiffs`, or
  `esp_littlefs` refuses to find it.
- Arduino's default `LittleFS.begin(true)` looks for a partition labelled
  `spiffs`. Use `LittleFS.begin(true, "/littlefs", 10, "littlefs")`.

After that, write/read/reopen a file round-trips, and `--save-state` persists
flash across runs, so a **save → reboot → load** test is possible without a
board.

### 2.4 The display pipeline produces real PNGs

This is the most valuable feature for this project. With `--cosim-tcp` plus the
`lcd-view` device, an `esp_lcd` + ST7789 driver on the **real T-Deck pins**
(`SCLK 40, MOSI 41, CS 12, DC 11`) draws into a PNG:

```sh
esp-emu --chip esp32s3 --firmware merged.bin --psram-size 8M \
        --cosim-tcp 127.0.0.1:5641 &

python3 ~/esp-emulator/tools/cosim-tcp.py 5641 lcd-view \
        --cs 12 --dc 11 --out frame.png --every 0.4
```

Verified: a 320×240 gradient with a white rectangle came out pixel-correct in
`frame.png`. **This means you can see what the rasteriser draws, on the host,
with no camera pointed at a screen.** Combined with the host reference capture
tool in `08-testing-and-debug.md`, that is a real visual-regression loop.

Caveat: the viewer must be attached **before** the firmware draws, or the
frames are lost. Start the emulator, attach the viewer, then reset the chip.

### 2.5 Audio comes out as a WAV

`--i2s-wav out.wav` captures the I2S transmit stream using the stock
`i2s_std` driver. A 440 Hz tone written at 32 kHz came out at **439.6 Hz** in
the WAV, correct amplitude, correct channel count.

So the **audio path** can be developed and listened to on the host. What it
cannot tell you is whether `create_next_audio_buffer` fits in the frame budget
(§3.2).

### 2.6 Input devices

`--i2c-dev 0:0x55` makes the keyboard's I2C address ACK, so the T-Deck
keyboard driver initialises. The `press` device presses a GPIO for a measured
number of emulated milliseconds, so button and trackball edges can be scripted.

### 2.7 GDB is real

`--gdb 3333` gives a working GDB stub with the installed
`xtensa-esp32s3-elf-gdb`:

```
(gdb) info threads
  1  Thread 1 (CPU#0 [halted])   esp_cpu_wait_for_intr ()
* 2  Thread 2 (CPU#1 [running])  systimer_ticks_to_us ()
(gdb) p counter
$1 = 46281
(gdb) bt
```

Both cores are threads, symbols and line numbers resolve, variables read
correctly. For a port whose failure mode is "wild pointer deep inside the game's
own memory pool", this is far better than `printf`.

### 2.8 Crashes are diagnosed properly

A store to `0x12345678` produced:

```
Firmware abort: StoreProhibited
CPU fault at PC=0x42001BCF after 123282826 cycles
Backtrace:
  #0  0x42001bcf in _Z5setupv () at main.cpp:6
```

with `EXCVADDR=0x12345678` in the log. That is exactly the information needed
for R9 (compiler/UB divergence) and for pool corruption.

### 2.9 The profiler works (but read §3 first)

`--trace run.json --elf firmware.elf` records per-task CPU time and sampled
hot functions, viewable in Perfetto or via `tools/trace-view.py`. It confirmed
the dual-core scheduling behaviour — which is also how the biggest limitation
was found.

### 2.10 The S3 SIMD instructions are bit-exact

`ee.vld.128.ip`, `ee.vst.128.ip`, `ee.vmul.s16`, `ee.vmul.u16`,
`ee.vmulas.s16.accx` all produced correct results, **provided `SAR` is zero**.
The emulator faithfully models the `SAR` shift, which is real silicon
behaviour — if `SAR` is left dirty from earlier code, `ee.vmul.s16` silently
shifts its result. That is a genuine hardware hazard the emulator reproduces,
and a trap worth knowing about if the rasteriser ever uses the PIE unit.

---

## 3. What does not work — and why it rules out phase 2

### 3.1 Instruction costs are wrong in the ways that matter, and right in one that misleads

Subtracting the measured loop baseline (16.04 cycles/iteration of pure loop
overhead), the marginal cost of each operation is:

| Operation | esp-emu | Real S3 |
|---|---|---|
| integer multiply | **3.0** | ~1 |
| integer divide | **3.0** | ~4–8 |
| float multiply | **1.0** | ~1 |
| float divide | **36.1** | **~255** |
| `recip0.s` | **2.0** | ~2 |

Two things follow, and they pull in opposite directions.

**The good news:** the emulator is not flat after all — it models FP divide as
expensive (36 vs 1), so it does reproduce *that* a float divide is bad. My
first pass concluded "float divide = integer multiply = 10.27 cycles" by
measuring latency-bound loops without subtracting the loop overhead; that was
my error, and this table is the corrected version.

**The bad news, and it is still disqualifying:** the **magnitude is 7× off**
(36 vs ~255). A float divide costs 36× a multiply here and 255× on silicon.
So the emulator will show the fixed-point rewrite gaining *something*, but it
will systematically **understate** the gain by roughly 7×, which is exactly the
wrong direction for the project's single most important optimisation decision.

And it does not model what the divide is being replaced *with* at any
meaningful resolution: `recip0.s` is 2 cycles here against ~2–5 on silicon
(close), but one Newton–Raphson step is charged the same as any multiply, so
the whole `recip0.s`+NR sequence shows ~4 cycles against a real ~5–8. The
comparison the plan actually needs (`03-renderer-spec.md` §4: 255 → 5) is
therefore visible in *sign* but not in *size*.

Integer divide, at 3 cycles, is also 2× too cheap; the plan's advice to avoid
64-bit divides for edge setup (`03-renderer-spec.md` §2) is understated too.

And there is a third bias, which is the most dangerous of all because it is the
subtle one: **integer multiply is charged 3 cycles against a real ~1.** The
whole renderer design is *fixed-point*, i.e. built out of integer multiplies.
So the emulator makes fixed-point code look 3× more expensive per multiply while
understating the float divide it removes by 7×. Both biases push the same way:
**toward "fixed point isn't worth it", which is the opposite of the truth.**
If you ever benchmark this renderer in the emulator for a decision, it will
argue against the correct architecture twice over.

### 3.2 There is no memory hierarchy at all

Sequential read bandwidth, cache-warm, identical code:

| Buffer size | Internal SRAM | PSRAM |
|---|---|---|
| 4 B | 58 cycles | 58 cycles |
| 1 KB | 6178 cycles | 6178 cycles |
| 64 KB | 394413 cycles | 393847 cycles |
| 256 KB | 1576891 cycles | 1576315 cycles |

They are the **same to within 0.1 %**, at every size up to 256 KB. Real
silicon: internal ~372–746 MB/s, PSRAM ~33–57 MB/s — a **10–20× gap**.

Consequences:

- The emulator cannot show that deleting the 197 KB of `gfx_soft.c` lookup
  tables helps (R3). The tables are in internal RAM in both worlds; only on
  silicon does that push something else into PSRAM.
- It cannot show that a hot-texture window in internal RAM beats PSRAM (R5).
  This is the single most decision-relevant measurement in the project and the
  emulator is blind to it by construction.
- IRAM vs flash placement is also invisible: `IRAM_ATTR` and flash code ran in
  **553304682 vs 553304681 cycles** — one cycle apart over a half-billion-cycle
  loop.

### 3.3 The two cores run in series, not in parallel

This one is subtle and would have caused a nasty surprise. Holding total work
constant and splitting it across the two cores:

```
one core, 60 M iterations:                 5763 ms emulated
two cores, 30 M iterations each:           5763 ms emulated   (ideal: 2881)
```

Identical. The emulator models both harts sharing one execution slot, so
**emulated time behaves as a single core**. Wall-clock on the host is unchanged
either way.

The **entire dual-core banded-rasteriser design** (`01-architecture.md`,
`03-renderer-spec.md` §7, and the working `RasterWorker.hpp` it is based on)
depends on the two cores being ~2× parallel. The emulator will report a 2×
regression for the correct design and a 1× result for the wrong one, i.e. it
incentivises exactly the wrong architecture.

### 3.4 SPI timing is the one number that transfers

Measured on the T-Deck (2026-11-29, `bench/RESULTS.md`), full-frame RGB565
transfer through LovyanGFX vs. the emulator's `esp_lcd_panel_draw_bitmap`:

| Frame | Clock | Wire time | T-Deck measured | esp-emu |
|---|---|---|---|---|
| 320x240 | 40 MHz | 30.7 ms | 31.3 ms | — |
| 320x240 | 80 MHz | 15.4 ms | 16.1 ms | — |
| 240x180 | 40 MHz | 17.3 ms | 17.8 ms | 20.8 ms |
| 240x180 | 80 MHz | 8.6 ms | — | 12.5 ms |

The hardware is wire-bound: 98 % of the theoretical transfer time in every case,
so there is nothing to optimise below that. The emulator is within ~20 % of that
at 40 MHz, so an earlier "~4× too slow" reading in this document was wrong — it
compared against 5.2 ms for 240x180, which is below the bus's own wire time for
that many pixels (17.3 ms at 40 MHz) and therefore cannot be a real transfer
time. Use the emulator's numbers as a rough scanout budget when no board is
attached; the board's are the real ones, and they are almost exactly
`pixels × 16 / clock`.

### 3.5 Emulation speed

Roughly **0.8× real time** for compute-bound code (2.88 s emulated took 3.67 s
wall; 9.22 s emulated took 11.25 s wall). That is fine for interactive
development — the emulator is marginally *slower* than the chip, so nothing
feels artificially fast — but it also means you are not buying wall-clock
speed. You are buying **no-flash-cycle iteration** and **host-side
observability** (PNG, WAV, GDB, traces, saved flash state).

---

## 4. What this changes in the plan

### 4.1 Phase 2 cannot be done in the emulator. Full stop.

`02-roadmap.md` phase 2 is the go/no-go benchmark, and its whole point is
`real silicon, not a model`. §3.1–§3.4 above mean the emulator would produce
numbers whose magnitudes are wrong by 2×–7×, and confidently so. A "36 cycles
vs 255 cycles" error on the one optimisation the whole renderer plan is built
around is not a rounding error, it is a wrong answer.

The gate stays: **measure Jet's fixed-point rasteriser on the actual T-Deck.**
Do not accept an emulator number for it.

### 4.2 Phases 4, 5 and 6 can be developed in the emulator first

These are the platform phases (display + input, audio, storage). None of them
is performance-critical in a way the emulator distorts, and all of them are
slow and fiddly on real hardware:

| Phase | In the emulator | Why it works |
|---|---|---|
| 4a Display bring-up | ⚠️ | `esp_lcd` + ST7789 → PNG, but **not for LovyanGFX**: it drives CS as a plain GPIO, so no transfer is routed to `lcd-view` (§5.2). The driver still runs; only the capture is lost. |
| 4b Input | ✅ | `--i2c-dev` keyboard ACK, `press` device for buttons |
| 5a Audio plumbing | ✅ | I2S → WAV, verify rate/channels/amplitude |
| 5b Audio *cost* | ❌ | §3.1; needs hardware |
| 6 Storage/saves | ✅ | LittleFS + `--save-state` save→reboot→load |

This is the real scheduling gain: **the platform layer can be built and
debugged before the rasteriser exists**, because it does not depend on it. It
converts a serial plan into a partially parallel one, and it removes the
"flash, watch, guess" loop from the least interesting work.

### 4.3 It is the reference harness for the renderer's correctness, not speed

Once a frame capture is wired up, every rasteriser change can be checked
against a stored image **on the host, in seconds**. For this build that is the
UART `[frame]` dump (`08-testing-and-debug.md` §5.x), not the PNG path — see
§5.2. That is the `08` visual
regression loop, and the emulator makes it cheap. Perf still comes from the
board.

### 4.4 It makes the determinism test easy

Emulated time is deterministic: three runs of the same firmware produced
byte-identical `ccount` and identical fixed-point physics state
(`px=-543042296 py=1249476000 vx=150037 vy=49989` every time). So
`08-testing-and-debug.md` §2's 2 000-frame determinism trace can run in the
emulator as a **first** check (has the Xtensa build diverged from the host
build?) before it is ever run on hardware. Compiler-divergence bugs (R9) will
show up here.

### 4.5 Phase 1 was developed this way, and it worked

The whole phase-1 bring-up — link, boot, 60 frames, memory layout — was done in
`esp-emu`. Three consecutive runs produced identical output
(`draw_calls=350`, `triangles=48386`, 236,337 µs for 60 frames), which is what
made the memory bugs tractable: a corrupt-heap crash reproduced the same way
every time and could be bisected with GDB against the ELF. Every bug listed in
`02-roadmap.md` phase 1's status block (DROM segment count, `Serial.printf`
deadlock, un-zeroed `NOLOAD` PSRAM, the heap/`.psram_bss` overlap) was found
here, not on the board. The 253.874 fps is the one number from that work that
must never be quoted as a result.

The same firmware, timed the same way, then ran on a bare ESP32-S3 N16R8 at
**9.170 ms/frame of engine time against the emulator's 3.322 ms** — 2.8×
optimistic, with a dummy renderer and before any of the float-heavy work that
§3.1 says the emulator models worst. The triangle count was bit-identical
(48,386), which is the useful part: behaviour transfers, cost does not.

---

## 5. Practical setup notes

### 5.1 A working recipe, verified end to end

With the PlatformIO toolchain already installed (`~/.platformio`):

```sh
# 1. build
pio run -e tdeck         # board profile; uncomment tdeck-emu in platformio.ini
                         # to rebuild with -DSM64_EMU=1

# 2. merge into one flash image at the offsets your partition table implies
cd .pio/build/tdeck
~/.platformio/packages/tool-esptool/esptool \
    --chip esp32s3 merge-bin -o merged.bin \
    --flash-mode dio --flash-freq 80m --flash-size 16MB \
    0x0 bootloader.bin 0x8000 partitions.bin 0x20000 firmware.bin

# 3. run
esp-emu --chip esp32s3 --firmware merged.bin --psram-size 8M \
        --elf firmware.elf --timeout 60s --exit-on "DONE"
```

Note the esptool binary is `esptool` (v5 CLI), not `esptool.py`, and its
options are `--flash-mode/--flash-freq/--flash-size` with dashes. The older
`tool-esptoolpy/esptool.py` in `~/.platformio/packages` does **not** support
`esp32s3`.

### 5.2 Frame capture, verified

```sh
# terminal 1
esp-emu --chip esp32s3 --firmware merged.bin --psram-size 8M \
        --cosim-tcp 127.0.0.1:5641 --timeout 120s

# terminal 2, immediately (the viewer must attach before the firmware draws)
python3 ~/esp-emulator/tools/cosim-tcp.py 5641 lcd-view \
        --cs 12 --dc 11 --out frame.png --every 0.4
```

If the panel uses LovyanGFX rather than `esp_lcd`, the capture still works as
long as the SPI controller drives the real CS pin. A driver that bit-bangs CS
as a plain GPIO will *not* be routed to the viewer — the emulator says so at
attach time ("no single chip select went to no part").

**This project's display driver is the second case, verified 2026-11-29.**
LovyanGFX adds its SPI device with `spics_io_num = -1`
(`platforms/esp32/common.inl:1102`) and drives chip select as a plain GPIO, so
Espressif's emulator routes no transfer to `lcd-view`: it attaches, warns
"no single chip select went to no part", and reports `0x0, 0 windows, 0
transfers` while the firmware pushes thousands of frames. The PNG path from
§2.4 was verified here against an `esp_lcd` driver, not against this one.
Frames are compared through the UART instead: `-e tdeck-soft-dump` and
`tools/compare_frames.py` (`08-testing-and-debug.md` §5.x).

### 5.3 Audio capture, verified

```sh
esp-emu --chip esp32s3 --firmware merged.bin --psram-size 8M \
        --i2s-wav /tmp/out.wav --timeout 30s --exit-on "DONE"
```

Produces a standard 32 kHz / 2 ch / 16-bit WAV of the I2S TX stream. Confirmed
against a 440 Hz test tone (measured 439.6 Hz).

### 5.4 Other notes

- **Merged image:** `0xe000 boot_app0.bin` is not needed and PlatformIO does
  not produce it.
- **PlatformIO is fine.** No ESP-IDF installation is required; the emulator
  only ever sees the merged binary.
- **Do not use `pkill -f esp-emu`** in a shell that also matches your own
  command line — kill by PID. (Cost me two aborted runs.)
- Rebuild *and* re-merge after source changes; a stale `merged.bin` is the
  easiest way to debug the wrong program.
- `--exit-on "DONE"` plus `--timeout` makes it usable in a script.
- `--psram-size 8M` matches the N16R8. `--chip esp32s3` is required.

---

## 6. Summary table

| Question | Answer |
|---|---|
| Can it boot the real firmware? | **Yes**, unmodified, through the real ROM |
| Can it validate memory *capacity*? | **Yes** (393 KB internal heap, malloc failures correct) |
| Can it validate memory *bandwidth / placement*? | **No** — PSRAM is as fast as SRAM |
| Can it measure renderer performance? | **No** — every magnitude is wrong |
| Can it measure the dual-core benefit? | **No** — cores are serialised |
| Can it measure scanout cost? | **Roughly** — within ~20 % at 40 MHz; the board is wire-bound |
| Can it measure scanout *overlap*? | **No** — cores are serialised, so async push looks like a loss |
| Can it show me the rendered frame? | **Only with an `esp_lcd` driver** — PNG of the ST7789 stream. LovyanGFX bit-bangs CS, so nothing is routed (§5.2) |
| Can it play me the audio? | **Yes** — WAV of the real I2S stream |
| Can I debug with GDB? | **Yes**, both cores, symbols, backtraces |
| Can I diagnose a crash? | **Yes** — fault type, EXCVADDR, backtrace |
| Is it deterministic? | **Yes**, bit-exact across runs |
| Is it faster than flashing? | Much, for iteration; ~0.8× real time in compute |

**Use it for phases 0, 1, 4, 5a, 6, the determinism test, and every
correctness check. Never for phase 2, and never for any number that goes into
`bench/RESULTS.md` as a performance figure.**

One new trap worth naming, because tier 1 walked into it: the emulator cannot
show scanout *overlap*. Moving the conversion and SPI transfer to a core-0 task
made the board 30 % faster and would make the emulator appear slower, because it
runs the two cores in series. Anything whose win is "this now happens on the
other core" is unmeasurable here — only the board can tell you whether the
overlap is real. (It was: 143.4 → 102.0 ms, with the per-fragment reciprocal
accounting for 10.7 ms of it.)
