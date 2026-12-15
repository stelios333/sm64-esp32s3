Where the 143 ms actually goes (320×240, 40 MHz SPI)
stage	ms	%	source
rasteriser (draw_triangles)	75.6	53	measured (esp_soft_raster_us)
SPI push	31.3	22	measured, 98 % of wire time
ARGB→RGB565 conversion	10.1	7	measured
clears + sky fill	~13.6	9	inferred, see below
engine, non-clear	~12.8	9	measured minus the above
The inferred row is worth pinning down because it's pure waste: other is 26.4 / 20.6 / 16.4 ms at 320×240 / 240×180 / 160×120. A full-frame memset(z_buffer) (gfx_soft.c:650) plus the sky fill_rect (gfx_soft.c:921) is 460,800 / 259,200 / 115,200 bytes at those resolutions. The differences between them fit 34 MB/s — exactly the documented PSRAM memset rate to within 3 %. So ~13.6 ms/frame at 320×240 is spent clearing PSRAM, and the engine proper is a flat ~13 ms.
Two more inferred-but-large terms inside the rasteriser: z read+write is 307 KB/frame and the texcache is hit per fragment → total PSRAM traffic is roughly 1.5 MB/frame ≈ 44 ms at 34 MB/s. The renderer is not purely CPU-bound. That reframes the optimisation list: bandwidth and cycles both matter.
Tier 1 — cheap, one flash cycle each, big
1. Kill the per-fragment divide — gfx_soft.c:519, w = 1.f / p[3]; sits inside the pixel loop (necessarily — p[3] is interpolated 1/w). Replace with recip0.s + one Newton–Raphson step (~6 cycles, ~22 bits, plenty for a colour multiplier). Also available: the combiner multiplies its props by z and the shader multiplies by the interpolated 1/w; one of those can absorb the reciprocal.
Caveat I want to measure rather than assume: libgcc's __divsf3 may already use recip0.s internally, in which case this is 30–40 cycles not 255. Either way 6 is better, but the gain could be −10 ms or −35 ms. This is the first experiment.
2. LUTs → arithmetic (rgba_modulate, rgba_blend, ~lines 240–260): each call is 4 or 8 random reads into 64 KB mult_tab + 128 KB lerp_tab in PSRAM. Replacing with mul8() (~4 instructions, exact) removes up to 12 PSRAM lookups per fragment and frees 256 KB of .psram_bss. Estimate −5 to −15 ms.
3. Clear with DMA, don't clear with the CPU. 460 KB of streaming writes at 34 MB/s. Either GDMA-memset both buffers asynchronously (hide it behind the display-list walk, ~13 ms of other work) or, better, don't clear the framebuffer at all if the sky fill covers every pixel. Combined with 565 output this drops to ~9 ms of traffic. Estimate −10 ms and it's hideable, so possibly −13.6.
4. Async scanout. esp_display_present() currently blocks inside swap_buffers_end() (esp_gfx_dummy.c:88). Double-buffer the 150 KB staging buffer and push from a task on core 0. The SPI reads staging from PSRAM while the rasteriser writes the framebuffer to PSRAM, so you won't get all 31.3 ms back — expect 60–80 % of it hidden. −20 to −25 ms. Cheapest big win after the divide.
Tier 2 — medium effort, compounding
5. RGB565 output end to end. Removes the 10.1 ms conversion outright, halves framebuffer write traffic and clear cost, and reduces cache pressure. Blending in 565 is a few extra shifts. Already in the plan (03-renderer-spec.md §5.3); measured reason to do it now is −15 ms at 320×240.
6. De-indirect the inner loop. Two indirect calls per fragment: draw_fn(...) and cur_shader->combine(...). The rasteriser already has rast_fn_6..N per shader, so fold the combiner into those variants and specialise by nprops. Estimate −3 to −8 ms; also what makes a fixed-point rewrite tractable.
7. Texture path. Texcache is only 64 KB for this scene — it would fit in a 32 KB internal-RAM hot window (74 KB internal free, 30 KB largest block today). Random PSRAM texel reads through the 32 KB dcache also evict everything else, so this may pay more than its size suggests. Needs the sampler specialisation from (6) to measure honestly.
8. Fixed point inner loop (D4). Removes float compares/__eqsf2, enables the 32-bit MACs and lets gradients ride in registers. Biggest single rewrite, biggest ceiling. Do it after 1, 2, 6 so each step is measured independently.
9. Dual-core band split. Not an optimisation on top of a working baseline — with (4) it's where half the frame time comes from. Balanced case at 320×240: one band ~38 ms raster vs 31 ms SPI on core 0, other band ~38 ms on core 1 → ~50–55 ms/frame without touching the rasteriser.
10. z/framebuffer in internal RAM. 10–20× faster than PSRAM for both clear and random traffic. 320×240 doesn't fit (300 KB+), 240×180 z alone is 84 KB (doesn't fit either), 160×120 z+565fb is 77 KB (fits). This is what forces the resolution decision, and it argues for banded rendering at higher resolutions.
Ordering, with the target in view
Rough model, 240×180, after tiers 1–2 and (5)+(9): raster ~26–35 ms, engine 13, clears ~5, conversion ~0, SPI 17.8 hidden → CPU work 44–53 ms over two cores → 22–31 ms/frame = 32–45 fps. That's the plan's "~2× at 240×180" and it lands at or above 30 fps without fixed point. At 320×240 the same treatment gives ~35–45 ms = 22–28 fps, so 320×240 probably needs (8) as well.
So: reciprocal → LUT arithmetic → DMA clear → async scanout → 565 → dual core, re-measuring after each. That's six flashes, ~8 minutes of measurement, and it should get 240×180 to 30 fps.
Before spending any of that
We're missing the one number that decides between tier 1 and tier 2: fragments/frame and cycles per fragment. Current raster time implies 180–450 cycles/fragment depending on overdraw (which we've never counted — 1.35× is the feasibility estimate, not our scene). I'd add a fragment counter (tested vs z-passed), a texel counter, and split esp_soft_raster_us into z-test / combine / store. Cheap, and it tells us whether the divide is 20 % or 50 % of the raster before rewriting anything.
Traps to avoid
- Lowering render resolution to save SPI: measured not to work — the panel receives 76,800 px regardless; you pay the 31.3 ms again on upscale.
- Frameskip as a frame-time fix: doesn't help unless you also skip the push (D11); the 30 Hz logic tick and the panel are both still there.
- 80 MHz SPI is tempting (−15.2 ms, the single cheapest 15 ms available) but it's above the ST7789's ~62.5 MHz write-cycle limit. It needs your eyes on the panel before it becomes the default — that's still the open item.

  **Resolved 2026-11-29:** checked on the panel, no artefacts; 80 MHz is now the default for `tdeck-soft`.
What would you like first: the instrumentation patch (fragment/texel counters + per-stage timers), or straight to the recip_approx swap since it's five lines and we can see the checksum stay identical?

---

# Status — tier 1 done (2026-11-29)

Measured on the T-Deck, 30 frames, castle grounds, 780 triangles/frame. Full
detail and every A/B in `bench/RESULTS.md`.

| res | before | after | fps now |
|---|---|---|---|
| 320x240 | 143.4 ms | **102.0 ms** | 9.71 |
| 240x180 | 88.6 ms | **65.0 ms** | 15.15 |
| 160x120 | 49.0 ms | **38.1 ms** | 25.57 |

What each item actually gave:

1. **Divide → `recip0.s`**: −10.7 ms (raster 75.9 → 65.2). Clean, checksum
   unchanged. The A/B env is gone; `-DESP_SOFT_NO_RECIP` still puts the divide
   back.
2. **LUTs → `mul8`/`lerp8`**: no time change (the tables were dcache-hot) but
   **−192 KB `.psram_bss`**. Worth keeping for the space and for removing a
   per-fragment PSRAM dependency, not for speed.
3. **DMA clear: rejected by measurement.** CPU streaming stores already run at
   the bus limit (34.9 MB/s) and GDMA copies only reach 39.5 MB/s, with no
   memset form — so a DMA clear doubles the traffic. Instead the clear and sky
   fill are now counted: 21.4 ms/frame at 320x240, ~2/3 of the bus's capacity
   for the bytes they touch. They also got *slower* with async scanout, because
   conversion now competes for PSRAM.
4. **Async scanout**: the push (10.1 ms convert + 31.3 ms SPI) is gone from the
   frame — `wait` measures 8 µs. Costs one extra 300 KB framebuffer
   (double buffering) and 2×150 KB staging.

   A consequence worth knowing: **the SPI clock stopped mattering at 320x240.**
   40 MHz now measures 103.6 ms against 102.0 at 80 MHz, because the transfer
   is fully hidden behind the raster. 80 MHz is kept as headroom for when the
   raster gets faster, not because it is worth 15 ms any more.

Measured load, replacing the earlier estimates:

- 88,796 fragments tested, 69,642 passing per frame → **1.28× overdraw**
  (the feasibility estimate was 1.35×, so that held).
- 19,934 texels/frame → only **22 % of fragments sample a texture**, and 3.5
  fragments per texel. Texture work is *not* the bottleneck; z-test + colour
  combine + stores are.
- **179 cycles/fragment tested, 228 per shaded fragment** at 240 MHz.
- PSRAM, measured: `write32` 34.9 MB/s, `memset` 34.9, `memcpy` 22.2,
  GDMA copy 39.5.

## What this changes in the plan

- Tier 1 is closed. Tier 2 item 5 (**RGB565 end to end**) is now the clear
  first choice: conversion doubled to 21.2 ms/frame purely from PSRAM
  contention, and the framebuffer is the largest single stream. It removes that
  pass and halves the clear + sky-fill traffic.
- Item 7 (texture hot window) is demoted: at 22 % sampling and 64 KB of cache,
  there is little to win. Item 6 (de-indirection) and item 8 (fixed point) are
  where the 179 cycles/fragment are.
- Item 9 (dual-core band split) is now cheaper to do than before, because the
  scanout already owns core 0 and the remaining main-thread work is pure
  shading.
- Item 10 (internal RAM) gains: measured 61 KB internal free after the display
  build, so a 160x120 z-buffer (38 KB) fits, a 240x180 one (84 KB) does not.
- **Known cost of the overlap**: the same build without the panel runs the
  raster in 64.3 ms instead of 66.2, the clear in 4.5 instead of 7.4 and the
  sky fill in 8.8 instead of 14.0. ~10 ms/frame is PSRAM contention, and it is
  the direct argument for item 5.

## Next, in order

1. RGB565 framebuffer (item 5) — removes 21.2 ms of contention and half the
   clear traffic.
2. De-indirect the inner loop (item 6), then fixed point (item 8).
3. Then re-evaluate: at 240x180 with 1 and 2 the estimate is ~45-50 ms.

---

# Status — tier 2 item 5 done (2026-11-29)

RGB565 end to end, and then one step further because the format change made it
obvious. Measured on the T-Deck, 30 frames, same scene.

| res | tier 1 | now | fps |
|---|---|---|---|
| 320x240 | 102.0 ms | **90.6 ms** | 10.90 |
| 240x180 | 65.0 ms | **59.0 ms** | 16.68 |
| 160x120 | 38.1 ms | **35.6 ms** | 27.29 |

- **The framebuffer is RGB565.** The panel's own format, so nothing converts.
  −5.0 ms at 320x240 (`-DESP_SOFT_ARGB8888`). The shading side actually got
  **1.5 ms slower** — a blend has to unpack the stored 565 destination while
  the ARGB path read the channels directly — and the win came entirely from
  the bandwidth: sky fill 14.1 → 6.9 ms, conversion 21.3 → 14.4 ms.
- **The staging copy is gone; the push DMAs the framebuffer.** −6.3 ms more
  (`-DESP_DISPLAY_STAGE`), `conv` to 0 µs, and **300 KB of PSRAM freed**.
  This was not in the plan; it only became visible once the framebuffer was
  already in panel format and the copy was therefore moving exactly the bytes
  it was about to send.
- Pixel-identical to the old path: **0 of 76,800 pixels differ** between the
  565 and ARGB builds (`tools/compare_frames.py`).

## What this changes in the plan

- The rasteriser is now **66.1 of 90.6 ms, 73 % of the frame**. The remaining
  items are all about that number: item 6 (de-indirect) and item 8 (fixed
  point). Nothing on the display or memory side is worth another flash cycle.
- The plan predicted −15 ms from RGB565; the format change alone measured
  **−5.0 ms**, and the direct push on top of it took the total to −11.4 ms. The
  reason is in the table above: most of the predicted win was the conversion
  pass, and the pass was already hidden behind the raster, so deleting it only
  showed up as the *contention* it had been causing. That contention is
  measurable and it is where the saving came from — clear+fill fell 21.4 → 10.3
  ms across the two steps. The lesson for the remaining estimates in this file:
  anything already overlapped on the other core is worth roughly what it costs
  the main thread in bandwidth, not what it costs in wall time.
- **Item 7 (texture hot window) stays demoted** and is now actively wrong to
  pursue before item 6: the texcache is only read by 22 % of fragments.
- **Item 10 (internal RAM) is now cheaper to reconsider**: the display build
  frees 300 KB of staging, so 320x240's z-buffer (150 KB) is still too big, but
  240x180's 84 KB is closer to fitting than the tier-1 note implied.
- The overlap margin is the thing to watch now (`07-risk-register.md` R10): the
  transfer reads the framebuffer, so the buffer must stay untouched for the
  whole SPI transfer. At 320x240 that is 15.5 ms of 66 ms raster — fine; at
  160x120 it is 4.3 ms of 19.6 ms — also fine, but it is the reason a faster
  rasteriser eventually needs a third buffer or a band split.

## Next, in order

1. De-indirect the inner loop (item 6): fold `draw_fn` and
   `cur_shader->combine` into the `rast_fn_N` variants. 178 cycles/fragment is
   the whole remaining budget, and two indirect calls sit inside it.
2. Fixed point (item 8) on top of that, in the q16.16 form
   `03-renderer-spec.md` §4 already specifies. The RGB565 store is now a
   three-shift pack, which is exactly what the fixed-point loop wants to emit.
3. Then re-evaluate 240x180 vs 320x240 against `00-decisions.md` D3. At
   240x180 the raster is 39.3 ms of 59.0; item 6 + 8 have to halve it before
   30 fps is on the table at 320x240.

> **All the numbers above are the castle-grounds attract mode at frame 30.**
> A free run (`-e tdeck-soft-run`) shows that is the cheapest scene in the
> game: the same build measures 90–102 ms of raster by frame 150 in the *same*
> scene, and 160–280 ms once the title screen's Mario head starts drawing.
> Two consequences for this plan:
>
> - Frame 30 is warm-up. Treat every headline figure here as a lower bound and
>   leave headroom in budget arguments.
> - D3 (resolution) should be re-taken on a heavier scene before it is frozen.
>   It does not change the priority order — items 6 and 8 are wins in every
>   scene — but it could change the answer.
>
> `07-risk-register.md` R16 has the measured curve. The free run is also what
> found the Goddard cache-fault crash (R14), which the 30-frame window cannot
> reach; use it before calling any change to `tools/sm64_ld.py` done.

---

# Status — tier 2 item 6 done (2026-11-29)

De-indirect the inner loop. Measured on the T-Deck, 30 frames, same scene.

| res | item 5 | now | fps |
|---|---|---|---|
| 320x240 | 90.6 ms | **66.7 ms** | 15.0 |
| 240x180 | 59.0 ms | **45.5 ms** | 22.0 |
| 160x120 | 35.6 ms | **29.9 ms** | 33.5 |

- **The rasteriser fell 66.5 -> 41.7 ms at 320x240 (-37 %)**, 179 -> 112
  cycles/fragment, and the image is bit-identical (0 of 76,800 pixels differ
  against the generic build). `-DESP_SOFT_NO_SPEC` is the A/B switch.
- The cost was not the two `callx8` per fragment. It was the float
  register spills around them: the compiler cannot know a function reached by
  pointer does not touch the 14 live interpolation registers, so it saves and
  reloads them. Inlining the combiner and the plotter into the scanline loop
  removed both the calls and the spills.
- **The set of instantiations is measured.** `-DESP_SOFT_CENSUS` showed 26
  shader programs created and **3 drawing** at frame 30; the table is all 26 x
  two z_write states = 36 compile-time variants. This matters because the
  instantiations are compile-time, so the *complete* created set is the input,
  not the set one scene uses.
- **A transcription bug in that table passed every test except the free run.**
  `CID_TEX_RGB_RGB` was mapped to `combine_tex_tex_rgba`, which samples texture
  unit 1; the shader only selects unit 0, so the free run panicked at the title
  screen while the 30-frame benchmark produced a bit-identical image. The table
  is now an X-macro over one `COMBINE_LIST` so a CID and its function cannot
  drift apart. `08-testing-and-debug.md` §5.ac has the procedure.

## What this changes in the plan

- **Item 8 (fixed point) is the whole remainder.** 112 cycles/fragment with no
  calls left in the loop is roughly what float arithmetic costs on this core.
  The plan's ordering (items 1, 2, 6 before 8) is now satisfied: do item 8.
- **The remaining per-fragment cost is the texture sampler**, still a `callx8`
  through `tex->sample`. Folding the sampler into the same specialisation is
  the natural follow-on, but the wrap mode is draw-time state like z_write, so
  it multiplies the instantiation count. Item 7 (hot window) stays demoted: the
  *call* is the interesting part, not the cache. *(Done 2026-11-30 by inlining
  the sampler instead of multiplying the table; see below.)*
- The title-screen scene is 73.9 ms of raster against 41.7 at frame 30 - 1.8x -
  so D3 (resolution) should still be re-taken on it.
- At 240x180, 45.5 ms is 22 fps. The plan's "30 fps at 240x180" needs item 8 or
  the dual-core band split (item 9), and the band split is now the cheaper of
  the two: the raster is 25.5 ms, which would fit comfortably in half a frame
  if the display push already owns the other core.

---

# Status — item 6 in Bob-omb Battlefield, and the inline sampler (2026-11-30)

Direct boot (`-DSM64_BOOT_LEVEL=LEVEL_BOB`) made a real level the cheap
benchmark, so item 6 was re-checked and finished there.

- **Coverage:** BOB creates 18 distinct `(nprops, combiner, plotter)` triples
  and all 18 are already in the table. Over 600 frames: 51 027 specialised
  binds, **0 generic**. The title-screen census was sufficient; no rows added.
- **Item 6 A/B in BOB:** raster 240.5 -> **196.0 ms** (-18 %), engine 283.1 ->
  **239.2 ms**, cycles/fragment 262 -> 213, checksum `5b1965b5` both ways. The
  relative gain is smaller than the title screen's -37 % because BOB spends
  ~43 ms/frame outside the rasteriser; the title screen spends ~25 ms.
- **The sampler was the remaining call.** 204 344 of 219 949 fragments per frame
  are textured (93 %), against 22 % on the title screen. The measured wrap-mode
  split is repeat/repeat 43 %, clamp/clamp 36 %, mirror/mirror 13 %, rest 0.6 %,
  so this is a three-mode problem, not nine.
- **Change:** `tex_sample_inline()` inlines the coordinate scale, the per-axis
  wrap switch and the texel load into each combiner. The old call through
  `tex->sample` remains behind `-DESP_SOFT_NO_INLINE_SAMPLER` (same-tree A/B).
- **Measured:** raster 196.0 -> **170.3 ms** (-13 %), cycles/fragment 213 -> 185,
  engine 239.2 -> **213.4 ms**, checksum unchanged. The A/B build reproduces
  196.05 ms, so this is the change and not board drift.
- **It only works because of item 6:** with generic loops the inline sampler
  changes nothing (240.5 -> 241.0 ms). Entered through a pointer, the combiner
  still spills the interpolants; the same register-lifetime effect as item 6.
- **Disassembly:** `rast_s11_cCID_TEX_FOG_RGBA_f2` (90 878 fragments/frame) goes
  from 8 `callx8` to 4; the four left are `__divsf3` in triangle setup, none in
  the inner loop.
- **Correctness:** 0 of 76 800 pixels differ against the no-inline build
  (`tdeck-soft-dump` + `tools/compare_frames.py`), and the title-screen
  references moved with the same checksums: 320×240 66.7 -> **64.3 ms**
  (`23795095`), 240×180 45.5 -> **44.4 ms** (`1411a231`), 160×120 29.9 ->
  **29.5 ms** (`08e53f8f`).
- Free run: `tdeck-soft-run` + `LEVEL_BOB` reached frame 1290 clean.

## What this changes in the plan

- Item 8 (fixed point) is now the only large per-fragment item, and the
  `__divsf3` in triangle setup belongs to the same rewrite.
- The wrap switch could be removed by keying the instantiation on wrap mode
  (three modes cover 92 %), but the measured win came from removing the call.
  Leave it unless item 8 leaves fragments dominated by wrap math.
- D3 should be re-taken on BOB rather than the title screen: BOB is 3.6x the
  frame-30 raster and texture-dominated.
- Item 7 (hot window) stays demoted; item 9 (band split) is still the cheaper
  route to 30 fps than item 8 alone.

# Status — the raster split before item 8 (2026-11-30)

Before starting the Q16.16 rewrite, the raster was split by measurement, using
two temporary switches: `-DESP_SOFT_TEX_DUMMY` (whole texture path removed,
`=2` keeps the coordinate math) and `-DESP_SOFT_NO_PLOT` (framebuffer store
removed, z-test untouched). `bench/RESULTS.md` has the four-corner table.

BOB, 320×240, 30 frames, 170.3 ms raster, 185 cycles/fragment:

| bucket | ms | share | fixed point helps? |
|---|---|---|---|
| interpolation + combiner + z-test | 71.8 | 42 % | yes |
| texture: coordinate scale + wrap | 34.4 | 20 % | yes |
| texture: texel-dependent arithmetic | 12.3 | 7 % | partly |
| texture: address + cache read | 9.5 | 6 % | a little |
| framebuffer read/blend/pack/store | 47.3 | 28 % | **no** |
| interaction | −5.0 | −3 % | |

- **The texel load is 9.5 ms of 170 (5.6 %).** The texture cost is the float
  coordinate math in front of the load, not the memory. Packing the texcache to
  a 16-bit texel format (still suggested by `03-renderer-spec.md` §6.1) would
  chase 5 %; it is not worth doing before fixed point, if at all.
- **Item 8 touches 69 % of the raster**, so it is still the largest lever, but
  the floor is ≈57 ms raster / ≈100 ms frame at 320×240 — about 10 fps — with a
  perfect rewrite. 30 fps at 320×240 is not reachable by item 8, or by any
  raster-only work.
- **The 47 ms pixel store is new information.** All three buffers (two
  framebuffers, one z-buffer, 150 KB each) are `MALLOC_CAP_SPIRAM`, so this is
  PSRAM read-modify-write. It deserves an item next to fixed point rather than
  being discovered afterwards.

## Next, in order

1. ~~Fixed point (item 8)~~ — **done 2026-11-30, rejected**: the Q16.16 loop
   measures 209.8 ms against 169.9 ms for float in BOB. See the status below.
2. Framebuffer traffic, the other measured half: the 47 ms read-modify-write.
   First candidate is moving the z-buffer (150 KB) to internal SRAM — it is a
   read *and* a write per fragment and is no longer needed by the display path;
   measure before believing, the internal heap may not allow it alongside two
   PSRAM framebuffers.
3. Re-evaluate 240x180 vs 320x240 (D3) on BOB, now that BOB boots directly and
   the split above is known.
4. Item 9 (dual-core band split) if 30 fps at 320x240 is still the goal; the
   raster would need to be ≈66 ms to fit two per frame, and the measured floor
   for perfect fixed point is 57.

---

# Status — item 8 (Q16.16) measured and rejected (2026-11-30)

The full Q16.16 fragment loop was built behind `-DESP_SOFT_FIXED` and measured
in BOB at 320×240: **209.8 ms raster / 228 cycles per fragment** against
**169.9 ms / 185** for the float loop. Isolating the texture path shows
+27.7 ms there and +11.8 ms in interpolation/combiner/z. The S3 FPU executes
float mul/add/trunc in one cycle; a Q16.16 multiply takes four instructions,
and the hot loop had no float compares to remove in the first place. Full table
and the two failed attempts at register pressure: `bench/RESULTS.md`,
2026-11-30.

The float loop is back as the default and re-verified bit-identical to the
pre-item-8 reference (`5b1965b5`, 169.9 ms).

## Next, in order

1. **Framebuffer traffic** — the 47.3 ms read-modify-write, 28 % of the raster
   and the part fixed point could not touch. Measure before choosing: the
   z-buffer is 150 KB at 320×240 and the internal heap has ≈82 KB free with a
   30 KB largest block, so a single internal z-buffer does not fit. Candidates
   are chunking it through several internal blocks (6 × 25 KB) with an index
   translation, or evaluating the 160×120 layout where both buffers are
   38.4 KB and fit.
2. **Re-evaluate 240×180 vs 320×240 (D3)** on BOB with the final renderer.
3. **Item 9 (dual-core band split)** if 30 fps at 320×240 is still the goal.
   The float raster is 170 ms/frame; a band split halves the CPU work, but the
   measured floor for a perfect rewrite was ~57 ms, so 320×240 still lands near
   10 fps and 160×120 / 160×2 remain the playable modes.
4. Texcache format (RGBA5551) is still not worth 5.6 % on its own.

---

---

# Status — experimental audio added (2026-11-30)

Sound is now on in `env:tdeck-soft-160x2` only, behind `-DESP_AUDIO`: MAX98357A
I2S at 32 kHz stereo, software volume 1/8, synthesis on core 0 kicked inside
`exec_display_list()` so it overlaps the raster (join 6–13 µs). At 160×2 in BOB
the frame goes from ~88 ms silent to ~105 ms with audio; synthesis itself is
hidden under the raster, and the ~17 ms is PSRAM contention. Details:
`bench/RESULTS.md` 2026-11-30 and `00-decisions.md` D17. This does not change
the renderer ordering above; the framebuffer-traffic item is still the next
renderer job.


---

# Status — title-screen audio crash fixed (2026-12-01)

Free-running the title screen with the stock 16-voice audio preset aborted on
the task watchdog every ~25 s: synthesis crossed real time at ~14 voices, the
ring could not refill, and IDLE0 starved. Fixed by clamping the audio presets
to 10 voices before `audio_init()` and yielding a tick every 20 ms of
synthesis (D18). 100 s free-run now: one boot, zero watchdog resets, ~10.5 fps.
The renderer ordering is untouched; framebuffer traffic is still the next
renderer job. Details: `bench/RESULTS.md` 2026-12-01.

---

# Status — file-select watchdog and held-key bounce fixed (2026-12-01)

Press START on the free-run board, and the file-select screen rebooted after
~5 s on the task watchdog. This was not the mixer: the scanout task
(`disp_push`, core 0 priority 2) always had a queued frame because the screen
renders faster than the panel is fed, and LovyanGFX's 512-byte DMA chunks
busy-wait inside `writePixels`, so IDLE0 never ran. The push task now yields
one tick after each frame (`ESP_DISPLAY_PUSH_YIELD_MS`, <=1 ms/frame); the
audio feeder also yields on a zero-progress write. File select ran 80 s after
the fix with 0 watchdog resets, and the 30-frame build is unchanged
(36.2 ms engine, checksum `08e53f8f`). A separate input bug made held keys
bounce when the frame beat the 20 ms poll; the frame now ORs the live matrix
with the accumulator. D19/D20, `bench/RESULTS.md` 2026-12-01,
`08-testing-and-debug.md` 5.ah. The sample rate was not lowered: the synth was
at <=10 voices and well below real time on that screen.

---

# Status — BOB frame budget measured, the walk is renderer work (2026-12-01)

A full BOB frame at 320×240 is **213.4 ms**, and it is not just the rasteriser:

| bucket | ms/frame | share |
|---|---|---|
| scanline raster | 170.0 | 79.8 % |
| display-list walk | 26.5 | 12.4 % |
| depth clear + sky fill | 5.5 | 2.6 % |
| game logic | 12.0 | 5.6 % |
| SPI push (async) | 15.9 | hidden |

Checksum `5b1965b5`, the same image every earlier measurement used. The switch
`-DESP_FRAME_PROFILE` produced the split; the walk was previously called
"engine outside the raster" (43 ms), which lumped 26.5 ms of renderer
front-end work with 12 ms of objects/physics. Timing `gfx_sp_vertex()` and
`gfx_sp_tri1()` splits the walk into **15.0 ms per-triangle setup, 8.3 ms
vertex transform/lighting and 7.8 ms command decode**. That is renderer work
and it is now a target.

> **Correction (2026-12-01):** those three numbers were taken with
> `esp_timer_get_time()` hooks, which cost ~2 µs per call; two per G_TRI1 is
> ~10 ms/frame charged to "tri setup". The corrected split at 160×2 is vertex
> 9.3, tri setup 13.1, decode 6.5 (see the front-end status at the end), and
> the walk is ~29 ms, not 37. Treat the older per-command figures as relative
> only.

The census says **96 % of passing fragments use a blend plotter**, but a
bit-identical "skip the destination read at alpha 255" build measured 169.8 ms
against 170.0 ms. The 47.3 ms plotter cost is the store/traffic, not the read.
The switch stays behind `-DESP_SOFT_OPAQUE_FASTPATH` as the negative result.

## Next, in order

1. **Dual-core band split (item 9) at 320×240 — now the biggest lever.** Core 1
   does the 161 ms raster + 26 ms walk + 10 ms logic (measured free-run split)
   while core 0 does only the 16 ms push. Splitting the raster evenly puts ~81
   ms on each core, so the main core would run ~81 + 26 + 10 = **117 ms**
   (measured 199 ms today) - a projection, not a measurement, and it ignores
   the PSRAM contention the two bands would create. Split z and clear by band too, and expect ~10 % PSRAM
   contention between the cores. At 160×2 core 0 already runs the audio synth
   (37.7 ms/frame at 22.05 kHz) and an 80 ms-wall scanout, so the split has much
   less free core-0 time there.
2. ~~Per-triangle setup + vertex (the front end)~~ — **done 2026-12-01**: 1/w
   cached per vertex, exact tile-size reciprocals, cached aspect scale, shader
   inputs cached at bind. Measured **-3.9 ms at 320×240 (-1.9 %)**, -2.4 ms at
   160×2 silent, -1.4 ms in the 160×2 audio play build. Bit-identical checksums
   at both resolutions. The walk was also found to be ~12 ms cheaper than the
   old profile claimed: the profiler's per-triangle hook cost ~2 µs per call.
   See the status below.
3. **Banded internal-RAM framebuffer (item 10) — but plan the RAM first.**
   The 47.3 ms plotter and the z traffic are PSRAM latency/bandwidth; the read
   fast path proved the problem is not the read alone. A 320×24 or 320×32 band
   (fb + z = 30–40 KB) looked like it fit the ~71 KB internal free at boot, but
   the internal-SRAM z experiment (D24) showed the real constraint: a static
   array overflows `dram0_0_seg` by 34 KB, the largest internal heap block is
   **30 KB**, and the two-chunk z allocator dropped the largest block to 11 KB.
   A band must therefore be a heap allocation that fits one 30 KB block
   (320×16 fb+z at 4 B = 20 KB is the realistic size), not a `.bss` array, and
   it competes with the ~11 KB the display/audio tasks want. Z alone in
   internal RAM is measured at **0.0 ms** (D24); the win here is the
   framebuffer store, which has to pay for itself with much less RAM than
   first assumed.
4. **Texture coordinate DDA.** 34.4 of the texture path's 56.2 ms is
   `u*fw`, `v*fh`, float→int and the wrap switch. A 16.16 integer DDA is a much
   narrower change than the rejected full Q16.16 inner loop (D4) and targets
   16 % of the 320×240 frame. Measure before touching the texel format: the load
   is only 9.5 ms.
5. **Software-pipeline the vertex stream.** The front end is now 22 ms at
   160×2 (vertex 9.3, tri setup 13.1) with only a 12-multiply transform per
   vertex, so it is dominated by loads/stores and PSRAM latency, not
   arithmetic. Loading the next `Vtx` while shading the current one is the only
   remaining idea of size there; unmeasured, and `-Ofast` may already schedule
   most of it.
6. **Resolution (D3).** BOB at 160×2 is measured at 85.5 ms silent (after the
   front-end change) and 104.3 ms mean with audio at 22.05 kHz (111.1 ms at
   32 kHz, D22). The walk + game logic floor (~42 ms in the corrected profile)
   does not scale with resolution, so lower resolutions buy less than the pixel
   ratio suggests. 240×180 BOB still needs its own measurement; the
   title-screen numbers are not a substitute.
7. **Clear.** 5.2 ms at 320×240 is a streaming write at the bus limit; DMA was
   measured slower. Only a banded or tagged z-buffer changes this.


---

# Status — audio at 22.05 kHz, and the block-size trap (2026-12-01)

The synth and I2S clock now run at **22 050 Hz** instead of 32 kHz (D22). The
engine resamples its 32 kHz assets through `gAudioSessionPresets[].frequency`,
so pitch is unchanged. Measured A/B on BOB 160×2, 90 s free-run each:

| | 32 kHz | 22.05 kHz |
|---|---|---|
| synthesis wall | 51.7 ms/frame | **37.7 ms/frame (-27 %)** |
| frame mean | 111.1 ms | **105.6 ms (-5 %)** |
| frame std-dev | 15.4 ms | 7.2 ms |
| frame max | 162 ms | 128 ms |

The median barely moves (104.8 → 104.1 ms) because the 66.9 ms raster already
hides the synth; the win is less PSRAM contention and less preemption of the
scanout. But the CPU headroom matters for the short-frame screens (title, file
select), where the synth was closest to real time.

**The trap:** the first build changed only the rate and kept the 544-sample
block. It bootlooped with `gfx_rapi == 0` panics in `gfx_flush`: the engine at
22.05 kHz uses `updatesPerFrame = 3`, so 544 samples make 181-sample chunks,
and the fixed `DEFAULT_LEN_1CH` staging buffer holds 160. `SAMPLES_HIGH/LOW`
are now durations (17 ms), 374/363 at 22.05 kHz, which is 125/121 per update.
At 32 kHz they still evaluate to 544/528, so the A/B isolates the rate.

This does not change the renderer ranking below: at 160×2 the walk is still
31 % of the frame, at 320×240 the raster is still 80 %, and the band split's
core-0 budget just got ~14 ms of synth time back.



---

# Status — internal-SRAM z buffer at 160x2: rejected (2026-12-01)

Asked whether the 160x120 depth buffer (38,400 bytes, 16-bit) can live in
internal SRAM and be faster. It can, and it is not worth it.

- **Fit:** a static `.bss` array overflows `dram0_0_seg` by 34,008 bytes, and
  the internal heap's largest block after init is 30 KB, so the buffer has to
  be two 19,200-byte chunks with one predictable compare per z access.
  `[mem] init int_free` falls 51 KB -> 33 KB (silent) and `int_largest`
  30 KB -> 11 KB.
- **Result, silent 160x2 free-run, 37-38 windows:** frame **87.59 -> 87.58 ms**.
  The clear bucket falls **1.9 ms -> 59 us** (-1.8 ms) and the raster counter
  only -0.5 ms; the frame does not move. With audio (31 windows each):
  106.22 -> 105.65 ms mean, inside the ~5.5 ms sd of that build.
- **Decision (D24):** reverted. 38 KB of the only internal headroom the display
  and audio tasks have, for 0.0 ms in the play build.

This also corrects the RAM assumption behind item 3 below: the internal free at
boot is ~71 KB but the largest block is 30 KB, so a 320x240 band has to fit one
block (320x16 fb+z = 20 KB), and the z half of it is already measured worthless
on its own.

---

# Status — renderer front end: 1/w per vertex, hoisted divides (2026-12-01)

Move 2 of the plan. The front end transformed **4034 vertices**, took **~2450
G_TRI1** commands and pushed **~1060 triangles** per BOB frame; the divides it
spent were about 33 000 per frame (19.6k in the cull, 6.4k on texture
coordinates, 3.2k on 1/w, 4k on the aspect ratio). Float division is a
`__divsf3` ROM call at ~30 cycles, so this was worth removing.

- `LoadedVertex` carries `w_inv`, computed once beside `w` (and for clip-fan
  vertices when they are built). The cull's eight divides per triangle became
  eight multiplies; only the cross product's sign is used, so the 1-ulp change
  cannot move a pixel. The VBO pack reuses it instead of dividing.
- `u/tex_width` and `v/tex_height` use an exact reciprocal when the tile size is
  a power of two - every SM64 texture - and divide otherwise, so the result is
  bit-identical either way. The reciprocal, the tile origin and the linear-
  filter test are hoisted out of the per-vertex loop.
- The aspect-ratio divide per vertex became a cached reciprocal. At 4:3 (both
  shipping resolutions) it is exactly 1.0, so nothing changes numerically.
- The fog path reuses `w_inv` instead of dividing again.
- `shader_get_info()` is called when the program is bound, not per triangle.

Measured A/B on the board, free-run BOB, no input: **320×240 202.85 -> 198.93 ms
(-3.9 ms, -1.9 %)**, 160×2 silent 87.86 -> 85.48 (-2.4 ms), 160×2 with audio
105.76 -> 104.34 (-1.4 ms). Checksums unchanged (`5b1965b5`, `16dc3537`). The
raster was unchanged in every pair, so nothing leaked into the scanline path.
Full table and method: `bench/RESULTS.md` 2026-12-01.

**The old walk split was partly profiler overhead.** D21's hooks used
`esp_timer_get_time()`, which costs ~2 µs per call here; two calls per triangle
put ~10 ms/frame into the "tri setup" bucket. The hooks now use CCOUNT and the
buckets add up to the frame. Corrected 160×2 audio profile: raster 62.8,
clear 1.9, walk 28.9 (vertex 9.3, tri setup 13.1, decode 6.5), logic 13.1.
The front end is therefore ~22 ms of a 104 ms frame, not ~30 ms, and the
tri-setup work that the change removed was ~1.7 ms, not the 3.5 ms the old
bucket suggested. Anything ranked from the old D21 numbers should be
re-checked against the corrected split.

---

# Status — clip fast-path fixed; jump-tables kept; -Os rejected (2026-12-10)

Re-evaluation of what was left found one dead-code bug in the front end:
`gfx_clip_triangle()`'s fully-inside fast path required `clip_and != 0`, but
`gfx_sp_tri1()` returns earlier in exactly that case, so every surviving
triangle paid for the `v_buf` copy and plane loop. Fixed, and A/B'd on the
board (BOB 320x240, `-DESP_FRAME_PROFILE`, 30 frames):

- **Clip fast path (kept):** tri setup 10.911 -> 8.19 ms/frame, engine
  210.52 -> 207.90 ms. Checksums unchanged at both resolutions
  (`5b1965b5`, `16dc3537`).
- **`-fjump-tables` (kept):** the uncommitted flag in `platformio.ini` is
  worth ~2.3 ms/frame at 320x240 (engine 207.90 vs 210.13-210.20 with
  `-fno-jump-tables`), raster and walk both faster. Committed with this.
- **`-Os` for `gfx_soft.c` (rejected):** a `#pragma GCC optimize("Os")`
  probe doubled raster time (328 ms) and changed the checksum — the pragma
  discards `-ffast-math`/FP contraction. A fair global `-Os` A/B (fast-math
  retained) was identical to `-Ofast` (raster 169.06 vs 169.04 ms), so
  there is nothing in an optimisation-level change for the rasteriser.

Full tables: `bench/RESULTS.md`, 2026-12-10.

# Status — dual-core band split done (2026-12-10)

Item 9 is in: per-flush adaptive band split between the calling core and a
core-0 worker (priority 3), bit-identical checksums, 320x240 engine
-17.6 %, 160x2 neutral. The two failed first versions (clamped setup ->
504 pixels off by 1-2 LSB; fixed midpoint -> 60 ms join-wait) and every
number are in `bench/RESULTS.md` 2026-12-10 and D25.

## Next, in order

1. ~~**Dual-core band split (item 9)**~~ — **done 2026-12-10**: per-flush
   adaptive row split, worker on core 0 at priority 3. 320x240 engine
   205.80 -> 169.57 ms (-17.6 %), checksums bit-identical; 160x2+audio
   neutral (core 0 is synth-saturated; worker priority 5 above the synth
   was measured and rejected, +11 ms engine through contention). The
   projection of ~125-145 ms at 320x240 was optimistic: own-time sums
   show ~63 ms/frame of duplicated setup + shared-PSRAM contention.
   Details: `bench/RESULTS.md` 2026-12-10, D25.
2. **Banded internal-SRAM fb+z** — the z-only experiment (D24) makes a
   standalone win unlikely, and the band split now supplies the banding
   infrastructure if it is ever wanted. The contention numbers above cut
   both ways: internal bands would also remove fb/z traffic from the
   shared port, which is the current limiter at 320x240. Unmeasured.
3. **Profile game logic** (13.1 ms at 160x2, never split) before touching
   engine code.
4. Wrap-mode sampler specialisation (1-3 %) — still only worth bundling
   with other rasteriser work.

---

# Status — skybox off, fog/reverb off, draw distance 6000, rare frame yield

Measured on the board 2026-12-14/15 and recorded in `bench/RESULTS.md` of
those dates.

- **Skybox off (`-DESP_NO_SKY`, `configDrawSky`).** D10 recommended
  `draw_sky=false` on 2026-11-29 and it was never implemented; the skybox has
  been drawing every frame since. `geo_skybox_main()` now returns the engine's
  own solid-background fill list (the one `geo_process_background()` builds for
  a null background function) when `configDrawSky` is false, coloured from the
  level's `BACKGROUND_*` id. The census says the skybox is 79 040 of BOB's
  219 949 fragments (36 %, one full screen of clamp/clamp textured quads), so
  expect the raster to fall by roughly that share and the `fill` bucket to rise
  by one full-screen fill. The image changes by design, so the checksum will
  differ; this is not a bit-identical change. Envs: `tdeck-soft-nosky`,
  `tdeck-soft-160x2-nosky`.
- **Rare frame yield.** The per-frame `vTaskDelay(1)` in
  `sm64_produce_one_frame()` cost 0–10 ms of wall time per frame (mean ~5 ms) on
  the 100 Hz tick, and is most of the frame-time std-dev. IDLE1 is now fed once
  per second (`SM64_FRAME_YIELD_US`), still 5x inside the 5 s task watchdog; the
  watchdog stays armed, so a genuinely wedged frame still aborts. This moves
  `wall`, not `engine`.
- **Draw distance (`-DESP_DRAW_DIST`, `configDrawDistance`).** BOB asks for a
  30000-unit far plane and has no per-display-list distance test, so every
  triangle in the area is submitted every frame. `geo_process_perspective()`
  now clamps the projection far plane to `configDrawDistance` and
  `obj_is_in_view()` culls objects beyond it (0 = the old behaviour, so
  ordinary builds are unchanged). The skybox is drawn in an ortho pass, so it
  is unaffected. Clipping is a plane perpendicular to the view and these
  builds have fog off, so the cut shows as pop-in on far scenery rather than
  haze; the envs use 6000, chosen from the 4000/6000/8000/10000 curve.

Emulator checks (correctness only, timings are meaningless there): both BOB
builds boot clean; sky-on reproduces `5b1965b5`, sky-off gives `55277ab6`, 99 %
non-black, the geometry rows of the ASCII map are identical and only the
background rows change; free-run 780 frames with no watchdog reset.

**Measured on the board 2026-12-14** (four profile builds, BOB, 30 frames):
320x240 engine **172.96 -> 140.06 ms (-19.0 %)**, raster 132.03 -> 96.07
(-27.2 %), fragments -71 535 (-32.7 %), fps 5.76 -> 7.11; 160x2+audio engine
**102.98 -> 89.53 ms (-13.1 %)**, raster 63.57 -> 48.84, fps 9.66 -> 11.11,
0 dropped audio bytes. The solid background costs +4.5 ms of `fill` at
320x240 (one 150 KB PSRAM write) and +1.6 ms at 160x2. wall - engine is
0.5-0.6 ms/frame, the timer yield, against ~5 ms for the old every-frame
tick. Full table, checksums and method: `bench/RESULTS.md` 2026-12-14.

**Fog and reverb off, same day.** The nosky envs now also set
`-DESP_NO_FOG` (`configEnableFog = false`: no per-vertex fog factor, no
`SHADER_OPT_FOG` combiners), and `tdeck-soft-160x2-nosky` sets
`-DESP_AUDIO_NO_REVERB`. Measured: 320x240 engine **140.06 -> 129.99 ms
(-7.2 %)**, raster 96.07 -> 86.56, fps 7.11 -> 7.66, fragment count unchanged
(fog is arithmetic, not coverage); 160x2+audio engine **89.53 -> 80.56 ms
(-10.0 %)**, raster 48.84 -> 40.97, synth 24.29 -> 18.65 (-23 %), fps
11.11 -> 12.34. The 160x2 engine delta equals raster+walk, so reverb stayed
hidden under the raster. Cumulative sky+fog(+reverb) off: **320x240 -24.8 %
engine, +32.9 % fps; 160x2 -21.8 % engine, +27.7 % fps**. Caveat: with fog on,
`gfx_sp_vertex()` stores the fog factor in `color.a`, so fog-off also restores
the real vertex alpha; `pass`/`texel` move ~0.2 %. Full table:
`bench/RESULTS.md` 2026-12-14 (later).

**Draw distance 6000, 2026-12-15.** 320x240, sky+fog off, only the distance
changed: no limit 129.99 ms -> **6000: 102.90 ms (-20.8 %)**, raster
86.56 -> 63.89 (-26.2 %), fragments -33 171 (-22.5 %), triangles 1022 -> 631,
fps 7.66 -> 9.66; 160x2+audio+sky+fog+reverb off: 80.56 -> **66.58 ms
(-17.4 %)**, raster 40.97 -> 31.28, fps 12.34 -> 14.91, 0 dropped audio bytes.
Curve at 320x240: 10000 -14.6 %, 8000 -17.7 %, 6000 -20.8 %, 4000 -25.2 %.
Dumps at 6000 confirm only far scenery changes (floating island, waterfall/back
ridge, far tree line); at 4000 the far side of the brown mountain goes too.
Cumulative: **320x240 172.96 -> 102.90 ms (-40.5 %), fps 5.76 -> 9.66 (+67.7 %);
160x2+audio 102.98 -> 66.58 ms (-35.3 %), fps 9.66 -> 14.91 (+54.4 %)**. Full
table, checksums and reproduce commands: `bench/RESULTS.md` 2026-12-15.

**Rejected: 16-bit RGBA5551 texcache, 2026-12-15 (later).** Built and measured
on the same two profile builds: 320x240 engine **102.90 -> 106.17 ms
(+3.2 %)**, raster 63.89 -> 67.48, fps 9.66 -> 9.37; 160x2+audio **66.58 ->
67.76 ms (+1.8 %)**. The 5551->8888 unpack costs ~9.4 cycles/texel (39 ns),
more than halving the cached PSRAM texel load saves; the image also changes
101/76 800 px (0.13 %, IA shadow alpha becomes 1 bit). Reverted; the cache
stays RGBA8888. Details: `bench/RESULTS.md` 2026-12-15 (later).

**Audio synth split / esp-dsp check, 2026-12-15 (later still).** Temporary
CCOUNT instrumentation of `mixer.c` on 160x2 BOB (22.05 kHz, reverb off):
synth 15.81 ms/frame = envmixer 6.34 (40 %) + ADPCM 2.12 (13 %) + resample
2.02 (13 %) + copies/clear/move 0.68 (4 %) + 4.65 outside mixer ops; aMix 0
calls (reverb off). esp-dsp 1.8.0 is linked by the Arduino core but has no
drop-in match for the dominant loops (no envelope mixer, no ADPCM, FIR/resampler
formats and algorithms differ); only `dsps_memcpy_aes3`/`memset_aes3` apply,
bounded by the 0.68 ms copy share. Real lever is bespoke S3 PIE code for the
envelope mixer and resampler. Docs: `bench/RESULTS.md` 2026-12-15 (later still),
`04-platform-spec.md` §3.6.

**Raster follow-up, 2026-12-15 (later still).** Three code changes on top of
the 6000/sky/fog baseline, all checksum-preserving at 320x240 (`4e7549fe`) and
160x2 (`13a47a70`) and verified against a full frame dump (0/76800 pixels
different):
- `ESP_SOFT_STATS` now defaults to 0 (the in-loop counters cost ~4 ms of engine
  at 320x240; pass `-DESP_SOFT_STATS=1` when counts are wanted).
- `ESP_SOFT_OPAQUE_FASTPATH` is on by default and skips the destination read
  for alpha >= 254 (the TEXA combiner emits 254 for opaque texels, so the old
  `a != 0xFF` check missed almost all of them): 320x240 stats-off engine
  98.809 -> 96.313 ms, raster 60.283 -> 57.852.
- Texture coordinates reach the rasteriser in texel units (no per-fragment
  `tex->fw/fh` multiply; texrect path updated) and each triangle snapshots the
  `Texture` header into a local `TexState` so wrap/size/address reloads leave
  the fragment loop: engine 96.313 -> 93.886 ms, raster 57.852 -> 56.336 ms.

Final BOB profile with shipping defaults: **320x240 engine 93.886 ms, raster
56.336 ms, wall 94.463 ms (10.586 fps)**; **160x2+audio engine 63.551 ms,
raster 29.125 ms, wall 64.032 ms (15.616 fps, 0 dropped audio)**. Against the
draw-distance section numbers (which still had stats on): 320x240 engine
-8.8 %, raster -11.8 %, fps +9.6 %; 160x2 engine -4.5 %, fps +4.7 %. Full
table: `bench/RESULTS.md` 2026-12-15 (Raster follow-up).

---

# Status — audio synth PIE pass done (2026-12-15)

The synthesiser was the remaining core-0 load: 15.13 ms/frame on 160x2 BOB
with reverb off, including 6.34 ms in `aEnvMixerImpl`, 2.12 ms ADPCM, 2.02 ms
resampling and 4.65 ms outside the mixer ops. The audio pass attacks the
envelope mixer and the PSRAM/task overhead first; the final clean board
measurement (`tdeck-soft-160x2-nosky`, `-DSM64_BOOT_LEVEL=LEVEL_BOB
-DESP_FRAME_PROFILE`, 30 frames, reverb off, draw distance 6000):

- **Synthesis 15.13 -> 7.97 ms/frame (-47.3 %).**
- **Engine 63.55 -> 57.65 ms (-9.3 %), raster 29.13 -> 23.16 ms (-20.5 %),
  wall 64.03 -> 58.11 ms, fps 15.62 -> 17.21.** The raster gain is contention:
  core 0 spends less time in synthesis/PSRAM, so core 1 waits less.
- Checksum `13a47a70` unchanged, **0 dropped audio**; free-run (`SM64_FREE_RUN`)
  ran 510+ frames with avg synth 7.1-7.2 ms, `slow 0`, `dropped 0`.
- 320x240 silent checksum `4e7549fe` unchanged (engine 93.445 ms / raster
  56.215 ms, within noise of 93.886 / 56.336).

What landed on the active US scalar-ucode path:

- `clamp16` Xtensa `clamps`, `env_vol_step` `mulsh`/`mull`, rewritten dry
  formula, PIE `qacc` 8-sample dry mix, and a whole-channel 8-lane PIE vector
  envelope recurrence (`ee.vmul.u16`, `vzip`/`vunzip`, `vadds.s32`) with a
  constant-saturation fast path. Host harness bit-exact against the scalar
  baseline; temporary randomized board selftest `fails=0` (removed).
- Inlined US mixer command setters in `mixer.h`; `mixer_copy16` PIE load/save;
  PIE `vzip.16` interleave.
- Direct sample DMA bypass in `load.c` (no redundant PSRAM->PSRAM slot copy).
- 16-byte-aligned ring/synth buffers, PIE ring volume scaling (`ee.vmul.s16`),
  and `SAMPLES_HIGH/LOW` rounded to a multiple of 4 samples.
- Up to 20 notes/synthesis buffers in internal DRAM (`gInternalNotes` /
  `gInternalNoteSynthBuffers`, heap fallback kept); unused Goddard
  `sHilites`/`sGdDLArray` moved to `.psram_bss`; direct `note->frequency`
  assignment in US playback.

Rejected/unfinished: scalar ADPCM and resampler loop unrolling were slower
(reverted). A PIE ADPCM decoder was not shipped while its 8-lane 32-bit
accumulator could not be proven bit-equivalent to the scalar overflow path.
Full table and method: `bench/RESULTS.md` 2026-12-15 (audio pass).
