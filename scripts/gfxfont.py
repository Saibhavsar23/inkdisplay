"""Measures text the way the display does, using the font bitmaps in fonts.h.
Used by make_summary.py (does the AI text fit?) and preview.py (drawing). No extra packages needed.

The wrap() here works like wrapLines() in grad_display.ino: keep the two the same.
"""

import re
from functools import lru_cache
from pathlib import Path

FONTS_H = Path(__file__).resolve().parent.parent / "firmware" / "grad_display" / "fonts.h"


@lru_cache(maxsize=1)
def fonts():
    src = FONTS_H.read_text()
    out = {}
    for name in re.findall(r"const GFXfont (\w+) PROGMEM", src):
        bm = re.search(rf"{name}Bitmaps\[\] PROGMEM = \{{(.*?)\}};", src, re.S).group(1)
        gl = re.search(rf"{name}Glyphs\[\] PROGMEM = \{{(.*?)\n\}};", src, re.S).group(1)
        hdr = re.search(rf"const GFXfont {name} PROGMEM = \{{.*?, (0x\w+), (0x\w+), (\d+)\}}", src)
        out[name] = {
            "bitmap": [int(b, 16) for b in re.findall(r"0x[0-9A-F]{2}", bm)],
            "glyphs": [tuple(map(int, g)) for g in re.findall(r"\{(\d+), (\d+), (\d+), (\d+), (-?\d+), (-?\d+)\}", gl)],
            "first": int(hdr.group(1), 16), "last": int(hdr.group(2), 16),
        }
    return out


def glyph(font, ch):
    f = fonts()[font]
    c = ord(ch)
    return f["glyphs"][c - f["first"]] if f["first"] <= c <= f["last"] else None


def bounds(text, font, x=0, y=100):
    """(left, top, width, height) like Adafruit GFX getTextBounds."""
    minx = miny = 10**9
    maxx = maxy = -10**9
    for ch in text:
        g = glyph(font, ch)
        if not g:
            continue
        _, w, h, adv, xo, yo = g
        if w and h:
            minx, miny = min(minx, x + xo), min(miny, y + yo)
            maxx, maxy = max(maxx, x + xo + w - 1), max(maxy, y + yo + h - 1)
        x += adv
    if maxx < minx:
        return x, y, 0, 0
    return minx, miny, maxx - minx + 1, maxy - miny + 1


def width(text, font):
    return bounds(text, font)[2]


def wrap(text, font, max_w, n):
    """Word-wrap onto up to n lines. Returns (lines, fits): fits is False if it had to cut with '...'."""
    lines, line = [""] * n, 0
    for word in text.split():
        cur = lines[line]
        trial = f"{cur} {word}" if cur else word
        if width(trial, font) <= max_w:
            lines[line] = trial
            continue
        if line < n - 1 and cur and width(word, font) <= max_w:
            line += 1
            lines[line] = word
            continue
        cur = trial
        while cur and width(cur + "...", font) > max_w:
            cur = cur[:-1]
        lines[line] = cur.strip() + "..."
        return lines, False
    return lines, True


def fits(text, font, max_w, n):
    return wrap(text, font, max_w, n)[1]


# The text boxes on the screen: (font, width, lines), tried in order, biggest font first.
# Keep in step with grad_display.ino (RAIN_* and the bottom text).
PILL_WIDEST = "News 3/3"
BOTTOM_X = 20 + width(PILL_WIDEST, "InterSmallBold") + 20 + 12
BOTTOM = [("InterBody", 772 - BOTTOM_X, 2), ("InterSmall", 772 - BOTTOM_X, 2)]
STORM = [("InterBody", 380, 4), ("InterSmall", 380, 5)]


def fits_box(text, box):
    """True if the text fits the box in at least its smallest font."""
    return any(fits(text, font, w, n) for font, w, n in box)
