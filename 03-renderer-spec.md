
# 03 — Renderer specification

The rasteriser is the project. Everything else is glue. This document is
written to be implementable without re-deriving the design decisions.

If you only read one section, read **§2 The seam** and **§5 Fixed point**.

---

## 1. What the existing renderer does

`src/pc/gfx/gfx_soft.c` (1045 lines) implements the `GfxRenderingAPI`. It is a
scanline triangle rasteriser with:

- **Perspective divide per fragment** (`w = 1.f / p[3]` inside the pixel loop).
  ← the single biggest cost on Xtensa.
- **Per-fragment virtual dispatch** through a `combine_fn_t` function pointer
  chosen per triangle (`cur_shader->combine`) and a `draw_fn_t` for the pixel
  operation (`draw_fn(idx, uz, colour)`).
- **Float attributes** interpolated per pixel (`for (i = 2; i < nprops; ++i)
  p[i] += dp[i].x;`), where `nprops` is 6–14 depending on the shader.
- **RGBA8888 output** to `gfx_output` (uint32 per pixel).
- **16-bit z-buffer**, cleared to 0xFFFF every frame.
- **Two 197 KB lookup tables** for blending and lerp.
- **A texture cache** (`texcache`) holding RGBA8888 copies of every uploaded
  texture, realloc'd as needed.
- **Manual clipping done upstream** in `gfx_pc.c` (`GFX_MANUAL_CLIPPING`), so
  triangles arrive already near-plane clipped … except the slow path your notes
  flagged.

It is correct and complete. It is also ~130 x86 instructions per fragment,
which is ~10× too expensive here.

### The vertex format arriving at `draw_triangles`

From `gfx_pc.c:gfx_push_triangle` (ENABLE_SOFTRAST branch):

```
per vertex, stride floats:
  [0] x * w_inv      (screen-space-ish, pre-viewport)
  [1] y * w_inv
  [2] (z + w) * 0.5 * w_inv      (depth, 0..1)
  [3] w_inv                       (ALREADY INVERTED — good news)
  [4..] shader props, each already multiplied by w_inv:
        texture coords (u/texw, v/texh) if textured
        fog colour/interp if fog
        shading colour r,g,b[,a]
```

Attributes are stored **premultiplied by `1/w`**; the combiner multiplies by
`w = 1/p[3]` at draw time to recover perspective-correct values. That is a
neat trick to avoid storing `w` twice, but it means a division per pixel.

The stride is `buf_vbo_len / (3 * ntris)` and `nprops` is derived from it.
Vertex count per `draw_triangles` call is up to `MAX_BUFFERED = 256` triangles
in `buf_vbo` (`MAX_BUFFERED * 26 * 3` floats = 80 KB — **this static buffer is
itself 80 KB of `.bss`, on the PC build it showed as 13.8 KB `buf_vbo` because
of actual usage; budget for it**).

---

## 2. The seam

```
gfx_pc.c (float, ~1k verts/frame, cheap)
        │
        │  draw_triangles(float *vbo, len, ntris)
        ▼
═════════════════════════════════════════════════════════
  CONVERT ONCE PER TRIANGLE: float → Q16.16
═════════════════════════════════════════════════════════
        │
        ▼
rasteriser (integer, ~107k fragments/frame, expensive)
```

**Do not** convert the transform pipeline to fixed point. ~1 000 vertices ×
even 3 000 cycles is 3 M cycles ≈ 12 ms worst case *if* the FPU were absent —
and the S3 has a single-precision FPU, so a float matrix-vector multiply is
~20 cycles, not 3 000. Transform and lighting are **not** the problem. Leave
`gfx_pc.c`'s float maths alone; it is correct, and touching it risks breaking
clipping and lighting for no gain.

Everything downstream of the conversion is integer.

### Why Q16.16 and not Q24.8 or float

- **Q16.16** gives 1/65536 subpixel precision and ±32767 range. Screen
  coordinates are 0..320, depth 0..65535 — fits with room. Gradients over a
  240-row span stay well inside 32 bits.
- **Q24.8** loses subpixel precision on small triangles (SM64 has many).
- **Float** would be *fine* for the setup maths but not the inner loop: the
  compiler's ability to keep floats in registers is good, but `>=`/`<` on
  floats and the soft-float compares add up, and you cannot use the 32-bit
  MAC instructions as effectively. Jet already demonstrates fixed point works
  well here.

Keep floats at the very start (they arrive as floats) and convert.

> **Measured, 2026-11-29 (board).** The "~107k fragments/frame" figure above is
> the feasibility study's ceiling across levels. The intro castle-grounds scene
> the phase-1/2 builds actually render is lighter in triangles (780/frame), but
> its raster cost is 75.6 ms at 320x240 with the float DOS rasteriser, and that
> cost tracks *pixels*, not triangles: 240x180 is 56 % of the pixels and 59 % of
> the raster time, 160x120 is 25 % / 29 %. So treat 75.6 ms as the number the
> seam has to improve, and treat the fragment count — not the triangle count —
> as the driver when comparing against the feasibility estimate. The LUT reads
> (`mult_tab`/`lerp_tab`, 570 KB) come from PSRAM in this build and are the
> first thing `03-renderer-spec.md` §5.3 removes.
>
> **Updated after tier 1 (2026-11-29).** §5.3's LUT removal is done, and it
> bought **no time** — the tables were dcache-hot — though it did free 192 KB
> of `.psram_bss`. The per-fragment `1/w` reciprocal in §3 step 4 is also done
> (`recip0.s` + two Newton steps), and that bought **10.7 ms of 75.9**. The
> fragments are now counted rather than assumed: **88,796 tested, 69,642
> passing (1.28× overdraw), 19,934 texels**, i.e. **179 cycles/fragment tested
> and 228 per shaded fragment**, with only 22 % of fragments sampling a
> texture. The §4 target of "40–60 instructions per fragment" is therefore
> ~3–4× away from where the float DOS code sits, and the gap is z-test,
> combine and the store loop — not divides, and not texture sampling.
>
> **Updated after RGB565 (2026-11-29).** The framebuffer is now RGB565 end to
> end (see `bench/RESULTS.md`), which changes two things in §4 and §5 below.
> The store is `soft_pixel_pack()`, three shifts and a 16-bit write — which is
> exactly what the fixed-point loop wants. And a **blend** now reads the
> destination back out of 565 and expands it to 8-bit per channel, which cost
> the raster **1.5 ms** and is the reason the fixed-point rewrite should
> consider blending in the 565 domain (§5.4 below) rather than round-tripping
> through 8-bit. Cycles/fragment did not move: 178.

---

## 3. Triangle setup

For each triangle, once:

```
1. viewport transform (float, cheap, keep as is)
     x = x * hw + cx + 0.5
     y = y * hh + cy + 0.5
2. sort vertices by y (v0, v1, v2 with y0 <= y1 <= y2)
3. compute screen-space gradients:
     inv_area  = recip( (x1-x0)*(y2-y0) - (x2-x0)*(y1-y0) )   // recip0.s + NR
     dz/dx, dz/dy
     for each attribute a: da/dx, da/dy
        (do this on the /w-premultiplied values, and store 1/w separately)
4. compute per-triangle 1/w handling:
     w0 = 1/v0.w  ... note v.w already holds w_inv, so:
     we need w = 1/w_inv => w = recip(v.w); but per-fragment we only need
     to multiply attributes by w. Instead: interpolate w_inv linearly in
     screen space (it is linear!), then w = recip(w_inv_interp).
     => ONE reciprocal per FRAGMENT still. Fix this in §5.2.
5. convert all gradients and the starting attributes to Q16.16
6. pick the specialised scanline function by (shader_id, blend mode, z mode)
```

**All of this is per-triangle.** At ~800 triangles/frame, even 500 cycles each
is 400 k cycles — 0.2 % of a frame. You can afford to be generous here and
stingy in the pixel loop.

---

## 4. Scanline fill

Classic two-segment trapezoid:

```
for y in [y0, y1):     segment A (top, between edge 0-2 and edge 0-1)
for y in [y1, y2):     segment B (bottom, between edge 0-2 and edge 1-2)
```

Per row: compute left/right x from the edge equations (integer, with
fixed-point stepping), clamp to scissor, then walk the span.

Span walk, and this is where every cycle counts:

```
for x = x_start .. x_end:
    z = z_row >> 16                     // or accumulate 32-bit
    if (z <= zbuf[idx]):                // 16-bit compare
        texel = texture_sample(u >> 16, v >> 16)     // Q16 coords -> int
        colour = combine(texel, shade)               // specialised, no fn ptr
        fb[idx] = pack_rgb565(colour)
        zbuf[idx] = z
    z_row  += dzdx
    u      += dudx
    v      += dvdx
    shade  += dshade_dx
    idx++
```

**No divisions. No float. No indirect calls.** Target ~40–60 instructions per
fragment for the common textured+shaded case, ~20 for untextured solid.

### 4.1 Attribute precision

Store interpolants as **Q16.16 for position/depth/uv**, and **Q8.8 or Q16.16
for colour** depending on what the combiner needs. Texture coordinates in
Q16.16 with 16.16 addition per pixel is exact enough; wrap addresses by masking
(`(u >> 16) & wrap_mask`) rather than modulo — `texcache` already stores
power-of-two-ish sizes with `wrap_w/wrap_h` masks.

### 4.2 The z-buffer

- Keep **16-bit** depth, stored so that *smaller is nearer* (as now, cleared to
  0xFFFF). Matches the existing convention; do not invert.
- Clear cost: `memset(zbuf, 0xFF, w*h*2)` — measured 4.2–4.5 ms for fb+z on
  your board at 320×240 in PSRAM. **Framebuffer and z-buffer in internal RAM**
  brings this down a lot; measure. Internal-SRAM memset is ~746 MB/s per your
  notes vs 33 MB/s PSRAM — a 20× difference, so this matters.
- `FAST_Z` artefacts your car work found (bumper clipping) came from the cheat;
  SM64 has far more coincident/near-coincident surfaces (decals, shadows,
  ground-painted details) so **do not use FAST_Z**. Use the real z-buffer plus
  `zmode_decal`'s existing `z_offset` bias (`-32` in the current code) for
  decals.

### 4.3 Overdraw

Measured 1.35× — already good. Do not add a front-to-back sort initially (SM64's
display list order comes from its own render-graph traversal which is roughly
sorted); measure first. If overdraw rises on complex levels, the cheapest win
is **not** sorting but skipping the texture fetch when the z-test fails — which
the loop above already does by testing z first.

---

## 5. Fixed point — the specifics

> **Measured 2026-11-30 and not adopted.** This Q16.16 design was built in
> `gfx_soft.c` (`-DESP_SOFT_FIXED`) and is **23 % slower** than the float loop
> on the S3: 209.8 ms vs 169.9 ms at 320×240/BOB, 228 vs 185 cycles/fragment.
> The S3 FPU does `mul.s`/`add.s`/`trunc.s` in one cycle each, while a Q16.16
> multiply is `mull`+`mulsh`+`ssai`+`src`, and the hot loop has no float
> compares to remove. The section below is kept as the design for a target
> without an FPU (or with a slow one); `bench/RESULTS.md`, 2026-11-30, has the
> measurements and `00-decisions.md` D4 the revised decision.

### 5.1 Conversion

```c
#define Q16_ONE 65536
static inline int32_t to_q16(float f) { return (int32_t)(f * 65536.0f); }
```
Clamp before converting; values outside ±32767 would overflow. Screen
coordinates cannot, but **depth and attributes can** if a triangle is degenerate
— clamp defensively, it is one compare per triangle.

### 5.2 Killing the per-pixel reciprocal

This is the highest-value change in the project.

The current code does, per fragment:

```c
w = 1.f / p[3];                       // __divsf3 call, ~60-250 cycles
draw_fn(idx, uz, cur_shader->combine(w, p + 4));
```

> **Measured, 2026-11-29.** This is not theoretical: the ported build calls
> `__divsf3` per fragment (the DOS `gfx_pc.c` passes premultiplied W and
> `gfx_soft.c` divides at every texel). At 320x240 it runs at 75.6 ms, and the
> fragment count for this scene is small relative to the feasibility estimate,
> so per-fragment divide is a large share of it.

**Fix A — hardware reciprocal.** The S3 has `recip0.s` (estimate) but no
full-precision divide. One Newton–Raphson step gets ~22 bits, which is plenty
for a colour multiplier:

```c
static inline float recip_approx(float x) {
    float r;
    __asm__ volatile("recip0.s %0, %1" : "=f"(r) : "f"(x));
    return r * (2.0f - x * r);        // lowers to msub.s + mul.s
}
```
Verified to assemble on the ESP32-S3 toolchain. ~5 cycles vs a library call.
Use this everywhere in the port (`math_util.c` sqrts too — `sqrt0.s`).

**Fix B — hoist it out entirely (preferred).** `w_inv` is linear in screen
space, but `w = 1/w_inv` is *not*. However, the combiner only needs
`attribute * w` where `attribute` was premultiplied by `w_inv`, i.e. it needs
`attr*w_inv*w = attr`. So if you interpolate the **un-premultiplied** attribute
directly you need no multiply at all — but the attributes arrive premultiplied.

Practical resolution: for perspective-correct texturing, interpolate
**`u/w`, `v/w`, `1/w` linearly** (all three are linear in screen space), then
per fragment:

```
w_inv_i = interpolated 1/w
u = (u_over_w) * recip(w_inv_i)
```
which is the same division. The genuine fix is **to interpolate the reciprocal
directly**: since `1/(1/w)` is not linear, you cannot. What you *can* do is:

> Use `recip_approx()` (Fix A) — 5 cycles — or
> accept **affine texturing for small/near triangles** (span < N pixels or
> area < threshold) and perspective only for large ones.

SM64's geometry is mostly small triangles; the perspective error on a triangle
under ~32 px is invisible at 240×180. **Recommended: Fix A everywhere, plus an
affine fast path for tiny triangles** (measured: `rast_fn_6` and `rast_fn_7`,
the fewest-property shaders, were 4 % of raster time, i.e. mostly untextured
solid geometry that needs no reciprocal at all — just skip the multiply).

### 5.3 Multiply-by-colour without LUTs

The current `rgba_modulate` does four `mult_tab[a][b]` lookups into a 64 KB
table, and `draw_pixel_blend` does four more. Replace with:

```c
static inline uint8_t mul8(uint8_t a, uint8_t b) {
    return (uint8_t)((a * b + 127) / 255);
}
```
...but `/255` is a division. Use the standard exact trick:

```c
static inline uint8_t mul8(uint8_t a, uint8_t b) {
    uint32_t t = a * b + 128;
    return (uint8_t)((t + (t >> 8)) >> 8);      // exact /255, ~4 instructions
}
```
This removes both tables (**197 KB freed**, which is what makes internal SRAM
work) at the cost of ~4 cheap instructions where a table lookup cost 1 plus a
cache miss. On a machine with a 32 KB dcache and a 64 KB table, **the
arithmetic version is likely faster**, not just smaller. Measure both.

> **Not yet measured (2026-11-29).** The phase-1/2 build still uses the tables,
> in PSRAM, because that was the smallest change that made the upstream code
> run. So the 75.6 ms raster figure includes PSRAM random reads in
> `rgba_modulate`/`rgba_blend`, and the arithmetic replacement is the first
> planned experiment. If it is a large win, it also shrinks `.psram_bss` by
> 256 KB, which the PSRAM budget will want back for a second framebuffer.

For RGB565 output, pack directly:
```c
static inline uint16_t pack565(uint8_t r, uint8_t g, uint8_t b) {
    return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
```
and, better, do the whole combiner in **565 domain** where possible — blend of
two 565 values needs the 5/6/5 channels split, so keep 8-bit intermediates for
blending and pack at the store.

> **Done 2026-11-29** (`soft_pixel.h`, `bench/RESULTS.md`). The framebuffer is
> RGB565, the combiners stayed in 8-bit (alpha has to reach the plotter and
> 565 has no room for it), and the store packs. Measured consequence of the
> 8-bit intermediates for blending: unpacking the 565 destination costs the
> raster **1.5 ms** at 320x240. That is small enough to live with now, but it
> is a per-fragment cost that a fixed-point blend could avoid, so it is on the
> list for §5.4 below.
>
> The texcache deliberately stays RGBA8888. §6.1's RGBA5551 suggestion would
> halve texel traffic, but it would also lose the texel alpha that the decal
> combiners blend by, so it needs a 5-5-5-1 unpack that preserves alpha — not
> the same change as the framebuffer format. Built and measured 2026-12-15:
> the 16-bit cache costs **+3.2 % engine at 320x240** (the per-texel 5551→8888
> unpack is ~9 cycles) and changes 0.13 % of pixels (IA shadows), so it was
> reverted. See `bench/RESULTS.md` 2026-12-15 (later).

### 5.4 Blending in the 565 domain

The RGB565 framebuffer makes one thing newly worth doing. `draw_pixel_blend`
currently unpacks the destination to three 8-bit channels, modulates in 8-bit,
and repacks — measured at **1.5 ms** of extra raster time against the old
32-bit buffer. Two ways out, in order of preference:

1. **Blend on the packed value with a channel correction.** For `a` in 0..255
   and a 565 destination, `dst*a/255` per channel is *not* expressible as one
   multiply on the packed value, because the channels have different widths
   and the multiply would carry between them. It becomes exact if you unpack,
   and the unpack is three shifts and two masks — which is what the current
   code already does. So this is the floor for a correct blend.
2. **Do the blend in 5/6/5 with a smaller kernel.** `mul5(x,a)` and `mul6(x,a)`
   on the narrowed channels avoid the expansion to 8 bits entirely:
   `mul5(x,a) ≈ (x*a) >> 8` scaled to 5 bits. It is not bit-identical to the
   8-bit path, which breaks the pixel-exact gate, so it needs its own visual
   comparison rather than the reference diff.

Recommendation: leave it as measured until item 8 (fixed point), then fold the
blend into the specialised span function so the unpack is done once per
fragment instead of through a function call, and re-measure. 1.5 ms is not
worth an inexact blend on its own.

---

## 6. Colour combiner specialisation

The profile (callgrind, 3000 frames) says:

| Function | Share of raster self-time |
|---|---|
| `combine_tex_rgba` | 15.7 % |
| `draw_pixel_blend` | 12.2 % |
| `combine_tex_rgb` | 10.4 % |
| `tex_sample_nearest_cc` | 6.4 % |
| `tex_sample_nearest_rr` | 2.4 % |
| `draw_pixel_zwrite` | 1.5 % |
| `combine_tex_rgb_rgb` | 1.3 % |
| rest | remainder |

Two combiners cover 26 % of raster time; adding the two samplers gets to
~35 %. Those four cases deserve hand-written scanline loops.

> **Measured on the T-Deck 2026-11-29 and this estimate was low — the direction
> was right.** On the board the two hot combiners were **98 % of fragments**
> (`-DESP_SOFT_CENSUS`, `bench/RESULTS.md`), and folding them and their
> plotters into the scanline loop took the raster from 66.5 to 41.7 ms at
> 320×240 with a bit-identical image. The saving came less from the calls
> themselves than from the float register spills the compiler had to emit
> around a call it could not see inside.
>
> **What is built differs from the sketch below in one way worth recording:**
> the instantiations are keyed on (property count, `combine_id`, draw flags),
> not on the `shader_id`. There are 36, chosen from the census's list of every
> program the game creates rather than from "~12 variants cover essentially all
> of SM64" — the title screen reaches shaders the attract mode does not, and a
> missing variant is a silent fallback rather than a crash. The one exception
> that is keyed on `shader_id` is the decal/texa split inside the combiner
> choice, which was already there.
>
> **Re-measured in Bob-omb Battlefield 2026-11-30** (direct boot): the table
> covers all 18 triples the level creates, 0 generic binds over 600 frames, but
> the gain is smaller there — raster 240.5 → 196.0 ms (−18 %), because BOB has
> ~43 ms/frame outside the rasteriser. BOB is also 93 % textured fragments
> (title screen: 22 %), so the sampler, not the combiner, was the remaining
> per-fragment call. See `bench/RESULTS.md`.

Approach: **generate the inner loop as a macro** parameterised by
(textured?, shaded?, blended?, zwrite?, fog?, alpha?) and instantiate the
combinations that actually occur. Then `create_and_load_new_shader(shader_id)`
selects the function pointer **once per triangle** instead of once per
fragment.

Concretely:

```c
#define SPAN_BODY(TEX, SHADE, BLEND, ZWRITE, FOG)  ...
static void span_tex_shade_blend_zwrite(...) { SPAN_BODY(1,1,1,1,0) }
static void span_tex_blend_zwrite(...)        { SPAN_BODY(1,0,1,1,0) }
static void span_solid_zwrite(...)            { SPAN_BODY(0,0,0,1,0) }
/* ~12 variants cover essentially all of SM64 */
```

The trick SM64's own RDP used: **the combiner is a small enum, not arbitrary
code**. Enumerate what `gfx_cc_get_features()` reports for SM64's shaders — the
DOS port's `create_and_load_new_shader` already categorises them
(`SH_MT_TEXTURE_COLOR`, decal variants, etc.). That list is your function table.

### 6.1 Texture sampling

> **Changed 2026-11-30 (measured on BOB).** The sampler call was still one
> `callx8` per textured fragment. The wrap mode is fixed for a draw call and
> BOB uses only three modes (rr 43 %, cc 36 %, mm 13 % of textured fragments),
> so `tex_sample_inline()` now inlines the coordinate scale, the per-axis wrap
> switch and the texel load inside each combiner. Raster 196.0 → 170.3 ms
> (−13 %), cycles/fragment 213 → 185, checksum unchanged. It only pays in the
> specialised build: with generic loops the same change is 240.5 → 241.0 ms,
> because the combiner is still entered through a pointer and still spills the
> interpolation registers. The per-mode `tex_sample_nearest_*` functions remain
> as the `-DESP_SOFT_NO_INLINE_SAMPLER` A/B reference; the generic path still
> uses `tex->sample`. Keying the instantiation on wrap mode instead was not
> worth it: removing the call was the measured win, and the switch predicts
> perfectly.

Keep the existing abstraction (`tex->sample(tex,x,y)` dispatched per sampler
config) but:
- Store textures in the texcache as **RGBA 5-5-5-1 in a uint16** rather than
  RGBA8888 — halves the cache size and bandwidth, and RGB565 output only needs
  5-6-5. The N64's own texture formats are ≤16-bit; nothing is lost.
  **This doubles the effective texture cache and halves PSRAM traffic.**
  *Measured 2026-11-30, and demoted:* halving the load can win at most 9.5 ms
  of a 170 ms BOB frame (5.6 %) — the texel load is not where texture time
  goes, the float coordinate math in front of it is (34.4 ms). The cache-size
  argument (320 KB of PSRAM) still stands; the frame-time argument does not.
  See `bench/RESULTS.md`, 2026-11-30 raster split. *Built and measured
  2026-12-15, and reverted:* the 16-bit cache is **+3.2 % engine at 320x240**
  (+1.8 % at 160x2) — the unpack costs more than the narrower load saves —
  and loses IA alpha (0.13 % of pixels). The idea only pays if the combiners
  consume 5551 directly.
> **Changed 2026-12-15.** `gfx_pc.c:gfx_push_triangle` now hands u/v to the
> soft rasteriser in texel units instead of normalised coordinates, removing
> the per-fragment multiply by `tex->fw`/`tex->fh` from `tex_sample_inline`
> (the texrect path was updated to match; the 320x240 frame dump is
> bit-identical). Each triangle also snapshots the `Texture` header into a
> small local `TexState` (data pointer, width, wrap masks/modes) so the
> compiler does not reload `.psram_bss` fields inside the fragment loop. Along
> with the opaque-fragment fastpath (skip destination read/blend when alpha >=
> 254) and `ESP_SOFT_STATS` now defaulting off, BOB 320x240 raster went
> 60.283 -> 56.336 ms and engine 98.809 -> 93.886 ms (checksum `4e7549fe`
> unchanged); 160x2+audio engine 66.580 -> 63.551 ms (checksum `13a47a70`).
> Details: `bench/RESULTS.md` 2026-12-15 (Raster follow-up).
- One sampler variant per wrap mode, as now (the existing `tex_sample_nearest_*`
  matrix is already good design — keep it, it costs nothing).
- **Bilinear filtering: no.** Costs ~4 samples/px. Nearest only. The DOS port
  already recommends `texture_filtering=false`.

---

## 7. Dual-core banding

Reuse `RasterWorker.hpp`'s pattern exactly:

- Both cores rasterise disjoint horizontal bands of the same scene.
- `splitY` adaptive, damped proportional correction, clamped 20–80 %.
- Shared state is read-only during the raster phase (`buf_vbo`, texcache,
  shader table) — no locking needed, exactly as Jet does it.
- The two **z-buffers and framebuffers are one buffer each**, with disjoint row
  ranges, so no contention.
- Synchronisation: one binary semaphore per frame.

Caveats specific to SM64:
- Alpha-blended geometry must be drawn **after** opaque geometry or the band
  split will show a seam where a blended surface crosses the split line and
  one band has the opaque behind it and the other doesn't. Two options:
  (a) **two-pass**: all opaque bands first, then all blended bands; or
  (b) **draw blended geometry on the game thread single-core after both bands
  finish**. Option (a) costs a second setup pass over the triangle buffer;
  option (b) serialises a small (15 %) subset. Start with (b) — simpler and
  probably fine.
- The band split must be **per draw call batch**, because `buf_vbo` is a
  contiguous list of triangles in submission order, and submission order matters
  for blending. Split by triangle, not by screen row, then let each core cull
  triangles that fall outside its band using the triangle's bounding box. This
  is what Jet does (`rasterizeBand(scene, y0, y1)` walks all triangles, skips
  those whose bbox misses the band); it costs a bbox test per triangle but is
  the only correct way to preserve order.

---

## 8. IRAM

Put the scanline inner loops in IRAM. On the S3, flash is cached through a
32 KB (or 64 KB) icache; a tight loop with a large body thrashes it. Jet does
this and your notes say it mattered.

- `IRAM_ATTR` on the `span_*` functions and the texture fetch helpers they call.
- IRAM is scarce (~256 KB usable after the IDF reserves). Budget: the span
  functions plus samplers should fit in ~16–24 KB of code. Do **not** put
  `IRAM_ATTR` on anything with a large body or on callers.
- Verify with `xtensa-esp32s3-elf-size` and the linker's IRAM region map.

Interaction with `-O2` vs `-Os`: use `-O2` for the rasteriser files
specifically (`src/gfx/*`), `-Os` elsewhere. LTO off by default (it makes the
IRAM placement harder to reason about); consider selective LTO later.

---

## 9. Correctness hazards to design for from day one

These are the things that will bite, in order of likelihood:

1. **Near-plane clipping.** `gfx_pc.c` clips manually, but your notes recorded
   a slow path for geometry crossing the near plane (95 ms/frame on a floor
   quad). SM64's camera intersects walls and floors constantly. **Profile Bob-omb
   Battlefield's ground plane specifically in phase 3, not phase 7.**
2. **Decals / coplanar surfaces.** SM64 paints details on top of geometry
   (shadows, ground markings, coin sparkles). The `zmode_decal` z-offset bias
   must be right or they z-fight. Test the castle grounds stonework.
3. **Alpha edge test.** `draw_pixel_blend_edge` uses `alpha > 0x80`. SM64's
   foliage (trees, bushes) depends on it. Do not drop it.
4. **Fog.** A cheap linear fog is fine, but disabling it entirely changes the
   look of distant levels (RR, the castle exterior). Configurable.
5. **The skybox.** Big fill cost. The DOS port recommends disabling it. Do that
   by default; add a solid-colour or gradient background as the car demo does
   with its cyclorama.
6. **16-bit vs 32-bit vertex indices and `MAX_VERTICES = 64`.** `gfx_pc.c`
   assumes ≤64 vertices per `G_VTX` batch. Do not change it.
7. **`buf_vbo` size.** `MAX_BUFFERED * 26 * 3` floats = 79 872 bytes. That is
   a big `.bss` item; if internal RAM is tight, drop `MAX_BUFFERED` to 64
   (triangles are flushed per draw call anyway) and measure the extra flush
   overhead. It is probably negligible.

---

## 10. Test plan for the renderer (see also `08-testing-and-debug.md`)

Build these as the renderer develops, in this order:

1. **Solid-colour triangle** at known coordinates, compare pixel-exact against a
   CPU reference implementation you write (trivial, 20 lines).
2. **Gradient triangle** — verify interpolator precision at the edges (the
   classic off-by-one in scanline fill).
3. **Textured quad** — verify UV wrapping and clamp modes against the host
   build's output.
4. **Z-buffer** — two overlapping triangles, verify order both ways, verify the
   z values match the host build's `gfx_soft` output.
5. **Known frames** — capture frames from the host build at specific camera
   positions and diff against the device, allowing tolerance for the resolution
   difference and the RGB565 quantisation.
6. **Full-scene capture diff** — the phase-3 gate.
