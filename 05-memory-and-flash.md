
# 05 — Memory and flash

The ESP32-S3FN16R8 has **16 MB flash**, **8 MB PSRAM (octal, 80 MHz)** and
**512 KB internal SRAM**. Three separate budgets, three different failure modes.

---

## 1. Numbers from measurement

Cross-compiled with the ESP32-S3 GCC 14.2 toolchain (see the feasibility doc).
These are 32-bit; the 64-bit PC build's figures are omitted because pointers
halve.

| Component | `.text` | `.data` | `.bss` |
|---|---|---|---|
| Engine (game, engine, audio, buffers, goddard, menu) | ~688 KB | 51 KB | 1.67 MB |
| Notable `.bss` items | | | |
| — `pool.0` (main game pool, `pc_main.c`) | | | 1.46 MB (32-bit) |
| — `gFrameBuffers` | | | 461 KB |
| — `gAudioHeap` | | | 405 KB |
| — `gObjectPool` | | | 334 KB |
| — `gGfxSPTaskOutputBuffer` | | | 127 KB |
| — `gZBuffer` (game's own, unused on non-N64) | | | 154 KB |
| — `gDecompressionHeap` | | | 53 KB |
| — `gfx_soft` LUTs (`mult_tab`+`lerp_tab`) | | | **197 KB** ← remove |
| — `buf_vbo` (`gfx_pc.c`) | | | 80 KB |
| — `gSoundDataRaw` | | 2.22 MB | |
| — `gMarioAnims` | | 584 KB (rodata) | |
| — `gSoundDataADSR` | | 135 KB | |
| — `gMusicData` | | 114 KB | |

Asset data (levels, actors, textures, behaviours) cross-compiles to roughly
**5.4 MB** of rodata+data across all levels, before MIO0 compression.

---

## 2. The three memories

### 2.1 Flash — 16 MB, comfortable

```
0x000000  bootloader + partition table
0x010000  app        (firmware)              ~1.2 MB
0x140000  assets     (read-only, mmapped)    ~6.5 MB
0x800000  littlefs   (saves, config)         ~1.0 MB
0xFF0000  coredump                           ~64 KB
```

**The stock `default_16MB.csv` is not usable** — it gives `app0` only 6.4 MB
and reserves two OTA slots you do not need. Write a custom `partitions.csv`:

```csv
# Name,    Type, SubType,  Offset,   Size,     Flags
nvs,       data, nvs,      0x9000,   0x4000,
phy_init,  data, phy,      0xd000,   0x1000,
factory,   app,  factory,  0x10000,  0x140000,
assets,    data, spiffs,   0x150000, 0x6A0000,
littlefs,  data, spiffs,   0x7F0000, 0x100000,
coredump,  data, coredump, 0x8F0000, 0x10000,
```

(Adjust to taste; the point is a dedicated read-only assets partition.)

> **What is actually on the device (2026-11-29).** `partitions.csv` in the repo
> is the phase-1 table: assets are still linked into the app, so `factory` is
> 12 MB at `0x20000` and there is no assets partition yet. The `nvs` partition
> at `0x9000` (16 KB) **is** in use — it holds the 512-byte save image
> (`esp_save.c`, `04-platform-spec.md` §4.1). `littlefs` at `0xC20000` is
> reserved and unused. The table above is the target once assets move out.

### 2.2 PSRAM — 8 MB, comfortable

Requirements:

| Item | Size |
|---|---|
| main game pool | 1.46 MB |
| audio heap | 0.41 MB |
| object pool | 0.33 MB |
| gfx pools | 0.23 MB |
| decompression heap | 0.05 MB |
| texture cache (growable, measured 114–196 KB in use) | 0.2–2.0 MB |
| staging buffer (scanout) | 0.15 MB |
| **Total** | **≈ 2.8–4.6 MB** |

Leaves 3–5 MB headroom, which the biggest levels will use. **Keep a per-level
memory table** (see `02-roadmap.md` phase 8) because Rainbow Ride, TTC and the
Bowser stages load the most segments.

**PSRAM is not a substitute for internal RAM for hot data.** Measured: PSRAM
memcpy 36–57 MB/s, memset 33 MB/s, vs internal 372 / 746 MB/s. Anything touched
per pixel must be internal.

### 2.3 Internal SRAM — 512 KB, **this is the tight one**

Rough allocation after IDF + Arduino + driver overhead (WiFi and BT off):

```
usable                                      ~350-400 KB
  framebuffer  (320x240 x2)                   150 KB
  z-buffer     (320x240 x2)                   150 KB
  ------------------------------------------------
  remaining                                     50-100 KB
  rasteriser span code (IRAM)                   16-24 KB
  FreeRTOS task stacks                          32 KB
  DMA descriptors, driver buffers               ~20 KB
  misc globals                                  ...
```

At 320×240 **it does not comfortably fit**. At 240×180 (84+84 KB) it does.
At 160×120 (38+38 KB) there is lots of room.

Actions required, in order:

1. **Delete the 197 KB of LUTs.** Replace `mult_tab`/`lerp_tab` with the
   exact `mul8()` arithmetic in `03-renderer-spec.md` §5.3. This single change
   is what makes internal RAM feasible. Verify visually — the arithmetic is
   exact (`/255` via the `(t + (t>>8))>>8` trick), so there should be zero
   pixel difference.
2. **Use RGB565 framebuffer** — **done 2026-11-29**, halves it, and removed
   the staging buffers as well.
3. **Storage-class attributes** so the game pool, audio heap, object pool and
   texture cache land in PSRAM, not internal. Two ways:
   - IDF: `EXT_RAM_BSS_ATTR` / `EXT_RAM_NOINIT_ATTR` on the arrays, or
     `heap_caps_malloc(MALLOC_CAP_SPIRAM)` for the pool initialisation.
     `pc_main.c` allocates the pool as a static `static u64 pool[...]`, so the
     cleanest fix is to **replace that static array with
     `heap_caps_malloc(size, MALLOC_CAP_SPIRAM)`** and pass it to
     `main_pool_init`.
   - The car demo's trick: `heap_caps_malloc_extmem_enable(1024)` makes large
     allocations go to PSRAM by default, then `heap_caps_malloc_extmem_enable(16384)`
     restores the threshold. Use the same bracket around
     scene/level loading.
4. **WiFi and BT off.** `CONFIG_ESP_WIFI_ENABLED=n`,
   `CONFIG_BT_ENABLED=n`. This is worth tens of KB and eliminates latency
   spikes. There is no reason for a single-player SM64 port to have a radio on.
5. If still short: reduce `MAX_BUFFERED` in `gfx_pc.c` from 256 to 64
   (saves 60 KB) at the cost of more frequent `draw_triangles` flushes.
6. If still short: render in **horizontal bands with a smaller z-buffer**
   (render 4 bands of 60 rows, reuse a 320×60 z-buffer). Costs a second pass
   over the triangle list per band and breaks blending order — last resort.

> **Measured headroom (2026-11-29, T-Deck).** With the engine, the DOS
> rasteriser and LovyanGFX linked, `.dram0.data + .dram0.bss` is 285 KB of
> 327,680 B, and the running heap reports **~70 KB internal free (30 KB largest
> block)** once the engine is up. That is why the implementation keeps the
> framebuffer, z-buffer and texture cache in PSRAM: there is no room for even
> the 160×120 pair (38+38 KB) in internal RAM while the engine is resident, and
> the largest single block (30 KB) is smaller than either. Moving the z-buffer
> into internal RAM is item 10 in `optimization_plan.md`, and it is tied to the
> resolution decision — 160×120's 38 KB does not fit in one block today.

**Updated after RGB565 (2026-11-29).** The framebuffer is 16-bit now and the
staging buffers are gone entirely, so the buffers cost about 600 KB less than
the tier-1 table above:

| | tier 1 (ARGB8888 + staging) | now (565, direct push) |
|---|---|---|
| 2 framebuffers, 320×240 | 600 KB | 300 KB |
| staging ×2 | 300 KB | 0 |
| z-buffer | 150 KB | 150 KB |
| 2 framebuffers, 240×180 | 338 KB | 169 KB |
| 2 framebuffers, 160×120 | 150 KB | 75 KB |

Measured PSRAM free after the buffers went 3,186 → 3,785 KB at 320×240, and
3,786 → 3,938 KB without the panel (one framebuffer, no staging either way) —
which is exactly one 152 KB framebuffer's worth, so the accounting closes. The
internal-RAM budget did not change: `.dram0` is the same 285 KB.

---

## 3. Asset strategy

### 3.1 Why not just link everything into the app?

The naive approach links all level/actor/texture data into the app image,
which would be ~5.4 MB of rodata plus 688 KB of code. That fits in flash but:

- The app image is then dominated by data that is identical across builds.
- OTA (if ever) would have to ship all of it.
- **The MIO0-compressed form on flash is what the game expects.** The port
  avoids segmented memory (`NO_SEGMENTED_MEMORY`) and uses direct pointers, but
  the level scripts still call `load_segment_decompress()` which does
  `mio0_decode` into a pool allocation. So the data must exist in
  MIO0-compressed form somewhere addressable.

### 3.2 Recommended: flash-mapped asset partition

1. Run `extract_assets.py` **once** on a workstation with the base ROM.
2. Build a "data blob" — the same MIO0 segments the ROM would contain, laid
   out with an index table.
3. Flash it into the `assets` partition.
4. At runtime, `esp_partition_mmap()` the partition and replace the ROM-pointer
   globals (`_bobSegmentRomStart` etc.) with offsets into the mapping.

The mechanism: in the non-N64 build, `LOAD_MIO0(seg, romStart, romEnd)` in
`include/level_commands.h` stores **NULL** for the rom pointers and the level
script's load commands become no-ops:

```c
#ifdef NO_SEGMENTED_MEMORY
#define LOAD_MIO0(seg, romStart, romEnd) \
    CMD_BBH(0x18, 0x0C, 0x0000), CMD_PTR(NULL), CMD_PTR(NULL)
```

...which means **the current port relies on everything being linked directly**
(the `NO_SEGMENTED_MEMORY` level scripts reference the data by direct symbol).
Check which behaviour your fork has. If the level scripts are the NULL-pointer
form, then everything is a direct link and the flash-mapping job is simply
"make the linker place rodata in the assets region". If they are the
segment form, you need the mmap indirection.

**Simplest correct approach:** link all data into a **separate ELF section**
(`.assets`) and have the linker script place that section at the assets
partition offset, then flash the section's binary separately. `const` data in
flash is directly readable through the S3's cache — no copy, no mmap call.

Tooling:
```
xtensa-esp32s3-elf-objcopy -O binary --only-section=.assets \
    build/sm64.elf build/assets.bin
esptool.py write_flash 0x150000 build/assets.bin
```
and in the linker script, `.assets` gets `> assets_region` at the right
offset. This avoids `esp_partition_mmap` entirely and is the least code.

Watch: **flash cache and `.rodata` alignment.** Reads through the cache are
fast (80 MHz octal flash + 32/64 KB cache) but the first access to a cold region
stalls. Level loading touches everything once (collision, display lists) so
this is a one-time cost per level transition, hidden by the transition fade.

### 3.3 Compressed or not?

Uncompressed assets are ~5.4 MB, compressed (MIO0) ~2.5–3 MB. Flash is
plenty, so **keep them uncompressed** at the section level and let the game's
own MIO0 segments be what they are. The decompression cost on level load is
a few MB memcpy + LZ77 — a couple of hundred ms on the S3, hidden by the
fade-to-black. Do not add a second compression layer.

---

## 4. Linker script edits

You will need a custom `sections.ld` / linker fragment for:

1. Placing `gSoundDataRaw`, `gMusicData`, `gSoundDataADSR`, `gMarioAnims` and
   all level/actor data in flash (they are `const`/`.rodata`, so this is
   automatic — but **verify** with `xtensa-esp32s3-elf-nm` that none landed in
   `.data`).
2. Placing the `.assets` output section at the partition offset.
3. IRAM placement for the span functions (`IRAM_ATTR` handles this).
4. PSRAM placement for the large mutable heaps via attributes, not the script.

Verify with:
```
xtensa-esp32s3-elf-nm --size-sort -S build/sm64.elf | tail -40
xtensa-esp32s3-elf-size -A build/sm64.elf
```

A useful invariant: **`.dram0.data` should stay under ~64 KB.** If it grows,something `const` became mutable or a big static without `const` slipped in.
(Measured in phase 1: 87 KB, above the target. The excess is the read-only
tables that upstream declares non-`const`; `tools/sm64_ld.py` moves them to
flash by renaming their sections to `.rodata.sm64_data*` with `objcopy`. A
linker fragment cannot do this — `sections.ld` ends with a `*(.data .data.*)`
catch-all that wins over any earlier rule.)

> **The flip side: never move a variable that is written.** Flash-mapped rodata
> is read-only at the MMU, so a store to it is a cache fault, not silent
> corruption:
>
> ```
> Guru Meditation Error: Core 1 panic'ed (Cache error).
> Dbus write to cache rejected, error address: 0x3c799970
> ```
>
> This shipped once. `renderer.o` is mostly immutable Goddard tables but also
> holds `sMtxParamType`, `sTimeScaleFactor` and `sGdPerspTimer`, all written at
> runtime. Because `-fdata-sections` gives every variable its own section, the
> move is per-variable; `WRITABLE_EXCEPTIONS` in `tools/sm64_ld.py` names the
> three to leave in DRAM and the script prints how many it kept. Miss one and
> the failure is delayed and confusing: the game boots, runs the castle-grounds
> attract mode for ~15 s, and then reboot-loops exactly when the title screen's
> Mario head starts drawing. See `07-risk-register.md` R12.
>
> Sanity check after touching that list — every moved symbol must be in the
> `0x3c…` flash window and every kept one in `0x3fc9…` DRAM:
>
> ```
> xtensa-esp32s3-elf-nm -n .pio/build/tdeck-soft/firmware.elf | \
>     grep -E 'sMtxParamType|sTimeScaleFactor|sGdPerspTimer'
> ```

### 4.1 `.psram_bss` vs. the PSRAM heap — read this before adding static PSRAM

The external-memory window on the S3 is `0x3c000000`–`0x3e000000` (32 MB), and
flash-mapped rodata (DROM) and PSRAM are both mapped inside it. IDF models the
whole window as **one** `soc_memory_region_t`, subtracts the flash-rodata
reservation, and registers the rest as the PSRAM heap. `SOC_RESERVE_MEMORY_REGION`
therefore cannot carve anything out: it aborts at boot with
`region range 0x3c000000 - 0x3e000000 overlaps with ...`.

That matters because our `.psram_bss` section is laid out by
`sm64_psram.ld` in `extern_ram_seg`, immediately after the rodata reservation —
i.e. **at the heap's base address**. Measured in phase 1:

```
flash rodata          0x3c0c0120 .. 0x3c950418   (8.56 MiB)
heap base (= our start)  0x3c960000
.psram_bss            0x3c960000 .. 0x3ccb4b00   (3.34 MiB)
```

Consequences, both observed:

- `heap_caps_malloc(MALLOC_CAP_SPIRAM)` returns pointers inside
  `gFrameBuffers` (first block at `__psram_bss_start + 0xeec`). Silent
  corruption, and the crash surfaces later inside Goddard, nowhere near the
  cause.
- Zeroing the region (it is `NOLOAD`, so the startup code does not) wipes the
  TLSF control block that lives in the first `0xeec` bytes of the same address,
  and every subsequent heap query faults in `tlsf_walk_pool`.

The fix in `src/platform/esp_memory.c` is claim-then-zero:

1. `sm64_psram.ld` skips `0x2000` bytes before `__psram_bss_start`, so the
   heap's control block is outside our data.
2. `sm64_psram_init()` allocates `sizeof(.psram_bss) + 0x2000` from
   `MALLOC_CAP_SPIRAM` and never frees it. TLSF allocates lowest-first, so the
   block starts at the heap's first free byte and covers our whole region. It
   verifies containment and refuses to zero on mismatch.
3. Only then does it `memset` the region.

**Order is part of the contract: the claim must be the first PSRAM allocation.**
`sm64_psram_init()` is therefore called at the top of `setup()`, before
`esp_display_init()` and `bench_memory()`. Measured the hard way (2026-11-30):
in the 160×2 build the display's 2×150 KB staging buffers were allocated before
the claim, landed at the heap base inside `.psram_bss`, made containment fail,
and skipped the zero-fill. The engine then ran on the ROM's PSRAM test pattern,
which surfaced as a bootloop in `audio_init()` (`seqCount = 0x5555`, a 174 KB
DMA to NULL). The 320×240 builds never allocated PSRAM that early, so the bug
was invisible there. A failed claim now logs the pointer range it got and the
one it needed; success logs `[psram] .psram_bss N KB claimed and zeroed`.
`bench/RESULTS.md`, 2026-11-30.

Measured after the claim: 4,715 KB PSRAM heap free (largest block 4,607 KB),
and `heap_caps_get_info(MALLOC_CAP_SPIRAM)` is safe again. This is generic: when
assets move to their own partition (§3.2) the rodata reservation shrinks, the
PSRAM base drops to ~`0x3c0c0000`, and the same code claims the region wherever
it lands.

The region grows with what is put in it, and every byte of growth comes straight
out of the PSRAM heap. Current builds:

```
build                     .psram_bss   PSRAM heap free at engine-up
phase 1 (dummy renderer)      3.34 MiB   4,715 KB   no dynamic PSRAM yet
rasteriser, no panel          3.77 MiB   3,938 KB     fb + z + texcache
tdeck-soft                    3.77 MiB   3,785 KB     + panel, 70 KB internal left
```

(The bare-devkit env that produced the first two rows has been removed; the
numbers are kept because they are the only measurement of the rasteriser
without a panel competing for PSRAM.)

The software rasteriser adds 8 x 32 KB of texture-import scratch (upstream kept
those on the stack) plus `tex_hdr`, growing the section by 364 KB. It used to
include `lerp_tab`/`mult_tab` as well (another 192 KB); those are gone as of
2026-11-29 — colour maths is `mul8()`/`lerp8()` arithmetic now, so `.psram_bss`
fell from 3.97 to 3.77 MiB and nothing has to be read from PSRAM to blend a
pixel.

On top of that, dynamic PSRAM at engine start:

| Buffer | 320x240 | note |
|---|---|---|
| framebuffer x2 (RGB565) | 300 KB | the second only exists in `ENABLE_DISPLAY` builds, for async scanout |
| z-buffer | 150 KB | |
| texture cache | 64 KB | this scene; grows with texture count |

There is no staging buffer any more: the panel receives the framebuffer
directly, which is what the RGB565 change made possible (2026-11-29). Before
it, the buffers above were 600 KB of 32-bit framebuffers plus 300 KB of staging.

Measured on the T-Deck: 3,809 KB free at engine-up, **3,785 KB after the
buffers above** (up from 3,481 KB). That leaves 3.7 MB, which is comfortable,
but the double buffering is still what spends 300 KB of it — worth knowing
before adding a third framebuffer for the dual-core band split.

Internal RAM is the tighter number: **70 KB free** after the display build
starts (89 KB without it), largest block 30 KB. A 160x120 z-buffer (38 KB)
would fit only if the largest block grew; a 240x180 one (84 KB) does not. See
[`bench/RESULTS.md`](bench/RESULTS.md).

> If you ever add another static PSRAM section, put it inside `.psram_bss`
> rather than inventing a new output section — one claim covers it, and a
> second section would need its own reservation.

---

## 5. Memory debugging

- `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)` and `MALLOC_CAP_SPIRAM` printed
  after each level load (a `#ifdef` in `level_script.c`'s `CLEAR_LEVEL`).
- `esp_get_minimum_free_heap_size()` at the end of a level to find the
  high-water mark.
- The game's own `main_pool_available()` (it exists in `src/game/memory.c`) to
  watch the pool as levels load — the feasibility study used this successfully.
- Stack high-water: `uxTaskGetStackHighWaterMark`.
- If `malloc` starts failing at a specific level, the failure is almost always
  the **main pool**, not the heap — SM64 allocates from `main_pool_alloc`, and
  an exhausted pool returns NULL which the game does not always check.
  Instrument `main_pool_alloc` to log failures.
