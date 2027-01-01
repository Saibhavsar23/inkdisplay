"""Draws a PNG preview of the e-paper screen on your computer, using the real font
bitmaps from fonts.h, today's forecast and summary.json. The layout numbers here copy
the drawing code in grad_display.ino: if you change one, change the other.

Usage: python scripts/preview.py [out.png] [--hour H] [--dry]   (needs Pillow)
  --hour H  pretend it's H o'clock (0-23), e.g. 9 for the morning text
  --dry     pretend there's no rain or snow coming
  --chances 0,26,0,0,0,32,0  pretend there's no storm, only these chances for the 7 days
  --maybe   show a storm that has become less likely;  --night  show one that's only at night
  --stale T show the "weather update failed" line, with T as when the saved forecast is from
  --alert T show the alert banner with text T (the board works out its own alerts)
"""

import json
import math
import re
import sys
import urllib.request
from datetime import datetime, timedelta
from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
BLACK, WHITE = 0, 255


def load_fonts():
    src = (ROOT / "firmware" / "grad_display" / "fonts.h").read_text()
    fonts = {}
    for name in re.findall(r"const GFXfont (\w+) PROGMEM", src):
        bm = re.search(rf"{name}Bitmaps\[\] PROGMEM = \{{(.*?)\}};", src, re.S).group(1)
        gl = re.search(rf"{name}Glyphs\[\] PROGMEM = \{{(.*?)\n\}};", src, re.S).group(1)
        hdr = re.search(rf"const GFXfont {name} PROGMEM = \{{.*?, (0x\w+), (0x\w+), (\d+)\}}", src)
        fonts[name] = {
            "bitmap": [int(b, 16) for b in re.findall(r"0x[0-9A-F]{2}", bm)],
            "glyphs": [tuple(map(int, g)) for g in re.findall(r"\{(\d+), (\d+), (\d+), (\d+), (-?\d+), (-?\d+)\}", gl)],
            "first": int(hdr.group(1), 16), "last": int(hdr.group(2), 16),
        }
    return fonts


class Screen:
    """Just enough of Adafruit GFX to draw the layout."""

    def __init__(self):
        self.img = Image.new("L", (792, 272), WHITE)
        self.d = ImageDraw.Draw(self.img)
        self.fonts = load_fonts()
        self.font, self.color, self.cx, self.cy = None, BLACK, 0, 0

    def set_font(self, name): self.font = self.fonts[name]
    def set_color(self, c): self.color = c
    def set_cursor(self, x, y): self.cx, self.cy = x, y

    def glyph(self, ch):
        f = self.font
        c = ord(ch)
        return f["glyphs"][c - f["first"]] if f["first"] <= c <= f["last"] else None

    def bounds(self, s, x, y):
        minx = miny = 10**9; maxx = maxy = -10**9
        for ch in s:
            g = self.glyph(ch)
            if not g: continue
            off, w, h, adv, xo, yo = g
            if w and h:
                minx, miny = min(minx, x + xo), min(miny, y + yo)
                maxx, maxy = max(maxx, x + xo + w - 1), max(maxy, y + yo + h - 1)
            x += adv
        if maxx < minx: return x, y, 0, 0
        return minx, miny, maxx - minx + 1, maxy - miny + 1

    def width(self, s): return self.bounds(s, 0, 100)[2]

    def print(self, s):
        f = self.font
        for ch in s:
            g = self.glyph(ch)
            if not g: continue
            off, w, h, adv, xo, yo = g
            bit = 0
            for yy in range(h):
                for xx in range(w):
                    if f["bitmap"][off + bit // 8] & (0x80 >> (bit % 8)):
                        self.img.putpixel((self.cx + xo + xx, self.cy + yo + yy), self.color) \
                            if 0 <= self.cx + xo + xx < 792 and 0 <= self.cy + yo + yy < 272 else None
                    bit += 1
            self.cx += adv

    # shapes
    def fill_circle(self, x, y, r, c): self.d.ellipse([x - r, y - r, x + r, y + r], fill=c)
    def line(self, x0, y0, x1, y1, c=BLACK): self.d.line([x0, y0, x1, y1], fill=c)
    def fill_rect(self, x, y, w, h, c): self.d.rectangle([x, y, x + w - 1, y + h - 1], fill=c)
    def round_rect(self, x, y, w, h, r, c): self.d.rounded_rectangle([x, y, x + w - 1, y + h - 1], r, outline=c)
    def fill_round_rect(self, x, y, w, h, r, c): self.d.rounded_rectangle([x, y, x + w - 1, y + h - 1], r, fill=c)
    def tri(self, a, b, c, col): self.d.polygon([a, b, c], fill=col)


S = None  # the Screen


# ---- helpers, as in grad_display.ino ----
def draw_centered(s, cx, y):
    x1, _, w, _ = S.bounds(s, 0, y)
    S.set_cursor(cx - w // 2 - x1, y); S.print(s)


def draw_right(s, x, y):
    x1, _, w, _ = S.bounds(s, 0, y)
    S.set_cursor(x - w - x1, y); S.print(s)


def draw_left(s, x, y, max_w, font):
    S.set_font(font)
    if S.width(s) > max_w:
        while s and S.width(s + "...") > max_w: s = s[:-1]
        s = s.strip() + "..."
    x1, _, _, _ = S.bounds(s, 0, y)
    S.set_cursor(x - x1, y); S.print(s)


def draw_fitted(s, cx, y, max_w, big, small):
    S.set_font(big)
    if S.width(s) > max_w:
        S.set_font(small)
        if S.width(s) > max_w:
            while s and S.width(s + "...") > max_w: s = s[:-1]
            s += "..."
    draw_centered(s, cx, y)


def wrap_lines(text, max_w, n):
    lines, line = [""] * n, 0
    for word in text.split():
        cur = lines[line]
        trial = cur + " " + word if cur else word
        if S.width(trial) <= max_w: lines[line] = trial; continue
        if line < n - 1 and cur and S.width(word) <= max_w: line += 1; lines[line] = word; continue
        cur = trial
        while cur and S.width(cur + "...") > max_w: cur = cur[:-1]
        lines[line] = cur.strip() + "..."
        break
    return lines


def fmt_hour(h):
    h %= 24
    return f"{h % 12 or 12} {'AM' if h < 12 else 'PM'}"


def fmt_clock(h, m): return f"{h % 12 or 12}:{m:02d} {'AM' if h < 12 else 'PM'}"


DAYS = ["Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"]


def day_label(w, day, short):
    if day == 0: return "Today"
    if day == 1: return "Tmrw" if short else "Tomorrow"
    names = ["Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"]
    i = (w["weekday"] + day) % 7
    return DAYS[i] if short else names[i]


def describe(c):
    for codes, name in [((0,), "Clear"), ((1,), "Mostly clear"), ((2,), "Partly cloudy"), ((3,), "Overcast"),
                        ((45, 48), "Fog"), (range(51, 58), "Drizzle"), (range(61, 68), "Rain"),
                        (range(71, 78), "Snow"), (range(80, 83), "Showers"), ((85, 86), "Snow showers")]:
        if c in codes: return name
    return "Thunderstorm" if c >= 95 else "Unknown"


def short_sky(c):
    if c <= 1: return "clear"
    if c == 2: return "some sun"
    if c == 3: return "cloudy"
    if c in (45, 48): return "fog"
    if 51 <= c <= 57: return "drizzle"
    if 61 <= c <= 67: return "rain"
    if 71 <= c <= 77 or c in (85, 86): return "snow"
    if 80 <= c <= 82: return "showers"
    return "storms" if c >= 95 else ""


def temp_text(t): return "--" if t is None else f"{t}`"


# ---- icons ----
def thick_line(x0, y0, x1, y1):
    for dx in (-1, 0, 1):
        for dy in (-1, 0, 1): S.line(x0 + dx, y0 + dy, x1 + dx, y1 + dy)


def draw_sun(cx, cy, r):
    S.fill_circle(cx, cy, r, BLACK); S.fill_circle(cx, cy, r - 3, WHITE)
    for i in range(8):
        a = i * math.pi / 4
        thick_line(int(cx + math.cos(a) * (r + 5)), int(cy + math.sin(a) * (r + 5)),
                   int(cx + math.cos(a) * (r + 10)), int(cy + math.sin(a) * (r + 10)))


def draw_moon(cx, cy, r):
    S.fill_circle(cx, cy, r, BLACK); S.fill_circle(cx + r * 2 // 5, cy - r * 2 // 5, r * 4 // 5, WHITE)


def draw_cloud(cx, cy, w):
    big, left, right = w * 3 // 10, w // 5, w * 9 // 50
    bottom = cy + 2 + left
    for t, c in ((3, BLACK), (0, WHITE)):
        S.fill_circle(cx - 2, cy - 6, big + t, c)
        S.fill_circle(cx - w * 13 // 50, cy + 2, left + t, c)
        S.fill_circle(cx + w * 6 // 25, bottom - right, right + t, c)
        S.fill_rect(cx - w * 13 // 50, cy - 2 - t, w // 2, bottom - cy + 2 + 2 * t, c)


def draw_icon(code, day, cx, cy):
    W = 52
    if code <= 1:
        draw_sun(cx, cy, 13) if day else draw_moon(cx, cy, 17)
    elif code == 2:
        draw_sun(cx - 9, cy - 10, 10) if day else draw_moon(cx - 9, cy - 10, 12)
        draw_cloud(cx + 4, cy + 6, W - 8)
    elif code in (45, 48):
        for i in range(3): S.fill_round_rect(cx - 22 + (i % 2) * 6, cy - 12 + i * 11, 40, 4, 2, BLACK)
    else:
        wet = code >= 51
        draw_cloud(cx, cy - 7 if wet else cy, W)
        if not wet: return
        top, x = cy + 12, cx - 12
        snow = 71 <= code <= 77 or code in (85, 86)
        if code >= 95:
            S.tri((cx + 2, top), (cx - 8, top + 13), (cx + 1, top + 13), BLACK)
            S.tri((cx - 1, top + 10), (cx + 8, top + 10), (cx - 4, top + 23), BLACK)
        else:
            for i in range(3):
                if snow: S.fill_circle(x, top + 6 + (i % 2) * 6, 3, BLACK)
                else: thick_line(x + 3, top + 2, x - 2, top + 14)
                x += 12


def mini_cloud(cx, cy):
    S.fill_circle(cx - 5, cy + 1, 4, BLACK); S.fill_circle(cx + 1, cy - 2, 6, BLACK)
    S.fill_circle(cx + 6, cy + 1, 4, BLACK); S.fill_rect(cx - 5, cy + 1, 11, 5, BLACK)


def draw_mini_icon(code, day, cx, cy):
    if code <= 1:
        if day:
            S.fill_circle(cx, cy, 4, BLACK)
            for i in range(8):
                a = i * math.pi / 4
                S.line(int(cx + math.cos(a) * 6), int(cy + math.sin(a) * 6), int(cx + math.cos(a) * 9), int(cy + math.sin(a) * 9))
        else:
            S.fill_circle(cx, cy, 7, BLACK); S.fill_circle(cx + 3, cy - 3, 6, WHITE)
    elif code == 2:
        S.fill_circle(cx - 4, cy - 4, 5, BLACK)
        if not day: S.fill_circle(cx - 2, cy - 6, 4, WHITE)
        S.fill_circle(cx + 1, cy + 1, 7, WHITE); mini_cloud(cx + 2, cy + 3)
    elif code in (45, 48):
        for i in range(3): S.fill_rect(cx - 8 + (i % 2) * 2, cy - 5 + i * 5, 14, 2, BLACK)
    elif code < 51:
        mini_cloud(cx, cy)
    else:
        mini_cloud(cx, cy - 3)
        snow = 71 <= code <= 77 or code in (85, 86)
        for i in (-1, 0, 1):
            x = cx + i * 5
            if code >= 95 and i == 0: S.tri((x + 1, cy + 4), (x - 3, cy + 10), (x + 2, cy + 10), BLACK)
            elif snow: S.fill_circle(x, cy + 8, 1, BLACK)
            else: S.line(x + 1, cy + 5, x - 1, cy + 10); S.line(x + 2, cy + 5, x, cy + 10)


# ---- cards (positions as in grad_display.ino) ----
CARD_Y, CARD_H, CARD_R = 46, 158, 10
DATE_Y, STAMP_Y, STAMP1_Y, STAMP2_Y = 34, 31, 19, 39
CPILL_Y, CPILL_H, CPILL_TEXT_Y = 9, 30, 31
SPLIT, ICON_X, ICON_Y, TEMP_Y, DESC_Y, HL_Y = 222, 59, 108, 130, 166, 192
ROW_Y, ROW_STEP, RUN_LABEL_Y, RUN_Y = 94, 24, 168, 193
BAND_H, HEAD_Y, FACTS_Y = 32, 69, 102
AI_BIG_Y, LINE_BIG, AI_SMALL_Y, LINE_SMALL = 127, 23, 125, 18
PILL_Y, PILL_H, PILL_TEXT_Y, TEXT1_Y, TEXT2_Y = 213, 26, 232, 234, 262
WEA_X, WEA_W, RAIN_X, RAIN_W, PAD = 20, 334, 364, 408, 14
LABEL_Y = CARD_Y + 22


def draw_card(x, w):
    S.round_rect(x, CARD_Y, w, CARD_H, CARD_R, BLACK)
    S.round_rect(x + 1, CARD_Y + 1, w - 2, CARD_H - 2, CARD_R - 1, BLACK)


def wrap_fitted(text, max_w, big, n_big, small, n_small):
    S.set_font(big)
    lines, ok = wrap_lines_ok(text, max_w, n_big)
    if ok: return big, lines
    S.set_font(small)
    return small, wrap_lines_ok(text, max_w, n_small)[0]


def wrap_lines_ok(text, max_w, n):
    lines = wrap_lines(text, max_w, n)
    return lines, not any(l.endswith("...") for l in lines)


def weather_card(w):
    draw_card(WEA_X, WEA_W)
    left_w = SPLIT - 12 - WEA_X - PAD
    evening = w["hour"] * 60 >= 16 * 60 + 30 or w["hour"] < 5
    draw_left(f"Now: {describe(w['code'])}", WEA_X + PAD, LABEL_Y, left_w, "InterSmallBold")
    draw_icon(w["code"], w["is_day"], ICON_X, ICON_Y)
    S.set_font("InterHero")
    t = f"{w['temp']}/"
    tx = min(98, SPLIT - 10 - S.width(t))
    x1, _, _, _ = S.bounds(t, 0, TEMP_Y)
    S.set_cursor(tx - x1, TEMP_Y); S.print(t)
    feels = f"Feels like {w['feels']}`"
    S.set_font("InterBodyBold")
    draw_left(feels, WEA_X + PAD, DESC_Y, left_w, "InterBodyBold" if S.width(feels) <= left_w else "InterSmallBold")
    hl = f"Low tonight {w['tonight']}`" if evening else f"High {w['hi']}`  Low {w['lo']}`"
    hl_w = left_w
    S.set_font("InterBody")
    draw_left(hl, WEA_X + PAD, HL_Y, hl_w, "InterBody" if S.width(hl) <= hl_w else "InterSmall")
    S.line(SPLIT, CARD_Y + 30, SPLIT, CARD_Y + 30 + CARD_H - 44 - 1)
    col_l, col_r = SPLIT + 12, WEA_X + WEA_W - 12
    morning = w["hour"] < 12
    draw_left("Today" if morning else "Tomorrow", col_l, LABEL_Y, col_r - col_l, "InterSmallBold")
    slots = [x for x in (8, 10, 12, 14, 16, 18, 20) if x > w["hour"]][:5] if morning else [7, 14, 17]
    for row, hour in enumerate(slots):
        temp, code = w["hours"].get((0 if morning else 1, hour), (None, 3))
        y = ROW_Y + row * ROW_STEP
        draw_left(f"{hour % 12 or 12}{'a' if hour < 12 else 'p'}", col_l, y, 40, "InterSmall")
        draw_mini_icon(code, 7 <= hour <= 17, col_l + 50, y - 6)
        S.set_font("InterBodyBold"); draw_right("--" if temp is None else f"{round(temp)}`", col_r, y)
    if morning: return
    draw_left(f"Run {w['run_time']}", col_l, RUN_LABEL_Y, col_r - col_l, "InterSmall")
    if w["run_chance"] >= 30:
        S.set_font("InterSmallBold"); draw_right(f"{w['run_chance']}%", col_r, RUN_LABEL_Y)
    else:
        draw_mini_icon(w["run_code"], True, col_r - 10, RUN_LABEL_Y - 6)
    draw_left(temp_text(w["run_temp"]), col_l, RUN_Y, 50, "InterBodyBold")
    S.set_font("InterSmall"); draw_right(f"feels {temp_text(w['run_feels'])}", col_r, RUN_Y)


def countdown_pill(d, label, left, right):
    title = label[:1].upper() + label[1:]
    if d > 0:
        days = f"{d} {'day' if d == 1 else 'days'}"
        options = [f"{days} to {label}", f"{days} to go", days]
    elif d == 0:
        options = [f"{title} day!", "Today!"]
    elif label == "graduation":
        options = ["Congrats, graduate!", "Congrats!"]
    else:
        options = [f"{title} has passed", "Passed"]
    cap = label == "graduation"
    cap_space = CAP_W + 8 if cap else 0
    S.set_font("InterBodyBold")
    for o in options:
        tw = S.width(o)
        pw = tw + 22 + cap_space
        if pw > right - left: continue
        px = (left + right - pw) // 2
        S.fill_round_rect(px, CPILL_Y, pw, CPILL_H, CPILL_H // 2, BLACK)
        if cap: grad_cap(px + 12, CPILL_Y + CPILL_H // 2)
        S.set_color(WHITE); draw_centered(o, px + 11 + cap_space + tw // 2, CPILL_TEXT_Y); S.set_color(BLACK)
        return


CAP_W = 26


def grad_cap(x, cy):
    S.fill_round_rect(x + 7, cy - 2, 13, 9, 3, WHITE)
    S.tri((x - 1, cy - 4), (x + 13, cy - 12), (x + 27, cy - 4), BLACK)
    S.tri((x - 1, cy - 4), (x + 13, cy + 4), (x + 27, cy - 4), BLACK)
    S.tri((x + 1, cy - 4), (x + 13, cy - 10), (x + 25, cy - 4), WHITE)
    S.tri((x + 1, cy - 4), (x + 13, cy + 2), (x + 25, cy - 4), WHITE)
    S.line(x + 22, cy - 4, x + 22, cy + 5, WHITE); S.line(x + 23, cy - 4, x + 23, cy + 5, WHITE)
    S.fill_rect(x + 21, cy + 5, 4, 4, WHITE)


def quiet_forecast(w, cx, max_w):
    n = w.get("overnight")
    if n:
        draw_icon(61, False, cx, 104)
        S.set_font("InterBodyBold"); draw_centered(f"{n['type']} at night", cx, 158)
        t = lambda d, h: fmt_hour(h) if d == 0 else f"{day_label(w, d, True)} {fmt_hour(h)}"
        draw_fitted(f"{t(n['start_day'], n['start_hour'])} - {t(n['end_day'], n['end_hour'])}, {n['chance']}% chance",
                    cx, 186, max_w, "InterBody", "InterSmall")
        return
    best = w["chances"]
    top = max(best)
    if top < 20:
        draw_sun(cx, 106, 12)
        S.set_font("InterBodyBold"); draw_centered("Dry all week", cx, 158)
        draw_fitted("Under a 20% chance every day", cx, 186, max_w, "InterBody", "InterSmall")
        return
    draw_icon(2, True, cx, 104)
    S.set_font("InterBodyBold")
    draw_centered("No rain or snow likely" if top < 50 else "Rain or snow possible", cx, 158)
    S.set_font("InterBody")
    for count in (3, 2, 1):
        picks = sorted(sorted((d for d in range(7) if best[d] >= 20), key=lambda d: -best[d])[:count])
        line = ("Small chance: " if top < 50 else "Chance: ") + ", ".join(f"{day_label(w, d, True)} {best[d]}%" for d in picks)
        if S.width(line) <= max_w: break
    draw_fitted(line, cx, 186, max_w, "InterBody", "InterSmall")


def rain_card(w, ai_text):
    x, max_w, cx = RAIN_X + PAD, RAIN_W - 2 * PAD, RAIN_X + RAIN_W // 2
    s = w["storm"]
    if not s:
        draw_card(RAIN_X, RAIN_W)
        draw_left("Next rain", x, LABEL_Y, max_w, "InterSmallBold")
        quiet_forecast(w, cx, max_w)
        return
    S.fill_round_rect(RAIN_X, CARD_Y, RAIN_W, CARD_H, CARD_R, BLACK)
    S.fill_round_rect(RAIN_X + 2, CARD_Y + BAND_H, RAIN_W - 4, CARD_H - BAND_H - 2, CARD_R - 2, WHITE)
    now = s["start_day"] == 0 and s["start_hour"] <= w["hour"]
    frm = "now" if now else (f"today {fmt_hour(s['start_hour'])}" if s["start_day"] == 0
                             else f"{day_label(w, s['start_day'], True)} {fmt_hour(s['start_hour'])}")
    to = fmt_hour(s["end_hour"])
    if s["end_day"] != s["start_day"]: to = f"{day_label(w, s['end_day'], True)} {to}"
    maybe = s.get("maybe")
    if maybe: ai_text = "Less certain than it was earlier. It may stay dry."
    head = f"{'Maybe ' + s['type'].lower() if maybe else s['type']}: {frm} - {to}"
    S.set_color(WHITE); S.set_font("InterBodyBold")
    draw_left(head, x, HEAD_Y, max_w, "InterBodyBold" if S.width(head) <= max_w else "InterSmallBold")
    S.set_color(BLACK)
    length = (s["end_day"] * 24 + s["end_hour"]) - (s["start_day"] * 24 + s["start_hour"])
    facts = f"{length} {'hour' if length == 1 else 'hours'}, {s['amount'] or ('little or none' if maybe else 'light amounts')}, {s['chance']}% chance"
    S.set_font("InterSmallBold")
    if S.width(facts) > max_w: facts = facts.replace("% chance", "%")
    S.set_font("InterBodyBold")
    draw_left(facts, x, FACTS_Y, max_w, "InterBodyBold" if S.width(facts) <= max_w else "InterSmallBold")
    font, lines = wrap_fitted(ai_text, max_w, "InterBody", 4, "InterSmall", 5)
    big = font == "InterBody"
    for k, line in enumerate(lines):
        draw_left(line, x, (AI_BIG_Y if big else AI_SMALL_Y) + k * (LINE_BIG if big else LINE_SMALL), max_w, font)


def weather_from_forecast(cfg, hour_override):
    sys.path.insert(0, str(ROOT / "scripts"))
    import make_summary as m
    d = m.forecast(cfg)
    url = ("https://api.open-meteo.com/v1/forecast?latitude={latitude}&longitude={longitude}"
           "&current=temperature_2m,apparent_temperature,weather_code,is_day&temperature_unit=fahrenheit&timezone=auto").format(**cfg["location"])
    cur = json.loads(urllib.request.urlopen(url, timeout=20).read())["current"]
    if hour_override is not None: d["current"]["time"] = d["current"]["time"][:11] + f"{hour_override:02d}:00"
    h = d["hourly"]
    now = datetime.fromisoformat(d["current"]["time"])
    today = [(int(t[11:13]), h["temperature_2m"][i]) for i, t in enumerate(h["time"]) if t[:10] == h["time"][0][:10]]
    tmrw = {int(t[11:13]): i for i, t in enumerate(h["time"]) if t[:10] == h["time"][24][:10]}
    at = dict(today)
    tmrw_weekend = (now + timedelta(days=1)).weekday() >= 5
    rh = 9 if tmrw_weekend else 14
    pair = (rh, rh) if tmrw_weekend else (14, 15)
    rest = [i for i in (range(10, 12) if tmrw_weekend else range(15, 18))]
    night = [h["temperature_2m"][i] for i, t in enumerate(h["time"])
             if datetime.fromisoformat(t) > now and datetime.fromisoformat(t) <= (now + timedelta(days=0 if now.hour < 5 else 1)).replace(hour=7, minute=0)]
    w = {"temp": round(cur["temperature_2m"]), "code": cur["weather_code"], "is_day": cur["is_day"] == 1,
         "feels": round(cur["apparent_temperature"]), "tonight": round(min(night)) if night else None,
         "run_time": "9:00" if tmrw_weekend else "2:30",
         "run_feels": round((h["apparent_temperature"][tmrw[pair[0]]] + h["apparent_temperature"][tmrw[pair[1]]]) / 2),
         "hi": round(max(at.values())), "lo": round(min(at.values())),
         "hours": {(day, int(t[11:13])): (h["temperature_2m"][i], h["weather_code"][i])
                   for i, t in enumerate(h["time"]) for day in (0, 1) if t[:10] == h["time"][day * 24][:10]},
         "run_temp": round((h["temperature_2m"][tmrw[pair[0]]] + h["temperature_2m"][tmrw[pair[1]]]) / 2),
         "run_code": h["weather_code"][tmrw[pair[1]]],
         "run_chance": max(h["precipitation_probability"][tmrw[k]] or 0 for k in rest),
         "hour": now.hour, "weekday": (now.weekday() + 1) % 7, "storm": None}
    w["chances"] = [0] * 7  # highest chance per day; each entry covers the hour before it
    for i, t in enumerate(h["time"]):
        t = datetime.fromisoformat(t)
        if t > now.replace(minute=0):
            day = ((t - timedelta(hours=1)).date() - now.date()).days
            w["chances"][day] = max(w["chances"][day], h["precipitation_probability"][i] or 0)
    e = m.find_event(d)
    if e:
        start = datetime.fromisoformat(e["start"]); end = datetime.fromisoformat(e["end"])
        rng = range(e["first"], e["last"] + 1)
        wet = [i for i in rng if m.is_wet(h, i)]
        rain = sum(h["rain"][i] + h["showers"][i] for i in wet); snow = sum(h["snowfall"][i] for i in wet)
        codes = [h["weather_code"][i] for i in wet]
        amount = []
        if rain >= 0.01: amount.append(f"{rain:.2f} in rain")
        if snow >= 0.05: amount.append(f"{snow:.1f} in snow")
        kind = ("Storms" if any(c >= 95 for c in codes) else "Freezing rain" if any(c in (56, 57, 66, 67) for c in codes)
                else "Rain & snow" if snow >= 0.05 and rain >= 0.01 else "Snow" if snow >= 0.05 else "Rain")
        w["storm"] = {"start_day": (start.date() - now.date()).days, "start_hour": start.hour,
                      "end_day": (end.date() - now.date()).days, "end_hour": end.hour,
                      "chance": max(h["precipitation_probability"][i] for i in wet), "type": kind,
                      "amount": " + ".join(amount)}
    return w, now


BANNER_Y = 209
NOTICE_Y = 267


def alert_banner(alert, compact=False):
    h = 41 if compact else 272 - BANNER_Y - 2
    S.fill_round_rect(20, BANNER_Y, 752, h, 10, BLACK)
    ix, iy = 34, BANNER_Y + (7 if compact else 12)
    S.tri((ix + 14, iy), (ix, iy + 26), (ix + 28, iy + 26), WHITE)
    S.fill_rect(ix + 12, iy + 8, 4, 10, BLACK); S.fill_rect(ix + 12, iy + 20, 4, 3, BLACK)
    x = 76; max_w = 772 - 14 - x
    font, lines = wrap_fitted(alert, max_w, "InterBodyBold", 1 if compact else 2, "InterSmallBold", 2)
    S.set_color(WHITE)
    if len(lines) < 2 or not lines[1]:
        draw_left(lines[0], x, BANNER_Y + (27 if compact else 38), max_w, font)
    else:
        draw_left(lines[0], x, BANNER_Y + (17 if compact else 26), max_w, font)
        draw_left(lines[1], x, BANNER_Y + (35 if compact else 52), max_w, font)
    S.set_color(BLACK)


def main():
    global S
    args = sys.argv[1:]
    out = next((a for a in args if a.endswith(".png")), str(ROOT / "preview.png"))
    hour = int(args[args.index("--hour") + 1]) if "--hour" in args else None
    cfg = json.loads((ROOT / "config.json").read_text())
    summary = json.loads((ROOT / "summary.json").read_text())
    w, now = weather_from_forecast(cfg, hour)
    if "--dry" in args: w["storm"], w["chances"] = None, [0] * 7
    if "--chances" in args:
        w["storm"], w["chances"] = None, [int(c) for c in args[args.index("--chances") + 1].split(",")]
    sample = {"type": "Rain or snow", "start_day": 1, "start_hour": 4, "end_day": 1, "end_hour": 8, "chance": 26, "amount": ""}
    if "--maybe" in args: w["storm"] = {**sample, "maybe": True}
    if "--night" in args: w["storm"], w["overnight"] = None, {**sample, "type": "Rain & snow", "start_hour": 21, "end_day": 2, "end_hour": 4, "chance": 80}
    S = Screen()

    date = f"{now:%A, %B} {now.day}"
    draw_left(date, 20, DATE_Y, 470, "InterTitle")
    date_right = 20 + S.width(date)
    gen = datetime.fromisoformat(summary["generated"])
    ai = fmt_clock(gen.hour, gen.minute) if gen.date() == now.date() else f"{DAYS[(gen.weekday() + 1) % 7]} {fmt_clock(gen.hour, gen.minute)}"
    updated, ai = f"Updated {fmt_clock(now.hour, now.minute)}", f"AI summary {ai}"
    S.set_font("InterSmall")
    stamp_w = max(S.width(updated), S.width(ai))
    draw_right(updated, 772, STAMP1_Y); draw_right(ai, 772, STAMP2_Y)
    grad = datetime.fromisoformat(cfg["graduation"]["date"])
    countdown_pill((grad.date() - now.date()).days, cfg["graduation"]["label"], date_right + 12, 772 - stamp_w - 12)

    weather_card(w)
    rain_card(w, (summary.get("storm") or {}).get("text", ""))

    stale = args[args.index("--stale") + 1] if "--stale" in args else ""
    if stale: draw_left(f"Weather update failed. Showing the forecast from {stale}.", 20, NOTICE_Y, 752, "InterSmallBold")
    up = 4 if stale else 0
    alert = args[args.index("--alert") + 1] if "--alert" in args else ""
    if alert:
        alert_banner(alert, bool(stale))
        S.img.convert("1", dither=Image.NONE).save(out)
        print("Saved", out)
        return
    if now.hour < 12: label, text = "Today", summary["morning"]
    else: label, text = "News 1/3", summary["news"][0]
    S.set_font("InterSmallBold")
    pw = S.width(label) + 20
    S.fill_round_rect(20, PILL_Y - up, pw, PILL_H, PILL_H // 2, BLACK)
    S.set_color(WHITE); draw_centered(label, 20 + pw // 2, PILL_TEXT_Y - up); S.set_color(BLACK)
    tx = 20 + pw + 12
    font, lines = wrap_fitted(text, 772 - tx, "InterSmall" if stale else "InterBody", 2, "InterSmall", 2)
    draw_left(lines[0], tx, 227 if stale else TEXT1_Y, 772 - tx, font)
    draw_left(lines[1], tx, 246 if stale else TEXT2_Y, 772 - tx, font)

    S.img.convert("1", dither=Image.NONE).save(out)
    print("Saved", out)


if __name__ == "__main__":
    main()
