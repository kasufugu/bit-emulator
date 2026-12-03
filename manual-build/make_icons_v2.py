#!/usr/bin/env python3
"""BitNES icon generator v2 — user-confirmed design (2026-12-03).

Design: store-assets/icon-free-1d.png (512px master). Cream background,
dark-burgundy pixel cross, two red pixel circles, gold + black accent dots.
Flat 5-color pixel art; all derivatives use NEAREST resampling to keep
the hard pixel edges.

Outputs mirror manual/make_icons.py (v1, cartridge design):
  store-assets/icon-512.png                  (store master, exact copy)
  store-assets/icon-safe-512.png             (safe-zone variant, see below)
  repo/NES.emu/res/icons/icon-{48,64,72,96,144,192}.png
  repo/NES.emu/res/icons/adaptive-icon-bg.webp        (solid cream)
  repo/NES.emu/res/icons/adaptive-icon-fg-{216,324,432}.webp
  repo/NES.emu/res/icons/tv-banner.webp      (320x180)
  repo/NES.emu/res/icons/ouya_icon.png       (732x412)
build/android res entries are symlinks into res/icons, so no copy step.

Safe-zone revision (2026-12-03): on the user's device the launcher mask
(squircle) clipped the motifs, which reach within ~40px of the canvas
edges in the master (farthest motif pixel is 298px from the motif-group
center). Launcher-facing icons (legacy + adaptive fg) are therefore
generated from a "safe" variant: the cream background stays full-bleed,
but the whole motif group is uniformly scaled (relative layout, colors
and pixel feel unchanged) and centered so every motif pixel lies within
the central circle of radius SAFE_RADIUS (200px = 78% of the width), so
circle / squircle / rounded-square masks cannot clip it.
The store master icon-512.png keeps the ORIGINAL full-bleed design:
store surfaces do not circle-crop app icons, and a 20%-radius
rounded-rect mask (Play style) was verified to clip 0 motif pixels.
TV banner / OUYA also keep the original (shown unmasked).
"""
from PIL import Image, ImageDraw
import math, os, shutil

BASE = os.path.expanduser("~/workspace/nes-emu-build")
ICONS_DIR = os.path.join(BASE, "repo/NES.emu/res/icons")
STORE_DIR = os.path.join(BASE, "store-assets")
MASTER_PATH = os.path.join(STORE_DIR, "icon-free-1d.png")

CREAM = (240, 230, 205, 255)
BURGUNDY = (116, 20, 38, 255)   # cross / text
RED = (165, 30, 52, 255)        # circles / underline

MASTER = Image.open(MASTER_PATH).convert("RGBA")
assert MASTER.size == (512, 512), MASTER.size

SAFE_RADIUS = 200  # px from canvas center; 2*200/512 = 78% of width


def _motif_radius(img, cx, cy):
    px = img.load()
    W, H = img.size
    return max(math.hypot(x - cx, y - cy)
               for y in range(H) for x in range(W) if px[x, y] != CREAM)


def build_safe_master():
    """Uniformly scale the motif group so all motifs fit inside the
    central SAFE_RADIUS circle, centered on a full-bleed cream canvas."""
    W, H = MASTER.size
    px = MASTER.load()
    pts = [(x, y) for y in range(H) for x in range(W) if px[x, y] != CREAM]
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    cx, cy = (x0 + x1) / 2.0, (y0 + y1) / 2.0
    maxr = max(math.hypot(x - cx, y - cy) for x, y in pts)
    crop = MASTER.crop((x0, y0, x1 + 1, y1 + 1))
    f = SAFE_RADIUS / maxr
    for _ in range(20):
        nw, nh = round(crop.width * f), round(crop.height * f)
        img = Image.new("RGBA", (W, H), CREAM)
        img.paste(crop.resize((nw, nh), Image.NEAREST),
                  (round(W / 2 - nw / 2), round(H / 2 - nh / 2)))
        if _motif_radius(img, (W - 1) / 2, (H - 1) / 2) <= SAFE_RADIUS + 2:
            return img
        f *= 0.99
    raise RuntimeError("safe master did not converge")


SAFE = build_safe_master()


def scaled(size):
    return MASTER.resize((size, size), Image.NEAREST)


def scaled_safe(size):
    return SAFE.resize((size, size), Image.NEAREST)


def fg_icon(size):
    """Adaptive foreground: safe-zone design inside the 68% area on
    transparency; the cream bg layer shows through as matching margins.
    Motif radius becomes 0.68 * 200/512 * 108dp = 28.7dp, inside the
    33dp adaptive-icon safe zone, so no mask shape can clip a motif."""
    art = round(size * 0.68)
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    off = (size - art) // 2
    img.paste(scaled_safe(art), (off, off))
    return img


FONT = {
    "B": ["11110", "10001", "10001", "11110", "10001", "10001", "11110"],
    "i": ["00100", "00000", "01100", "00100", "00100", "00100", "01110"],
    "t": ["00100", "00100", "01110", "00100", "00100", "00101", "00010"],
    "N": ["10001", "11001", "10101", "10011", "10001", "10001", "10001"],
    "E": ["11111", "10000", "10000", "11110", "10000", "10000", "11111"],
    "S": ["01111", "10000", "10000", "01110", "00001", "00001", "11110"],
}


def draw_text(d, text, x, y, unit, color):
    cx = x
    for ch in text:
        glyph = FONT[ch]
        for row, line in enumerate(glyph):
            for col, bit in enumerate(line):
                if bit == "1":
                    d.rectangle([cx + col * unit, y + row * unit,
                                 cx + (col + 1) * unit - 1, y + (row + 1) * unit - 1],
                                fill=color)
        cx += 6 * unit
    return cx - x - unit  # text width


def banner(w, h, art_size, art_x, font_unit, path, fmt):
    img = Image.new("RGBA", (w, h), CREAM)
    art_y = (h - art_size) // 2
    img.paste(scaled(art_size), (art_x, art_y))
    d = ImageDraw.Draw(img)
    text = "BitNES"
    tw = 35 * font_unit
    area_x0 = art_x + art_size
    tx = area_x0 + (w - area_x0 - tw) / 2.0
    ty = (h - 7 * font_unit) / 2.0
    draw_text(d, text, tx, ty, font_unit, BURGUNDY)
    d.rectangle([tx, ty + 8.5 * font_unit, tx + tw, ty + 9.5 * font_unit], fill=RED)
    if fmt == "WEBP":
        img.convert("RGB").save(path, "WEBP", quality=95)
    else:
        img.convert("RGB").save(path, "PNG")


def main():
    # Play store master icon: exact copy of the confirmed design
    # (store surfaces are not circle-masked; see docstring)
    shutil.copyfile(MASTER_PATH, os.path.join(STORE_DIR, "icon-512.png"))

    # Safe-zone variant used for all launcher-facing icons
    SAFE.save(os.path.join(STORE_DIR, "icon-safe-512.png"), "PNG")

    # Legacy launcher icons (from the safe variant, so launcher masks
    # cannot clip the motifs)
    for s in (48, 64, 72, 96, 144, 192):
        scaled_safe(s).save(os.path.join(ICONS_DIR, f"icon-{s}.png"), "PNG")

    # Adaptive icon layers
    Image.new("RGB", (216, 216), CREAM[:3]).save(
        os.path.join(ICONS_DIR, "adaptive-icon-bg.webp"), "WEBP", quality=95)
    for s in (216, 324, 432):
        fg_icon(s).save(os.path.join(ICONS_DIR, f"adaptive-icon-fg-{s}.webp"),
                        "WEBP", quality=95)

    # TV banner 320x180 and OUYA icon 732x412
    banner(320, 180, 140, 10, 4, os.path.join(ICONS_DIR, "tv-banner.webp"), "WEBP")
    banner(732, 412, 340, 20, 9, os.path.join(ICONS_DIR, "ouya_icon.png"), "PNG")

    print("icons v2 generated")


if __name__ == "__main__":
    main()
