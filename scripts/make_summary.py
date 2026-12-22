"""Writes summary.json for the display:
  morning - one weather/run line, shown before noon (written once a day, from 2 AM)
  news    - three short news stories, shown after noon, one per hourly refresh
  storm   - a short, weather-only description of the next rain/snow event, for the right-hand box

GitHub Actions starts it every hour. Each time it checks what's due (local time): the weather
line once a day from 2 AM, the news after 2 AM, 2 PM and 8 PM, the storm note with either.
If nothing is due it stops without calling the AI. Needs the ANTHROPIC_API_KEY secret.
Usage: python scripts/make_summary.py [--force] [--dry-run]
  --force    write everything now (manual runs from the Actions tab)
  --dry-run  print the prompts, no API call
"""

import json
import re
import sys
import urllib.request
import xml.etree.ElementTree as ET
from datetime import datetime, timedelta, timezone
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gfxfont  # noqa: E402  (measures text with the display's fonts)
import factcheck  # noqa: E402  (checks the AI's numbers against the data)

ROOT = Path(__file__).resolve().parent.parent
# Lengths to aim for. Whether text really fits is checked with the display's fonts (gfxfont.py).
MAX_CHARS = 110  # the bottom box: two lines
STORM_CHARS = 140  # the rain/snow card: four lines
NEWS_COUNT = 3
# When the run is: 2:30-4:30 PM on school days, 9-11 AM on weekends (same as the board)
RUNS = {"weekday": ((14, 15, 16), "2:30-4:30 PM"), "weekend": ((9, 10, 11), "9-11 AM")}


def run_for(data):
    weekend = datetime.fromisoformat(data["current"]["time"]).weekday() >= 5
    return RUNS["weekend" if weekend else "weekday"]
FEEDS = [
    "https://feeds.npr.org/1001/rss.xml",
    "https://feeds.bbci.co.uk/news/world/rss.xml",
]


def get(url):
    req = urllib.request.Request(url, headers={"User-Agent": "inkdisplay-summary"})
    with urllib.request.urlopen(req, timeout=20) as r:
        return r.read()


def describe(code):
    table = [
        ((0,), "clear"), ((1,), "mostly clear"), ((2,), "partly cloudy"), ((3,), "overcast"),
        ((45, 48), "fog"), (range(51, 58), "drizzle"), (range(61, 68), "rain"),
        (range(71, 78), "snow"), (range(80, 83), "showers"), ((85, 86), "snow showers"),
        (range(95, 100), "thunderstorms"),
    ]
    return next((name for codes, name in table if code in codes), "unknown")


def forecast(cfg):
    loc = cfg["location"]
    url = (
        "https://api.open-meteo.com/v1/forecast"
        f"?latitude={loc['latitude']}&longitude={loc['longitude']}"
        "&current=temperature_2m"
        "&hourly=temperature_2m,apparent_temperature,precipitation_probability,precipitation,"
        "rain,showers,snowfall,weather_code,wind_speed_10m,wind_gusts_10m"
        "&daily=temperature_2m_max,temperature_2m_min,apparent_temperature_max,apparent_temperature_min,"
        "precipitation_probability_max,weather_code"
        "&temperature_unit=fahrenheit&wind_speed_unit=mph&precipitation_unit=inch"
        "&timezone=auto&forecast_days=7"
    )
    data = json.loads(get(url))
    # The forecast sometimes has gaps (null), mostly near its end. Fill them with the last known
    # value (0 if there's none yet) so the maths below never trips over a missing number.
    for block in ("hourly", "daily"):
        for key, values in data[block].items():
            if key == "time" or not isinstance(values, list):
                continue
            last = 0
            for i, v in enumerate(values):
                if v is None:
                    values[i] = last
                else:
                    last = v
    return data


def normals(cfg, today):
    """Normal high and low for this date: the average over the last 10 years, within a week either side.
    The board compares the forecast with these to flag unusually cold or warm days."""
    loc = cfg["location"]
    url = (
        "https://archive-api.open-meteo.com/v1/archive"
        f"?latitude={loc['latitude']}&longitude={loc['longitude']}"
        f"&start_date={today.year - 10}-01-01&end_date={today.year - 1}-12-31"
        "&daily=temperature_2m_max,temperature_2m_min&temperature_unit=fahrenheit&timezone=auto"
    )
    d = json.loads(get(url))["daily"]
    doy = today.timetuple().tm_yday
    highs, lows = [], []
    for t, hi, lo in zip(d["time"], d["temperature_2m_max"], d["temperature_2m_min"]):
        gap = abs(datetime.fromisoformat(t).timetuple().tm_yday - doy)
        if min(gap, 365 - gap) <= 7 and hi is not None and lo is not None:
            highs.append(hi)
            lows.append(lo)
    return {"high": round(sum(highs) / len(highs)), "low": round(sum(lows) / len(lows))}


def weather_text(data, normal=None):
    d, h = data["daily"], data["hourly"]
    lines = [
        f"Today: {describe(d['weather_code'][0])}, high {round(d['temperature_2m_max'][0])}F "
        f"(feels like {round(d['apparent_temperature_max'][0])}F), "
        f"low {round(d['temperature_2m_min'][0])}F (feels like {round(d['apparent_temperature_min'][0])}F), "
        f"chance of rain {d['precipitation_probability_max'][0]}%."
    ]
    if normal:
        lines.append(f"Normal for this date: high {normal['high']}F, low {normal['low']}F.")
    for i in run_for(data)[0]:
        lines.append(
            f"{h['time'][i][11:]}: {round(h['temperature_2m'][i])}F "
            f"(feels like {round(h['apparent_temperature'][i])}F), {describe(h['weather_code'][i])}, "
            f"rain chance {h['precipitation_probability'][i]}%, wind {round(h['wind_speed_10m'][i])} mph."
        )
    return "\n".join(lines)


def is_wet(h, i):
    """Same rule as the board: measurable with 30%+ chance, or 70%+ chance."""
    pct = h["precipitation_probability"][i] or 0
    amount = h["precipitation"][i] or 0
    return (amount > 0 and pct >= 30) or pct >= 70


def find_event(data):
    """The next rain/snow that touches 5 AM-8 PM, stretched to its full length.
    Same steps as findEvent() on the board. Each hourly value covers the hour before it."""
    h = data["hourly"]
    now = data["current"]["time"][:13]  # "2026-12-20T13"
    first = next((i for i, t in enumerate(h["time"]) if t[:13] > now), None)
    if first is None:
        return None
    n = len(h["time"])
    trigger = next((i for i in range(first, n)
                    if 6 <= int(h["time"][i][11:13]) <= 20 and is_wet(h, i)), None)
    if trigger is None:
        return None
    start = end = trigger
    dry, k = 0, trigger - 1
    while k >= first:  # back, allowing gaps of up to 3 dry hours
        if is_wet(h, k):
            start, dry = k, 0
        else:
            dry += 1
            if dry > 3:
                break
        k -= 1
    dry, k = 0, trigger + 1
    while k < n:  # forward
        if is_wet(h, k):
            end, dry = k, 0
        else:
            dry += 1
            if dry > 3:
                break
        k += 1
    begins = datetime.fromisoformat(h["time"][start]) - timedelta(hours=1)
    return {"start": begins.isoformat(timespec="minutes"), "end": h["time"][end],
            "first": start, "last": end}


def clock(t):
    """datetime -> "Wed 3 PM" (what the model reads: no date maths for it to get wrong)."""
    return f"{t:%a} {t.hour % 12 or 12} {'AM' if t.hour < 12 else 'PM'}"


def hour_kind(h, i):
    """One hour as a word a forecaster would use: dry, drizzle, light/steady/heavy rain or snow, ice, storms."""
    code, amount = h["weather_code"][i], h["precipitation"][i] or 0
    if not is_wet(h, i):
        return "dry"
    if code >= 95:
        return "thunderstorms"
    if code in (56, 57, 66, 67):
        return "freezing rain"
    snow = (h["snowfall"][i] or 0) > 0 or 71 <= code <= 77 or code in (85, 86)
    if snow and (h["rain"][i] or 0) + (h["showers"][i] or 0) > 0:
        return "rain and snow mix"
    if 51 <= code <= 57 or (not snow and amount < 0.02):
        return "drizzle"
    size = "heavy" if amount >= 0.1 else "steady" if amount >= 0.03 else "light"
    return f"{size} {'snow' if snow else 'rain'}"


def phases(h, first, last):
    """Group hours into stretches of the same kind: 'Wed 7 PM to Thu 2 AM: drizzle (max gusts 40 mph)'."""
    out, start = [], first
    for i in range(first, last + 2):
        if i == last + 1 or hour_kind(h, i) != hour_kind(h, start):
            begin = datetime.fromisoformat(h["time"][start]) - timedelta(hours=1)
            end = datetime.fromisoformat(h["time"][i - 1])
            gust = max(round(h["wind_gusts_10m"][k]) for k in range(start, i))
            temps = [round(h["temperature_2m"][k]) for k in range(start, i)]
            feels = [round(h["apparent_temperature"][k]) for k in range(start, i)]
            out.append(f"{clock(begin)} to {clock(end)}: {hour_kind(h, start)} "
                       f"({min(temps)}-{max(temps)}F, feels like {min(feels)}-{max(feels)}F, gusts to {gust} mph)")
            start = i
    return out


def storm_prompt(data, event):
    h = data["hourly"]
    rows, idx = [], range(event["first"], event["last"] + 1)
    for i in idx:
        start = datetime.fromisoformat(h["time"][i]) - timedelta(hours=1)  # each value covers the hour before
        rows.append(
            f"{clock(start)}-{(start.hour + 1) % 12 or 12}: {h['precipitation'][i]:.2f} in "
            f"(snow {h['snowfall'][i]:.1f} in), chance {h['precipitation_probability'][i]}%, "
            f"{describe(h['weather_code'][i])}, {round(h['temperature_2m'][i])}F "
            f"(feels like {round(h['apparent_temperature'][i])}F), gusts {round(h['wind_gusts_10m'][i])} mph"
        )
    peak = max(idx, key=lambda i: h["precipitation"][i])
    gust = max(idx, key=lambda i: h["wind_gusts_10m"][i])
    when = lambda i: clock(datetime.fromisoformat(h["time"][i]) - timedelta(hours=1))
    temps = [h["temperature_2m"][i] for i in idx]
    now = datetime.fromisoformat(data["current"]["time"])
    # The 24 hours after it ends too, so a change to snow the next day gets mentioned
    after_end = min(event["last"] + 24, len(h["time"]) - 1)
    after = [p for p in phases(h, event["last"] + 1, after_end) if ": dry" not in p] if after_end > event["last"] else []
    return (
        "Your reply is shown as-is in a small box on a black-and-white e-paper screen. "
        f"Reply in at most {STORM_CHARS} characters (about {words(STORM_CHARS) - 1} words). "
        "Plain ASCII only: no emoji, no markdown, no quotation marks, no degree symbol.\n\n"
        f"It is now {clock(now)} in New Jersey. The next rain/snow event, in stages:\n"
        + "\n".join(phases(h, event["first"], event["last"])) + "\n"
        + ("Within a day after it ends:\n" + "\n".join(after) + "\n" if after else "")
        + f"\nKey facts: heaviest {when(peak)} ({h['precipitation'][peak]:.2f} in/hr); strongest gust "
        f"{round(h['wind_gusts_10m'][gust])} mph {when(gust)}; temperature {round(min(temps))}-{round(max(temps))}F.\n\n"
        "Hour by hour:\n" + "\n".join(rows) + "\n\n"
        "The screen already shows the type, the start and end times, the total and the chance: don't repeat "
        "them. Tell the story of the storm in order, stage by stage: how it starts, how it builds or eases, "
        "the worst stretch with day and time, strong wind, and any change to snow or ice, including within "
        "a day after it ends. Use day names and times from the data exactly (like Thu 3a-1p); never dates. "
        "Skip one-hour blips. If you mention a feels-like temperature, label it (feels 30F) so it isn't "
        "mistaken for the real one. Weather only: no advice, nothing about travel or activities.\n"
        "Example of the style: Drizzle Wed night, heavy rain Thu AM, gusts 60. Snow Fri."
    )


def headlines():
    items = []
    for url in FEEDS:
        try:
            root = ET.fromstring(get(url))
        except Exception as e:  # one broken feed shouldn't stop the other
            print(f"Feed failed: {url}: {e}", file=sys.stderr)
            continue
        for item in list(root.iter("item"))[:12]:
            title = (item.findtext("title") or "").strip()
            desc = (item.findtext("description") or "").strip()
            if title:
                items.append((to_ascii(title), to_ascii(re.sub(r"<[^>]+>", " ", desc))[:200]))
    if not items:
        raise RuntimeError("no headlines from any feed")
    return items  # (title, description) pairs


STYLE = (
    "Your reply is shown as-is on a small black-and-white e-paper screen. "
    "Plain ASCII only: no emoji, no markdown, no quotation marks, no degree symbol (write 45F)."
)


def weather_prompt(text, run):
    return (
        f"{STYLE} Reply with one or two short sentences, at most {MAX_CHARS} characters in total "
        f"(about {words(MAX_CHARS) - 1} words).\n\n"
        f"Today's forecast:\n{text}\n\n"
        "Say what today's weather is like, then what it will be like for a run from "
        f"{run}, with what to wear for the run. Be specific: numbers, not adjectives. "
        "Give the feels-like next to every temperature you mention, labeled so it can't be mistaken "
        "for the real one (42F, feels 34F). If today is far from normal for the date, say so briefly.\n"
        "Example of the style: Overcast today, 24-42F (feels 18-36F). Run 2:30-4:30: clear, 40F "
        "(feels 33F); wear tights, layers, gloves."
    )


def news_prompt(items):
    news = "\n".join(f"- {t}: {d}" for t, d in items)
    return (
        f"{STYLE}\n\nToday's headlines:\n{news}\n\n"
        f"Pick the {NEWS_COUNT} most important separate stories for a reader in the USA. "
        f"Write each as one or two short sentences of at most {MAX_CHARS} characters (about "
        f"{words(MAX_CHARS) - 1} words), saying what happened. Use only facts stated in that story's "
        "headline and description above: don't add local angles, consequences, numbers or names that "
        "aren't there. If the description doesn't say why it matters, don't guess. "
        f"Put each story on its own line: exactly {NEWS_COUNT} lines, no numbering, no blank lines."
    )


def to_ascii(text):
    swaps = {"\u2018": "'", "\u2019": "'", "\u201c": "", "\u201d": "", "\u2013": "-",
             "\u2014": "-", "\u2026": "...", "\u00b0": "", "\n": " "}
    for a, b in swaps.items():
        text = text.replace(a, b)
    return " ".join("".join(c for c in text if 32 <= ord(c) < 127).split()).strip('" ')


def shorten(text, limit):
    if len(text) <= limit:
        return text
    return text[: limit - 3].rsplit(" ", 1)[0] + "..."


USAGE = {"calls": 0, "input": 0, "output": 0}  # printed at the end of each run


def call(client, messages):
    # Haiku: the cheapest model. Thinking is on (adaptive, the default) at medium effort, which
    # makes it read the forecast more carefully; it still costs a fraction of a cent per run.
    response = client.messages.create(
        model="claude-haiku-5-5",
        max_tokens=8000,
        output_config={"effort": "medium"},
        messages=messages,
    )
    USAGE["calls"] += 1
    USAGE["input"] += response.usage.input_tokens
    USAGE["output"] += response.usage.output_tokens
    if response.stop_reason == "refusal":
        raise RuntimeError("the model declined this request")
    return response, "".join(b.text for b in response.content if b.type == "text")


def words(limit):
    """Rough word count that fits in `limit` characters. Models count words better than characters."""
    return limit // 7


def fit(client, text, box, limit):
    """Make sure the text fits its box on the screen, measured with the display's own fonts.
    Asks for shorter rewrites (up to 3), keeping the shortest; drops words only as a last resort."""
    best = text
    for _ in range(3):
        if gfxfont.fits_box(best, box):
            return best
        target = min(limit, len(best) * 4 // 5)
        _, raw = call(client, [{"role": "user", "content": (
            f"This is too long for its space on the screen. Shorten it to at most {target} characters, "
            f"about {words(target)} words. Keep it complete: drop details rather than stopping mid-thought. "
            "Plain ASCII, reply with only the new text.\n\n" + best)}])
        new = to_ascii(raw)
        if new and len(new) < len(best):
            best = new
    while not gfxfont.fits_box(best, box) and " " in best:  # last resort
        best = best.rsplit(" ", 1)[0].rstrip(",;:") + "..."
        best = best.replace("......", "...")
    return best


def trim_to_fit(text, box):
    """Cut whole words until it fits (no AI): for the plain fallbacks."""
    while not gfxfont.fits_box(text, box) and " " in text:
        text = text.rsplit(" ", 1)[0].rstrip(",;:") + "..."
        text = text.replace("......", "...")
    return text


def ask_checked(client, prompt, box, limit, check, name):
    """Text that fits `box` and passes `check` (a list of problems, [] if fine). One rewrite with the
    problems pointed out; if it still fails, returns None and the caller uses plain text instead."""
    messages = [{"role": "user", "content": prompt}]
    for attempt in range(2):
        response, raw = call(client, messages)
        text = fit(client, to_ascii(raw), box, limit)
        problems = check(text)
        if not problems:
            return text
        print(f"Fact check, {name}, try {attempt + 1}: {'; '.join(problems)} | text: {text}")
        messages += [
            {"role": "assistant", "content": response.content},
            {"role": "user", "content": "Some details aren't in the data: " + "; ".join(problems) +
             ". Rewrite it using only numbers, days and times that appear in the data above."},
        ]
    print(f"Fact check, {name}: still failing, using plain text from the data instead")
    return None


def ask_stories(client, prompt, items):
    """NEWS_COUNT stories, one per line, each fitting the bottom box and passing the fact check.
    A story that fails twice is replaced by the headline it came from."""
    source = "\n".join(f"{t} {d}" for t, d in items)
    stories = []
    for _ in range(2):  # a second try only if it didn't give NEWS_COUNT lines
        _, raw = call(client, [{"role": "user", "content": prompt}])
        stories = [re.sub(r"^(?:[-*]|\d+[.)])\s+", "", to_ascii(line)) for line in raw.splitlines()]
        stories = [s for s in stories if s]
        if len(stories) >= NEWS_COUNT:
            break
    checked = []
    for story in stories[:NEWS_COUNT]:
        text = fit(client, story, gfxfont.BOTTOM, MAX_CHARS)
        problems = factcheck.check_news(text, source)
        if problems:
            print(f"Fact check, news: {'; '.join(problems)} | text: {text}")
            _, raw = call(client, [{"role": "user", "content": (
                f"{STYLE}\n\nHeadlines:\n{source}\n\nThis summary has details that aren't in the headlines: "
                + "; ".join(problems) + f". Rewrite it in at most {MAX_CHARS} characters using only facts from "
                "the headlines. Reply with only the new text.\n\n" + text)}])
            text = fit(client, to_ascii(raw), gfxfont.BOTTOM, MAX_CHARS)
            if factcheck.check_news(text, source):
                text = trim_to_fit(factcheck.best_headline(story, items), gfxfont.BOTTOM)
                print(f"Fact check, news: still failing, using the headline instead: {text}")
        checked.append(text)
    return checked


NEWS_HOURS = (2, 14, 20)  # local hours the news is rewritten (2 AM, 2 PM, 8 PM)
MORNING_FROM = 2          # the day's weather line is written once, from 2 AM


def due(old, now, force):
    """What needs writing now. GitHub starts this every hour but sometimes hours late, so instead of
    trusting the clock it was started at, check what's missing: anything late gets caught up."""
    if force:
        return True, True
    today = now.date().isoformat()
    morning = old.get("morning_date") != today and now.hour >= MORNING_FROM
    slots = [now.replace(hour=h, minute=0, second=0, microsecond=0) for h in NEWS_HOURS]
    slots.append(slots[-1] - timedelta(days=1))  # yesterday 8 PM, for just after midnight
    last_slot = max(t for t in slots if t <= now)
    try:
        news_time = datetime.fromisoformat(old.get("news_generated", ""))
    except ValueError:
        news_time = None
    news = news_time is None or news_time < last_slot
    return morning, news


def main():
    cfg = json.loads((ROOT / "config.json").read_text())
    path = ROOT / "summary.json"
    old = json.loads(path.read_text()) if path.exists() else {}
    data = forecast(cfg)
    now = datetime.fromisoformat(data["current"]["time"])  # local time where the display is
    need_morning, need_news = due(old, now, "--force" in sys.argv or "--dry-run" in sys.argv)
    print(f"Local time {now:%a %H:%M}: weather line {'due' if need_morning else 'done'}, "
          f"news {'due' if need_news else 'done'}")
    if not (need_morning or need_news):
        return  # nothing to do this hour: no AI call, no commit

    event = find_event(data)
    try:
        normal = normals(cfg, now)
    except Exception as e:  # the board just skips the "colder than normal" alert without it
        print(f"Normals failed: {e}", file=sys.stderr)
        normal = old.get("normals")
    prompts = {}
    if need_news:
        items = headlines()
        prompts["news"] = news_prompt(items)
    if event:
        prompts["storm"] = storm_prompt(data, event)
    if need_morning:
        prompts["morning"] = weather_prompt(weather_text(data, normal), run_for(data)[1])

    if "--dry-run" in sys.argv:
        print("Next event:", event, "| normals:", normal)
        for name, prompt in prompts.items():
            print(f"===== {name} =====\n{prompt}\n")
        return

    import anthropic

    client = anthropic.Anthropic()  # reads ANTHROPIC_API_KEY
    summary = dict(old)
    summary.update({
        "version": 1,
        "date": now.date().isoformat(),
        # local time at the display's location; the board shows it as "AI summary 5:07 PM"
        "generated": datetime.now(timezone(timedelta(seconds=data["utc_offset_seconds"])))
                     .isoformat(timespec="minutes"),
        "normals": normal,  # normal high/low for this date, for the "colder than normal" alert
        "storm": None,
    })
    if need_morning:
        run_hours, run_label = run_for(data)
        facts = factcheck.morning_facts(data, normal)
        summary["morning"] = (
            ask_checked(client, prompts["morning"], gfxfont.BOTTOM, MAX_CHARS,
                        lambda t: factcheck.check_weather(t, facts), "weather line")
            or trim_to_fit(factcheck.plain_morning(data, normal, run_hours, run_label), gfxfont.BOTTOM))
        summary["morning_date"] = now.date().isoformat()  # the board shows it only on this day
    if need_news:
        news = ask_stories(client, prompts["news"], items) or old.get("news", [])  # never blank the screen
        summary["news"] = news
        summary["afternoon"] = news[0] if news else ""  # for firmware v2 and older
        summary["news_generated"] = now.isoformat(timespec="minutes")
    if event:
        facts = factcheck.storm_facts(data, event["first"], event["last"])
        text = ask_checked(client, prompts["storm"], gfxfont.STORM, STORM_CHARS,
                           lambda t: factcheck.check_weather(t, facts), "storm note")
        # No text if it fails: the board then shows its own facts (heaviest hour, gusts) instead
        summary["storm"] = {"start": event["start"], "end": event["end"], "text": text or ""}
    path.write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))
    # Haiku 5.5: $0.10 per million input tokens, $0.50 per million output tokens
    cost = USAGE["input"] / 1e6 * 0.10 + USAGE["output"] / 1e6 * 0.50
    print(f"AI use this run: {USAGE['calls']} calls, {USAGE['input']} tokens in, "
          f"{USAGE['output']} tokens out, about ${cost:.4f}")


if __name__ == "__main__":
    main()
