#!/usr/bin/env python3
"""Compare two `[frame]` dumps from the board's serial log.

`-e tdeck-soft-dump` (`-DESP_SOFT_DUMP_FRAME`) ends a run with the last
framebuffer as RGB565 hex, 64 pixels per line:

    [frame] begin 320 240
    [frame] 0 0 f800f800...
    [frame] end

Both dumps are reported through `soft_pixel_to_565()`, so the two images are
directly comparable whatever the builds store internally. This was written for
the RGB565 change, where the expected answer was *zero* differing pixels
against the old 32-bit build; it is equally useful as a general "did I change
the image?" gate.

Usage:
    tools/compare_frames.py dump565.txt dump_argb.txt [--png out.png]

The emulator's `lcd-view` PNG capture is not usable for this build: LovyanGFX
drives the panel's chip select as a plain GPIO (`spics_io_num = -1`), so the
emulator routes no transfer to the viewer. The UART dump is the substitute.
"""

import argparse
import sys


def load(path):
    width = height = None
    rows = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if not line.startswith("[frame] "):
                continue
            if line.startswith("[frame] begin"):
                _, _, w, h = line.split()
                width, height = int(w), int(h)
                continue
            if line.startswith("[frame] end"):
                break
            parts = line.split(None, 3)
            if len(parts) < 4:
                continue
            y, x0, hexes = int(parts[1]), int(parts[2]), parts[3].strip()
            rows[(y, x0)] = [int(hexes[i:i + 4], 16) for i in range(0, len(hexes), 4)]
    if width is None:
        raise SystemExit(f"{path}: no [frame] begin line")
    return width, height, rows


def to_image(width, height, rows):
    img = [[0] * width for _ in range(height)]
    for (y, x0), vals in rows.items():
        for i, v in enumerate(vals):
            if x0 + i < width:
                img[y][x0 + i] = v
    return img


def rgb565_to_rgb888(v):
    r = (v >> 11) & 0x1F
    g = (v >> 5) & 0x3F
    b = v & 0x1F
    return [(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)]


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("a", help="the RGB565 build's dump")
    ap.add_argument("b", help="the ARGB8888 build's dump (the reference)")
    ap.add_argument("--png", help="write the differences as a PNG")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    wa, ha, ra = load(args.a)
    wb, hb, rb = load(args.b)
    if (wa, ha) != (wb, hb):
        raise SystemExit(f"dimensions differ: {wa}x{ha} vs {wb}x{hb}")
    if set(ra) != set(rb):
        missing = sorted(set(ra) ^ set(rb))[:5]
        raise SystemExit(f"different line coverage, e.g. {missing}")

    pixels = wa * ha
    differing = 0
    per_channel = [0, 0, 0]
    first = None
    diffs = []
    for key in sorted(ra):
        for i, (pa, pb) in enumerate(zip(ra[key], rb[key])):
            if pa == pb:
                continue
            differing += 1
            y, x = key[0], key[1] + i
            if first is None:
                first = (x, y, pa, pb)
            diffs.append((x, y))
            for c, (ca, cb) in enumerate(zip(rgb565_to_rgb888(pa), rgb565_to_rgb888(pb))):
                per_channel[c] = max(per_channel[c], abs(ca - cb))

    print(f"{wa}x{ha}: {differing} of {pixels} pixels differ "
          f"({100.0 * differing / pixels:.4f}%)")
    print(f"max channel delta (8-bit): r={per_channel[0]} g={per_channel[1]} "
          f"b={per_channel[2]}")
    if first:
        x, y, pa, pb = first
        print(f"first difference at ({x},{y}): {pa:04x} vs {pb:04x}")
    if args.verbose and diffs:
        # Structured differences mean a real bug; scattered single-LSB ones
        # would mean rounding. Anything over a couple of pixels per line is
        # worth looking at.
        by_row = {}
        for _, y in diffs:
            by_row[y] = by_row.get(y, 0) + 1
        worst = sorted(by_row.items(), key=lambda kv: -kv[1])[:5]
        print("rows with most differences:", worst)

    if args.png and diffs:
        img = to_image(wa, ha, ra)
        ref = to_image(wb, hb, rb)
        try:
            from PIL import Image
        except ImportError:
            raise SystemExit("--png needs Pillow")
        out = Image.new("RGB", (wa, ha))
        out.putdata([tuple(rgb565_to_rgb888(img[y][x])) for y in range(ha) for x in range(wa)])
        marked = out.copy()
        px = marked.load()
        for x, y in diffs:
            px[x, y] = (255, 0, 255)
        marked.save(args.png)
        print(f"wrote {args.png}")

    # A pixel-exact match is the expected result: both builds quantise to 565.
    return 0 if differing == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
