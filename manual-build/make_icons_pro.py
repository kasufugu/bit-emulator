#!/usr/bin/env python3
"""BitNES Pro icon generator — gold version of the confirmed design.

Same layout as store-assets/icon-free-1d.png (free version master),
recolored to a gold palette (PPSSPP Gold style):
  cream background   -> rich gold background
  burgundy cross     -> dark bronze
  red circles        -> bronze gold
  gold accent dot    -> pale highlight
  dark accent dot    -> darkest bronze

Outputs mirror manual/make_icons_v2.py (into repo/NES.emu/res/icons),
plus:
  store-assets/icon-pro-512.png         (Pro store master, full-bleed)
  store-assets/icon-pro-safe-512.png    (safe-zone variant)
  store-assets/icon-pro-mask-preview.png (circle/squircle mask check)

Run manual/make_icons_v2.py afterwards to restore the free icons.
"""
from PIL import Image, ImageDraw
import math, os

BASE = os.path.expanduser("~/workspace/nes-emu-build")
ICONS_DIR = os.path.join(BASE, "repo/NES.emu/res/icons")
STORE_DIR = os.path.join(BASE, "store-assets")
MASTER_PATH = os.path.join(STORE_DIR, "icon-free-1d.png")

REMAP = {
    (240, 230, 205, 255): (243, 205, 108, 255),   # cream bg -> gold bg
    (116, 20, 38, 255):   (96, 62, 6, 255),       # burgundy cross -> dark bronze
    (165, 30, 52, 255):   (176, 124, 22, 255),    # red circles -> bronze gold
    (198, 148, 44, 255):  (255, 242, 190, 255),   # gold dot -> pale highlight
    (43, 38, 34, 255):    (58, 40, 4, 255),       # dark dot -> darkest bronze
}
BG = REMAP[(240, 230, 205, 255)]
BRONZE = REMAP[(116, 20, 38, 255)]
GOLD = REMAP[(165, 30, 52, 255)]

src = Image.open(MASTER_PATH).convert("RGBA")
assert src.size == (512, 512)
px = src.load()
MASTER = Image.new("RGBA", src.size)
mpx = MASTER.load()
for y in range(512):
    for x in range(512):
        mpx[x, y] = REMAP[px[x, y]]

SAFE_RADIUS = 200


def _motif_radius(img, cx, cy):
    p = img.load()
    W, H = img.size
    return max(math.hypot(x - cx, y - cy)
               for y in range(H) for x in range(W) if p[x, y] != BG)


def build_safe_master():
    W, H = MASTER.size
    p = MASTER.load()
    pts = [(x, y) for y in range(H) for x in range(W) if p[x, y] != BG]
    xs = [q[0] for q in pts]
    ys = [q[1] for q in pts]
    x0, x1, y0, y1 = min(xs), max(xs), min(ys), max(ys)
    cx, cy = (x0 + x1) / 2.0, (y0 + y1) / 2.0
    maxr = max(math.hypot(x - cx, y - cy) for x, y in pts)
    crop = MASTER.crop((x0, y0, x1 + 1, y1 + 1))
    f = SAFE_RADIUS / maxr
    for _ in range(20):
        nw, nh = round(crop.width * f), round(crop.height * f)
        img = Image.new("RGBA", (W, H), BG)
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
    "P": ["11110", "10001", "10001", "11110", "10000", "10000", "10000"],
    "r": ["00000", "00000", "10110", "11001", "10000", "10000", "10000"],
    "o": ["00000", "00000", "01110", "10001", "10001", "10001", "01110"],
    " ": ["00000", "00000", "00000", "00000", "00000", "00000", "00000"],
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
    return cx - x - unit


def banner(w, h, art_size, art_x, font_unit, path, fmt):
    img = Image.new("RGBA", (w, h), BG)
    art_y = (h - art_size) // 2
    img.paste(scaled(art_size), (art_x, art_y))
    d = ImageDraw.Draw(img)
    text = "BitNES Pro"
    tw = (6 * len(text) - 1) * font_unit
    area_x0 = art_x + art_size
    tx = area_x0 + (w - area_x0 - tw) / 2.0
    ty = (h - 7 * font_unit) / 2.0
    draw_text(d, text, tx, ty, font_unit, BRONZE)
    d.rectangle([tx, ty + 8.5 * font_unit, tx + tw, ty + 9.5 * font_unit], fill=GOLD)
    if fmt == "WEBP":
        img.convert("RGB").save(path, "WEBP", quality=95)
    else:
        img.convert("RGB").save(path, "PNG")


def mask_preview():
    """Apply circle + squircle masks to the safe master; count motif
    pixels that would be clipped (must be 0) and save a preview."""
    S = 512
    cx = cy = (S - 1) / 2.0
    p = SAFE.load()
    clipped = {"circle": 0, "squircle": 0}
    preview = Image.new("RGBA", (S * 2 + 24, S), (255, 255, 255, 255))
    for idx, kind in enumerate(("circle", "squircle")):
        tile = Image.new("RGBA", (S, S), (230, 230, 230, 255))
        tp = tile.load()
        for y in range(S):
            for x in range(S):
                nx, ny = (x - cx) / cx, (y - cy) / cy
                if kind == "circle":
                    inside = nx * nx + ny * ny <= 1.0
                else:  # superellipse n=4
                    inside = abs(nx) ** 4 + abs(ny) ** 4 <= 1.0
                if inside:
                    tp[x, y] = p[x, y]
                elif p[x, y] != BG:
                    clipped[kind] += 1
        preview.paste(tile, (idx * (S + 24), 0))
    preview.save(os.path.join(STORE_DIR, "icon-pro-mask-preview.png"), "PNG")
    return clipped


def main():
    MASTER.save(os.path.join(STORE_DIR, "icon-pro-512.png"), "PNG")
    SAFE.save(os.path.join(STORE_DIR, "icon-pro-safe-512.png"), "PNG")
    for s in (48, 64, 72, 96, 144, 192):
        scaled_safe(s).save(os.path.join(ICONS_DIR, f"icon-{s}.png"), "PNG")
    Image.new("RGB", (216, 216), BG[:3]).save(
        os.path.join(ICONS_DIR, "adaptive-icon-bg.webp"), "WEBP", quality=95)
    for s in (216, 324, 432):
        fg_icon(s).save(os.path.join(ICONS_DIR, f"adaptive-icon-fg-{s}.webp"),
                        "WEBP", quality=95)
    banner(320, 180, 120, 8, 3, os.path.join(ICONS_DIR, "tv-banner.webp"), "WEBP")
    banner(732, 412, 300, 20, 6, os.path.join(ICONS_DIR, "ouya_icon.png"), "PNG")
    clipped = mask_preview()
    print("pro icons generated; mask clipped pixels:", clipped)
    assert clipped["circle"] == 0 and clipped["squircle"] == 0


if __name__ == "__main__":
    main()
