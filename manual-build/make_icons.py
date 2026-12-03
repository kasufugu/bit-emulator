#!/usr/bin/env python3
"""BitNES original icon/banner generator.

Design: chunky 8-bit pixel-art game cartridge (original proportions/colors)
on a deep-indigo background. No console/controller likeness, no original
NES.emu artwork. Drawn on a 48-unit grid and scaled per output size.
"""
from PIL import Image, ImageDraw
import os

INK    = (16, 19, 42, 255)     # outline
BG     = (34, 40, 78, 255)     # deep indigo
BG_BIT = (49, 58, 107, 255)    # subtle background pixel
BODY   = (223, 227, 240, 255)  # cartridge body
GRIP   = (201, 206, 224, 255)  # grip band
RIDGE  = (166, 173, 198, 255)  # grip ridges / seam
LABEL  = (20, 184, 220, 255)   # cyan label
LABEL_D= (11, 135, 166, 255)   # label dark band
YELLOW = (255, 210, 63, 255)
WHITE  = (255, 255, 255, 255)
SLOT   = (58, 64, 102, 255)    # connector slot

ICONS_DIR = os.path.expanduser("~/workspace/nes-emu-build/repo/NES.emu/res/icons")
STORE_DIR = os.path.expanduser("~/workspace/nes-emu-build/store-assets")


class Canvas:
    def __init__(self, w, h):
        self.img = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        self.d = ImageDraw.Draw(self.img)

    def rect(self, x0, y0, x1, y1, color):
        self.d.rectangle([x0, y0, x1 - 1, y1 - 1], fill=color)


def draw_cartridge(cv: Canvas, ox, oy, unit):
    """Draw the cartridge with its 48-unit grid origin at (ox, oy); unit = px per grid unit."""
    def R(x0, y0, x1, y1, color):
        cv.rect(ox + x0 * unit, oy + y0 * unit, ox + x1 * unit, oy + y1 * unit, color)

    # body
    R(11, 6, 37, 42, INK)
    R(13, 8, 35, 40, BODY)
    # grip band + ridges
    R(13, 8, 35, 16, GRIP)
    for x in (16, 19, 22, 25, 28, 31):
        R(x, 9, x + 1, 15, RIDGE)
    # label
    R(16, 19, 32, 33, LABEL)
    R(16, 30, 32, 33, LABEL_D)
    # label motif: dark diamond with yellow core and white center
    cx, cy = 24, 24
    for dy in range(-4, 5):
        w = 4 - abs(dy)
        R(cx - w, cy + dy, cx + w + 1, cy + dy + 1, INK)
    for dy in range(-2, 3):
        w = 2 - abs(dy)
        R(cx - w, cy + dy, cx + w + 1, cy + dy + 1, YELLOW)
    R(cx, cy, cx + 1, cy + 1, WHITE)
    # sparkles on the label
    for (sx, sy) in ((18, 21), (29, 27)):
        R(sx, sy - 1, sx + 1, sy + 2, WHITE)
        R(sx - 1, sy, sx + 2, sy + 1, WHITE)
    # seam + screws
    R(13, 34, 35, 35, RIDGE)
    R(15, 36, 17, 38, INK)
    R(31, 36, 33, 38, INK)
    # bottom connector slot with gold pins
    R(20, 37, 28, 40, SLOT)
    for x in (21, 23, 25):
        R(x, 37, x + 1, 40, YELLOW)


def full_icon(size):
    cv = Canvas(size, size)
    cv.rect(0, 0, size, size, BG)
    u = size / 48.0
    # subtle background "bits"
    for (x, y) in ((4, 4), (42, 9), (5, 39), (41, 41), (38, 3), (8, 42)):
        cv.rect(x * u, y * u, (x + 2) * u, (y + 2) * u, BG_BIT)
    draw_cartridge(cv, 0, 0, u)
    return cv.img


def fg_icon(size):
    cv = Canvas(size, size)
    scale = 0.68  # adaptive-icon safe zone
    art = size * scale
    off = (size - art) / 2.0
    draw_cartridge(cv, off, off, art / 48.0)
    return cv.img


def bg_icon(size):
    cv = Canvas(size, size)
    cv.rect(0, 0, size, size, BG)
    return cv.img


FONT = {
    "B": ["11110", "10001", "10001", "11110", "10001", "10001", "11110"],
    "i": ["00100", "00000", "01100", "00100", "00100", "00100", "01110"],
    "t": ["00100", "00100", "01110", "00100", "00100", "00101", "00010"],
    "N": ["10001", "11001", "10101", "10011", "10001", "10001", "10001"],
    "E": ["11111", "10000", "10000", "11110", "10000", "10000", "11111"],
    "S": ["01111", "10000", "10000", "01110", "00001", "00001", "11110"],
}


def draw_text(cv: Canvas, text, x, y, unit, color):
    cx = x
    for ch in text:
        glyph = FONT[ch]
        for row, line in enumerate(glyph):
            for col, bit in enumerate(line):
                if bit == "1":
                    cv.rect(cx + col * unit, y + row * unit,
                            cx + (col + 1) * unit, y + (row + 1) * unit, color)
        cx += 6 * unit
    return cx - x - unit  # text width


def banner(w, h, cart_h, font_unit, path, fmt):
    cv = Canvas(w, h)
    cv.rect(0, 0, w, h, BG)
    u = w / 160.0
    for (x, y) in ((6, 6), (150, 12), (10, 78), (146, 74)):
        cv.rect(x * u, y * u, (x + 3) * u, (y + 3) * u, BG_BIT)
    # cartridge art on the left
    art_off_x = (h - cart_h) / 2.0
    draw_cartridge(cv, art_off_x, (h - cart_h) / 2.0, cart_h / 48.0)
    cart_right = art_off_x + 37 * (cart_h / 48.0)
    # text on the right
    text = "BitNES"
    tw = 6 * 6 * font_unit - font_unit
    tx = cart_right + (w - cart_right - tw) / 2.0
    ty = (h - 7 * font_unit) / 2.0
    draw_text(cv, text, tx, ty, font_unit, WHITE)
    cv.rect(tx, ty + 8.5 * font_unit, tx + tw, ty + 9.5 * font_unit, LABEL)
    if fmt == "WEBP":
        cv.img.convert("RGB").save(path, "WEBP", quality=95)
    else:
        cv.img.convert("RGB").save(path, "PNG")


def main():
    os.makedirs(STORE_DIR, exist_ok=True)

    # Play store master icon
    full_icon(512).save(os.path.join(STORE_DIR, "icon-512.png"), "PNG")

    # Legacy launcher icons
    for s in (48, 64, 72, 96, 144, 192):
        full_icon(s).save(os.path.join(ICONS_DIR, f"icon-{s}.png"), "PNG")

    # Adaptive icon layers
    bg_icon(216).convert("RGB").save(os.path.join(ICONS_DIR, "adaptive-icon-bg.webp"), "WEBP", quality=95)
    for s in (216, 324, 432):
        fg_icon(s).save(os.path.join(ICONS_DIR, f"adaptive-icon-fg-{s}.webp"), "WEBP", quality=95)

    # TV banner 320x180 and OUYA icon 732x412
    banner(320, 180, 150, 4, os.path.join(ICONS_DIR, "tv-banner.webp"), "WEBP")
    banner(732, 412, 340, 9, os.path.join(ICONS_DIR, "ouya_icon.png"), "PNG")

    print("icons generated")


if __name__ == "__main__":
    main()
