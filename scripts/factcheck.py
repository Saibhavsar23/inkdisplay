"""Fact check for the AI-written text, before it goes on the screen.

The AI is told to use only the data it's given, but that isn't a guarantee. So every number,
day and time it writes is compared with the real data: the forecast for the weather text, the
headlines for the news. make_summary.py gives a failed text one rewrite with the problems
pointed out, and if it still fails, replaces it with plain text built straight from the data.
"""

import re
from datetime import datetime, timedelta

DAYS = ("Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat")

# What the AI writes, and what's pulled out of it to check
TEMP_RANGE = re.compile(r"(-?\d+)\s*(?:-|to)\s*(-?\d+)\s*F\b")
TEMP = re.compile(r"(-?\d+)\s*(?:F|degrees?|deg)\b")
MPH = re.compile(r"(\d+)\s*(?:-|to)?\s*(\d+)?\s*mph\b", re.I)
GUSTS = re.compile(r"gusts?(?:ing)?\s*(?:to|of|up to)?\s*(\d+)", re.I)  # "gusts 65" without "mph"
PERCENT = re.compile(r"(\d+)\s*%")
INCHES = re.compile(r"(\d*\.\d+|\d+)\s*(?:in|inches|inch|\")(?![a-z])", re.I)
DAY = re.compile(r"\b(Sun|Mon|Tue|Wed|Thu|Fri|Sat)(?:day|sday|nesday|urday|rsday)?\b")
HOUR = re.compile(r"\b(\d{1,2})(?::\d\d)?\s*(am|pm|a|p)\b", re.I)
# "11F above normal", "15 degrees colder": a difference, not a temperature
DIFF = re.compile(r"(\d+)\s*(?:F|degrees?|deg)\s+(?:above|below|warmer|colder|higher|lower|more|less)\b", re.I)
# A day followed by a time, or a time range: "Thu 10a", "Thu 4a-1p", "Wed 7 PM to 11 PM"
DAY_TIME = re.compile(r"\b(Sun|Mon|Tue|Wed|Thu|Fri|Sat)[a-z]*\.?\s+(\d{1,2})(?::\d\d)?\s*(am|pm|a|p)?"
                      r"(?:\s*(?:-|to)\s*(\d{1,2})(?::\d\d)?\s*(am|pm|a|p))?\b", re.I)


def _hour24(h, ampm):
    h = int(h) % 12
    return h + 12 if ampm.lower().startswith("p") else h


def numbers_in(text):
    """Everything checkable in a weather text: temperatures, mph, percents, inches, days, hours."""
    temps, mph = [], []
    diffs = [int(d) for d in DIFF.findall(text)]
    rest = DIFF.sub(" ", text)
    text_for_ranges = rest
    for a, b in TEMP_RANGE.findall(text_for_ranges):
        temps += [int(a), int(b)]
    rest = TEMP_RANGE.sub(" ", rest)
    temps += [int(t) for t in TEMP.findall(rest)]
    for a, b in MPH.findall(text):
        mph.append(int(a))
        if b:
            mph.append(int(b))
    mph += [int(g) for g in GUSTS.findall(MPH.sub(" ", text))]
    return {
        "temps": temps,
        "mph": mph,
        "percent": [int(p) for p in PERCENT.findall(text)],
        "inches": [float(x) for x in INCHES.findall(text)],
        "days": DAY.findall(text),
        "hours": [_hour24(h, ap) for h, ap in HOUR.findall(text)],
        "diffs": diffs,
        "day_times": _day_times(text),
    }


def _day_times(text):
    """("Thu", 10), ("Thu", 13)... for every day written with a time. A range's end that's earlier
    than its start ("Thu 10p-2a") is on the next day."""
    out = []
    for day, h1, ap1, h2, ap2 in DAY_TIME.findall(text):
        day = day[:3].capitalize()
        if not ap1 and not ap2:
            continue  # "Thu 3" with no AM/PM: not a time
        a = _hour24(h1, ap1 or ap2)
        out.append((day, a))
        if h2:
            b = _hour24(h2, ap2)
            nxt = DAYS[(DAYS.index(day) + 1) % 7]
            out.append((day if b >= a else nxt, b))
    return out


def check_weather(text, facts):
    """Problems with a weather text, as a list of short notes ([] = everything checks out).
    facts: allowed values from the data (sets), as built by storm_facts() / morning_facts()."""
    found = numbers_in(text)
    problems = []
    for t in found["temps"]:
        if not any(abs(t - a) <= 1 for a in facts["temps"]):
            problems.append(f"{t}F is not a temperature in the data")
    for m in found["mph"]:
        if not any(abs(m - a) <= 2 for a in facts["mph"]):
            problems.append(f"{m} mph is not a wind or gust speed in the data")
    for p in found["percent"]:
        if not any(abs(p - a) <= 2 for a in facts["percent"]):
            problems.append(f"{p}% is not a chance in the data")
    for x in found["inches"]:
        if not any(abs(x - a) <= max(0.05, a * 0.15) for a in facts["inches"]):
            problems.append(f"{x} in is not an amount in the data")
    if facts.get("days") is not None:
        for d in found["days"]:
            if d not in facts["days"]:
                problems.append(f"{d} is not a day in the data")
    if facts.get("hours") is not None:
        for h in found["hours"]:
            if h not in facts["hours"]:
                problems.append(f"{h % 12 or 12} {'AM' if h < 12 else 'PM'} is not a time in the data")
    if facts.get("day_times") is not None:
        for d, h in found["day_times"]:
            if (d, h) not in facts["day_times"]:
                problems.append(f"{d} {h % 12 or 12} {'AM' if h < 12 else 'PM'} is not a time in the data")
    diffs = {abs(a - b) for a in facts["temps"] for b in facts["temps"]}
    for dd in found["diffs"]:
        if not any(abs(dd - a) <= 1 for a in diffs):
            problems.append(f"a {dd}-degree difference isn't in the data")
    return problems


def _sums(values):
    """Every total of consecutive values (any stretch of hours), rounded."""
    out = set()
    for i in range(len(values)):
        total = 0
        for j in range(i, len(values)):
            total += values[j] or 0
            out.add(round(total, 2))
    return out


def storm_facts(data, first, last, extra=24):
    """Allowed values for the storm note: the storm's hours plus a day after it (the prompt shows both)."""
    h = data["hourly"]
    end = min(last + extra, len(h["time"]) - 1)
    span = range(first, end + 1)
    starts = [datetime.fromisoformat(h["time"][i]) - timedelta(hours=1) for i in span]
    temps = {round(h["temperature_2m"][i]) for i in span} | {round(h["apparent_temperature"][i]) for i in span}
    return {
        "temps": temps,
        "mph": {round(h["wind_gusts_10m"][i]) for i in span} | {round(h["wind_speed_10m"][i]) for i in span},
        "percent": {h["precipitation_probability"][i] for i in span},
        "inches": _sums([h["precipitation"][i] for i in span]) | _sums([h["snowfall"][i] for i in span])
                  | _sums([h["rain"][i] + h["showers"][i] for i in span]),
        "days": {DAYS[(t.weekday() + 1) % 7] for t in starts} | {DAYS[(t.weekday() + 1) % 7] for t in
                                                                  [s + timedelta(hours=1) for s in starts]},
        "hours": {t.hour for t in starts} | {(t.hour + 1) % 24 for t in starts},
        "day_times": {(DAYS[(t.weekday() + 1) % 7], t.hour) for t in starts}
                     | {(DAYS[(e.weekday() + 1) % 7], e.hour) for e in [t + timedelta(hours=1) for t in starts]},
    }


def morning_facts(data, normal):
    """Allowed values for the morning line: today's hours, the daily numbers, and the normals."""
    h, d = data["hourly"], data["daily"]
    today = h["time"][0][:10]
    idx = [i for i, t in enumerate(h["time"]) if t[:10] == today]
    temps = {round(h["temperature_2m"][i]) for i in idx} | {round(h["apparent_temperature"][i]) for i in idx}
    temps |= {round(d[k][0]) for k in ("temperature_2m_max", "temperature_2m_min",
                                       "apparent_temperature_max", "apparent_temperature_min")}
    if normal:
        temps |= {normal["high"], normal["low"]}
    return {
        "temps": temps,
        "mph": {round(h["wind_speed_10m"][i]) for i in idx} | {round(h["wind_gusts_10m"][i]) for i in idx},
        "percent": {h["precipitation_probability"][i] for i in idx} | {d["precipitation_probability_max"][0]},
        "inches": _sums([h["precipitation"][i] for i in idx]) | _sums([h["snowfall"][i] for i in idx]),
        "days": None,   # the morning line is about today
        "hours": None,  # it repeats the run window ("2:30-4:30"), which isn't an hourly value
        "day_times": None,
    }


# ---------- News ----------
# Words that may start a sentence or are too common to check
COMMON = {"The", "A", "An", "In", "On", "At", "For", "And", "But", "Some", "New", "After", "Before", "With",
          "Two", "Three", "Four", "Five", "As", "It", "Its", "This", "That", "US", "U.S", "U.S.", "American",
          "Americans", "President", "Thousands", "Millions", "Officials", "Police", "Many", "Most", "More"}
NUMBER = re.compile(r"\$?\d[\d,]*(?:\.\d+)?")
NAME = re.compile(r"\b[A-Z][A-Za-z'.-]+\b")


def _norm(text):
    return re.sub(r"\s+", " ", text.replace("\u2019", "'")).lower()


def check_news(story, source):
    """Problems with a news story: numbers and names that aren't in the headlines it came from."""
    src = _norm(source)
    src_digits = re.sub(r"[,$]", "", src)
    problems = []
    for n in NUMBER.findall(story):
        plain = re.sub(r"[,$]", "", n).rstrip(".")
        if plain and plain not in src_digits:
            problems.append(f"the number {n} is not in the headlines")
    words = story.split()
    for i, w in enumerate(words):
        if i == 0 or words[i - 1].endswith((".", ":", ";")):
            continue  # first word of a sentence: capitalized anyway
        for name in NAME.findall(w):
            base = re.sub(r"'s$", "", name).rstrip(".")
            if base in COMMON or len(base) < 3:
                continue
            if base.lower()[:5] not in src:
                problems.append(f"{base} is not in the headlines")
    return problems


def best_headline(story, items):
    """The headline a story was most likely written from (most shared words): used if it fails the check."""
    words = set(re.findall(r"[a-z]{4,}", story.lower()))
    return max(items, key=lambda it: len(words & set(re.findall(r"[a-z]{4,}", (it[0] + " " + it[1]).lower()))))[0]


def plain_morning(data, normal, run_hours, run_label):
    """A plain weather line built straight from the data (no AI)."""
    h, d = data["hourly"], data["daily"]
    i = run_hours[0]
    text = (f"Today {round(d['temperature_2m_min'][0])}-{round(d['temperature_2m_max'][0])}F "
            f"(feels {round(d['apparent_temperature_min'][0])}-{round(d['apparent_temperature_max'][0])}F), "
            f"rain chance {d['precipitation_probability_max'][0]}%. Run {run_label}: "
            f"{round(h['temperature_2m'][i])}F (feels {round(h['apparent_temperature'][i])}F).")
    return text
