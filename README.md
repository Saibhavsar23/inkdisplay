# E-paper graduation countdown

Date, weather and a countdown on an Elecrow CrowPanel 5.79" (ESP32-S3, 792x272).
The board wakes, downloads [config.json](config.json), redraws, and deep-sleeps.

## Change settings (no USB needed)

Edit `config.json` on the `main` branch. It applies at the next wake (GitHub caches the file for a few minutes).

| Field | Notes |
|---|---|
| `version` | Must be `1`, or the whole file is ignored |
| `graduation.date` | `YYYY-MM-DD` |
| `graduation.label` | Shown in the countdown pill on the date line: "173 days to graduation" (up to 40 characters; it shortens to "173 days to go" when space is tight) |
| `location.latitude` / `longitude` | Both required to change location |
| `location.timezone_posix` | POSIX timezone string, not a name like `America/New_York`. A typo here gives wrong dates |
| `refresh_minutes` | 15 to 1440. The board wakes just after each whole period (60: every hour, at :00). If Wi-Fi fails it tries again at the next one, keeping the last screen |
| `message` | Plain ASCII, up to 80 characters. When set, it replaces the AI text in the box. `""` brings the AI text back |

A missing or invalid value keeps the previous one. If the download fails, the board uses the last good copy saved in flash.

If the weather download fails, the board tries 3 times, then uses the last good forecast (saved in flash after every download), looking up the current hour in it. The bottom line then says "Weather update failed. Showing the forecast from 9:00 PM." It only says "Weather unavailable" if there's no saved forecast, or it's too old to cover today.

## AI text box

The box at the bottom shows two lines from [summary.json](summary.json), with a label pill: "Today" (weather and run outlook) before noon, "News 1/3" etc. after noon, "Note" for your config message. The top right shows when the screen refreshed and when the AI summary was written.

- `.github/workflows/summary.yml` starts [scripts/make_summary.py](scripts/make_summary.py) every hour (at :23). The script checks the local time and what's already in `summary.json`, and only calls the AI when something is due: the weather line once a day from 2 AM, the news after 2 AM, 2 PM and 8 PM. GitHub sometimes starts scheduled runs hours late or skips them; the next hour catches up. The weather line has its own date (`morning_date`) and the board shows it only on that day.
- After noon the box shows three news stories, a different one each hourly refresh (back to the first whenever a new summary arrives).
- The right-hand box shows the next rain or snow that touches 5 AM-8 PM in the next 7 days, from when it starts to when it stops (dry gaps up to 3 hours count as the same storm), with its length, amount and chance from Open-Meteo, plus a short AI description from `summary.json` when it's about the same storm. An hour counts as wet if measurable precipitation has at least a 30% chance, or the chance is 70%+. The same rules are in the sketch and the script; keep them alike.
- When no daytime storm is likely, that box shows the days with a small chance (20% or more), or rain that only comes at night. "Dry all week" means every hour is under 20%. A storm that was likely at an earlier refresh and has dropped to a small chance shows as "Maybe rain" until it falls below 20%, so the box doesn't flip between a storm and dry. "Maybe" storms never set off the storm alert.
- The weather card shows the real temperature big, with "Feels like" under it. After 4:30 PM its bottom line is tonight's low instead of today's high/low.
- Its right column follows the time of day: before noon, the rest of today every 2 hours; after noon, tomorrow at 7 AM, 2 PM and 5 PM plus your run (2:30 PM on school days, 9 AM when tomorrow is a weekend day; set in `grad_display.ino`).
- **Alert banner:** when something notable is coming, the bottom strip turns black with a warning, one hour on and one hour off (the usual summary or news in between). The board checks every refresh, most important first, and shows up to two:
  official National Weather Service warnings, watches and advisories for this spot (api.weather.gov);
  2 in of snow overnight before a school day ("possible snow day");
  a real storm within 12 hours (0.5 in of rain, 1 in of snow, thunder, ice or 40 mph gusts);
  thunderstorms during your next run;
  icy roads (wet, then 32F or colder, within 18 hours);
  a temperature crash of 20 degrees within 6 hours;
  1 in of rain in 24 hours; gusts of 40 mph; feels-like of 10F or less or 95F or more;
  unhealthy air (US AQI 101+, smoke/haze or ozone, from Open-Meteo's air-quality data);
  dense fog in the morning; dew point 70F+ or UV 8+ at your run;
  the first freeze of the autumn; clocks changing tonight;
  a high 12 degrees from normal for the date; tomorrow 15 degrees warmer or colder; rain falling right now.
  Thresholds are the `ALERT_*` numbers in `grad_display.ino`.
- The normal high and low for the date (10-year average from Open-Meteo's history) are worked out by the summary script and saved in `summary.json` as `normals`.
- It uses Open-Meteo for the forecast, NPR and BBC headlines for news, and Claude Haiku (`claude-haiku-5-5`, the cheapest model, with thinking on) to write the text.
- It needs a repository secret named `ANTHROPIC_API_KEY`. API use is billed to your Claude Console account, separately from any claude.ai plan.
- GitHub's own schedule has run hours late, so a free outside timer also starts it: a cron-job.org job ("inkdisplay hourly summary", every hour at :05, New York time) sends a POST to `https://api.github.com/repos/Saibhavsar23/inkdisplay/actions/workflows/summary.yml/dispatches` with body `{"ref":"main","inputs":{"force":"false"}}`. It uses a fine-grained GitHub token ("inkdisplay hourly summary (cron-job.org)", no expiry) that can only start workflows in this repository. If summaries stop: check the job's history on cron-job.org, and the token under GitHub Settings > Developer settings > Fine-grained tokens. Revoking the token stops the timer; GitHub's own schedule keeps running.
- Run it now from the Actions tab: Daily summary > Run workflow (a manual run rewrites everything).
- **Fact check:** before anything AI-written is saved, [scripts/factcheck.py](scripts/factcheck.py) compares every temperature, wind speed, chance, amount, day and time in it with the forecast data, and every number and name in a news story with the headlines. A text that fails gets one rewrite with the problems pointed out; if it still fails, it's replaced: the weather line by a plain sentence built from the data, a news story by its original headline, the storm note by the board's own facts. The Actions log shows every failure ("Fact check, ...").
- `python scripts/make_summary.py --dry-run` prints the prompts without calling the API.
- If the day's summary hasn't been written, the box says so instead of showing yesterday's.

## Change code (no USB needed)

Push a change under `firmware/` to `main`. GitHub Actions builds it and publishes a release, and the board installs it at its next wake.

- Check the Actions tab: if the build fails, no release is made and the board keeps what it has.
- If new firmware crashes, hangs or can't join Wi-Fi on its first run, the board goes back to the previous one. It tries that version up to 3 times in all, then waits for a newer release.
- That can't catch everything. Firmware that runs but breaks updating needs a USB upload to fix.
- After a USB upload (version 0) the board replaces it with the latest release, unless that release is the last one it installed.

## Upload firmware over USB (needed the first time)

1. Copy `firmware/grad_display/secrets.h.example` to `secrets.h` in the same folder and fill in your Wi-Fi.
2. Close the Arduino IDE Serial Monitor (it holds the COM port).
3. Run `.\flash.ps1 COM3`, using your board's port. `.\flash.ps1` alone only compiles.

Board options are in `firmware/grad_display/sketch.yaml`. Built with ESP32 core 3.3.12, GxEPD2 1.6.9, ArduinoJson 7.4.3.

## Look and fonts

- `python scripts/preview.py` draws `preview.png`: the screen as it would look now, with today's forecast and `summary.json` (`--hour 9` for the morning, `--dry` for no rain, `--chances 0,26,0,0,0,32,0`, `--maybe` or `--night` for the unlikely and night-only versions, `--alert "text"` for the banner, `--stale "9:00 PM"` for a failed weather update). It copies the layout numbers in `grad_display.ino`: change both together.
- AI text never gets cut off: `scripts/gfxfont.py` measures it with the display's own fonts before it's saved, and asks for a shorter version if it won't fit. The board then uses the bigger font when the text fits, else the smaller one.
- The text uses Inter (SIL Open Font License, [fonts/OFL.txt](fonts/OFL.txt)), converted to display fonts in `firmware/grad_display/fonts.h` by `python scripts/make_fonts.py path/to/Inter.ttf`. Both scripts need Pillow.

## Hardware notes

Pins (enable 7, BUSY 48, RST 47, DC 46, CS 45, SCK 12, MOSI 11) come from a third-party project, not Elecrow documentation.
The `GxEPD2_579_GDEY0579T93` display class is a community-confirmed match.

## Security

- `secrets.h` is compiled into the firmware. Never publish a `.bin` built with it.
- Wi-Fi details saved on the board are not encrypted.
- Anyone who can push to this repo can run code on the board, on your home network. Keep 2FA on.
- Firmware updates verify GitHub's certificate. The config and weather downloads don't.
