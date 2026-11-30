
# 06 — Benchmarks and the go/no-go experiment

The feasibility study produced a model. This document turns it into a
measurement you can run in three days and get a real answer from the silicon.

**Do this before writing the rasteriser.** It is the difference between
"three months well spent" and "three months discovering the fill rate is
hopeless".

> **Do not run this in `esp-emu`.** The emulator reproduces every *direction*
> but no *magnitude*: a float divide costs ~36 cycles against a real ~255,
> integer divide 3 against 4–8, PSRAM reads as fast as internal SRAM, and the
> two cores run in series. It would report the fixed-point rewrite as a modest
> win instead of the decisive one, and the dual-core band split as a 2×
> regression. Every number in this document must come from the board. The
> emulator is still useful here for the *harness itself* (build the scene,
> drive the counters, check it draws); it just cannot supply the timings. See
> [`09-emulator.md`](09-emulator.md) §3.

---

## 1. The experiment: SM64-shaped synthetic load

### 1.1 Why synthetic

You cannot run SM64 yet. You *can* drive your existing Jet `RasterWorker` with
geometry and settings that match what SM64 actually measures, and that is
enough to bound the problem, because the rasteriser cost is dominated by
fragments and triangles — which you can reproduce exactly.

### 1.2 What to reproduce (measured from the real game)

From callgrind instrumentation of the running PC build (3 000 frames of
attract-mode + castle grounds, 320×240):

| Quantity | Value per frame | Source |
|---|---|---|
| Triangles submitted | 389–1 042 (mean ~400, peaks 1 040) | `dbg_tris` |
| Fragments passing z-test | ~100 000–191 000 (mean ~107 000) | `dbg_px` |
| Fragments covered (incl. z-fails) | ~105 000–208 000 | `dbg_overdraw` |
| Overdraw ratio | ~1.35× | derived |
| Draw calls | 14–140 (mean ~65) | `dbg_calls` |
| Distinct shaders | ~10 enumerated | `gfx_cc_get_features` |

The instrumented build is reproducible; the patch is four lines in
`gfx_soft.c` (counters in `gfx_soft_draw_triangles` and the z-test branch) and
two in `pc_main.c` (per-frame timer). Re-create it if you need fresh numbers:

```c
/* in gfx_soft.c */
unsigned long long dbg_tris, dbg_px, dbg_overdraw, dbg_calls;
/* in gfx_soft_draw_triangles: */ dbg_tris += buf_vbo_num_tris; dbg_calls++;
/* on z-pass: */ dbg_px++; ... /* after the test: */ dbg_overdraw++;
```

### 1.3 The synthetic scene

Build a scene with:

- **800 triangles**, mixed sizes: ~70 % small (10–40 px), 25 % medium
  (40–120 px), 5 % large (the ground plane, 300+ px). SM64's distribution is
  heavily skewed to small triangles.
- **~107 000 fragments** drawn total, **~1.35× overdraw** (draw the same
  triangles twice in overlapping arrangements, or tune the count until the
  coverage counter matches).
- **All textured**, nearest sampling, RGB565 AA-equivalent (`BILINEAR_FILTER 0`).
- **Perspective-correct UVs** (`PERSPECTIVE_CORRECT_TEXTURES 1`).
- **Z-buffer on** (`Z_BUFFERING 1`, `FAST_Z 0`).
- **~15 % alpha-blended** geometry, interleaved with opaque (SM64's real mix).
- **Two lights** max (`MAX_LIGHTS 2`) — SM64 uses at most 2 active lights.
- Camera moving so you cannot cache the whole frame.

The car demo's `CarScene` is close; add a second "ground" object with a large
screen-area quad and duplicate the mesh a few times to reach 800 triangles.

### 1.4 Variants to measure

Measure the matrix:

| | float (Jet as-is) | Q16.16 fixed point |
|---|---|---|
| **320×240, 1 core** | | |
| **320×240, 2 core** | | |
| **240×180, 2 core** | | |
| **160×120, 2 core** | | |

Jet is already fixed point (`JET32_WORLD_SCALE 4`), so "float" here means the
straight port of `gfx_soft.c`'s maths — for the bounding measurement, just take
Jet's fixed-point number and multiply by the measured ratio of `gfx_soft`
instructions per fragment (≈130 x86) to Jet's (≈20). **That ratio, times the
fixed-point frame time, is your straight-port estimate.** You do not have to
implement the float variant.

**The number that actually matters is Jet's fixed-point time at each
resolution with the SM64-shaped scene.** That is the optimistic bound.

### 1.5 Reporting

Print, once per second:

```
fps | render ms | split | upper ms lower ms | push ms | tris | frags
```
which is the car demo's existing stats line plus a fragment counter. Fill in
the table in `02-roadmap.md` phase 2.

### 1.6 Interpreting the result

| Jet fixed-point @ 320×240, SM64-shaped scene | Meaning |
|---|---|
| ≤ 25 ms render | Straight port would be ~30 ms. **Target 320×240.** |
| 25–40 ms | Straight port ~35–55 ms. **Target 240×180.** |
| 40–70 ms | Straight port 55–95 ms. **Target 160×120.** |
| > 70 ms | **Investigate before committing.** Either the scene is unrepresentative or the fill rate is genuinely inadequate. |

The conversion from "Jet time" to "straight gfx_soft port time" uses:

```
straight_port_ms ≈ jet_ms × (gfx_soft_instr_per_frag / jet_instr_per_frag)
```

with 130 and ~20 respectively — i.e. roughly **6×**. That is why the plan is
built around replacing the inner loop rather than porting it. **The real target
is not the straight-port number; it is the post-rewrite number, which should
land between 1× and 2× Jet's.** Measure Jet, multiply by 1.5–2, compare to your
frame budget.

---

## 2. The audio experiment

Independent of graphics. On core 0, in isolation:

1. Link the game's audio code plus `create_next_audio_buffer`.
2. Call it for one frame's worth of samples (2 × 544 at 32 kHz).
3. Time it with `esp_timer_get_time()` over 1 000 iterations.
4. Report µs per frame and % of a 33 ms budget.

| Result | Action |
|---|---|
| < 3 ms | Fold audio into core 1 later if it helps; no work needed |
| 3–8 ms | Keep on core 0 dedicated. Fine. |
| 8–15 ms | Optimise: drop reverb, 22 kHz, esp-dsp FIRs (`04-platform-spec.md` §3.5) |
| > 15 ms | Ship silent first; audio becomes a separate multi-week workstream |

The feasibility study measured audio at **0.03 ms/frame on x86**, which says
nothing about the S3 — the code path is the same but the S3 lacks the x86's
SIMD and has a weaker FPU. Expect 1–10 ms. This is the least predictable
number in the whole project, which is why it gets its own experiment.

### 2.1 A cheaper proxy (if you want an answer in an hour)

Time `memset(buffer, 0, 2176)` and a simple 544-tap FIR over 544 samples:

```c
for (int i = 0; i < 544; i++) {
    for (int j = 0; j < 8; j++) acc += s[i+j] * h[j];   // 8-tap resample
}
```
That is the shape of the resampler's inner loop. If 8 taps × 544 × 2 channels
takes T µs, then SM64's ~30 active voices with similar tap counts gives you an
order-of-magnitude estimate.

---

## 3. The on-device perf harness

Build this once, reuse forever. It lives in `tools/perf_harness/` as its own
PlatformIO env (`pio run -e perf`).

### 3.1 Capabilities

- Fixed camera path (no input), so runs are comparable.
- Serial command interface: `1..5` picks a scene, `p` prints stats, `r` resets.
- Per-frame CSV over serial: `frame,render_us,upper_us,lower_us,push_us,tris,frags`.
- Optional: RMT/GPIO pulse per frame for an external logic analyser.
- Runs at a fixed, unlimited frame rate (no vsync wait) so you measure the
  renderer, not the display.

### 3.2 Counters

Use the ESP32-S3's **cycle counter** for the inner loop, not
`esp_timer_get_time()` (which has ~1 µs granularity and syscall overhead):

```c
static inline uint32_t cycles(void) {
    uint32_t c; __asm__ volatile("rsr %0, ccount" : "=r"(c)); return c;
}
```
`ccount` wraps at 2^32 — at 240 MHz that is ~18 s, so a uint32 subtract is fine
for anything shorter than that. **Do not** call it on every pixel; call it
around the span functions.

### 3.3 What to instrument in the rasteriser

- Cycles per `draw_triangles` call (setup) and per span (fill), separated.
- Fragments drawn, fragments z-rejected.
- Texture cache hits/misses (you will need a counter; the cache is an address
  range check, so a miss is "address outside the hot window").
- Count of triangles that hit the slow clip path.

Print a summary every 30 frames so serial bandwidth is not the bottleneck.

### 3.4 A warning about serial

`Serial.printf` at 115200 baud costs ~1 ms per short line and **will** distort
measurements if called per frame. Buffer the CSV and flush every N frames, or
use `Serial.write` with a larger baud (921600 works on this board).

---

## 4. Microbenchmarks worth having

Write these as a small `bench/` firmware, run once, record the numbers in this
file. They are the constants every later decision leans on.

| Benchmark | What it tells you | Expected (from your docs) |
|---|---|---|
| `memset` internal 150 KB | z-clear cost | ~0.2 ms (746 MB/s) |
| `memset` PSRAM 150 KB | why fb/z must be internal | ~4.5 ms (33 MB/s) |
| `memcpy` internal→PSRAM 150 KB | staging copy cost | ~2.6 ms (57 MB/s) |
| `memcpy` PSRAM→PSRAM | if staging becomes fb | ~4 ms |
| SPI push 320×240 @40 MHz | scanout budget | **31.3 ms measured** (98 % of wire) |
| SPI push 320×240 @80 MHz | scanout budget | **16.1 ms measured** (above panel spec) |
| SPI push 240×180 @40 MHz | at lower res | **17.8 ms measured** |
| SPI push 160×120 @40 MHz | at lower res | **8.1 ms measured** |
| ARGB8888→RGB565, 320×240, PSRAM | conversion cost | **10.1 ms alone, 21.2 ms contended** |
| 565 staging copy, 320×240, PSRAM | why the copy went | **6.3 ms measured** (565+staging vs direct push) |
| 565 framebuffer vs ARGB8888 | the format change on its own | **−5.0 ms measured**, of which −7.2 sky fill, +1.5 raster |
| PSRAM streaming write, 32-bit | clear/fill ceiling | **34.9 MB/s measured** |
| PSRAM `memset` | clear cost | **34.9 MB/s measured** |
| PSRAM→PSRAM `memcpy` | staging copy | **22.2 MB/s measured** |
| PSRAM GDMA copy | why DMA clear loses | **39.5 MB/s measured** |
| 1 M float multiplies | FPU throughput | ~4 M/s? measure |
| 1 M float divides | why `recip0.s` matters | **~29 cycles/fragment in situ** |
| 1 M `recip0.s`+NR | the fix | 7 instructions, ~2^-32 |
| 1 M 32-bit divides | Jet's edge setup relies on hw div | ~1/cycle? measure |
| 1 M 64-bit divides | avoid at all costs | ~70+ cycles |
| 8-tap FIR, 544 samples ×2ch | audio proxy | measure |
| `mio0_decode` 1 MB | level load time | measure |
| Texture sample from PSRAM, random | texcache placement | measure vs internal |
| Texture sample from internal, random | the target | measure |

The SPI rows are measured end-to-end through LovyanGFX (`bench/RESULTS.md`,
T-Deck sections). They scale linearly with pixels and match the wire time, so a
band-based or compressed transfer is the only way to beat them, and the only
way to avoid paying for them at all is to overlap the transfer with rendering —
which is what the tier-1 scanout does (the push no longer appears in the frame).

The memory rows were measured on the board at boot (`[mem]` lines in
`src/main.cpp`). `memset` and hand-written 32-bit stores are identical at
34.9 MB/s, i.e. the loop is not the limit, the bus is. GDMA copies reach
39.5 MB/s — but `esp_async_memcpy` has no memset, so a DMA clear costs twice
the traffic and is slower in wall time. That is a measured "no".

The float divide row is the interesting correction: the in-situ cost measured
10.7 ms over 88,796 fragments, i.e. **~29 cycles/fragment**, three orders of
magnitude below the "~255 cycles" figure the emulator-based estimate gave. It
was still the cheapest 10.7 ms in the project, but it means D4's fixed-point
case has to be made on the other 179-cycles-per-fragment, not on divides.

The texture-sample pair is the most decision-relevant: if internal texcache is
much faster than PSRAM, then a **hot-texture window in internal RAM** (the 4–8
most-used textures, ~32–64 KB) is worth implementing.

---

## 5. Recording results

Create `bench/RESULTS.md` in the repo and keep it current. Format:

```
## 2026-12-05  commit abc1234
Target: ESP32-S3 @ 240MHz, 80MHz octal PSRAM, WiFi/BT off

### SM64-shaped synthetic scene (Jet fixed point)
res       cores   render_ms  upper_ms  lower_ms  push_ms  fps
320x240   1       __         -         -         -        __
320x240   2       __         __        __        __       __
240x180   2       __         __        __        __       __
160x120   2       __         __        __        __       __

### Audio
create_next_audio_buffer 2x544:  __ us/frame   (__% of 33ms)

### Micro
internal memset 150KB: __ ms
psram memset 150KB:    __ ms
spi push 320x240:      __ ms
float divide:          __ cycles
recip0+NR:             __ cycles
```

This file is the project's memory. Every "why did we choose 240×180?" question
is answered there.
