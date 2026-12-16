# Benchmark results

Append a section per measurement run. This file is the project's memory: every
"why did we pick 240x180?" question should be answerable from here.

> **Env names in this file are historical.** The A/B envs that produced each
> comparison (`tdeck-soft-recip`, `tdeck-soft-argb`, `tdeck-soft-stage`,
> `tdeck-soft-40`, `tdeck-soft-80`, `devkit-soft*`) have since been removed from
> `platformio.ini`, and the two `-dump` reference builds have been reduced to
> `tdeck-soft-dump`. The `-DESP_*` switches they used are still in the sources,
> so any of them can be recreated by adding one `-D` to a temporary env if a
> number ever needs re-taking.

> **Every number in this file must come from the board.** `esp-emu` gets every
> direction right and every magnitude wrong: float divide ~36 cycles (real
> ~255), integer divide 3 (real 4–8), PSRAM as fast as internal SRAM, and the
> two cores in series rather than parallel. Its timings are biased against the
> fixed-point rewrite, the internal-RAM texture window and the dual-core band
> split — i.e. against the whole design. It is fine to use the emulator to
> *build* the harness or to capture frames; it is not a source of performance
> figures. See `09-emulator.md` §3.

---

## 2026-12-16 (audio pass)  PIE mixer functions in IRAM: synth 7.89 -> 4.76 ms/frame

Board-only audio pass on top of `fe7e82d` (BOB 30 frames,
`tdeck-soft-160x2-nosky`, `-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE`,
22.05 kHz, reverb off, draw distance 6000). All temporary profiling counters
and the randomized on-board mixer selftest were removed before the final A/B.

### Clean A/B (160x2 profile build, 3 blocks/frame)

| audio synth (core 0) | before | after run 1 | after run 2 |
|---|---:|---:|---:|
| wall | 7.888 ms/frame | **4.807** | **4.723** |
| dropped | 0 | **0** | **0** |
| frame checksum | `13a47a70` | **`13a47a70`** | **`13a47a70`** |

The final build is 3.08-3.17 ms/frame (39-40 %) faster than the clean baseline.
The host mixer harness still hashes
`adpcm=35e396e2 resample=30d03259 env=236243b2`, and an on-board randomized
ADPCM/envelope selftest against the scalar references reported `fails=0`.

### What changed

- **Mixer hot paths in IRAM.** `aEnvMixerImpl`, `aADPCMdecImpl`,
  `aResampleImpl`, `env_init_vols` and `adpcm_expand_table` now run from IRAM
  instead of flash. The audio task overlaps the core-1 rasteriser, and shared
  cache pressure was inflating even tiny mixer calls; moving these five
  functions took the largest single bite out of synth time.
- **Vector ADPCM and table expansion.** PIE `vsmulas.s16.qacc` decodes 16
  samples per block from pre-expanded predictor rows with a scalar fallback for
  saturation-wrapping blocks; the expanded rows are built with PIE sliding
  windows and lazily rebuilt after `aLoadADPCM`.
- **Envelope ramp setup.** `env_init_vols` is rolled instead of unrolled, so
  the per-channel 16.16 volume ramp stays compact.
- **DRAM for IRAM.** `MAX_INTERNAL_AUDIO_NOTES` is reduced from 20 to 10 to
  match the port's 10-voice cap and make room for the IRAM placement; presets
  above 10 still fall back to the PSRAM pool.

---

## 2026-12-16  160x2 front-end attribution: LUT for G_SETCOMBINE and a single clip-flag store

Board-only investigation on top of `707964a` (BOB 30 frames,
`tdeck-soft-160x2-nosky`, `-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE`,
22.05 kHz, reverb off, draw distance 6000). Temporary CCOUNT/opcode
instrumentation was added for attribution and then removed before the numbers
below.

### Fresh split (baseline, clean profile build)

| bucket | ms/frame | share of engine |
|---|---:|---:|
| raster | 23.05 | 40.2 % |
| display-list walk | 17.66 | 30.8 % |
| - vertex | 8.13 | 14.2 % |
| - tri setup | 5.13 | 9.0 % |
| - decode | 4.40 | 7.7 % |
| game logic | 12.99 | 22.7 % |
| clear | 2.02 | 3.5 % |
| fill | 1.60 | 2.8 % |
| **engine** | **57.32** | **100 %** |
| audio synth (core 0) | 7.99 | overlapped |

Attribution detail (all temporary, not shipped):

- **Vertex (8.1 ms)** splits into transform+loads **4.33**, lighting **1.74**,
  clip flags + `1/w` + stores **2.06 ms**. Software prefetching the next `Vtx`
  line via an inline `l32i` measured slower (vertex 8.13 -> 8.58 ms) and a
  full matrix snapshot into locals also regressed (8.63 ms), so both were
  reverted.
- **Tri setup (5.1 ms)** is ~3.3 ms in `gfx_push_triangle` (state/combiner/
  texture checks ~2.2, VBO pack ~1.3) and ~1.9 ms in cull/clip/call overhead.
  Most texture changes still trigger a `gfx_flush()`: 50 texture-changed events
  and 49 cache hits per frame, one miss.
- **Decode (4.4 ms)** per-opcode timing (excluding nested `G_DL`) put `G_MTX`
  at ~0.6 ms, `G_TEXRECT` (direct HUD pixels) at ~0.67 ms, and `G_SETCOMBINE`
  at **0.55 ms** — the last because `color_comb_component()` was an
  out-of-line switch called 8x per command (520 calls/frame).

### Change and A/B (clean profile build)

- `color_comb_component()` is now an inline 16-entry LUT. `G_SETCOMBINE`
  measured 0.55 -> 0.12 ms/frame and decode 4.40 -> 4.07 ms/frame.
- `gfx_sp_vertex()` accumulates `clip_rej` in a local and stores once instead
  of up to six read-modify-writes through `LoadedVertex` (vertex 8.13 -> 8.07,
  within run noise but no downside).

| clean 160x2 profile | before | after |
|---|---:|---:|
| engine | 57.316 ms | **56.813 ms** |
| decode | 4.401 ms | **4.065 ms** |
| vertex | 8.127 ms | 8.070 ms |
| tri setup | 5.130 ms | 5.152 ms |
| raster | 23.045 ms | 23.078 ms |
| checksum | `13a47a70` | **`13a47a70`** |

The run-to-run engine spread is ~0.5 ms, so the LUT win is the solid part of
the total; the decoded-bucket delta and opcode measurement are direct. Front
end is still the next target: push-state caching/texture-flush reduction, then
matrix decode and vertex transform memory latency.

---

## 2026-12-15 (audio pass)  PIE envelope mixer, DMA bypass, aligned buffers: synth 15.13 -> 7.97 ms

Board-only pass on top of `a5a5111` (BOB 30 frames, `tdeck-soft-160x2-nosky`,
`-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE`, 22.05 kHz, reverb off,
draw distance 6000, no temporary profiling flags). The mixer was checked
against the scalar path with the host harness (`adpcm=35e396e2
resample=30d03259 env=236243b2`), the periodic checksum is unchanged and
dropped audio stays 0.

### Measured result (160x2 + audio, profile build)

| 160x2+audio | before (2026-12-15 raster follow-up) | **after audio pass** | delta |
|---|---|---|---|
| engine | 63.551 ms | **57.65 ms** | -5.90 (-9.3 %) |
| raster | 29.125 | **23.16** | -5.96 (-20.5 %) |
| wall / fps | 64.032 / 15.616 | **58.11 / 17.21** | +10.2 % fps |
| audio synth | 15.128 ms | **7.97 ms** | -7.16 (-47.3 %) |
| dropped / checksum | 0 / `13a47a70` | **0 / `13a47a70`** | unchanged |

Two runs were 57.654/57.655 ms engine, 23.177/23.148 ms raster, 58.105/58.113
ms wall, synth 7.969/7.989 ms. The raster falls ~6 ms even though no raster
code changed: lowering synthesis time and PSRAM traffic on core 0 cuts
contention with the core-1 rasteriser (`start` 28 us, `end` 8.03 ms,
`join` 5-6 us). Free-run build
(`-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN`) ran 510+ frames with
synthesis averaging 7.1-7.2 ms, `slow 0`, `dropped 0` in every report.
At 320x240 silent, the same audio tree gives the unchanged `4e7549fe` checksum
(engine 93.445 ms, raster 56.215 ms; baseline 93.886/56.336, within run noise).

### What changed

- **Envelope mixer (the 40 % op).** `clamp16` uses Xtensa `clamps`;
  `env_vol_step` uses `mulsh`/`mull`; the dry ramp uses the equivalent
  fused form and a PIE `qacc` 8-sample dry mix. The whole-channel envelope
  keeps the 8 volume lanes in a PIE vector recurrence (`ee.vmul.u16`,
  `vzip`/`vunzip`, `vadds.s32`) and has a constant-coefficient fast path once
  every lane is pinned at the target (the common steady state). The host
  mixer harness is bit-exact against the scalar baseline, and a temporary
  on-board randomized vector-envelope selftest reported `fails=0` (removed
  before this measurement).
- **Command/copy overhead.** The active US `aSetBuffer`/`aSetVolume`/`aSetLoop`
  setters are inlined through `mixer.h` around the shared `rspa` struct;
  load/save use a 16-byte `ee.vld.128`/`ee.vst.128` `mixer_copy16`, and
  interleave uses PIE `vzip.16`.
- **Sample DMA bypass.** `dma_sample_data()` returns the PSRAM source pointer
  directly on Xtensa US: the real copy into DMEM is the following
  `aLoadBuffer()`, so the old 1.3 KB PSRAM-to-PSRAM slot copy was redundant.
- **Ring/buffer alignment and volume.** `ring_copy_in()` scales with PIE
  `ee.vmul.s16` (SAR15); ring and synth buffers are 16-byte aligned and
  `SAMPLES_HIGH/LOW` are rounded up to a multiple of 4 samples (8 bytes
  stereo) so the vector paths trigger without changing the audio rate.
- **Note/synthesis placement and clutter.** Up to 20 `Note` and
  `NoteSynthesisBuffers` objects live in internal DRAM (`gInternalNotes` /
  `gInternalNoteSynthBuffers`) with the heap fallback preserved; unused
  Goddard `sHilites`/`sGdDLArray` moved to `.psram_bss`. US
  `note_set_frequency()` is redundant and replaced by a direct
  `note->frequency = frequency`.
- **Kept/reverted.** Scalar ADPCM/resampler loop unrolling was measured slower
  and reverted to the baseline loops. A PIE ADPCM decoder was prototyped but
  not shipped: its 8-lane accumulator would have to prove equivalence to the
  scalar 40-bit/32-bit overflow path before it can be trusted.

---

## 2026-12-15  Raster: stats off by default, opaque fastpath, texel coords, TexState

Follow-up to the raster decomposition in the sections above (all BOB 30 frames,
no input, `tdeck-soft-nosky` at 320x240 and `tdeck-soft-160x2-nosky` at 160x2,
both already at sky/fog off, draw distance 6000, and reverb off at 160x2).
Every step was checked against the existing frame checksums and, at 320x240,
a full frame dump.

### Instrumentation default and opaque fastpath (320x240, stats off)

`ESP_SOFT_STATS` now defaults to **0** (the per-fragment fragment/texel counters
cost ~4 ms of engine at 320x240: the same profile build with stats left on was
102.895 ms engine / 63.886 ms raster, with `-DESP_SOFT_STATS=0` 98.809 / 60.283).
Pass `-DESP_SOFT_STATS=1` explicitly when fragment counts are wanted in a report.

`ESP_SOFT_OPAQUE_FASTPATH` is now on by default. The threshold is `src.a < 0xFE`:
for alpha 254 and 255 both destination blend terms are zero (`mul8(dst,1) == 0`
for `dst <= 255`), so the framebuffer read and blend arithmetic are skipped
bit-identically. This was the main reason the previous `a != 0xFF` test barely
helped: the TEXA combiner produces alpha 254 for opaque texels
(`mul8(255, 255) = 254`).

| 320x240, stats off | baseline | + opaque fastpath | + texel coords | + TexState |
|---|---|---|---|---|
| engine | 98.809 ms | 96.313 | 94.457 | **93.886** |
| raster | 60.283 | 57.852 | 56.744 | **56.336** |
| delta engine | — | -2.50 % | -4.41 % | **-5.0 %** |
| delta raster | — | -4.03 % | -5.87 % | **-6.55 %** |
| wall / fps | 99.419 / 10.058 | 96.902 / — | 95.053 / — | **94.463 / 10.586** |
| checksum | `4e7549fe` | `4e7549fe` | `4e7549fe` | `4e7549fe` |

- **Texel coordinates.** `gfx_pc.c:gfx_push_triangle` now passes u/v in texel
  units (dividing the S10.5 vertex coordinates by 32 once per vertex) instead
  of normalising by the tile size; `tex_sample_inline`/`tex_sample_nearest`
  take those coordinates directly, so the two per-fragment multiplies by
  `tex->fw`/`tex->fh` are gone. `gfx_soft_tex_rect` no longer re-normalises its
  already-texel inputs (the earlier corrupted-texture build was this path plus
  the sampler mismatch; after the fix a full 320x240 dump is **0 of 76 800
  pixels different** from `dump-d6000`).
- **TexState.** `Texture` headers live in `.psram_bss`, and with
  `-fno-strict-aliasing` the compiler reloads their fields inside the fragment
  loop. A per-triangle local snapshot (`TexState`: texel data pointer, width,
  wrap masks/modes) is passed into the inlined combiners some of those loads
  move out of the loop; raster 56.744 -> 56.336 ms, checksum unchanged.

Final breakdown at 320x240 with the shipping defaults (only
`-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE` on the build command):

```
[sm64] engine 93886 us/frame (93.886 ms), wall 94463 us/frame, 10.586 fps
[soft] raster 56336 us/frame (56.336 ms)
[soft] dual main 52238 us, worker 45871 us, head 1120, wake 610, joinwait 405,
       pick 297, imbalance 6735 us
[soft] clear 5106 us, fill 4898 us, tris 631
[soft] frame 320x240 nonzero=99%  checksum=4e7549fe
```

### 160x2 + audio (same defaults)

`tdeck-soft-160x2-nosky`, `-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE`
(no explicit `-DESP_SOFT_STATS`/`-DESP_SOFT_OPAQUE_FASTPATH` needed any more):

| 160x2+audio | draw-distance section (stats on) | **now** | delta |
|---|---|---|---|
| engine | 66.580 ms | **63.551** | -3.03 (-4.5 %) |
| raster | 31.282 | **29.125** | -2.16 (-6.9 %) |
| wall / fps | — / 14.914 | **64.032 / 15.616** | +4.7 % fps |
| audio synth | — | 15.128 ms/frame, 0 dropped | |
| checksum | `13a47a70` | `13a47a70` | unchanged |

Cumulative from the draw-distance section at 320x240 (where the baseline still
had stats on): engine **102.895 -> 93.886 ms (-8.8 %)**, raster
**63.886 -> 56.336 ms (-11.8 %)**, wall fps **9.663 -> 10.586 (+9.6 %)**.

---

## 2026-12-15 (later still)  Audio synth cost split; esp-dsp has no drop-in fit

Before deciding whether to pull in esp-dsp, the synthesiser was split by ucode
op on the real board. `sm64/src/pc/mixer.c` was temporarily instrumented with
`esp_cpu_get_cycle_count()` around each implemented op (flag
`-DESP_AUDIO_OP_PROFILE`, reverted after the run; no product code change).
Build: `tdeck-soft-160x2-nosky` (22.05 kHz, reverb off, draw distance 6000),
`-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_AUDIO_OP_PROFILE`, 30 frames, 4 blocks/frame
(374 samples each), 0 dropped audio:

| op | us/frame | share of synth | calls/frame | cycles/call |
|---|---|---|---|---|
| **aEnvMixerImpl** | **6344** | **40.1 %** | 57 | 26 433 |
| aADPCMdecImpl | 2119 | 13.4 % | 63 | 8 066 |
| aResampleImpl | 2021 | 12.8 % | 68 | 7 100 |
| aLoadBufferImpl (memcpy) | 211 | 1.3 % | 63 | 803 |
| aInterleaveImpl | 168 | 1.1 % | 12 | 3 337 |
| aSaveBufferImpl (memcpy) | 149 | 0.9 % | 12 | 2 960 |
| aLoadADPCMImpl | 66 | 0.4 % | 54 | 289 |
| aDMEMMoveImpl (memmove) | 45 | 0.3 % | 5 | 1 984 |
| aClearBufferImpl (memset) | 38 | 0.2 % | 12 | 728 |
| aMixImpl | 0 | 0 | 0 | — |
| **timed ops total** | **11 161** | **70.6 %** | | |
| rest of `create_next_audio_buffer()` | 4647 | 29.4 % | | |
| **synth wall** | **15 808** | | | |

`aMixImpl` was never called in BOB: its aMix commands are reverb, stereo-strong
and headset-pan paths, none active with reverb off on this scene. The
unmeasured 4.6 ms is synthesis command generation, sequence-player processing
and note loading outside the ucode ops.

**esp-dsp (v1.8.0 is already bundled and linked by the Arduino-ESP32 core,
`libespressif__esp-dsp.a`, headers in the S3-libs include path) has no function
that maps onto the dominant loops:**

- `aEnvMixerImpl` (40 %) is a per-sample volume ramp with pan, dry and wet
  multiplies and rounding/clamping. esp-dsp has no envelope/ramp mixer; the
  S3 vector helpers (`dsps_add_s16_aes3`, `dsps_mul_s16_aes3`, `dsps_mulc_*`)
  are bulk fixed gains or plain add/sub without the fused multiply-round-
  saturate into a running buffer and do not steady a per-sample ramp.
- `aADPCMdecImpl` (13 %) is 4-bit nibble unpacking, table lookup and clamped
  8-tap prediction; esp-dsp has no ADPCM decoder, and `dsps_dotprod_s16` has
  no `_aes3` variant in this build anyway.
- `aResampleImpl` (13 %) is a 64-phase, 4-tap s16 polyphase interpolator at
  per-note pitch. `dsps_fird_s16_aes3` is a fixed-decimation FIR and the
  esp-dsp resamplers (`dsps_resampler_ph/mr`) are float polyphase/FIR with a
  different filter and format; none is a drop-in, and the 4-tap dot product is
  too small for call-per-sample helpers.
- No biquad/FFT/DCT/convolution is in the US audio path (the reverb is a
  feedback delay ring, and is off here). Only `dsps_memcpy_aes3`/
  `dsps_memset_aes3` match anything: the copy ops sum to **0.68 ms/frame
  (4.3 % of synth)**, so even a free copy saves <0.7 ms of a ~66 ms frame.

The S3 vector unit can almost certainly speed the envelope mixer and resampler
if they are rewritten with PIE intrinsics (the SSE/NEON paths in `mixer.c`
show the shape), but that is bespoke mixer code, not an esp-dsp call. The
board was restored to the 32-bit-cache free-run build afterwards (55-62 ms
frames, 0 dropped audio).

---

## 2026-12-15 (later)  16-bit RGBA5551 texcache: built, measured, reverted (+3.2 % engine)

The texcache was changed from RGBA8888 (4 B/texel) to RGBA5551 (2 B/texel,
`uint16_t`): `gfx_soft_upload_texture()` packed the 8-bit import buffer into
5551, `tex_get()` expanded it back to `Color4` with three 32-byte LUTs chosen
to equal the importers' `SCALE_5_8` (`(v * 255) / 31`), so RGBA16/CI4/CI8
texels round-trip exactly. Same profile builds and envs as the draw-distance
section above (`tdeck-soft-nosky` at 320x240, `tdeck-soft-160x2-nosky`, both
already at draw distance 6000 and sky/fog/reverb off):

| 320x240 | 8888 texcache | **5551 texcache** | delta |
|---|---|---|---|
| engine | 102.895 ms | 106.173 | **+3.28 (+3.2 %)** |
| raster | 63.886 | 67.478 | +3.59 (+5.6 %) |
| fps (wall) | 9.663 | 9.366 | -3.1 % |
| fragments/frame | 114 132 | 114 148 | +16 |
| fragments passed | 102 079 | 102 162 | +83 |
| texels/frame | 91 681 | 92 237 | +556 |
| cycles/fragment | 134 | 141 | +7 |
| cycles/texel | 167 | 175 | +8 |
| checksum | `4e7549fe` | `4e75304d` | |

| 160x2+audio | 8888 texcache | **5551 texcache** | delta |
|---|---|---|---|
| engine | 66.580 ms | 67.762 | **+1.18 (+1.8 %)** |
| raster | 31.282 | 32.294 | +1.01 (+3.2 %) |
| fps (wall) | 14.914 | 14.655 | -1.7 % |
| fragments/frame | 28 566 | 28 556 | -10 |
| texels/frame | 23 226 | 23 210 | -16 |
| cycles/texel | 323 | 333 | +10 |
| checksum | `13a47a70` | `13a47e50` | |

**Why it lost.** +3.59 ms over 92 237 texels is 39 ns = **9.4 cycles/texel**
at 240 MHz (160x2: 44 ns, 10.5 cycles). That is the unpack itself (shift/mask,
three LUT byte loads, alpha select), and it is larger than what halving the
load saves. The 2026-11-30 split already showed the texel load is not
bandwidth-bound (address + cache read 9.5 ms / 10 cycles of the texture path,
coordinate math 34.4 ms): the read is a cached PSRAM access, so halving its
width does not halve the cache-line fetch, while the extra per-texel
instructions sit in the inner loop. The footprint really halves, but the
reported allocation is stepped in 64 KB chunks and still printed 192 KB in
both builds for this scene; PSRAM is not the constraint.

**Image cost.** Dump pair at 320x240 (old `dump-d6000` `4e7549fe` vs 16-bit
`t16-dump` `4e75304d`): **101 of 76 800 pixels differ (0.13 %)**, max channel
delta 75. 90 pixels form two clusters at y=150-164 under Mario and the pink
bob-omb (their shadow textures are IA with an 8-bit alpha gradient, now 1 bit
at threshold 128); the other 11 are isolated edge pixels. Alpha quantisation
also moves the fragment counts by ~0.1 % (z-write on cut-outs). RGBA16/CI4/CI8
sources are untouched — all 101 changed pixels are IA/RGBA32.

**Verdict: reverted.** `src/softrast/gfx_soft.c` is back to the RGBA8888 cache
and the board was re-flashed with the 32-bit free-run build (55.9-62.2 ms/frame,
0 dropped audio). The 2026-11-30 demotion of 16-bit texels stands; a 16-bit
texel path would only pay if the combiners consumed 5551 directly instead of
expanding every texel, which is a combiner rewrite, not a cache-format change.

---

## 2026-12-15  Draw distance 6000: 320x240 engine -21 %, 160x2 -17 %

Follow-up to the sky+fog A/B below. New switch `-DESP_DRAW_DIST=<units>`
(`configDrawDistance` in `src/platform/esp_soft_config.c`, 0 = the level's own
far plane): `geo_process_perspective()` clamps the projection far plane and
`obj_is_in_view()` stops drawing objects past it, so everything beyond the
limit is rejected before it costs raster time. BOB asks for 30000. Method is
the same as the section below (`-DSM64_BOOT_LEVEL=LEVEL_BOB
-DESP_FRAME_PROFILE`, BOB, 30 frames, no input); the 320x240 baseline is
`tdeck-soft-nosky` (sky+fog off), the 160x2 one `tdeck-soft-160x2-nosky`
(sky+fog+reverb off). Only the distance changes in each comparison.

Curve at 320x240 (sky+fog off):

| 320x240 | no limit | 10000 | 8000 | **6000** | 4000 |
|---|---|---|---|---|---|
| engine | 129.993 ms | 110.985 | 106.959 | **102.895** | 97.200 |
| delta | — | -14.6 % | -17.7 % | **-20.8 %** | -25.2 % |
| raster | 86.556 | 70.298 | 67.263 | **63.886** | 59.501 |
| walk | 21.854 | 19.451 | 18.577 | **17.853** | 16.693 |
| fragments/frame | 147 303 | 122 789 | 119 230 | **114 132** | 107 379 |
| triangles/frame | 1022 | 750 | 710 | **631** | 555 |
| cycles/fragment | 141 | 137 | 135 | **134** | 132 |
| fps (wall) | 7.656 | 8.960 | 9.295 | **9.663** | 10.226 |
| checksum | `5035068a` | `50f83a52` | `4ffba236` | `4e7549fe` | `4f7575aa` |

At **6000**: engine **-27.10 ms (-20.8 %)**, raster -22.67 ms (-26.2 %),
fragments -33 171 (-22.5 %), fps **7.66 -> 9.66 (+26.2 %)**. The curve flattens
after 6000: 4000 buys another 5.7 ms but the 4000 image is visibly poorer (see
below), so 6000 is what the nosky envs now carry. Triangles and `walk` fall
too (1022 -> 631 tris, 21.85 -> 17.85 ms) because `obj_is_in_view()`'s far
cull removes distant display lists outright, not just their fragments.

160x2+audio at 6000, against the fog+reverb-off run below:

| 160x2+audio | no limit | **6000** | delta |
|---|---|---|---|
| engine | 80.555 ms | **66.580 ms** | **-13.98 (-17.4 %)** |
| raster | 40.969 | **31.282** | -9.69 (-23.6 %) |
| walk | 22.310 | 18.775 | -3.54 |
| fragments/frame | 36 777 | **28 566** | -8 211 (-22.3 %) |
| cycles/fragment | 267 | 262 | -5 |
| synth (core 0) | 18.649 (5 blk) | 16.043 (4 blk) | -2.61 |
| fps (wall) | 12.337 | **14.914** | **+20.9 %** |
| checksum | `1417e1d2` | `13a47a70` | by design |

Synth is 4 blocks rather than 5 because the shorter frame means fewer blocks
are due in the loop, not because a block got cheaper; 0 dropped bytes either
way. A free-run play build of the same config (no `-DESP_FRAME_PROFILE`)
reports **56-61 ms/frame (~16-17 fps)** with 0 dropped audio bytes and no
watchdog reset over 240 frames, so the profile overhead is real at this frame
length; compare profile numbers only with profile numbers.

**What the cut removes.** Checked with `-DESP_SOFT_DUMP_FRAME` dumps converted
to PNG (`/tmp/opencode/nolimit.png`, `d6000.png`, `d4000.png`); the dump
checksums reproduce the timing runs exactly (`5035068a`, `4e7549fe`,
`4f7575aa`), so these are the measured frames. At 6000 the playground, Mario,
the bob-omb, coins, HUD, trees and near ground are pixel-identical; what goes
is far scenery: the floating island top-right, the waterfall/back ridge behind
the mountain, and the far tree line on the right. At 4000 the far side of the
big brown mountain is cut too and the backdrop visibly shrinks. The clip is a
plane perpendicular to the view, so a high downward camera would show the solid
background where distant ground is cut — more visible than usual here because
these builds have fog off. The 6000 numbers are also the spawn camera; other
views will move both the saving and the pop-in.

Cumulative against the sky-on/fog-on reference in the section below:

| | engine | fps |
|---|---|---|
| 320x240 | 172.957 -> **102.895 ms (-40.5 %)** | 5.761 -> **9.663 (+67.7 %)** |
| 160x2+audio | 102.984 -> **66.580 ms (-35.3 %)** | 9.661 -> **14.914 (+54.4 %)** |

Reproduce (the envs now carry `-DESP_DRAW_DIST=6000`; add
`FLAGS=-DESP_DRAW_DIST=<n>` on the `pio` line to re-run the curve):

```
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE" \
    pio run -e tdeck-soft-nosky -t upload --upload-port /dev/ttyACM0
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE" \
    pio run -e tdeck-soft-160x2-nosky -t upload --upload-port /dev/ttyACM0
```

---

## 2026-12-14 (later)  Sky + fog off, reverb off: 320x240 -25 %, 160x2 -22 %

Follow-up to the skybox A/B below, same method: `-DSM64_BOOT_LEVEL=LEVEL_BOB
-DESP_FRAME_PROFILE`, 30 frames, no input, profile builds on both sides. The
nosky envs now also set `-DESP_NO_FOG`; `tdeck-soft-160x2-nosky` additionally
sets `-DESP_AUDIO_NO_REVERB`. The sky-on builds are unchanged, so their column
is the run above.

| 320x240 | sky on, fog on | sky off | **sky+fog off** |
|---|---|---|---|
| engine | 172.957 ms | 140.060 | **129.993 ms** |
| raster | 132.026 | 96.070 | **86.556** |
| walk | 23.789 | 22.496 | 21.854 |
| fill | 0.321 | 4.831 | 4.828 |
| game logic | 11.850 | 11.682 | 11.755 |
| fragments/frame | 218 862 | 147 327 | 147 303 |
| fps (wall) | 5.761 | 7.108 | **7.656** |
| checksum | `5b1965b5` | `55277ab6` | `5035068a` |

Fog alone (sky off, fog on -> off): engine **140.060 -> 129.993 ms
(-10.07 ms, -7.2 %)**, raster 96.070 -> 86.556 (-9.51 ms, -9.9 %). Fragment
count does not move (147 327 -> 147 303), so this is all arithmetic and
combiner selection, not coverage. Overall, sky+fog off against the reference:
**-42.96 ms engine (-24.8 %), fps 5.76 -> 7.66 (+32.9 %)**.

| 160x2+audio | sky on, fog+reverb on | sky off | **sky+fog+reverb off** |
|---|---|---|---|
| engine | 102.984 ms | 89.532 | **80.555 ms** |
| raster | 63.569 | 48.836 | **40.969** |
| walk | 23.363 | 23.213 | 22.310 |
| fill | 0.122 | 1.687 | 1.555 |
| game logic | 13.940 | 13.801 | 13.751 |
| synth (core 0) | 21.074 | 24.292 | **18.649** |
| fragments/frame | 54 565 | 36 770 | 36 777 |
| fps (wall) | 9.661 | 11.106 | **12.337** |
| checksum | `16dc3537` | `1557586a` | `1417e1d2` |

Fog+reverb together: engine **89.532 -> 80.555 ms (-8.98 ms, -10.0 %)**,
raster 48.836 -> 40.969 (-7.87 ms, -16.1 %), synth 24.292 -> 18.649
(-5.64 ms, -23.2 %). The engine delta is fully accounted for by raster+walk
(-8.77 ms); the reverb saving stayed on core 0, as D18/D22 predicted. Overall:
**-22.43 ms engine (-21.8 %), fps 9.66 -> 12.34 (+27.7 %)**, 0 dropped audio
bytes.

Cycles per remaining fragment: 320x240 156 -> **141**, 160x2 318 -> **267**.

Two caveats. The fog change is not purely subtractive: with fog on,
`gfx_sp_vertex()` stores the fog factor in `color.a`, so turning fog off also
restores the real vertex alpha. That is why `pass`/`texel` move by ~0.2 %
(320x240 pass 124 930 -> 124 590, texel 114 598 -> 114 221) even though the
fragment count is identical. The image changes by design, so the checksums are
new. wall - engine is still 0.50-0.61 ms/frame (the timer yield).

Reproduce: the two nosky envs above; sky-on columns are the previous section.

---

## 2026-12-14  Skybox off: 320x240 engine -19 %, 160x2+audio -13 %; frame-yield cost gone

The first implementation of D10's `draw_sky=false`
(`-DESP_NO_SKY` -> `configDrawSky`, solid background in
`geo_skybox_main()`), plus the rare frame yield that replaces the per-frame
`vTaskDelay(1)`. Four builds, `-DSM64_BOOT_LEVEL=LEVEL_BOB
-DESP_FRAME_PROFILE`, 30 frames from boot, no input, `tdeck-soft` and
`tdeck-soft-160x2` with the only A/B change `-DESP_NO_SKY`. The profile build
is used on both sides, so compare these numbers with other profile runs, not
with the default-build ones below. Sky-on checksums reproduce the references
(`5b1965b5`, `16dc3537`), so the builds are otherwise identical; sky-off
checksums differ by design.

| 320x240 | sky on | sky off | delta |
|---|---|---|---|
| engine | 172.957 ms | **140.060 ms** | **-32.90 ms (-19.0 %)** |
| gfx_run | 161.107 | 128.378 | -32.73 |
| raster | 132.026 | **96.070** | **-35.96 (-27.2 %)** |
| fill (solid background) | 0.321 | 4.831 | +4.51 |
| walk | 23.789 | 22.496 | -1.29 |
| game logic | 11.850 | 11.682 | -0.17 |
| fragments/frame | 218 862 | 147 327 | **-71 535 (-32.7 %)** |
| texels/frame | 180 828 | 114 598 | -66 230 (-36.6 %) |
| cycles/fragment | 144 | 156 | +12 |
| wall (30 frames) | 173.555 | 140.671 | -32.88 |
| fps | 5.761 | **7.108** | **+23.4 %** |
| checksum | `5b1965b5` | `55277ab6` | by design |

| 160x2+audio | sky on | sky off | delta |
|---|---|---|---|
| engine | 102.984 ms | **89.532 ms** | **-13.45 ms (-13.1 %)** |
| gfx_run | 89.044 | 75.731 | -13.31 |
| raster | 63.569 | **48.836** | **-14.73 (-23.2 %)** |
| fill (solid background) | 0.122 | 1.687 | +1.57 |
| walk | 23.363 | 23.213 | -0.15 |
| game logic | 13.940 | 13.801 | -0.14 |
| fragments/frame | 54 565 | 36 770 | **-17 795 (-32.6 %)** |
| texels/frame | 45 490 | 28 887 | -16 603 (-36.5 %) |
| cycles/fragment | 279 | 318 | +39 |
| wall (30 frames) | 103.501 | 90.034 | -13.47 |
| fps | 9.661 | **11.106** | **+15.0 %** |
| checksum | `16dc3537` | `1557586a` | by design |

**What went.** The fragment and texel counts are the direct evidence: the
skybox was 71.5 k of BOB's 218.9 k fragments at 320x240 and 17.8 k of 54.6 k
at 160x2, i.e. **32.6-32.7 % of all fragments and 36.5-36.6 % of all texels**
(the wrap census had put clamp/clamp at 36 %, one full screen). Cycles per
remaining fragment rise because what is left is the more expensive level
geometry, not the sky. The `fill` bucket rises by 4.5 ms at 320x240, which is a
full 150 KB write at the measured ~34.9 MB/s PSRAM store rate, as expected.

**The frame yield.** wall minus engine is **0.50-0.61 ms/frame** in all four
runs, where the old per-frame `vTaskDelay(1)` on the 100 Hz tick averaged ~5 ms
(0-10 ms). The 30-frame runs contain about five timer-driven yields, so this is
the per-second rate, not a one-off. The frame loop still yields once per second
(`SM64_FRAME_YIELD_US`), which leaves the 5 s task watchdog armed.

**Audio** at 160x2: 0 dropped bytes in both runs; synth 21.1 ms/frame
(6 blocks) sky-on and 24.3 ms (5 blocks) sky-off, i.e. not the limiter either
way.

**Cross-check, default builds** (no profile): the sky-off 320x240 build measured
**137.6 ms engine / 7.235 fps** on the same board, against the D25 sky-on
reference 169.57 ms - the same **-19 %**, with the ~2.5 ms difference from the
profile build. The sky-off image was also checked in `esp-emu`: `55277ab6` at
320x240, the same checksum the board produced, and the ASCII frame map differs
only in the background rows.

Reproduce:

```
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE" \
    pio run -e tdeck-soft-nosky -t upload --upload-port /dev/ttyACM0
# likewise -e tdeck-soft-160x2 / tdeck-soft-160x2-nosky
```

---

## 2026-12-10  Dual-core band split: 320x240 engine -17.6 %, 160x2 neutral

Plan item 9, implemented in `src/softrast/gfx_soft.c` behind
`-DESP_SOFT_DUALCORE` (default 1, header default in `gfx_soft.h`;
`=0` is the single-core A/B). Per `gfx_flush()` the calling core (1)
transforms the VBO in place, picks the draw state, releases a worker
task (core 0, priority 3, 2K-word stack) on the bottom band, rasterises
the top band itself, and joins. Bands are per-core row ranges read in
`R_RASTERIZE`; fb/z rows are disjoint, and everything read during a
flush is written between flushes on the calling core.

Two design points cost a failed first version each:

- **Bit-identical shading.** Only the shading is skipped for out-of-band
  rows; the float edge/prop advances run row-by-row exactly as
  single-core. Clamping the band into triangle setup instead (one-shot
  extrapolation of `p_a` from v0) scored 504 pixels off by 1-2 LSB in
  the worker's band near the split, dump-diff measured. With the
  accumulation preserved the checksum is `5b1965b5` (320x240) and
  `16dc3537` (160x2), identical to single-core, run after run.
- **Adaptive split row per flush.** 81 flushes/frame carry 1-256 tris
  (histogram in the profile build). A midpoint split left join-wait at
  60.5 ms/frame: Σ per-flush max(halves) >> max(Σhalves). The calling
  core now accumulates per-row weights (tri bbox width per covered row)
  during the transform pass and splits where cumulative weight halves:
  join-wait 1.5-2 ms. A `<4 tris run single-core` threshold was tried
  and removed — 1-2 tri flushes include sky quads; 55.5 ms/frame sat in
  that fallthrough.

Final A/B, default builds (no profile), BOB, 30 frames from boot:

| config | engine | raster | checksum |
|---|---|---|---|
| 320x240 single | 205.80 ms | 167.81 ms | `5b1965b5` |
| 320x240 dual | **169.57 ms (-17.6 %)** | **130.63 ms (-22.2 %)** | `5b1965b5` |
| 160x2+audio single | 100.87 ms | 62.07 ms | `16dc3537` |
| 160x2+audio dual | 100.81 ms (neutral) | 62.29 ms | `16dc3537` |

Own-core times at 320x240: main 122.3 ms, worker 109.3 ms per frame —
231 CPU-ms against 168 single-core, i.e. ~63 ms of duplicated setup
(crossing tris) and shared-PSRAM-port contention; that, not the sync
(head 1.7 ms, wake 1.3 ms, join-wait 2.0 ms in the profile build), is
what caps the gain at -22 % instead of -50 %. Worker stack HWM ~1044
words of 2048. The frag/pass/texel counters race between cores and
under-report a few percent in dual mode (pass 189876 vs 198326 at
320x240); pixels and checksums are unaffected.

**160x2 is neutral because core 0 is synth-saturated.** Wake latency
there measured ~207 us/flush at worker priority 3 (synth at 4 sits on
core 0 most of the frame; 81 flushes make that the whole saving). The
obvious fix — worker priority 5, above the synth — was built and
rejected: raster wall fell to 53.5 ms and wake/join-wait collapsed to
~1.4/1.3 ms, but walk+logic inflated by 22 ms through PSRAM contention
and engine went 102.7 -> **114.2 ms**. Priority 3 stays; the split row
adaptivity keeps 160x2 at exact parity rather than a loss. Audio:
0 dropped bytes in both builds; free-run 160x2 dual ran 120+ frames
with no watchdog reset. (The `[disp] full-frame readback N wrong`
line appears in both builds at 160x2 — 480 single / 631 dual of 76800 —
it is pre-existing scale-2 readback noise, not the split.)

Costs found along the way: the row-weight array (4 KB) overflowed
`dram0_0_seg` by 936 B in the 160x2+audio build; it lives in PSRAM now
(calling core only). Diagnostic counters beyond main/worker/HWM are
accumulated only under `-DESP_FRAME_PROFILE`.

Reproduce:

```
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_SOFT_DUALCORE=0" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
# likewise with -e tdeck-soft-160x2
```

---

## 2026-12-10  Clip fast-path fix: tri setup -2.7 ms; -fjump-tables kept; -Os rejected

All runs `-DSM64_BOOT_LEVEL=LEVEL_BOB`, 30 frames from boot, hands off the
board (`/dev/ttyACM0`). The scene is deterministic: repeat runs of the same
firmware reproduce engine time to <0.1 ms.

### The clip fast path was dead

`gfx_clip_triangle()` began with `if (!clip_or && clip_and) return false;`
— but its only caller, `gfx_sp_tri1()`, has already returned when
`clip_and != 0`, so the condition could never hold and *every* surviving
triangle paid for the `v_buf[2][12]` copy plus the six-plane loop, even when
fully inside the frustum. Fully-inside triangles now return `false` at once
and the caller pushes the original, as the surrounding code always intended.

`-DESP_FRAME_PROFILE` build, 320x240, before -> after (two runs each):

| bucket | before | after |
|---|---|---|
| tri setup | 10.911 ms | **8.19 ms** |
| walk | 24.519 ms | 22.11 ms |
| raster | 169.224 ms | 169.04 ms |
| engine | 210.522 ms | **207.90 ms (-1.2 %)** |

Checksum `5b1965b5`, frag/pass/texel counts identical. Kept.

### `-fjump-tables`: kept (+1.1 %)

The flag was sitting uncommitted in `platformio.ini`. A/B on the fixed code
(`-fno-jump-tables` appended vs the ini's `-fjump-tables`), profile build:

| | engine | raster | walk |
|---|---|---|---|
| `-fjump-tables` | **207.90 ms** | 169.04 ms | 22.11 ms |
| `-fno-jump-tables` | 210.13 / 210.20 ms | 170.33 / 170.37 ms | 23.02 / 23.07 ms |

Checksum identical in both. The flag stays in `platformio.ini`.

### `-Os` for the rasteriser: rejected two ways

- `#pragma GCC optimize ("Os")` around `gfx_soft.c`: raster **328.0 ms**
  (vs 169.0) and checksum changed (`5b19e76b`). The pragma resets the
  command-line optimisation options — `-ffast-math` and FP contraction
  (`madd.s`) go with it — so it is not a fair test of `-Os` *and* is a
  footgun. Reverted.
- Global `-Os` appended after the ini's `-Ofast` (level changes, fast-math
  retained): engine 207.83 ms, raster 169.06 ms — identical to `-Ofast`
  within 0.1 ms, checksum unchanged. There is nothing for a per-file `-Os`
  to gain; `-Ofast` stays.

### Ship-config sanity

`tdeck-soft-160x2` (audio on), BOB, 30 frames, default build with both kept
changes: **engine 101.24 ms, raster 61.96 ms, tris 1047, checksum
`16dc3537`** — the play-config reference checksum, unchanged. (30-frame
figures include texture-cache warm-up; the free-run 104.3 ms mean from
2026-12-01 is the comparable play number before this fix.)

---

## 2026-12-01  Internal-SRAM depth buffer at 160x2: clear 1.9 ms -> 0.06 ms, frame unchanged

**Rejected (not kept).** At 160x120 the 16-bit depth buffer is 38,400 bytes, the
one PSRAM structure in the play build small enough for internal DRAM. The
question was whether moving it would pay for the internal RAM it costs.

It fits, but only as two blocks. `dram0_0_seg` has no room for a static array
(a 37.5 KB `.bss` array overflowed the segment by 34,008 bytes), and the
internal heap's largest free block after init is 30 KB, so one 37.5 KB
`heap_caps_calloc()` fails too. Two 19,200-byte chunks succeed; the raster then
pays one predictable compare per z access to pick the chunk (`idx < 9600`).
That is what the A/B build did:

```
gfx_soft: zbuffer 160x120 in internal SRAM (9600+9600 px)
[mem] init int_free=51KB int_largest=30KB   (PSRAM z)
[mem] init int_free=33KB int_largest=11KB   (internal z, silent build)
```

**A/B, free-run BOB, no input, same tree, both builds flashed in one session.**
Silent 160x2 (38 and 37 report windows, frames >= 90) - no audio contention:

| z buffer | frame mean | frame median | raster (mean / median) |
|---|---|---|---|
| PSRAM | **87.59 ms** | 87.24 | 51.96 / 51.85 ms |
| internal | **87.58 ms** | 87.25 | **51.46 / 51.34 ms** |

With audio at 22.05 kHz (31 windows each): frame 106.22 -> 105.65 ms mean,
median 106.42 -> 104.26. The mean difference (-0.57 ms) is well inside the
run-to-run spread of that build (sd ~5.2-5.5 ms, so the standard error of each
mean is ~1 ms).

**The clear got 30x faster and the frame did not move.** `-DESP_FRAME_PROFILE`
on the internal build reports `clear 59 us` per frame, against ~1.9 ms when the
depth buffer is in PSRAM - a 1.8 ms saving on a 37.5 KB memset, matching the
35 MB/s PSRAM write figure. The silent frame mean is identical to 0.01 ms, and
the raster counter only falls 0.5 ms, so most of the clear saving is absorbed
somewhere else in the frame (it is not rendering work the CPU was waiting on;
the double-buffered scanout on core 0 overlaps it).

**Why it is not worth keeping:** it trades 38 KB of internal RAM - the largest
block falls 30 KB -> 11 KB, which is the only headroom the display/audio tasks
have - for a measured 0.0 ms in the shipping play build. The z traffic per
fragment was already the smaller half of the memory problem (the framebuffer
RMW is 47.3 ms at 320x240 against z's share inside the 71.8 ms
interpolation+combiner+z bucket), and a 160x2 fragment is the cheapest in the
project. If internal RAM is ever spent on the rasteriser, the 320x240 banded
framebuffer (plan item 3) is the version with a measured store cost to attack.

The code and the `-DESP_SOFT_Z_PIXELS` env flag were both reverted; the tree
after this run is the same as `c92d97c`.

Reproduce the internal build by adding the two-chunk allocator and
`-DESP_SOFT_Z_PIXELS=19200` to `env:tdeck-soft-160x2`, then the silent pair:

```
PLATFORMIO_BUILD_FLAGS="-UESP_AUDIO -DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0
```

---

## 2026-12-01  Renderer front end: 1/w per vertex and hoisted divides, -1.9 % at 320x240

Move 2 of the plan: the display-list walk. At 160x2 the walk is a third of the
frame, and the plan's `[prof]` split said 15-19 ms of it was "per-triangle
setup". Two things came out of this run: the front end was cheaper than that
(it was mostly profiler overhead), and the parts that could be removed were the
float divides, which are `__divsf3` ROM calls at ~30 cycles each.

**What was actually recomputed.** Per frame in BOB at 160x2 the RSP path
transforms **4034 vertices**, receives **~2450 G_TRI1 commands** and pushes
**~1060 triangles** (so the screen-space cull rejects 57 %). The divides per
frame were:

| site | divides/frame | fix |
|---|---|---|
| `gfx_sp_tri1` cull: `x/w` for 6 components | ~19,600 | 1/w cached per vertex; eight multiplies |
| VBO pack: `1/w` per vertex | 3,200 | reuse the cached 1/w |
| VBO pack: `u/tex_width`, `v/tex_height` | 6,400 | exact reciprocal, hoisted per triangle |
| `gfx_sp_vertex`: `(x*4/3)/aspect` | 4,034 | reciprocal cached when dimensions are set |
| `gfx_sp_vertex`: fog `1/w` | fogged verts | reuse the cached 1/w |

`LoadedVertex` now carries `w_inv`, computed once next to `w` (and for clipped
vertices when the clip fan is built). The tile-size reciprocal is only used
when the size is a power of two, which every SM64 texture is: 1/2^k is exact,
so it is bit-identical to the divide; odd sizes still divide. The aspect
reciprocal at 4:3 is exactly 1.0, so `x * 1.0f` is `x` - no numerical change
there either. The cull now multiplies instead of dividing, and only the sign of
the cross product is used, so its extra 1-ulp rounding cannot move a pixel.

Also cached: `shader_get_info()` (num_inputs, used_textures) is called when the
program is bound instead of once per triangle, and the tile origin, the filter
test and the texture-size reciprocals are hoisted out of the per-vertex loop.

**Board A/B, free-run BOB, no input, back-to-back builds in the same tree.**

| configuration | frame mean | frame median | raster | delta |
|---|---|---|---|---|
| 320x240, silent | **202.85 ms** | 202.38 | 160.64 | |
| 320x240, silent | **198.93 ms** | 199.28 | 160.27 | **-3.93 ms (-1.9 %)** |
| 160x2, silent | **87.86 ms** | 88.02 | 50.01 | |
| 160x2, silent | **85.48 ms** | 85.43 | 50.16 | **-2.38 ms (-2.7 %)** |
| 160x2, audio 22.05 kHz | **105.76 ms** | 104.35 | 61.30 | |
| 160x2, audio 22.05 kHz | **104.34 ms** | 103.12 | 61.37 | **-1.42 ms (-1.3 %)** |

The raster buckets are unchanged within noise (-0.4 to +0.2 ms), so nothing in
this change touched the scanline path. Two independent baseline runs at
160x2 with audio (105.76 and 105.70 ms) put the run-to-run spread of the mean
well under the 1.42 ms delta.

The gain is smallest in the play build. That build is the only one running the
audio synthesiser on core 0 (37.7 ms/frame of PSRAM traffic), and the front end
is the part that reads the vertex stream from PSRAM, so the CPU-bound saving is
partly absorbed there. The three configurations are *not* directly comparable
to each other: the free-run captures cover different numbers of game frames
(450 at 320x240, 1110 at 160x2), and SM64's scene evolves per frame, so
compare each row only with its own pair.

**Checksums are unchanged:** 160x2 `16dc3537`, 320x240 `5b1965b5`.

### The walk split was a quarter profiler overhead

The plan's D21 split timed `gfx_sp_vertex()` and `gfx_sp_tri1()` with
`esp_timer_get_time()`, which takes a lock and costs **~2 us per call** on this
part. Two calls per triangle over ~2450 triangles is **~10 ms/frame** charged
to the "tri setup" bucket. Measured against a cycle-count probe, the true
tri-setup work was ~8 ms, not 15-19 ms, and the published walk share (31 % of
a 160x2 frame) was ~12 ms too high.

The hooks now read CCOUNT (`esp_cpu_get_cycle_count()`, ~2 cycles) and convert
to microseconds, and the free-run report prints the same buckets as the
30-frame summary. The buckets then add up to the frame:

```
160x2, audio, BOB free-run, -DESP_FRAME_PROFILE, after this change:
  frame 107.2 ms (profiled build; the unprofiled build is 104.3 ms)
  raster 62.8   clear 1.9   walk 28.9   logic 13.1
  walk = vertex 9.3 + tri setup 13.1 + decode 6.5

320x240, silent, BOB free-run, after this change:
  frame 202.9 ms   raster 161.3   clear 5.1   walk 25.9   logic 10.3
  walk = vertex 8.4 + tri setup 10.7 + decode 6.8
```

So the front end costs 19-22 ms at both resolutions, while the raster differs
by 98 ms: that is why the band split is the 320x240 lever and the front end was
the 160x2 one. The 160x2 figure is 3 ms higher; that build is also the one
running the synthesiser on core 0, and the front end is the part that streams
the vertex array out of PSRAM, so audio contention is the likely cause. That
is not separated into its own experiment.

The 320x240 numbers also show how much of the old 213 ms budget was startup:
the 30-frame average from boot charges the texture-cache warm-up to the frame
(raster 170.0 then, 161.3 in a free-run median). Use free-run medians for
renderer A/Bs; keep 30-frame runs for checksums.

The old-hook A/B of the same change (same build method both sides) was
walk 34.0 -> 33.1 ms, tri setup 16.9 -> 15.2, vertex 9.5 -> 9.8: the tri bucket
fell 1.7 ms while vertex rose 0.3 ms (one extra divide per vertex, one fewer
per fogged vertex). That is the change, without the profiler change mixed in.
At 160x2 the front end is now ~22 ms of a 104 ms frame, and what is left is
loads/stores and FPU dependency chains around a 12-multiply transform, plus the
vertex stream's PSRAM latency - not arithmetic. Cutting that further means
software-pipelining the vertex loads, which is not measured yet.

Reproduce:

```
# A/B: front end (this change) at the reference resolution
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0

# the play build, with audio
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0

# and the silent 160x2 pair
PLATFORMIO_BUILD_FLAGS="-UESP_AUDIO -DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0
```

---

## 2026-12-01  Audio at 22.05 kHz: synthesis 27 % cheaper, frame mean ~5 % faster

The synthesiser now runs at **22.05 kHz**, not 32 kHz (D22). The engine resamples
its 32 kHz assets (`resampleRate = 32000/frequency` in `heap.c`, and playback
scales note frequency by `32000/gAiFrequency`), so pitch is unchanged; the I2S
clock and the synthesis cost scale with the rate. Board: `tdeck-soft-160x2`
(audio on), `-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN`, 90 s free-run each,
no input, back-to-back builds in the same tree. `-DESP_AUDIO_SAMPLE_RATE=32000`
is the A/B switch; the default is 22 050.

| | 32 kHz | 22.05 kHz |
|---|---|---|
| synthesis wall time | **51.7 ms/frame** (median 52.4) | **37.7 ms/frame** (median 38.3) |
| engine frame mean | **111.1 ms** | **105.6 ms** |
| frame median | 104.8 ms | 104.1 ms |
| frame std-dev | 15.4 ms | 7.2 ms |
| frame max | 162.3 ms | 128.3 ms |
| reports (30-frame windows) | 25 | 26 |
| ring bytes dropped | 0 | 0 |
| slow kicks (>250 ms) | 0 | 0 |

A second 22.05 kHz run (14 windows, the first build of the pair) measured
106.2 ms mean, 36.0 ms synthesis, so run-to-run spread is well under the 5.5 ms
difference. The synthesis drop is the solid result: **-27 %**, matching the
0.69x rate ratio. The frame time moves less because at 160×2 the raster
(66.9 ms) is longer than the synthesis (37.7 ms), so the synth is still hidden;
the win is less PSRAM contention and less preemption of `disp_push` (80 ms wall
at 32 kHz). The median barely moves; the mean and the worst frame do.

Blocks per kick were 6–7 at 374 samples, i.e. 101–118 ms of audio, matching the
~105 ms frame plus the 20 ms margin - a sanity check that the engine really is
synthesising at 22.05 kHz and not just feeding a slower I2S clock (which would
have needed ~10–11 blocks and played 45 % slow).

### The trap: the block size has to scale with the rate

The first attempt changed only `frequency` and the I2S clock, keeping the
544-sample block. It bootlooped: 11 panics in 50 s, every one a LoadProhibited
in `gfx_flush` dereferencing `gfx_rapi == 0` - i.e. a static pointer was being
overwritten, not an audio crash.

Cause: the US synthesiser splits each block into `gAudioUpdatesPerFrame`
chunks, and each chunk must fit the fixed `DEFAULT_LEN_1CH` staging buffer
(0x140 bytes = **160 mono samples**). At 32 kHz, `gSamplesPerFrameTarget` is
528 and `updatesPerFrame` is 4, so 544 samples give 136-sample chunks. At
22.05 kHz the target is 368 and `updatesPerFrame` is 3, so 544 samples give
181-sample chunks and the staging buffer is overrun.

Fix: `SAMPLES_HIGH`/`SAMPLES_LOW` are now **durations**, not counts
(`rate * 17 / 1000` and `rate * 33 / 2000`): 544/528 at 32 kHz, 374/363 at
22.05 kHz. That is 125/121 samples per update, under the 160 limit. The
32 kHz build still reproduces the old numbers exactly, so the A/B changes only
the rate.

Reproduce:

```
# default (22.05 kHz)
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0

# A/B at the old rate
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN \
    -DESP_AUDIO_SAMPLE_RATE=32000" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0
```

---

## 2026-12-01  Where BOB's 213 ms goes: frame budget, the display-list walk, and a rejected read fast path

The renderer had only ever been reported as "raster plus everything else". A
new measurement switch, `-DESP_FRAME_PROFILE`, splits the frame into the four
buckets that can be changed independently. Board: `tdeck-soft`,
`-DSM64_BOOT_LEVEL=LEVEL_BOB`, 320x240, 30 frames, no input, default build
(measurement switches off).

| bucket | ms/frame | share |
|---|---|---|
| scanline raster (`draw_triangles`) | **170.0** | **79.8 %** |
| display-list walk (`gfx_run` minus raster/clear/fill) | **26.5** | **12.4 %** |
| depth clear | 5.2 | 2.4 % |
| sky fill | 0.3 | 0.1 % |
| game logic (rest of `game_loop_one_iteration`) | 12.0 | 5.6 % |
| **engine total** | **213.4** | |
| SPI push (async, hidden behind the frame) | 15.9 | 0 of the frame |

Checksum `5b1965b5`, tris 1047, frag 219 949, pass 198 326, 185 cycles/fragment.
This reproduces the item-6/item-8 reference (213.4 / 170.3) exactly, so nothing
below is board drift.

### The raster, split (same build, from the 2026-11-30 measurements)

| piece | ms | share of frame |
|---|---|---|
| interpolation + combiner + z-test (no texture, no plot) | 71.8 | 33.7 % |
| texture path (coordinate math + wrap + texel load) | 56.2 | 26.4 % |
| framebuffer read/blend/pack/store | 47.3 | 22.2 % |
| texture x plotter interaction | -5.0 | -2.3 % |

### The walk is not game logic: it is the renderer front end

`-DESP_FRAME_PROFILE` also times `gfx_sp_vertex()` and `gfx_sp_tri1()`.
Instrumented run: engine 219.0 ms (about 5 ms of timer overhead), walk 31.1 ms:

| part | ms |
|---|---|
| `gfx_sp_tri1` (clip, cull, w/edge/attribute setup, shader+texture bind, VBO push) | **15.0** |
| `gfx_sp_vertex` (4x4 transform + per-light dot product + fog) | **8.3** |
| other command decode (3275 commands, 81 flushes) | 7.8 |

So the "43 ms outside the raster" is not objects/physics (12 ms): 26.5 ms of it
is display-list work. Per-triangle setup alone is 7 % of the frame and is
outside `esp_soft_raster_us`. Game logic is only 5.6 %.

Command mix per frame: 3275 commands, 81 draw flushes. The big ones are
`G_TRI2` x1042 (2084 candidate triangles; only 1047 survive cull/clip and reach
the raster), `G_VTX` x300, `G_MTX` x218, `G_DL` x226, and ~100 each of
`G_SETTILE`, `G_SETTIMG`, `G_LOADBLOCK`, `G_SETCOMBINE` and `G_TEXTURE`.
One matrix command per ~4.8 candidate triangles, and one draw flush per 13
surviving triangles, is a lot of per-draw state traffic.

### 96 % of fragments use a blend plotter, but removing the read saves nothing

`-DESP_SOFT_CENSUS` draw-mode histogram for the same frame:

| plotter | passes/frame | share |
|---|---|---|
| blend | 97 640 | 49.2 % |
| blend + z-write | 78 589 | 39.6 % |
| blend_edge + z-write | 7 004 | 3.5 % |
| plain | 12 706 | 6.4 % |
| zwrite | 2 385 | 1.2 % |
| blend_edge | 0 | |

Only 7.6 % of passing fragments are on a write-only path. A new switch,
`-DESP_SOFT_OPAQUE_FASTPATH`, skips the destination read when `src.a == 255`
while still applying `mul8(src, 255)`, so the output is bit-identical. Measured:
raster 169.779 ms against 169.989 ms default (run-to-run spread < 0.3 ms),
checksum `5b1965b5`. **Rejected.** The 47.3 ms plotter cost is the store and the
PSRAM traffic around it, not the destination read. Do not pursue read
elimination by itself.

### Play mode (160x2, audio on) shifts the balance to the front end

Same scene, `tdeck-soft-160x2` (`-DESP_AUDIO` is on in that env),
`-DSM64_BOOT_LEVEL=LEVEL_BOB`, 30 frames, profile build:

| bucket | ms/frame | share |
|---|---|---|
| scanline raster | 66.9 | 55.8 % |
| display-list walk | **37.2** | **31.0 %** |
| depth clear + sky fill | 2.0 | 1.7 % |
| game logic | 13.8 | 11.5 % |
| **engine total** | **119.8** | |
| audio synth (core 0, overlapped) | 51.2 | hidden in the raster |
| SPI push (core 0, async) | 80.5 wall | hidden (wait 17 us) |

Checksum `16dc3537`, 1047 tris, 54 975 fragments, 291 cycles/fragment. The
per-fragment cost is higher than at 320x240 because the triangle count is the
same but there are a quarter of the pixels: the per-triangle setup is amortised
over fewer fragments. The walk is 31 % of the play-mode frame, so optimising
only the raster has less headroom here than at 320x240.

The push's 80.5 ms is wall time, not wire time: `audio_synth` (priority 4)
preempts `disp_push` (priority 2) on core 0, so the 15.5 ms SPI transfer
stretches. It is still hidden (`wait 17 us`), but core 0 is not idle in the
play mode, and the scanout has only ~40 ms of slack in a 120 ms frame.

Caveat: this run has both the audio contention and the ~5 ms profiler overhead,
so use the silent 87-90 ms / audio ~105 ms figures for absolute play-mode
timing. The split is for attribution.

### What this changes in the plan

At 320x240 the renderer is 95 % of the frame (raster + walk + clear + fill =
202.0 of 213.4 ms), and the raster is 80 %. The largest lever is still the
dual-core band split: 170 ms of raster on one core against 16 ms of push on the
other. The second is the 47 ms framebuffer store, which a banded internal-RAM
target can attack but a read fast path cannot. The walk is now a first-class
target too (15 ms triangle setup + 8 ms vertex), and resolution alone leaves a
~38 ms floor from walk + game logic.

Reproduce (attribution only; the timer hooks add ~2.7 %):

```
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DESP_FRAME_PROFILE" \
    pio run -e tdeck-soft -t upload --upload-port /dev/ttyACM0
```

---

## 2026-12-01  File-select watchdog: the scanout task never blocked

With the audio crash fixed, the next reboot was on the **file-select screen**
(press START on the free-running title screen). It looked like the same audio
problem, but it was not:

```
E (54591) task_wdt: Task watchdog got triggered.
E (54591) task_wdt:  - IDLE0 (CPU 0)
E (54591) task_wdt: CPU 0: disp_push
Backtrace: ... Bus_SPI::writePixels -> push_task
```

A second capture caught `CPU 0: audio_out` instead, and the earlier core dump
had `disp_push` running while `audio_synth` was blocked on its kick
semaphore. The task named in the WDT line is only whichever task happened to
be running when the 5 s timer expired; the invariant is that **IDLE0 on core 0
did not run for 5 s**.

### Why: a runnable task with no blocking point

On the file-select screen the game renders faster than the panel can be fed,
so `disp_push` (core 0, priority 2) always has the next frame queued. Inside
one 320x240 push, LovyanGFX (`Bus_SPI::writePixels`) slices the image into
512-byte DMA chunks and waits for each with `while (*cmd & SPI_USR) {}`. The
`vTaskDelay(1)` in `writeBytes` only runs for transfers larger than 32 KB, and
these chunks are 512 bytes, so the task never blocks during the whole
~15-17 ms push and goes straight into the next one. Over 5 s IDLE0 never gets
the CPU. It is the same class of bug as D18, on a different task.

The synthesiser was **not** overloaded on that screen: notes <=10, synth
10-20 ms per kick, `slow 0`, and the core dump showed `audio_synth` asleep on
its semaphore. Dropping the sample rate to 22.05 kHz was therefore not needed
and was not done (it remains a future cost lever, `04-platform-spec.md` 3.6).

### Fix: yield once per pushed frame, and once on a stuck audio write

- `push_task()` does `vTaskDelay(1)` at the end of each job
  (`ESP_DISPLAY_PUSH_YIELD_MS`, default 1; set it to 0 to reproduce).
  The cost is <=1 ms per displayed frame, i.e. <=6 % of the 15.5 ms push, and
  it bounds the time without IDLE0 at one push instead of seconds.
- The I2S feeder yields a tick if `i2s_channel_write` returns an error with
  zero bytes written, so a stopped channel cannot become a tight retry loop.

**Measured after:** file select left running for **80 s**, one boot, **0
watchdog resets**, 0 panic, notes <=10, `slow 0`. Before the fix it aborted
~5 s after the screen appeared. The user then played through file select into
BOB for several minutes without a reboot.

The 30-frame title build is unchanged within noise:

| | before | after |
|---|---|---|
| engine | 36.124 ms/frame | 36.249 ms/frame |
| raster | 16.230 ms/frame | 16.301 ms/frame |
| fps | 26.743 | 26.574 |
| checksum | `08e53f8f` | `08e53f8f` |

The 1 ms push yield is inside the 30 frames, so the small change is expected;
the image is bit-identical.

### The same screen exposed a held-key bug

While playing, a held key (space/jump) behaved like repeated presses in areas
where the frame was shorter than the input poll. The input task only re-added a
held key on each **20 ms poll**, while the game reads the accumulator once per
**frame**. A frame landing between "accumulator cleared" and the next poll saw
the key up, so the engine saw a release+press. The fix is to OR the live
polled matrix into the frame's key word: a held key is continuously down, and
the accumulator is left to catch taps shorter than one poll. Confirmed by the
user holding jump after the change.

---

## 2026-12-01  Title-screen audio crash: synthesis past real time, polyphony capped

The free-running title screen (`-DSM64_FREE_RUN`, audio on, stock 16-voice
preset) rebooted every **~25 s** with a task-watchdog abort. It was not a
memory fault:

```
E (25381) task_wdt: Task watchdog got triggered...
E (25381) task_wdt:  - IDLE0 (CPU 0)
E (25381) task_wdt: CPU 0: audio_synth
Backtrace: clamp16 -> aEnvMixerImpl -> process_envelope -> synthesis_process_notes
           -> synthesis_do_one_audio_update -> synthesis_execute
           -> create_next_audio_buffer -> audio_synth_task
```

A core dump (the Arduino build has `CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH`)
confirms it: `audio_synth` was in a normal `aADPCMdecImpl` frame
(`bufLen=136`), its stack was 1168/15200 bytes used, and IDLE0/`audio_mon`
existed and were healthy. The abort is starvation, not corruption.

### Why: 16 voices is past real time on this core

The title theme layers voices in over the first ~20 s. As it does, the notes
and the cost of a 544-sample block (17.0 ms of audio at 32 kHz) both climb:

| title frame | voices | last kick | per block | x real time |
|---|---|---|---|---|
| 30-90 | 2 | 2 blocks, 8-9 ms | 4.4 ms | 0.26 |
| 150 | 11 | 5 blocks, 77.9 ms | 15.6 ms | 0.92 |
| 240 | 15 | 4 blocks, 61.2 ms | 15.3 ms | 0.90 |
| 270 | 13 | 4 blocks, 72.6 ms | 18.2 ms | 1.07 |

A block costs roughly **2.3 ms fixed + 1.0 ms per voice**, and a block *is*
17.0 ms of audio, so **~14-15 voices is the real-time limit** and 16 (the
stock `maxSimultaneousNotes`) is already over it. At the last report synth was
34 ms/frame and still rising (8 ms at frame 90); the frame had already gone
30 -> 96 ms and the raster 16 -> 38 ms.

Once production is below consumption the ring can never refill, so the
"top up to target" loop runs `ESP_AUDIO_MAX_BLOCKS` (16) every frame, the
target hits its 400 ms cap, and the join makes the frame follow the synthesised
audio time instead of the game. IDLE0 then never runs, and the 5 s task
watchdog aborts. Each reboot repeats the same sequence.

The emulator does **not** reproduce it (1500+ frames, ~8.7 ms synth): its
PSRAM is as fast as SRAM, which is exactly why this file only accepts
board numbers.

### Fix: cap polyphony before `audio_init()`, and make a long kick yield

- `gAudioSessionPresets[i].maxSimultaneousNotes` is clamped to
  `ESP_AUDIO_MAX_NOTES` (default **10**) in `sm64_main()` before `audio_init()`,
  so the note pools and `gMaxAudioCmds` are sized for the cap. At 10 voices a
  block measures 10.5-12 ms = **0.62-0.72x real time**, leaving room for PSRAM
  contention.
- The synth loop now does `vTaskDelay(1)` after 20 ms of synthesis. At the
  1 kHz tick that is <=5 % in the worst case and guarantees IDLE0 runs, so a
  future overload degrades the frame instead of tripping the watchdog.

Measured after, title screen free-running for **100 s**:

| | before | after |
|---|---|---|
| boots | 6 in 2 min (WDT every ~25 s) | 1 |
| watchdog resets | every ~25 s | 0 |
| voices | up to 16 | <=10 (13 at the last pre-fix report) |
| synth/frame | 8.5 -> 38 ms and rising | 56 ms (0.62x), flat |
| join | 0.1-0.5 ms until the spiral | ~6 ms |
| frame | 90 -> >400 ms | 78-138 ms |
| fps | collapsing | ~10.5 |

30-frame title build is unchanged: engine **36.1 ms**, raster **16.2 ms**,
synth 10.4 ms (2 blocks), join 10 us, **26.7 fps**, checksum `08e53f8f`.

**Cost of the cap:** the title theme asks for up to 15-16 voices, so 5-6 are
dropped. That is the trade that keeps the frame and the watchdog sane at
160x2; `-DESP_AUDIO_MAX_NOTES=12` is the documented step up (0.82x, less
margin). Reducing the cost instead of the voices is the next lever
(`04-platform-spec.md` section 3.6).

### Reproducing

```
# crash: free-run title, stock polyphony
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN -DESP_AUDIO_MAX_NOTES=16" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0

# fixed, and the cost trade
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN" pio run -e tdeck-soft-160x2 -t upload
PLATFORMIO_BUILD_FLAGS="-DSM64_FREE_RUN -DESP_AUDIO_MAX_NOTES=12" pio run ...
```

Read `[audio] polyphony capped at N voices` at boot and the per-frame
`notes n/N`, `last kick`, `max`, `slow` fields in the free-run report. `slow`
counts kicks over 250 ms; it stays 0 in the title at 10 voices.

---

## 2026-11-30  Experimental game sound: I2S/MAX98357A, synthesis overlapped with the raster

First audio on the board. The T-Deck Plus's MAX98357A is on the I2S bus
(`BCLK`=GPIO7, `WS`=GPIO5, `DOUT`=GPIO6; peripheral rail GPIO10), fed 32 kHz
stereo s16 from a 64 KB PSRAM ring. The engine's own US synthesis is used
unchanged. Software volume is 1/8 (-18 dB) because the amp has a fixed +9 dB
gain. Enabled with `-DESP_AUDIO`, which is on `env:tdeck-soft-160x2`.

### Three bugs before it made a sound

1. **The blobs were zeros.** They lived in `.psram_bss.sound` (NOLOAD), so the
   linker discarded their initialiser bytes and the region read as zero:
   `audio_init()` saw a sequence count of 0 and loaded nothing. They still have
   to be *writable* - `patch_audio_bank()` patches instrument and wavetable
   pointers in place, so putting them in flash (the first attempt) crashes with
   `LoadProhibited` at the `gSoundDataRaw` address on the first
   `load_banks_immediate()`. Final layout: writable arrays in `.psram_bss`, plus
   a byte-identical flash copy (`esp_sound_rom.c`, `.incbin` of the generated
   binaries) copied in at boot: **2,371 KB in 224 ms**.
2. **64-bit sound data on a 32-bit target.** `gen/endian-and-bitwidth` was
   `--endian little --bitwidth 64` (the host PC). `ALSeqData` embeds a pointer,
   so the loader read 16-byte entries as 8-byte ones and computed a garbage
   offset: `LoadProhibited` in `patch_audio_bank()`, `EXCVADDR 0xf9501eb1`.
   Regenerated just the sound binaries with `--bitwidth 32`:
   ctl 134,592→97,856, tbl 2,217,024→2,216,704, sequences 114,432→114,112.
   The `.inc.c` initialisers were regenerated from the same binaries.
3. **The app partition had no room.** +2.35 MB of flash copy does not fit the
   12 MB factory partition. It is now 14 MB (`partitions.csv`); littlefs and
   coredump moved up. Flash is 12.80 MB / 14 MB. `.psram_bss` is 3,756 KB;
   PSRAM free at init is 3,843 KB.

### Making it cost the least: overlap, not a bigger frame

The US audio path is synchronous: `create_next_audio_buffer()` reads sequence
state that `level_script_execute()` has just written, so it must not run while
game logic runs. But it does not have to run during the raster either, and the
raster is **not** in `gfx_end_frame()`: the engine calls `exec_display_list()`
from `display_and_vsync()` inside `game_loop_one_iteration()`, after game logic
and before the next frame. `exec_display_list()` now kicks a core-0 synthesis
task before `gfx_run()` and joins after it. The join measures **6–13 µs**;
synthesis runs under the raster.

A first version kicked after `game_loop_one_iteration()`, which is *after* the
raster, and paid the full synthesis time: join 24.8 ms, engine 116.7 ms. The
current placement is worth ~12 ms/frame.

I2S is a second core-0 task (priority 3) that blocks in the driver and drains
the ring; the frame thread never blocks on the amplifier. The synthesis task is
priority 4, the display push 2.

### Measured: 160×2, BOB, free-run 30-frame windows, hands off

| build | engine/frame | raster/frame | synth | join | fps |
|---|---|---|---|---|---|
| silent (`-UESP_AUDIO`) | 87.4–90.1 ms | 49.9–50.1 ms | — | — | ~11.2 |
| audio, reverb on | 101.7–129.1 ms (avg ~113) | 58.5–65.1 ms | 43–46 ms | 6–9 µs | ~8.8 |
| audio, `-DESP_AUDIO_NO_REVERB` | 101.4–115.2 ms (avg ~106) | 59.9–62.2 ms | 33–36 ms | 6 µs | ~9.4 |

- **Audio costs ~17 ms/frame (~19 %) at 160×2 BOB**, and it is not the
  synthesis time (that is hidden). The raster itself slows from 50 to ~60 ms
  and game logic from ~38 to ~45 ms: the synthesiser reads the 2.37 MB sound
  data and the 201 KB audio heap from PSRAM, on the same bus the raster writes
  the framebuffer to.
- **Reverb is 10 ms of synthesis but 0 ms of frame** at this resolution: it
  fits under the raster either way. It stays on (it is part of the music);
  `-DESP_AUDIO_NO_REVERB` is the lever for a scene whose raster is lighter.
  At the title screen the raster is 16 ms, so synthesis is partly exposed.
- Title screen, final `tdeck-soft-160x2` build, 30 frames: engine **36.4 ms**,
  raster **16.3 ms**, synth 10.5 ms, join 13 µs, **26.5 fps**, checksum
  `08e53f8f` unchanged.

### Volume

Samples are shifted right by the runtime volume shift, which starts at
`ESP_AUDIO_VOLUME_SHIFT` (default 3 = 1/8 = -18 dB); this was quiet on the
board. The keyboard changes it after boot: `I` (printed `-`) one step
quieter, `O` (printed `+`) one step louder, 1/2 ... 1/64, one step per press.
Override the boot value at build time with `-DESP_AUDIO_VOLUME_SHIFT=2` (1/4)
or `=4` (1/16). The amp's own gain is set by the SD_MODE resistor, not
software.

### Reproducing the A/B

```
# audio on (the env default)
pio run -e tdeck-soft-160x2

# silent, same tree: -U comes after the env's -D on the command line
PLATFORMIO_BUILD_FLAGS="-UESP_AUDIO" pio run -e tdeck-soft-160x2

# steady-state windows in BOB (free-run; reports every 30 frames)
PLATFORMIO_BUILD_FLAGS="-DSM64_BOOT_LEVEL=LEVEL_BOB -DSM64_FREE_RUN" \
    pio run -e tdeck-soft-160x2 -t upload --upload-port /dev/ttyACM0
```

If the generated sound binaries are ever regenerated, `esp_sound_rom.c.o` must
be rebuilt; `tools/sm64_build.py` now declares that dependency so a normal
build does it.

---

## 2026-11-30  Tier 2 item 8: Q16.16 fragment loop — built, measured, rejected

The plan expected fixed point to attack 118 of the 170 ms in BOB
(interpolation, texture coordinate math and texel-dependent arithmetic). The
whole loop was built and measured at 320×240. It is **23 % slower** on this
chip, so float stays the default.

### What was built

`src/softrast/gfx_soft.c`, behind `-DESP_SOFT_FIXED` (opt-in; the default build
is the unchanged float loop):

- interpolants in Q16.16: `p_f[nprops]`, `dp_f[nprops]`, one integer add per
  property per pixel, and the combiner takes `(int32_t w, const int32_t
  *props)`, so no float→int conversion at the combiner;
- depth in Q8.24 (`pz`, `dpz`) rather than Q16.16. z/w is 0..1, and a nearly
  flat floor can have dz/dx ≈ 1e-5; rounding that gradient to 1/65536 would
  drift more than the decal offset (−32) across a long span, and Q8.24 makes
  the same rounding a 0.1 % error;
- colours use one `mulsh` (`(int64) q * w >> 32`); UVs use one Q16.16 multiply
  (`mull`+`mulsh`+`ssai`+`src`) before the sampler scales by the texture size;
- triangle setup stays float (once per triangle) and each scanline re-derives
  its interpolants from the float edge state, so a rounded gradient cannot
  accumulate across rows;
- the texrect path and `-DESP_SOFT_NO_INLINE_SAMPLER` keep the float sampler.

### Measured

320×240, BOB, 30 frames, no input during the run, `-e tdeck-soft`:

| build | raster/frame | cycles/fragment | checksum |
|---|---|---|---|
| float (baseline, re-measured in this session) | 169.9 ms | 185 | `5b1965b5` |
| Q16.16 | 211.2 ms | 230 | `59451c9e` |
| Q16.16 + constant-index property steps | 209.8 ms | 228 | `59451c9e` |
| Q16.16, `-O2` instead of `-Os` | 224.9 ms | 245 | `5942b998` |
| float, texture path removed | 114.1 ms | — | — |
| Q16.16, texture path removed | 125.9 ms | 137 | — |

- Full frame: **+39.6 ms (+23 %)**, 185 → 228 cycles/fragment.
- The loss is mostly the texture path: removing it costs 56.2 ms in float but
  83.9 ms in Q16.16, i.e. **+27.7 ms** for coordinate scaling and the texel
  path. Interpolation + combiner + z-test is +11.8 ms.
- Fixed point changes the image slightly: **32 more fragments pass** the z-test
  (`pass 198358` vs `198326`) because Q8.24 depth quantises differently, and
  the checksum changes. It is not a pixel-exact transformation.

### Why it loses

The ESP32-S3 has a single-precision FPU: `mul.s`, `add.s` and `trunc.s` are one
instruction each. A Q16.16 multiply needs four (`mull`, `mulsh`, `ssai`, `src`)
because the result is a 64-bit intermediate shifted by 16. The hot loop has no
float compares to remove (the z-test is already integer, and there are no
`__eqsf2` calls in it); its float work is multiplication and truncation, which
is exactly what the FPU is good at. Colour properties *do* get cheaper
(`mulsh` replaces `mul.s`+`trunc.s`), but there are only 4–6 per fragment, and
the two UV scalings plus depth conversion and extra stack pressure cancel it.

Two attempts at the stack pressure were also measured:

- `#pragma GCC unroll 12` / `_Pragma` on the property loops: ignored at `-Os`
  (211.2 → 210.9 ms, within run-to-run noise, identical object code).
- Constant-index statements (`FIX_PROP_LIST`) instead of a loop over `i`:
  −1.1 ms. `p_f[]` still cannot be scalarised because its address is passed to
  the combiner, so the frame keeps both the float setup arrays and the integer
  interpolants; the loop body has ≈120 memory operations against ≈83 in the
  float version.
- `-O2` is worse for this code, and it changes FP contraction enough to alter
  the frame (219950 fragments, checksum `5942b998`), so it is not a free global
  flag either.

### Decision

Float stays the default; `-DESP_SOFT_FIXED` keeps the Q16.16 path for a
non-FPU target (see `00-decisions.md` D4). The four `__divsf3` calls in triangle
setup are 0.3 % of the frame (1,047 triangles × 4 × ~25 cycles ≈ 0.44 ms), so
they do not justify the rewrite on their own. The next measured item is the
47.3 ms framebuffer read-modify-write that fixed point cannot touch.

---

## 2026-11-30  Tier 2 item 6 re-run in Bob-omb Battlefield, and the texture sampler

Item 6 (instantiate the scanline loop per property/combiner/plotter triple) was
built and measured on the title screen. The direct-boot flag
(`-DSM64_BOOT_LEVEL`) makes a real level the cheaper benchmark, so this reruns
the A/B on Bob-omb Battlefield and finishes the piece item 6 left in the loop:
the texture sampler.

### Does the table cover BOB?

`-DESP_SOFT_CENSUS` at frame 30 creates 26 programs, 18 distinct
`(nprops, combiner, plotter)` triples, **all 18 already in the table**:
`binds: specialised=2789 generic=0`. A 600-frame run (`-DSM64_FRAMES=600`)
creates the same 18 triples and binds 51 027 times with **0 generic**. Nothing
in BOB needs a new instantiation; the title-screen census was sufficient.

BOB is the right scene for the next step for a different reason: **204 344 of
219 949 fragments per frame (93 %) are textured**, versus 22 % on the title
screen. That makes the one remaining indirect call (`tex->sample`) the dominant
per-fragment call.

### The sampler's wrap modes, measured

The census now counts fragments by the active texture's wrap mode
(`[census] sample rr-* frag=...`):

| mode (x/y) | fragments/frame | share |
|---|---|---|
| repeat / repeat | 95 267 | 43 % |
| clamp / clamp | 79 040 | 36 % |
| mirror / mirror | 28 660 | 13 % |
| clamp / repeat | 1 376 | 0.6 % |
| none (untextured) | 15 605 | 7 % |

Three modes cover 92 % of textured fragments. The sampler is not a nine-way
problem in this level.

### Change

`tex_sample_inline()` replaces the call through `tex->sample` inside every
combiner: texture coordinates, a switch on the per-axis wrap mode, and the
texel load, all inlined. The wrap mode is fixed for the draw call, so the
switch predicts perfectly; inlining is what lets the compiler keep the
interpolated properties in registers across the sample. The old path is kept
behind `-DESP_SOFT_NO_INLINE_SAMPLER` for a same-tree A/B.

The per-axis mode is stored in `struct Texture` (`wrap_mode_x/y`), derived from
the RDP tile's cms/cmt in `gfx_soft_set_sampler_parameters()`. The census also
records each program's mode (`smp=` in `[census]` lines).

### Measured (320×240, 30 frames, BOB, no input during the run)

Two switches that interact, so a 2×2 is the honest picture:

| raster/frame | generic loops | specialised loops |
|---|---|---|
| pointer sampler (`tex->sample`) | 240.5 ms | 196.0 ms |
| inline sampler | 241.0 ms | **170.3 ms** |

The rest of the numbers for the three cells that matter:

| | generic + pointer | specialised + pointer | specialised + inline |
|---|---|---|---|
| engine/frame | 283.1 ms | 239.2 ms | **213.4 ms** |
| cycles/fragment | 262 | 213 | **185** |
| tris/frame | 1047 | 1047 | 1047 |
| fragments/frame | 219 949 | 219 949 | 219 949 |
| checksum | `5b1965b5` | `5b1965b5` | `5b1965b5` |

- Item 6 on BOB, with the sampler unchanged: −44.5 ms raster (−18 %). Smaller
  than the title screen's −37 % because BOB spends ~43 ms/frame outside the
  rasteriser (objects, physics), against ~25 ms on the title screen.
- Inline sampler, specialised build: −25.7 ms raster on top (−13 %), cycles
  213 → 185.
- **The sampler inline buys nothing in the generic build** (241.0 vs 240.5 ms,
  i.e. noise). That is the same effect item 6 found: the win is not the call
  itself but the register lifetime across it. Inside a combiner that is still
  entered through a pointer, the outer call still forces the spill, and the
  per-fragment wrap switch just replaces the call cost. Item 6 is the
  prerequisite, not an independent change.
- Same-tree A/B: `-DESP_SOFT_NO_INLINE_SAMPLER` on the new source reproduces
  196.05 ms raster / 213 cycles and the same checksum, so the gain is the
  sampler change and not board drift.
- Disassembly of `rast_s11_cCID_TEX_FOG_RGBA_f2` (the 90 878-fragment shader):
  8 `callx8` before (4 sampler calls + 4 `__divsf3` in triangle setup), 4 after
  — all remaining ones are `__divsf3`, none per-fragment.

### Correctness

- **0 of 76 800 pixels differ** between the inline-sampler and
  `-DESP_SOFT_NO_INLINE_SAMPLER` builds in BOB (`tdeck-soft-dump` both ways,
  `tools/compare_frames.py`: max channel delta 0).
- The standard title-screen references were re-taken because the inline sampler
  also touches those fragments (22 % textured):

| title screen, 30 frames | engine/frame | raster/frame | checksum |
|---|---|---|---|
| 320×240 | 64.28 ms | 39.29 ms | `23795095` |
| 240×180 | 44.39 ms | 24.22 ms | `1411a231` |
| 160×120 | 29.48 ms | 12.99 ms | `08e53f8f` |

  All three checksums are unchanged, and the previous row for 320×240 was
  66.7 ms / 41.7 ms, so the sampler was worth ~2.4 ms even on the sparse-
  texture title screen.
- `tdeck-soft-run` + `LEVEL_BOB` reached **frame 1290** with no panic
  (`bench` free-run gate).

### A trap for this benchmark: input changes the checksum

An earlier generic run reported `5eb20947` and 1067 triangles against the
specialised run's `5b1965b5`/1047. That was not the rasteriser: a keypress had
started a jump, which changes Mario's animation and therefore the submitted
triangle count. Two back-to-back runs of the *same* image, hands off the board,
reproduce tris 1047 and `5b1965b5` exactly. Take timing A/Bs without touching
the keyboard, or the scene is not comparable.

### What is left

- **Item 8 (fixed point)** is still the remainder: 185 cycles/fragment, with no
  per-fragment calls left and 93 % of fragments now doing an inlined
  wrap + PSRAM texel load. `__divsf3` in triangle setup is also visible in the
  disassembly and belongs to the same rewrite.
- The sampler switch could be removed entirely by keying the instantiation on
  the wrap mode too (three modes cover 92 %), but the measured win here is from
  removing the call; the switch is the cheap part. Revisit only if item 8
  leaves fragments dominated by wrap math.

---

## 2026-11-29  Tier 2 item 6: de-indirect the inner loop

The rasteriser was 66.5 of 91.5 ms of the frame (73 %), at 179 cycles/fragment.
The per-fragment loop made two calls through memory - `cur_shader->combine()` and
`draw_fn()` - and the cost was not the calls themselves. The disassembly showed
the compiler spilling and reloading the ~14 live float interpolation registers
around each one, because from the outside a leaf function reached by pointer
might touch all of them.

**The fix: instantiate the scanline loop per (property count, combiner,
plotter) triple.** The property count was already a compile-time specialisation
(`rast_fn_6..14`); this extends the same treatment to the two calls that were
left, so both become inlined code and a store. 36 instantiations, selected once
per draw call, nothing in the inner loop.

### Which 36? The census said so, not a guess

`-DESP_SOFT_CENSUS` counts fragments per shader program and prints every
program the game creates. That matters because the instantiations are
compile-time: you need the complete set up front, not the set a single scene
happens to use.

| at frame 30 (title screen; previously mislabelled castle grounds) | programs created | programs that drew |
|---|---|---|
| | 26 | **3** |

The three that drew were `00000200` (untextured, 66 489 fragments),
`00000045` (tex×rgb, 20 157) and `01200a00` (tex×rgba decal, 2 150) - two
combiners doing 98 % of the work. The full 26-program list × two z_write states
is what the table in `gfx_soft.c` contains.

### Measured

| 320×240 | generic | specialised | delta |
|---|---|---|---|
| raster | 66.51 ms | **41.69 ms** | **−24.8 ms (−37 %)** |
| engine/frame | 91.51 ms | **66.67 ms** | −24.85 ms |
| cycles/fragment | 179 | **112** | −37 % |
| cycles/passing fragment | 229 | **143** | −38 % |
| checksum | `23795095` | `23795095` | identical |

Same A/B, other resolutions (all checksums unchanged):

| res | raster before | raster after | engine before | engine after |
|---|---|---|---|---|
| 320×240 | 66.51 ms | **41.69 ms** | 91.51 | **66.67** |
| 240×180 | 39.53 ms | **25.47 ms** | 59.66 | **45.54** |
| 160×120 | 19.78 ms | **13.43 ms** | 36.15 | **29.88** |

And on the heavy scene, because frame 30 is the cheapest in the game. Free run,
title screen, 30-frame window:

| title screen | generic | specialised |
|---|---|---|
| raster | 94.2 ms | **73.9 ms** (−22 %) |
| engine/frame | 131.3 ms | **111.6 ms** |

### Correctness

- **0 of 76 800 pixels differ** between the specialised and generic builds
  (`tdeck-soft-dump` both ways, `tools/compare_frames.py`). Not a checksum
  match - a full per-pixel comparison.
- All three reference checksums reproduce: 320×240 `23795095`,
  240×180 `1411a231`, 160×120 `08e53f8f`.
- `-DESP_SOFT_NO_SPEC` forces the generic path, which is how the A/B above was
  taken from one source tree.
- Free run past frame 900 (the gate for anything touching the renderer). More
  on that below - it caught a real bug.

### The bug this nearly shipped with

The first version of the instantiation table was written out by hand, and one
row mapped `CID_TEX_RGB_RGB` to `combine_tex_tex_rgba`. Both are "two
texture-ish things"; the first reads one tile and lerps two colours, the second
samples *two texture units*. The scene that reaches it only ever selects tile 0,
so the row dereferenced `cur_tex[1]`, which is NULL, and the free-run build
panicked at the title screen (`LoadProhibited` in `rast_s12_c14_f1`,
`EXCVADDR 0xc`).

**The 30-frame benchmark never reached that shader.** It passed with a
bit-identical image. Only the free-run gate found it.

Two things came out of that:

1. The table is now an X-macro over one `COMBINE_LIST`, so the combiner *name*
   is never typed next to a CID and cannot disagree with it. A row can still be
   wrong about which triples exist - that is what the census is for - but not
   about which combiner a CID means.
2. `rast_s12_c14_*` is now `combine_tex_rgb_rgb`, and the free run reaches
   frame 900 clean.

### What this changes in the plan

- **Item 8 (fixed point) is now the whole remainder.** The frame is 66.7 ms, of
  which the raster is 41.7. 112 cycles/fragment with no calls left in the loop
  is close to what float arithmetic costs; the next step is to stop paying for
  float at all.
- **What is left in the loop is the texture sampler.** It is still
  `tex->sample(tex, x, y)` through a pointer, and it is still one `callx8` per
  textured fragment. Item 7 (texture hot window) said 22 % of fragments sample
  a texture; that is 22 % of fragments paying a call plus a PSRAM read. Worth
  folding into the same specialisation, but it is a bigger change (the sample
  function depends on wrap mode, which is draw-time state like z_write).
  *(Done 2026-11-30: `tex_sample_inline()`; BOB has 93 % textured fragments, and
  the call costs 25.7 ms/frame there. See the section above.)*
- Item 7 itself stays demoted: the call is the interesting part, not the cache.
- The later attract-mode frame is 1.7× the raster cost of frame 30 even after
  this change. The resolution decision (D3) should still be taken on a real
  level (see the BOB section above).

---

## 2026-11-29  Saves persist, and a fake file A skips the intro cutscene

Two changes that came out of wanting to get past the title screen faster. The
second one costs no frame time; both were verified on the board.

### Saves now survive a reset

The EEPROM image (512 bytes) moved from a static array to NVS. That array was
written and read correctly but lost everything on reset, so this is the first
build where stars and cap switches survive a power cycle.

Also fixed while doing it: the old `osEepromLongRead/Write` accepted **only**
whole-image 512-byte transfers. The game saves one 56-byte block at a time,
addressed in 8-byte units. Every save was returning -1 and being discarded,
with the boot read still succeeding — silent progress loss. Both the addressing
and the partial-transfer cases are implemented now, modelled on
`src/pc/ultra_reimplementation.c` which had it right.

### Intro cutscene skipped via a pre-seeded save file

The intro is a Mario action (`ACT_INTRO_CUTSCENE`) chosen in `init_level()` by
one condition: whether save file A exists. `esp_save.c` plants the minimum
valid file A on a blank device, so the game skips the cutscene through its own
logic and **the decompilation is unaffected**. `-DSM64_FAKE_SAVE_FILE`, on by
default.

The planted file is file A only, with the file-exists flag and the four cap
flags: no stars, no coin scores, no doors unlocked. Files B/C/D stay empty and
still show "NEW".

### What broke while building it (worth remembering)

1. **Signing the block wrong.** `save_file_load_all()` erases any block that
   does not verify, and it sums `size - 2` bytes **including** the magic. The
   first version wrote the magic into a temporary struct `memcpy`'d afterwards,
   so the checksum covered zeroes — every block was rejected and the intro came
   back with no error message anywhere. Caught by running the game's own
   `verify_save_block_signature` (copied verbatim) over the planted bytes,
   which is now how this class of bug gets checked.
2. **Rejecting partial EEPROM transfers** (above).
3. **Assuming the log showed the first boot.** `pio run -t upload` resets the
   chip and boots once, so the first capture after flashing is already a
   second boot with populated NVS. The reliable way to see the seeding path is
   `-DESP_SAVE_WIPE`, which erases NVS before loading.

### Measurements

| | Value |
|---|---|
| 30-frame frame time | 91.47 ms (unchanged, within run-to-run noise of 91.3–91.7) |
| checksum | `23795095` (unchanged) |
| free run | 1380+ frames, no reboot |
| boot cost | one 512-byte `nvs_get_blob`, before the first frame |
| planted block | file A flags `0x0000000f`, all 10 blocks verify |

The 30-frame window never reaches the title screen, so the checksum cannot show
this change either way — it is a boot-path change, not a render one. The
evidence is the `[save]` boot log lines and a 1380-frame free run.

---

## 2026-11-30  Where BOB's raster time actually goes: arithmetic, textures, or pixel store

Before committing to the fixed-point rewrite (item 8) the obvious question is
whether the remaining 170 ms is arithmetic at all. It is 67 % arithmetic — but
the pixel store, which fixed point cannot help, is 28 % of the rasteriser on
its own, so the rewrite has a floor worth knowing before starting.

Two temporary measurement switches (`src/softrast/gfx_soft.c`):

- `-DESP_SOFT_TEX_DUMMY` — `tex_get()` returns a constant texel. Because it is
  inlined, the compiler then also drops the `u/v` scaling and wrap switches
  that only fed it, so this removes the whole texture path.
- `-DESP_SOFT_TEX_DUMMY=2` — same, but returns a texel derived from the wrapped
  coordinates, so the coordinate math and the texel-dependent combiner
  arithmetic both stay; only the cache read goes.
- `-DESP_SOFT_NO_PLOT` — drops the framebuffer read/blend/pack/store, but
  leaves the z-test and every z-write exactly as they are, so the fragment mix,
  pass count and geometry are identical. An asm barrier keeps the combiner
  result live.

All runs: `tdeck-soft`, `-DSM64_BOOT_LEVEL=LEVEL_BOB`, 30 frames, no input.
Each configuration was run twice (three times for the full build); the spread
is under 0.3 ms, and `tris 1047`/`frag 219 949` are identical in every cell.

### Four corners

| raster/frame | plotter on | plotter off |
|---|---|---|
| **texture on** | **170.3 ms** | 123.1 ms |
| **texture off** | 114.1 ms | 71.8 ms |

| | ms | cycles/fragment | share |
|---|---|---|---|
| interpolation + combiner + z-test (no texture, no plot) | 71.8 | 78 | 42 % |
| texture path (marginal, plotter on) | 56.2 | 61 | 33 % |
| framebuffer read/blend/pack/store (marginal, texture on) | 47.3 | 52 | 28 % |
| texture × plotter interaction | −5.0 | −5 | −3 % |
| **total** | **170.3** | **185** | |

The interaction is real and has a name: the texel's alpha decides whether a
blend reads the destination at all, and `draw_pixel_blend_edge_zwrite` writes z
only when `alpha > 0x80`. With a constant opaque texel the z-buffer is written
more often than with real cut-outs and 401 of 186 048 textured fragments/frame
(0.2 %) stop passing z. That is why `pass` and `texel` differ by exactly 401 in
every dummy run; it is a second-order effect, not noise, and it biases the
texture numbers by about ±0.2 ms.

### The texture path, split further (all with the plotter on)

| piece | ms | cycles/fragment | note |
|---|---|---|---|
| coordinate scale + wrap switch | 34.4 | 37 | `u*fw`, `v*fh`, float→int, wrap |
| texel-dependent combiner arithmetic | 12.3 | 13 | constant texel lets the compiler fold it |
| address computation + cache read | 9.5 | 10 | the only part that is memory |
| **texture total** | **56.2** | **61** | |

**The texel load is 9.5 ms of a 170 ms frame (5.6 %).** The expensive part of
"textures" is the float coordinate math in front of it, which is why the next
optimisation should not be a 16-bit texel format: even a free load would buy
5 %. That is a useful negative result, because `03-renderer-spec.md` §6.1 still
suggests packing the texcache to 16-bit.

### What this means for item 8

Fixed point addresses interpolation, the combiner and the coordinate math:
71.8 + 34.4 + 12.3 ≈ **118 ms of the 170 ms** (69 %). It cannot touch the
47.3 ms pixel store or the 9.5 ms texel load, so the rasteriser floor for a
perfect Q16.16 rewrite is ≈ 57 ms at 320×240, and the frame floor ≈ 100 ms
(the engine is 43 ms outside the rasteriser) — about 10 fps, not 30.

So item 8 is still the largest single lever and still the right next step, but
the 47 ms of PSRAM framebuffer read-modify-write is now a measured target in
its own right, and should be planned alongside it rather than discovered after.
All three buffers (two 150 KB framebuffers and the 150 KB z-buffer) are
`MALLOC_CAP_SPIRAM`; the z-buffer alone would fit in internal SRAM.

All three measurement switches are compiled out by default. The default build
was rebuilt and re-run after adding them: 170.373 ms, checksum `5b1965b5`,
`pass 198326`, `texel 186048` — bit-identical to before the refactor.

---

## 2026-11-30  160×120 rendered, nearest-neighbour doubled to the full panel

New env `tdeck-soft-160x2`: `-DESP_SCREEN_W/H=160/120` plus
`-DESP_DISPLAY_SCALE=2`. The rasteriser is untouched — it draws 160×120 into a
38 KB framebuffer — and the scanout task repeats every pixel into a 2×2 block
while staging into a 320×240 buffer, which then goes out in one windowed
transfer. Integer scale only: 2 is exact for 160→320 and 120→240, which is why
this mode exists for 160×120 and not for 240×180 (4:3, not an integer).

BOB, 30 frames, hands-off:

| | 320×240 | 160×120 ×2 | ratio |
|---|---|---|---|
| engine/frame | 213.3 ms | **91.9 ms** | 2.32× |
| raster/frame | 170.3 ms | **52.1 ms** | 3.27× |
| non-raster | 43.0 ms | 39.8 ms | 1.08× |
| fragments/frame | 219 949 | **54 975** | exactly ¼ |
| cycles/fragment | 185 | 227 | 1.23× |
| staging (2×2 expand) | — | 10.5 ms | on core 0 |
| SPI transfer | 15.5 ms (direct) | 18.5 ms (staged) | on core 0 |
| panel wait | 0 | 18 µs | — |
| checksum | `5b1965b5` | `16dc3537` | different scene, see below |

- **The raster does not scale by 4×**, because the same 1047 triangles now
  cover a quarter of the fragments: triangle setup and per-scanline work are
  amortised over fewer pixels, so cycles/fragment rise from 185 to 227.
- **The non-raster part barely moves** (43.0 → 39.8 ms): that is BOB's object
  and physics work, which does not care about resolution. At 160×120 the
  rasteriser is 57 % of the frame instead of 80 %, so fixed point buys less
  here than the raw raster ratio suggests.
- **The panel still receives 320×240**, so the transfer is the full 18.5 ms
  (higher than the 15.5 ms direct push because it reads the staging copy and
  competes with the raster for PSRAM). It is still entirely hidden: the main
  thread waited 18 µs over 30 frames.
- 10.9 fps in BOB against 4.7 at 320×240.

### Readback

The 30-frame run ends with the usual full-frame GRAM compare, which reports
26 294/76 800 wrong, first at (16,0) `10a2` → `10a1` — a 1-LSB difference. The
plain 320×240 build measured on the same board the same day is no better
(25 307 and 27 456 wrong, first at `(8,0) 31a6` → `31a7` and
`(0,0) 3c9f` → `3a9f`), so this is the panel readback quantising to 6 bits per
channel, not a scaling fault: pure-red `f800` still reads back exactly. The
screen was checked by eye — 2×2 blocks as expected, no artefact other than the
blockiness. Do not use this readback as a pixel check in any build.

---

## 2026-11-30  Bootloop in the 160×2 build: PSRAM claimed too late

Symptom: after playing Bob-omb Battlefield through the first star, the T-Deck
rebooted into a bootloop. Every boot died in the same place, before the first
frame:

```
[psram] pre-zero claimed=0  music=0x3cacca00 55555545 55551555 55555555 55145455
[psram] post-zero claimed=0 (identical)
[save] file A flags=0000000f exists=1 stars-free=intro skipped
Guru Meditation Error: Core 1 panic'ed (StoreProhibited). EXCVADDR: 0x00000000
Backtrace: 0x40056f5d memset/memcpy(ROM)
           0x420a0e09 osPiStartDma       esp_ultra_shims.c:32
           0x42008bcb audio_dma_copy_immediate  audio/load.c:114 (inlined)
           0x420a09aa audio_init          audio/load.c:1037
```

That line is `gSeqFileHeader = soundAlloc(&gAudioInitPool, size);` followed by
`audio_dma_copy_immediate(data, gSeqFileHeader, size)` with `gSeqFileHeader ==
NULL` and `size == 0x2aab0` (174,768 bytes, the `A4` in the register dump).
The size is the tell: `size = ALIGN16(seqCount * 8 + 4)`, so
`seqCount = 0x5555` — exactly the bootloader's PSRAM test pattern, not a
sequence count.

### Cause

`sm64_psram_init()` was called from the top of `sm64_main()`, but `setup()`
allocates PSRAM *before* that:

- `esp_display_init()` — always 2×150 KB staging buffers in a scaled build
  (`tdeck-soft-160x2`), because `ESP_DISPLAY_SCALE > 1` forces the staging path;
- `bench_memory()` — 600 KB for the memory benchmark.

TLSF hands out the lowest free block first, which is the base of the PSRAM
heap, i.e. inside `.psram_bss`. The claim in `sm64_psram_init()` then cannot
cover the region (`claimed != NULL && !contains`), so it returns **without the
zero-fill**. `.psram_bss` is `NOLOAD`, so nothing else initialises it either,
and the engine starts on whatever PSRAM held — here the ROM's 0x55 test
pattern. `audio_init()` read `seqCount = 0x5555`, asked the 181 KB audio heap
for 174 KB (already partly used by the AI buffers), got NULL, and DMA'd into
it.

Why only the 160×2 build: the 320×240, 240×180 and 160×120 envs push the
framebuffer directly (`DISPLAY_DIRECT_PUSH=1`) and allocate no staging memory,
so the claim ran first and the failure stayed latent. 160×2 is the first build
that needs PSRAM before `sm64_main()`. It had been running for 1,020 frames
because the uninitialised region happened to read as zeros; a power cycle left
it holding the ROM test pattern, which is deterministic from then on. The star
was a coincidence — the save blob is unrelated to any of this.

### Fix and verification

- `sm64_psram_init()` now runs at the top of `setup()`, before display init and
  `bench_memory()`. It stays idempotent, so the call in `sm64_main()` is a
  no-op.
- A failed claim is no longer silent: it prints the pointer range it got and
  the range it needed. Success prints one line per boot,
  `[psram] .psram_bss 3786 KB claimed and zeroed`.
- Measured after the fix: `claimed=1`, `gMusicData` reads zero before and after
  `audio_init()`, **1,680 frames free-running at 83.8 ms/frame, no reset**, and
  the NVS save was still loaded (`file A flags=0000000f exists=1`).

### Second, separate bug found on the way

The sound blobs in `src/platform/esp_sound_data.c` are declared in
`.psram_bss.sound`, which the linker fragment matches with `.psram_bss.*` — so
they are **not** flash-resident as that file claims, they are `NOLOAD` BSS that
the zero-fill wipes. `audio_init()` therefore reads zeros (with `audio_null`
this has been inaudible). Moving them to real flash rodata is not free: +2.4 MB
would push the 10.36 MB image past the 12 MB app partition. It is documented as
a known gap, not changed here.

---

## 2026-11-29  Input: keyboard + trackball, and what polling costs

Not a renderer change, but it is measured the same way and it spends frame
budget, so it belongs here.

`src/platform/esp_input.c` + `esp_controller.c` replace the "one controller,
all axes centred" stub. The split is **keyboard = buttons + WASD stick,
trackball = C buttons** (`04-platform-spec.md` §2.2).

### Cost, A/B on the board

Same 30-frame attract mode, checksum in every row is `23795095`:

| configuration | engine ms/frame | delta |
|---|---|---|
| input compiled out (`-DESP_INPUT_DISABLED`) | 90.81, 90.88 | baseline |
| core 1, 10 ms poll, 100 kHz I²C | 92.66, 92.66 | **+1.9 ms** |
| core 0, 10 ms poll, 400 kHz I²C | 91.73 | +0.9 ms |
| **core 0, 20 ms poll, 400 kHz, below scanout** | **91.27, 91.42** | **+0.5 ms** |

Three separate things cost time and each was removed by measurement:

1. **The core.** On core 1 every I²C read is CPU the rasteriser loses. Moving
   to core 0 took 1.9 ms down to 0.9 ms — core 0 only has the 15.5 ms scanout
   DMA, which is simultaneously overlapped anyway.
2. **The I²C clock.** A 5-byte read is 384 µs at 400 kHz against 768 µs at
   100 kHz. The slave accepts 400 kHz; the vendor demo's 100 kHz is the
   *internal* matrix bus on the ESP32-C3 side, not this one.
3. **The poll rate.** The engine samples the pad once per frame (100–300 ms),
   so 50 Hz loses nothing as long as presses are accumulated between reads —
   which they are.

Also below the scanout task in priority now: a 384 µs read preempting a
15.5 ms DMA burst lengthened frames, the same way it did on core 1.

### What did not change

- Checksum `23795095` with input enabled and disabled: the 30-frame harness
  is still deterministic, so input does not perturb the render path.
- Free run to **frame 1830**, no reboot (`tdeck-soft-run`), with the atomic
  trackball handover in place.
- All six envs build clean.

### Verified on hardware, not just compiled

With `-DESP_INPUT_TRACE` and pressing every key once, then rolling the
trackball in all four directions:

- all 11 bindings produced exactly the expected bit: `space→8000`, `x→4000`,
  `z→2000`, `enter→1000`, `q→`20`, `e→10`, and WASD produced
  `stick=±127` on the right axis;
- holding two direction keys produced a diagonal, `stick=-128,-128`;
- the trackball produced `btn=0008/0004/0002/0001` (C up/down/left/right) as it
  rolled.

The trackball's raw output also showed why the ISRs debounce: a single roll
registered every direction at once before the 4 ms filter, which is contact
bounce rather than four simultaneous presses.

---

## 2026-11-29  "PRESS START" drew as a bar: two G_TEXRECT decode bugs

Not a performance change — no frame time moved — but recorded here because it is
the second bug that only a run past frame ~900 could reveal, and because the
image gate is the only thing that catches it.

A frame dump at `SM64_FRAMES=140` (title screen, Mario head) showed a 52×202 px
block of cyan / white / pale-yellow stripes down the left edge instead of the
blinking "PRESS START" text at the bottom left.

| bug | where | what |
|---|---|---|
| 1 | `src/softrast/gfx_pc.c`, `G_TEXRECT` case | 3-word GBI decoded out of the wrong words: `yl` read from `w1.w1`, `s/t` from `w2.w0`. The glyph's top edge became the texture origin, so every glyph rect spanned `y=0` down to its real bottom. |
| 2 | `src/softrast/gfx_soft.c`, `gfx_soft_tex_rect()` | `u0`/`dudx` are in texels (`uls/32`, `dsdx/1024`) but `tex_sample_nearest()` multiplies by `fw`, i.e. wants normalised. With a 16 px glyph, `u` stepped a whole glyph per pixel and `& 15` wrapped every column to texel 0 — a solid block. |

After fixing 1 the rectangles were correct (`30 186 46 202`, i.e. real glyph
cells at the bottom left) but still solid white blocks; fixing 2 brought the
glyphs back. Full write-up and the trace switch in `08-testing-and-debug.md`
§5.z.

**Nothing else moved.** Attract-mode baseline before and after:
90.572 → 90.516 ms/frame, checksum `23795095` both times (no `tex_rect` occurs
in the first 30 frames). Free run to frame 1440, no reboot. All six envs build
clean.

**Frame-dump checksum with the fix:** at `SM64_FRAMES=140`, 320×240, the dump
checksum went `69fa8896` (striped bar) → `4f37d848` (correct rectangles, still
solid blocks — bug 1 fixed, bug 2 present) → `4fe6fd52` (text). Unlike
`23795095` these are title-screen values, so they are only comparable against
builds of the same frame count.

---


A new env, `-e tdeck-soft-run`, drops the frame limit (`SM64_FREE_RUN` in
`main.cpp`) so the game runs until reset. This is not a benchmark env — there
is no summary at the end and progress lines are every 30 frames instead of 15 —
but it is the only way to see scenes the 30-frame harness never reaches, and it
is what exposed the Goddard crash below.

Same build as the tier-2 rows (320x240, RGB565, direct push), board only:

```
frame      engine_ms   raster_ms/frame   what
   30         99.6          66.2          castle-grounds attract mode (the harness window)
   60         98.6          74.0
  120        133.2         107.1
  150-480    128-161        90-102        attract mode, steady
  900        146.3          93.4
  930        186.5         121.3          title screen starts (Goddard / Mario head)
  960-1320   204-313       159-281        title screen
```

Two things to read from this:

1. **The title screen is 2–3× the cost of the attract mode**, and it is not the
   rasteriser alone: engine time rises with it (98 ms → 230–310 ms) because
   Goddard builds its display lists on the CPU. The 30-frame window measures the
   cheapest scene in the game.
2. The attract-mode numbers also drift upward within the window the harness
   *does* cover (66 ms at frame 30 → 90–102 ms by frame 150). Frame 30 is
   warm-up; the 90.6 ms headline is therefore a best case, and `05-memory`-style
   budget arguments should leave headroom for it.

Run 1 of this env (before the fix below) crashed and reboot-looped; run 2 kept
going to frame 1320 (~4.5 min) with no reset. No frame rate is claimed here:
the UART progress line itself perturbs the frame, which is why it prints every
30 frames and why this is not a timing env.

### The crash this found: a writable variable in flash

```
Guru Meditation Error: Core 1 panic'ed (Cache error).
Dbus write to cache rejected, error address: 0x3c799970
Backtrace: drawscene (draw_objects.c:784) <- update_view <- gdm_gettestdl
           <- geo_draw_mario_head_goddard <- ... <- game_loop_one_iteration
```

`0x3c799970` is `sMtxParamType`, a 4-byte flag in `goddard/renderer.c` that the
Goddard matrix helpers write. `tools/sm64_ld.py` moves seven objects' `.data`
into flash to reclaim internal DRAM, and `renderer.o` is one of them — it is
mostly immutable tables, but those three scalars came along. Store to
flash-mapped rodata = cache fault.

Why it survived tier 1 and tier 2 undetected: Goddard only runs in the intro
and title screen, and the harness stops after 30 frames of the attract mode.

Fixed by `WRITABLE_EXCEPTIONS` in `tools/sm64_ld.py` (the other two are
`sTimeScaleFactor`, `sGdPerspTimer`); cost 16 bytes of DRAM. Verified:

```
nm: sGdPerspTimer 3fc9d084 D   sMtxParamType 3fc9d088 d   sTimeScaleFactor 3fc9d08c d
    (0x3fc9.... = internal DRAM; the broken build had them at 0x3c79...)

script output: moved 137 read-only data sections to flash, kept 3 writable in DRAM

tdeck-soft after the fix: 90.572 ms/frame, checksum 23795095  (unchanged)
```

So the fix is free: identical timing, identical image.

---


The rasteriser now stores RGB565, which is what the panel takes, so the scanout
has no format conversion at all. Then, because the framebuffer is already in
panel format, the staging copy became pure overhead and was removed too: the
push task DMAs the framebuffer itself. Two changes, measured separately.

```
res       frame_ms  raster_ms  clear_ms  fill_ms  conv_ms  spi_ms   fps
320x240    90.6      66.1       5.1      5.2      0       15.5   10.90
240x180    59.0      39.3       2.8      2.9      0        9.2   16.68
160x120    35.6      19.6       1.1      1.2      0        4.3   27.29
```

Against tier 1 (same build, same scene, same panel):

| res | tier 1 | 565 + staging | **565 + direct push** | gain |
|---|---|---|---|---|
| 320x240 | 102.0 | 96.9 | **90.6** | −11.4 ms, 9.71 → 10.90 fps |
| 240x180 | 65.0 | 62.0 | **59.0** | −6.0 ms, 15.15 → 16.68 fps |
| 160x120 | 38.1 | 36.6 | **35.6** | −2.5 ms, 25.57 → 27.29 fps |

### What each half actually bought

**1. RGB565 framebuffer: −5.0 ms at 320x240.** A/B build `-e tdeck-soft-argb`
(`-DESP_SOFT_ARGB8888`) keeps the old 32-bit r,g,b,a buffer and the conversion
pass, and keeps the staging copy, so the comparison is exactly the format:

| stage | ARGB8888 | RGB565 | delta |
|---|---|---|---|
| raster (incl. blend readback) | 66.4 | 67.9 | **+1.5** |
| depth clear | 7.4 | 7.8 | +0.4 |
| sky fill | 14.1 | 6.9 | **−7.2** |
| conversion pass | 21.3 | 14.4 | **−6.9** |

Read it honestly: **the rasteriser got slightly slower**, because a 565 store
followed by an alpha blend has to unpack the destination back to 8-bit, while
the ARGB path could read the destination's channels directly. That is +1.5 ms,
about 2 %. Everything else got faster because the streams halved: the sky fill
is half the bytes, and the conversion pass now reads 150 KB instead of 300 KB.
The net is a win, but not from the shading side — from the bandwidth side, which
is what tier 1 predicted.

The conversion did not go to zero at this stage (14.4 ms) because the staging
copy is itself a 150 KB read + 150 KB write through the same contended PSRAM.
That is what the second half removes.

**2. Direct push: another −6.3 ms at 320x240.** A/B build `-e tdeck-soft-stage`
(`-DESP_DISPLAY_STAGE`) keeps the staging copy. With the framebuffer already in
panel format the copy moves exactly the same bytes it would send, so it is pure
waste: `conv` drops from 14.4 ms to **0 µs**, and `clear`+`fill` also fall
(7.8+6.9 → 5.1+5.2) because the main thread is no longer competing with a
staging pass. It also **frees 300 KB** — two 150 KB staging buffers no longer
exist.

The cost is a narrower overlap window: the transfer now reads the framebuffer
itself, so the buffer must stay untouched until the SPI transfer finishes, not
just until the copy does. Per-framebuffer semaphores already express that, and
at 320x240 the transfer is 15.5 ms against a 66 ms raster, so it is still fully
hidden — the hand-off measures **11 µs**. At 160x120 the margin is thinner
(4.3 ms transfer, 19.6 ms raster) but still comfortable; this is the number to
watch when the rasteriser gets faster (`07-risk-register.md` R10).

### The 565 output is pixel-identical to the ARGB build

This is the check that matters for correctness, and it comes for free from a
`[frame]` dump: `-e tdeck-soft-dump` prints the last framebuffer as RGB565 hex
at the end of the run (then: same for a build with `-DESP_SOFT_ARGB8888`), and
`tools/compare_frames.py` compares them.

```
$ pio run -e tdeck-soft-dump -t upload && ...
$ pio run -e tdeck-soft-argb-dump -t upload && ...
$ tools/compare_frames.py dump565.txt dump_argb.txt
320x240: 0 of 76800 pixels differ (0.0000%)
max channel delta (8-bit): r=0 g=0 b=0
```

Zero differing pixels is the expected answer, and it is worth saying why: both
builds report through `soft_pixel_to_565()`, and the ARGB build's conversion
pass used exactly the same truncation. So 565 storage loses precisely the bits
the old pipeline threw away and nothing more. It also rules out a channel swap,
a green-bit misalignment and an endian mistake in one shot — a 565 pack is
easy to get subtly wrong, and a wrong one still looks "mostly right" on screen.

The same run also gives an independent check on the blend path: blending
unpacks the *stored* 565 pixel, so any error there accumulates over every
blended fragment and would show up as many differing pixels, not zero.

### Memory

At 320x240, PSRAM free after the buffers went **3,186 → 3,785 KB**, +599 KB,
as arithmetic predicts: two framebuffers 600 → 300 KB, staging 300 → 0 KB.
The no-panel build (one framebuffer, no staging either way) moved 3,786 → 3,938 KB,
i.e. exactly one framebuffer's 152 KB, which cross-checks the accounting.

### What the 565 change did not move

- **The rasteriser is still the frame**: 66.1 of 90.6 ms at 320x240, 73 %.
  179 → 178 cycles/fragment. The format change moved the memory, not the math.
- **Fragment load is identical**: 88,796 tested / 69,642 passing / 19,934
  texels, so 1.28× overdraw and 22 % texturing, as before. The combinatorics
  are unaffected by the pixel format.
- **The texcache stays RGBA8888.** A 565 texel would lose the texel alpha that
  the decal combiners blend by, so packing texels is the texture path's own
  change (a 16-bit RGBA5551 format), not this one. It is noted in
  `03-renderer-spec.md` §6.1 and deliberately not done here.

Reproduce with `-e tdeck-soft` (565, direct push) and `-e tdeck-soft-dump` for
the image. The comparison builds are gone; re-add `-DESP_SOFT_ARGB8888` or
`-DESP_DISPLAY_STAGE` to a temporary env to repeat them.

---

## 2026-11-29  Tier-1 renderer + scanout optimisations

All four tier-1 items from `optimization_plan.md`, each with the A/B that
justifies it. Same scene and build as the section below, now at 320x240,
8 MB PSRAM, SPI at 80 MHz.

What changed:

1. **Per-fragment reciprocal.** `gfx_soft.c`'s inner loop did `1.f / p[3]`
   per fragment, which is libgcc `__divsf3` (20 dependent FP instructions
   including `divn.s`). Replaced with `recip0.s` + two Newton–Raphson steps
   (7 instructions, ~2^-32 accurate). **Measured: raster 75.9 → 65.2 ms.**
   A/B build `-e tdeck-soft-recip` (which defines `ESP_SOFT_NO_RECIP` to put
   the divide back) measured 75.88 ms on the same silicon minutes later, so
   this is a clean 10.7 ms and the framebuffer checksum is unchanged.
2. **LUTs → arithmetic.** `mult_tab` (64 KB) and `lerp_tab` (128 KB) in
   `.psram_bss` replaced by `mul8()`/`lerp8()`, exact `(x*y)>>8` arithmetic.
   **Raster did not move** (the tables were in the dcache and stayed hot), but
   **192 KB of `.psram_bss` is gone** and the dependency on PSRAM for colour
   maths is. `.psram_bss` 3.97 → 3.77 MB.
3. **DMA clear — rejected, on measurement.** The depth clear is 150 KB of
   streaming PSRAM writes per frame. Boot benchmark, 1200 KB per case:
   `write32` 34.9 MB/s, `memset` 34.9 MB/s, `memcpy` 22.2 MB/s, GDMA copy
   39.5 MB/s. `esp_async_memcpy` has no memset, so a DMA clear is a copy from
   a full-size source: 2× the traffic for a 14 % faster engine, i.e. **slower**.
   Not implemented. The clear/fill times are now counted separately instead
   (`[soft] clear`/`fill`), and the real fix is RGB565 output (tier 2, item 5),
   which halves both.
4. **Async scanout.** The panel push used to block inside
   `swap_buffers_end()`: 10.1 ms conversion + 31.3 ms SPI, all serialised.
   Now the rasteriser double-buffers the framebuffer (two 300 KB PSRAM
   buffers), and a task on core 0 converts frame N and DMAs it while the main
   thread draws frame N+1. Each framebuffer has its own completion semaphore,
   so a frame only waits for the frame *two* frames ago.
   **Frame 143.4 → 102.0 ms** (6.9 → 9.7 fps), of which 10.7 ms is (1).
   The push no longer appears in the frame at all: `wait` measured 8 µs.

```
res       frame_ms  raster_ms  conv_ms  spi_ms  clear_ms  fill_ms  wait_us   fps
320x240   102.0      66.2      21.2    15.5     7.4     14.0        8    9.71
240x180    65.0      39.0      11.6     8.9     4.0      7.5       11   15.15
160x120    38.1      19.2       4.8     4.3     1.8      2.9       11   25.57
```

Reading it:

- `spi_ms` is per-frame *on the push task*, not in the frame. It now scales
  with the framebuffer, because the panel push is sized from `scr_width` /
  `scr_height` — the lower-resolution envs used to convert and transfer a full
  320x240 out of a smaller buffer (a real bug, found while measuring this
  table; the 240x180 and 160x120 rows above are the corrected figures).
- `conv_ms` **doubled** at 320x240 (10.3 → 21.2), because the push task's
  ARGB→RGB565 pass now streams the framebuffer out of PSRAM while the main
  thread streams the next frame, the z-buffer and the texcache in and out of
  the same PSRAM. This is contention, not extra work: it is still hidden, but
  it is why "hide the conversion" did not deliver its full 10 ms. It is the
  measured argument for RGB565 end to end (tier 2, item 5): that removes the
  pass, and with it the contention. The effect scales with the data both sides
  move, which is why 160x120's conversion only costs 4.8 ms.
- `clear_ms` and `fill_ms` **increased** at 320x240 (5.1 → 7.4, 10.1 → 14.0)
  for the same reason. Together they are 21.4 ms of PSRAM streaming per frame
  at 320x240, ~2/3 of the 34.9 MB/s the benchmark says the bus can do for
  690 KB. At 160x120 the same three figures are 1.8 / 2.9 / 4.8 ms — the
  contention is proportional to bandwidth, which is the whole story.
- Load, now counted rather than estimated: **88,796 fragments/frame tested,
  69,642 passing** (1.28× overdraw), **19,934 texels**, 780 triangles.
  So **179 cycles/fragment tested, 228 per shaded fragment** at 240 MHz.
  Only 22 % of fragments fetch a texel, and there are 3.5 fragments per texel.

The 240x180 and 160x120 numbers push only their own corner of the panel, so
their display costs are genuinely smaller. A playable mode at those resolutions
has to scale into the panel's address window, which costs the full 320x240 wire
time again — the numbers above are therefore an upper bound on what a
lower-resolution mode can reach, not what it will ship at.

### The same build without the panel (320x240, the since-removed `devkit-soft` env)

```
frame 90.9 ms   raster 64.3   clear 4.5   fill 8.8   everything else 13.3   fps 10.9
fragments 88,796 / 69,642 passed    texels 19,934    checksum 05b7d36e
```

This is the cleanest confirmation of the contention claim, because it is the
same rasteriser and the same scene with the display path compiled out:

| stage | devkit | T-Deck | delta |
|---|---|---|---|
| raster | 64.3 | 66.2 | +1.9 |
| depth clear | 4.5 | 7.4 | +2.9 |
| sky fill | 8.8 | 14.0 | +5.2 |

All three are PSRAM streams, and all three got slower purely because the push
task is reading 300 KB + writing 150 KB per frame through the same bus. That is
~10 ms of the panel build's cost that is *not* display work in the usual sense —
it is the price of doing two memory-heavy things at once. It also closes the
loop on the pre-tier-1 inference: this build measured 26.4 ms of "other" work
(clear 4.5 + fill 8.8 + engine 13.3 = 26.6), so the estimate that attributed
~13.6 ms of it to PSRAM clearing was right.

Reproduce with `-e tdeck-soft` (320x240), `-e tdeck-soft-240` and `-e
tdeck-soft-160`. The in-spec-SPI and float-divide A/B envs are gone; both are
one `-D` away (`-DESP_TFT_SPI_HZ=40000000`, `-DESP_SOFT_NO_RECIP`).

The SPI clock now barely matters at 320x240: the same build at 40 MHz
(`-e tdeck-soft-40`) measures **103.6 ms** against 102.0 at 80 MHz, i.e. 1.5 ms
for doubling the clock, because the 31 ms transfer is entirely hidden behind a
66 ms raster. That is the point of the async scanout, and it means 80 MHz is a
*robustness* choice (headroom for when the frame gets shorter, e.g. after the
fixed-point work) rather than the 15 ms it used to be worth. At 160x120, where
the frame is 38 ms and the transfer 4.3 ms, there is still 30 ms of slack.

Determinism at 320x240 after tier 1: two runs 101.98 and 101.85 ms/frame
(0.13 %), raster 66.24 / 66.18 ms, framebuffer checksum `05b7d36e` both times.
The float-divide build still checksums `06ccc568`, i.e. only the last colour
bits moved — as expected from a reciprocal accurate to ~2^-32 rather than
correctly rounded.

Frame is unchanged with the panel: a fresh flash after the doc edits measured
101.98 ms, the same as before them.

---

## 2026-11-29  T-Deck · software rasteriser + SPI display push (baseline)

The baseline this file started from: first end-to-end number on the real T-Deck: the DOS software rasteriser draws
into PSRAM, the frame is converted to RGB565, and the ST7789 is driven over
SPI2. This is the first measurement that includes the panel.

```
board   LilyGo T-Deck, ESP32-S3FN16R8 @ 240 MHz, 8 MB octal PSRAM
        ST7789 320x240, SPI2, 40 MHz write (vendor setting), GPIO40/41/38/11/12
        (the section above re-measures this build at 80 MHz after tier 1)
build   -e tdeck-soft (ENABLE_SOFTRAST + ENABLE_DISPLAY), LovyanGFX 1.3.1
scene   intro castle grounds, 30 frames, 780 triangles/frame (23,402 total)
memory  framebuffer/z-buffer/texture cache + 150 KB RGB565 staging in PSRAM
        (3.4 MB free after the 4.07 MB .psram_bss region)
```

```
res       frame_ms  raster_ms  conv_ms  spi_ms  other_ms   fps
320x240   143.4      75.6      10.1    31.3     26.4      6.92
240x180    88.6      44.6       5.7    17.8     20.6     11.14
160x120    49.0      21.9       2.5     8.1     16.4     20.00
```

At 80 MHz SPI (above the ST7789's ~62.5 MHz spec, see below), 320x240:

```
320x240   128.2      75.6      10.1    16.1     26.4      7.74
```

SPI clock steps, same build (320x240, full frame). Effective clock is
1,228,800 bits divided by the measured push time:

```
requested    spi_ms   effective   result
80 MHz       16.1     76.3 MHz    80/1 - real 2x step
60 MHz       31.3     39.3 MHz    lands on the 40 MHz setting
53.3 MHz     31.3     39.3 MHz    lands on the 40 MHz setting
40 MHz       31.3     39.3 MHz    80/2
26.7 MHz     56.7     21.7 MHz    below the request, not 80/3
```

The peripheral divides its 80 MHz source with an integer divider, so **53 and
60 MHz are not real steps** — they run at 40. Pushing the request below 40 does
not land on 26.67 either; it drops to ~21.7 MHz. In practice the usable points
are 40 and 80 MHz, and there is no settable clock between 40 and the ST7789's
~62.5 MHz limit. Note the 98 %/95 % wire efficiency at 40/80 MHz is not 100 %:
LovyanGFX splits the frame into DMA chunks, and the inter-chunk gaps are that
few percent.

`other` is engine time that is neither raster nor display (vertex transform,
display-list walk, audio); it is the same 26.4 ms the devkit measured without a
display, so the display work is cleanly separated.

Notes:

- **The SPI bus is saturated.** 320x240x16 bits = 1,228,800 bits; at 40 MHz the
  wire time is 30.7 ms and the measured push is 31.3 ms (98 %). At 80 MHz it is
  15.4 ms of wire and 16.1 ms measured (95 %); the remainder is the gap between
  DMA chunks. The only ways to cut it are a faster clock, fewer pixels, or
  overlapping the transfer with compute.
- **The push is blocking.** `pushImage()` copies each chunk and waits for the
  DMA. Overlapping it (double-buffered async DMA, or the second core) would
  hide the 31 ms behind the next frame's rasterisation and take 320x240 from
  143 ms to ~112 ms (6.9 -> 8.9 fps) without touching the rasteriser.
  **Done** — see the tier-1 section above, which measured 102.0 ms.
- **Render resolution does not buy SPI headroom.** The 160x120 run pushes only
  that corner of the panel, so its 8.1 ms is a real quarter-size transfer. A
  playable 160x120 mode has to upscale to 320x240, which costs the full 31 ms
  again. The panel's pixel count, not the framebuffer's, sets the SPI floor.
- **Conversion is not free.** ARGB8888 -> RGB565 reads 300 KB and writes 150 KB
  of PSRAM per frame: 10.1 ms at 320x240. Writing RGB565 directly from the
  rasteriser (or converting a strip into internal RAM just before each DMA)
  would remove most of it.
- **Display verification is only coarse.** A 16x16 solid-red block pushed and
  read back from panel GRAM comes back exact, which proves the SPI link, the
  address window and the RGB565 byte order. A full-frame readback is not
  trustworthy on this panel: ~1 % of pixels differ, the first mismatching pixel
  moves between runs ((270,46), then (281,45)), and the errors are multi-bit
  (`d69a` -> `f69a`), so it is the panel/driver read path rather than a
  repeatable transfer fault. Do not use it as a pixel-perfect check; confirm
  the image on the panel. The framebuffer itself is verified by its checksum,
  which is identical across runs and across build variants.
  **Updated 2026-11-30:** with the RGB565 build the full-frame mismatch is
  actually about a third of the pixels differing by 1 LSB both at 320×240 and
  in the 160×120×2 mode, i.e. the panel readback is quantising to 6 bits per
  channel rather than the earlier ARGB build's multi-bit errors. Either way:
  not a pixel check. See the 160×120 ×2 section.
- **80 MHz** halves the transfer (31.3 -> 16.1 ms) and the 16x16 readback still
  passes, but it is above the ST7789 write-cycle limit (~62.5 MHz) and the
  vendor uses 40 MHz. **It is now the default**: the image was checked on the
  panel and showed no artefacts, and it has since run for thousands of frames
  across every measurement in the tier-1 and tier-2 sections above.
  `-DESP_TFT_SPI_HZ=40000000` reproduces the in-spec configuration.
- Four 40 MHz runs of the 320x240 build agreed within 0.3 % (143.44, 143.40,
  143.14, 143.15 ms; raster 75.64, 75.62, 75.47, 75.47 ms), and the framebuffer
  checksum was identical every time.
- LovyanGFX costs ~100 KB of flash (`.flash.text` 927 KB, firmware 10.09 MB of
  the 12 MB app partition).

---

## 2026-11-29  phase 2 skipped · DOS software rasteriser on the board

Decision: skip the synthetic Jet benchmark and test the DOS port's real
software rasteriser (`~/sm64-port/src/pc/gfx/gfx_soft.c`) directly. This is the
first number that includes actual shading.

```
board   ESP32-S3 N16R8 @ 240 MHz, 8 MB octal PSRAM, WiFi/BT off
build   devkit-soft (ENABLE_SOFTRAST; env since removed), -Ofast, float maths,
        single core, gfx_soft.c + the DOS port's gfx_pc.c, unmodified algorithm
scene   intro castle grounds, 30 frames, 780 triangles/frame (23,402 total)
memory  framebuffer, z-buffer, 64 KB texture cache and the 197 KB lerp/mult
        tables all in PSRAM; no display, no SPI push, no audio output
```

```
res       frame_ms   raster_ms   fps    raster share
320x240   101.0      74.5         9.8    74 %
240x180    64.8      44.1        15.2    68 %
160x120    38.2      21.8        25.6    57 %

non-raster engine time   26.5 ms   20.7 ms   16.4 ms
```

(The same build on the T-Deck, in the section above, rasterises in 75.5 ms at
320x240 rather than 74.5 ms. Cause not isolated: the difference appeared once
the display path was linked in, which adds a 150 KB PSRAM staging buffer and
450 KB/frame of conversion traffic. It is 1.3 %, but it means the "no display"
numbers are not byte-for-byte transferable to the display build.)

Notes:

- Fill-bound, not setup-bound: raster time tracks pixel count (240x180 is 56 %
  of the pixels, 59 % of the time; 160x120 is 25 % / 29 %). Vertex transform and
  display-list work is a fixed-ish cost on top.
- The 26.5 ms non-raster figure at 320x240 is ~17 ms more than the same engine
  with the dummy renderer (9.17 ms). The DOS `gfx_pc.c` does its own triangle
  clipping and feeds premultiplied W coordinates, so it is not free either.
  Optimising only the pixel loop caps 320x240 at 1/26.5 ms ≈ 38 fps.
- To reach 30 fps: ~1.2x on this renderer at 160x120 (already 25.6), ~2x at
  240x180, ~3x at 320x240. Fixed point and the second core are the two planned
  levers and are not in these numbers.
- Scene caveat: the intro is a light scene (780 tris/frame, 64 KB of textures
  ever uploaded). The feasibility study measured 46k-191k fragments/frame across
  levels; heavier levels will scale with fill, not with this triangle count.
- Renders real geometry: 25 % of the 320x240 frame is non-black and the ASCII
  luminance dump shows the castle silhouette, so the timing is not a blank
  frame. Two consecutive runs were identical to the microsecond (frame time,
  raster time, checksum).

Porting work needed to get it running (all in `src/softrast/`, none in the
rasteriser's algorithm):

1. Framebuffer, z-buffer and texture cache allocated with
   `heap_caps_calloc(MALLOC_CAP_SPIRAM)`: internal DRAM has ~90 KB free and the
   320x240 framebuffer alone is 300 KB.
2. `lerp_tab`, `mult_tab` and `tex_hdr` (197 KB + 110 KB) moved to `.psram_bss`.
3. Texture-import scratch buffers were on the stack (up to 32 KB) against an
   8 KB Arduino loop stack; moved to static PSRAM. `import_texture_rgba16` and
   `_ia16` also had 8 KB buffers but need 16 KB for a 64x64 texture - a silent
   overflow on a PC stack, an "Unhandled debug exception" here.
4. `GfxRenderingAPI` extended with the DOS port's optional `fill_rect`,
   `tex_rect`, `set_fog_color`, `shutdown` callbacks (the DOS `gfx_pc.c` calls
   them).
5. `configEnableFog` / `configFiltering` stubs for the DOS `gfx_pc.c`.

---

## 2026-11-29  phase 1  ·  bare ESP32-S3 N16R8 (board)

**First real-silicon run of the engine.** Dummy renderer and null audio sink, so
this measures game logic + display-list interpretation + audio synthesis, *not*
rasterisation. It is the baseline phase 2 adds a rasteriser on top of.

```
board   ESP32-S3 QFN56 rev v0.2, 16 MB flash, 8 MB embedded octal PSRAM
build   devkit (env since removed; board esp32-s3-devkitc-1, qio_opi), -Ofast,
        WiFi/BT off
link    .flash.text 764 KB, static DRAM 85.1%, .psram_bss 3.34 MiB
```

```
60 frames, 3 runs:
wall                601,342 us   (99.776 fps)   <- includes one 10 ms tick delay per frame
engine              9,170-9,171 us/frame
draw calls          350
triangles           48,386       (806.4/frame)
internal heap       92 KB free, 41 KB largest
PSRAM heap          4,692 KB free, 4,607 KB largest
repeatability       3/3 runs identical (frame time, triangles)
```

Notes:

- The 1-tick `vTaskDelay(1)` is 10 ms at `CONFIG_FREERTOS_HZ=100`; because the
  engine finishes at 9.17 ms, the delay only waits ~0.85 ms and the loop locks
  to the tick grid. Wall fps therefore says nothing about headroom — use the
  engine figure. Any future frame-loop change must keep the delay, or the task
  watchdog needs explicit feeding.
- 9.17 ms/frame with **no rasteriser** is higher than the feasibility study's
  ~0.5 M instr/frame for logic + audio. The remainder is `gfx_pc.c`'s display
  list interpretation and vertex transform, which is real work that phase 2
  must add to, not replace. This is the number to watch when the renderer
  lands.
- Triangle count is bit-identical to the emulator (48,386), so the engine's
  behaviour does not diverge on Xtensa.

---

## 2026-11-29  phase 1  ·  link sizes and boot (esp-emu)

**Not a performance measurement.** Phase 1 ran on `esp-emu` (see the caveat
above); the fps line is recorded only to prove the frame loop is deterministic.
Everything else here is a property of the link and of IDF's memory layout, and
is identical on the board.

```
target            ESP32-S3 (LilyGo T-Deck, N16R8), Arduino/PlatformIO, -Ofast
partition table   app @0x20000, 12 MiB
```

### Image

```
firmware.bin                 9,919,808 B   78.8% of the 12 MiB app partition
.flash.text                    782,048 B   (764 KB)  engine code
.flash.rodata                8,979,224 B   (8.56 MiB) assets linked directly
.dram0.data                     89,524 B   (87 KB)
.dram0.bss                     189,288 B   (185 KB)
  -> static DRAM              278,812 B   85.1% of 327,680 B
.psram_bss                   3,500,800 B   (3.34 MiB) engine statics
```

### Runtime (emulator only)

```
60 frames in 236,337 us            253.874 fps   <- NOT a board number
engine time                          3.322 ms/frame   (board: 9.170 ms, 2.8x)
draw calls                            350
triangles                          48,386       806.4/frame
internal heap after init       94 KB free, 41 KB largest
PSRAM heap after .psram_bss claim  4,715 KB free, 4,607 KB largest
repeatability                  3/3 runs bit-identical (incl. frame counts)
```

Notes:

- 806.4 triangles/frame sits inside the feasibility study's 127–1042 range and
  near its ~400 typical figure; the intro scene is heavier than the study's
  average.
- The `.flash.rodata` figure is why the asset strategy in
  `05-memory-and-flash.md` §3 matters: 8.56 MiB of linked assets push the
  PSRAM mapping base to `0x3c960000`, leaving only 4.7 MB of PSRAM heap after
  the engine's statics. Moving assets to a flash-mapped partition in a later
  phase drops that base back to ~`0x3c0c0000`.

---

Template:

```
## YYYY-MM-DD  commit <sha>  [phase N]
Target: ESP32-S3 @ 240 MHz, 80 MHz octal PSRAM, WiFi/BT off, <build flags>

### SM64-shaped synthetic scene (Jet fixed point, ~800 tris, ~107k frags, 1.35x overdraw)
res       cores   render_ms  upper_ms  lower_ms  push_ms  fps
320x240   1       -          -         -         -        -
320x240   2       -          -         -         -        -
240x180   2       -          -         -         -        -
160x120   2       -          -         -         -        -

### Audio
create_next_audio_buffer 2x544:   - us/frame  (-% of a 33 ms budget)

### Microbenchmarks
internal memset 150 KB:      - ms
PSRAM memset 150 KB:         - ms
internal->PSRAM memcpy:      - ms
SPI push 320x240 @80MHz:     - ms
float divide:                - cycles
recip0.s + 1 NR step:        - cycles
tex sample internal random:  - cycles
tex sample PSRAM random:     - cycles

### Notes
-
```

Reference values from the feasibility study (x86 host, for context only — not
target numbers):

- Full softrast frame @320x240: 78 G instructions / 4000 frames (~19.5 M/frame
  including SDL present; ~14 M/frame excluding it)
- Rasteriser share: ~96 % of frame cost
- Game logic + audio mix: ~0.5 M instr/frame
- Fragments/frame: ~107 k (range 46 k - 191 k)
- Triangles/frame: ~400 (range 127 - 1042)
- Overdraw: ~1.35x
- Texture cache in use: 114 KB (intro), 196 KB capacity
- gfx_soft rasteriser: ~130 x86 instructions per fragment
