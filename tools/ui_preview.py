#!/usr/bin/env python3
"""
ui_preview.py - 按固件里 ui.c 的同一套坐标/配色渲染 240x135 界面预览图
（用于设计评审，不参与固件运行）
"""
from PIL import Image, ImageDraw, ImageFont

S = 4  # supersample
W, H = 240, 135
BG = (5, 7, 12)
PANEL = (10, 17, 28)
PANEL2 = (14, 24, 38)
LINE = (20, 36, 58)
TEXT = (215, 230, 245)
DIM = (90, 114, 136)
CYAN = (34, 224, 255)
MAGENTA = (255, 46, 136)
LIME = (156, 255, 61)
AMBER = (255, 176, 32)
RED = (255, 74, 61)
BLUE = (61, 165, 255)
VIOLET = (167, 123, 255)

CH_COLOR = [BLUE, BLUE, CYAN, CYAN, CYAN, CYAN, LIME, LIME,
            VIOLET, RED, AMBER, AMBER, AMBER, MAGENTA, MAGENTA, MAGENTA]

F8 = ImageFont.truetype("C:/Windows/Fonts/consola.ttf", 8 * S)
F10 = ImageFont.truetype("C:/Windows/Fonts/consola.ttf", 10 * S)
F12 = ImageFont.truetype("C:/Windows/Fonts/consola.ttf", 12 * S)


def px(v):
    return v * S


def rect(d, x, y, w, h, fill=None, outline=None, r=2, width=1):
    d.rounded_rectangle([px(x), px(y), px(x + w) - 1, px(y + h) - 1],
                        radius=px(r), fill=fill, outline=outline, width=px(width))


def text(d, x, y, s, font, color):
    d.text((px(x), px(y)), s, font=font, fill=color)


img = Image.new("RGB", (W * S, H * S), BG)
d = ImageDraw.Draw(img)

# subtle vertical gradient
for y in range(H * S):
    t = y / (H * S)
    c = (int(5 + 4 * t), int(7 + 6 * t), int(12 + 10 * t))
    d.line([(0, y), (W * S, y)], fill=c)

# header
rect(d, 3, 3, 26, 12, fill=CYAN, r=1)
text(d, 7, 4, "SF2", F8, (0, 16, 24))
text(d, 33, 3, "cannon_in_d.mid", F10, TEXT)
tb = "01:24/03:12"
tw = d.textlength(tb, font=F10) / S
text(d, 237 - tw, 3, tb, F10, CYAN)
d.line([px(3), px(16), px(237), px(16)], fill=LINE)

LEVEL = [72, 0, 90, 40, 66, 20, 0, 55, 30, 88, 62, 0, 74, 50, 36, 0]
PEAK = [80, 0, 96, 52, 74, 30, 0, 63, 40, 95, 70, 0, 84, 60, 44, 0]
PROG = ["P0", "P32", "P48", "P80", "P73", "P24", "P33", "P0",
        "P52", "DR", "P0", "P0", "P0", "P0", "P0", "P0"]

CELL_W, CELL_H, BAR_X, BAR_W, BAR_TOP, BAR_H = 30, 39, 19, 8, 3, 31
for ch in range(16):
    col, row = ch & 7, ch >> 3
    x = 2 + col * CELL_W
    y = 18 + row * CELL_H
    rect(d, x, y, CELL_W - 2, CELL_H - 2, fill=PANEL, outline=LINE, r=2)
    text(d, x + 3, y + 1, str(ch + 1), F8, CH_COLOR[ch])
    text(d, x + 3, y + 22, PROG[ch], F8, DIM)
    rect(d, x + BAR_X, y + BAR_TOP, BAR_W, BAR_H, fill=PANEL2, r=1)
    h = max(2, int(2 + LEVEL[ch] * (BAR_H - 2) / 100))
    if LEVEL[ch] > 0:
        rect(d, x + BAR_X, y + BAR_TOP + BAR_H - h, BAR_W, h, fill=CH_COLOR[ch], r=1)
    ph = max(2, int(1 + PEAK[ch] * (BAR_H - 1) / 100))
    if PEAK[ch] > 0:
        rect(d, x + BAR_X, y + BAR_TOP + BAR_H - ph, BAR_W, 2, fill=(255, 255, 255), r=0)

# scope
d.line([px(3), px(106), px(237), px(106)], fill=(15, 28, 43))
import math
pts = []
for i in range(96):
    v = math.sin(i * 0.35) * 0.55 + math.sin(i * 0.13) * 0.3
    pts.append((px(3 + i * 234 / 95), px(106 - v * 8)))
d.line(pts, fill=CYAN, width=S, joint="curve")

# progress
rect(d, 3, 118, 234, 3, fill=PANEL2, r=1)
rect(d, 3, 118, int(234 * 0.44), 3, fill=CYAN, r=1)

# footer
text(d, 3, 123, "PLAY", F8, LIME)
text(d, 44, 123, "128 BPM", F8, DIM)
text(d, 110, 123, "VOL 75", F8, DIM)
text(d, 152, 123, "TAB LIB  SPC PAUSE", F8, DIM)

img = img.resize((W * 2, H * 2), Image.LANCZOS)
img.save("docs/ui_preview.png")
print("saved docs/ui_preview.png", img.size)
