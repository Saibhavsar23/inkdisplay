"""Writes summary.json: one short weather line for the morning, one news line for the afternoon.

Runs in GitHub Actions at 2 AM (weather + news), 2 PM and 8 PM (news only).
Needs the ANTHROPIC_API_KEY secret.
Usage: python scripts/make_summary.py [--news-only] [--dry-run]
  --news-only  keep the saved weather line, only rewrite the news
  --dry-run    print the prompts, no API call
"""

import json
import sys
import urllib.request
import xml.etree.ElementTree as ET
from datetime import datetime
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAX_CHARS = 110  # two lines on the display, with room to spare
RUN_HOURS = (14, 15, 16)  # forecast hours that cover a 2:30-4:30 PM run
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
        "&hourly=temperature_2m,apparent_temperature,precipitation_probability,weather_code,wind_speed_10m"
        "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max,weather_code"
        "&temperature_unit=fahrenheit&wind_speed_unit=mph&timezone=auto&forecast_days=1"
    )
    data = json.loads(get(url))
    d, h = data["daily"], data["hourly"]
    lines = [
        f"Today: {describe(d['weather_code'][0])}, high {round(d['temperature_2m_max'][0])}F, "
        f"low {round(d['temperature_2m_min'][0])}F, "
        f"chance of rain {d['precipitation_probability_max'][0]}%."
    ]
    for i in RUN_HOURS:
        lines.append(
            f"{h['time'][i][11:]}: {round(h['temperature_2m'][i])}F "
            f"(feels like {round(h['apparent_temperature'][i])}F), {describe(h['weather_code'][i])}, "
            f"rain chance {h['precipitation_probability'][i]}%, wind {round(h['wind_speed_10m'][i])} mph."
        )
    return h["time"][0][:10], "\n".join(lines)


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
                items.append(f"- {title}: {desc[:200]}")
    if not items:
        raise RuntimeError("no headlines from any feed")
    return "\n".join(items)


STYLE = (
    f"Your reply is shown as-is on a small black-and-white e-paper screen. "
    f"Reply with one or two short sentences, at most {MAX_CHARS} characters in total. "
    "Plain ASCII only: no emoji, no markdown, no quotation marks, no degree symbol (write 45F)."
)


def weather_prompt(weather):
    return (
        f"{STYLE}\n\nForecast for {weather[0]}:\n{weather[1]}\n\n"
        "Say what today's weather is like, then what it will be like for a run between "
        "2:30 and 4:30 PM, with a few words on what to wear for the run."
    )


def news_prompt(news):
    return (
        f"{STYLE}\n\nToday's headlines:\n{news}\n\n"
        "Summarize the one or two most important stories for a reader in New Jersey, USA."
    )


def to_ascii(text):
    swaps = {"\u2018": "'", "\u2019": "'", "\u201c": "", "\u201d": "", "\u2013": "-",
             "\u2014": "-", "\u2026": "...", "\u00b0": "", "\n": " "}
    for a, b in swaps.items():
        text = text.replace(a, b)
    return " ".join("".join(c for c in text if 32 <= ord(c) < 127).split()).strip('" ')


def shorten(text):
    if len(text) <= MAX_CHARS:
        return text
    return text[: MAX_CHARS - 3].rsplit(" ", 1)[0] + "..."


def ask(client, prompt):
    messages = [{"role": "user", "content": prompt}]
    for _ in range(2):  # second try only if the first was too long
        response = client.beta.messages.create(
            model="claude-opus-5-5",
            max_tokens=16000,
            betas=["server-side-fallback-2026-07-01"],
            fallbacks="default",
            output_config={"effort": "low"},
            messages=messages,
        )
        if response.stop_reason == "refusal":
            raise RuntimeError("the model declined this request")
        text = to_ascii("".join(b.text for b in response.content if b.type == "text"))
        if len(text) <= MAX_CHARS:
            return text
        messages += [
            {"role": "assistant", "content": response.content},
            {"role": "user", "content": f"That is {len(text)} characters. Rewrite it in at most {MAX_CHARS}."},
        ]
    return shorten(text)


def main():
    cfg = json.loads((ROOT / "config.json").read_text())
    news_only = "--news-only" in sys.argv
    weather = forecast(cfg)  # also gives today's local date
    prompts = {"afternoon": news_prompt(headlines())}
    if not news_only:
        prompts["morning"] = weather_prompt(weather)

    if "--dry-run" in sys.argv:
        for name, prompt in prompts.items():
            print(f"===== {name} =====\n{prompt}\n")
        return

    import anthropic

    path = ROOT / "summary.json"
    old = json.loads(path.read_text()) if path.exists() else {}
    client = anthropic.Anthropic()  # reads ANTHROPIC_API_KEY
    summary = {
        "version": 1,
        "date": weather[0],  # the board only shows this on the same local date
        "generated": datetime.now().astimezone().isoformat(timespec="minutes"),
        "morning": old.get("morning", ""),  # kept as-is on news-only runs
        "afternoon": old.get("afternoon", ""),
    }
    for name, prompt in prompts.items():
        summary[name] = ask(client, prompt)
    path.write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
