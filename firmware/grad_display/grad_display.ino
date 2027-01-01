// CrowPanel ESP32 5.79" E-Paper (792x272) - date, weather, graduation countdown, next rain/snow
// Libraries: GxEPD2, ArduinoJson (v7), Adafruit GFX.
// Board settings are in sketch.yaml. Wi-Fi goes in secrets.h. Settings: config.json.
// The text box at the bottom comes from summary.json, written daily by a GitHub Action.

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <SPI.h>
#include <GxEPD2_BW.h>
#include "fonts.h"  // Inter, made by scripts/make_fonts.py
#include <time.h>
#include <esp_ota_ops.h>
#include <esp_timer.h>
#include "config.h"
#include "ota.h"
#include "summary.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else  // builds without secrets.h use the Wi-Fi details already saved on the board
#define SECRET_WIFI_SSID ""
#define SECRET_WIFI_PASS ""
#endif

// Pins for the 5.79" CrowPanel
#define EPD_ENABLE 7
#define EPD_BUSY   48
#define EPD_RST    47
#define EPD_DC     46
#define EPD_CS     45
#define EPD_SCK    12
#define EPD_MOSI   11

GxEPD2_BW<GxEPD2_579_GDEY0579T93, GxEPD2_579_GDEY0579T93::HEIGHT> display(
  GxEPD2_579_GDEY0579T93(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

Config config;

const int FORECAST_DAYS = 7;
const int NO_DATA = -999;

// One hour of the forecast. Each value covers the hour BEFORE its time
// (the 3 PM entry is rain from 2 to 3 PM).
struct Hour {
  int8_t day, hour;  // day 0 = today
  uint8_t chance, code;
  float amount, rain, snow, temp, feels, wind, gust;  // inches; F (feels = feels-like); mph
  float dew, uv;                                      // dew point F, UV index
  bool isDay;                                         // daylight (for sun or moon icons)
};
Hour hours[FORECAST_DAYS * 24];
int hourCount = 0;
String forecastStart;  // the first hourly time in the forecast, like "2026-12-21T00:00"


// Air quality (US AQI) for today and tomorrow, by the same hour index as hours[]: overall,
// and the parts from fine particles (smoke, haze) and ozone. -1 = unknown.
const int AQ_HOURS = 48;
int16_t aqi[AQ_HOURS], aqiPm[AQ_HOURS], aqiOzone[AQ_HOURS];
int aqCount = 0;

// Official National Weather Service alerts for this spot (up to 3, most severe first)
const int MAX_NWS = 3;
String nwsText[MAX_NWS];
int nwsCount = 0;

// The next rain/snow event that touches 5 AM-8 PM, from its first to its last wet hour
struct Storm {
  bool found = false;
  bool maybe = false;  // it was likely at an earlier refresh, and now there's only a small chance left
  int startDay = 0, startHour = 0, endDay = 0, endHour = 0;  // clock times it starts and stops
  int chance = 0;                  // highest chance, %
  float rain = 0, snow = 0;        // totals, inches
  int gust = 0;                    // strongest gust, mph
  int peakDay = 0, peakHour = 0;   // hour with the most rain/snow (start of that hour)
  float peak = 0;
  bool thunder = false, ice = false, snowCode = false;
  float tempSum = 0;
  int hours = 0;
};

// The last likely storm shown, kept between refreshes (0 = none). While some chance of it remains
// the card says "Maybe rain" instead of jumping to dry and back each time the forecast wobbles.
time_t lastStormStart = 0, lastStormEnd = 0;
const int SMALL_CHANCE = 20;  // %: below this on every day counts as dry

// When you run: 2:30 PM on school days, 9 AM on weekends (rain is checked for 2 hours from then)
const int WEEKDAY_RUN_HOUR = 14, WEEKDAY_RUN_MIN = 30;
const int WEEKEND_RUN_HOUR = 9, WEEKEND_RUN_MIN = 0;

// Conditions for a run
struct Run {
  int hour = WEEKDAY_RUN_HOUR, minute = WEEKDAY_RUN_MIN;  // when it starts
  int temp = NO_DATA, feels = NO_DATA, wind = 0, code = 0;
  int chance = 0;       // highest rain chance during the run, %
  int rainHour = -1;    // hour rain is likely to start during the run, or -1
  int thunderHour = -1; // hour thunderstorms are likely during the run, or -1
  int dew = NO_DATA, uv = 0;  // dew point F; highest UV index
};

struct Weather {
  bool ok = false;
  int temp = 0, feels = 0, hi = 0, lo = 0, code = 0;  // feels = feels-like right now
  bool isDay = true;  // for a sun or moon icon
  int tmrwHi = NO_DATA;
  int tonightLow = NO_DATA, tonightFeels = NO_DATA;  // coldest from now until 7 AM
  Run run[2];                                         // [0] today, [1] tomorrow
  Storm storm;
  Storm overnight;                        // if no daytime storm: the next one that's only at night
  int weekday = 0;                        // today, 0 = Sunday
  // Local date and time as reported by the weather API (a backup for the time servers)
  int year = 0, month = 0, day = 0, hour = 12, minute = 0;
  int daysAhead = 0;    // how many days the forecast covers, today included (7 when fresh)
  bool stale = false;   // the download failed, so this comes from the last forecast saved on the board
  String savedAt;       // when that one was downloaded: "9:00 PM" or "Mon 9:00 PM"
};

// Facts about this board that the alerts need, beyond the forecast
struct AlertContext {
  bool clockOk = false;   // the real clock is set (needed for clock changes)
  bool firstFreezeDone = false;  // there's already been a freeze this autumn
};

// (Functions go below the structs: Arduino puts its automatic declarations above the first one.)
bool isWeekend(int weekday) { return weekday == 0 || weekday == 6; }

const char* describeCode(int c) {
  if (c == 0) return "Clear";
  if (c == 1) return "Mostly clear";
  if (c == 2) return "Partly cloudy";
  if (c == 3) return "Overcast";
  if (c == 45 || c == 48) return "Fog";
  if (c >= 51 && c <= 57) return "Drizzle";
  if (c >= 61 && c <= 67) return "Rain";
  if (c >= 71 && c <= 77) return "Snow";
  if (c >= 80 && c <= 82) return "Showers";
  if (c == 85 || c == 86) return "Snow showers";
  if (c >= 95) return "Thunderstorm";
  return "Unknown";
}

// Use secrets.h if filled in (and remember it on the board), else the remembered copy
bool connectWiFi() {
  String ssid = SECRET_WIFI_SSID, pass = SECRET_WIFI_PASS;
  if (ssid == "YOUR_WIFI_NAME") ssid = "";

  Preferences prefs;
  if (prefs.begin("wifi", false)) {
    if (ssid.length()) {
      if (prefs.getString("ssid", "") != ssid) prefs.putString("ssid", ssid);
      if (prefs.getString("pass", "") != pass) prefs.putString("pass", pass);
    } else {
      ssid = prefs.getString("ssid", "");
      pass = prefs.getString("pass", "");
    }
    prefs.end();
  }
  if (!ssid.length()) {
    Serial.println("No Wi-Fi details: fill in secrets.h and upload over USB");
    return false;
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(250);
  return WiFi.status() == WL_CONNECTED;
}

// Try the internet time servers a few times
bool syncTime(struct tm &out) {
  for (int attempt = 0; attempt < 3; attempt++) {
    configTzTime(config.timezone.c_str(), "time.google.com", "pool.ntp.org", "time.cloudflare.com");
    if (getLocalTime(&out, 8000)) return true;
    delay(1000);
  }
  return false;
}

// The last good forecast, kept in the board's flash for when the weather service can't be reached
const char* const FORECAST_FILE = "/forecast.json";
const char* const FORECAST_TEMP = "/forecast.tmp";

// Read a forecast into w. For a saved one, pass the real clock in `now`: the numbers for "now",
// "today" and "tomorrow" are then looked up for the current day and hour, not the day it was saved.
bool parseForecast(const String &json, Weather &w, const struct tm *now) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) {
    Serial.printf("Forecast unreadable (%s, %u bytes)\n", err.c_str(), json.length());
    return false;
  }
  // Must be complete: at least a day of hours, and a current temperature
  if (doc["hourly"]["time"].size() < 24 || doc["hourly"]["temperature_2m"].size() < 24 ||
      !doc["current"]["temperature_2m"].is<float>()) {
    Serial.println("Forecast incomplete");
    return false;
  }
  if (now && (fabsf((doc["latitude"] | 999.0f) - config.latitude) > 0.3 ||
              fabsf((doc["longitude"] | 999.0f) - config.longitude) > 0.3)) {
    Serial.println("Saved forecast is for another place");  // the location changed in config.json
    return false;
  }
  w = Weather();
  w.temp = lroundf(doc["current"]["temperature_2m"].as<float>());
  w.feels = lroundf(doc["current"]["apparent_temperature"] | (float)w.temp);
  w.code = doc["current"]["weather_code"].as<int>();
  w.isDay = (doc["current"]["is_day"] | 1) == 1;
  // Local date like "2026-12-19T23:00" - used as a backup if time servers fail
  const char* ts = doc["current"]["time"] | "";
  if (sscanf(ts, "%d-%d-%dT%d:%d", &w.year, &w.month, &w.day, &w.hour, &w.minute) != 5) return false;
  if (now) {
    w.year = now->tm_year + 1900; w.month = now->tm_mon + 1; w.day = now->tm_mday;
    w.hour = now->tm_hour; w.minute = now->tm_min;
  }
  struct tm d = {};
  d.tm_year = w.year - 1900; d.tm_mon = w.month - 1; d.tm_mday = w.day; d.tm_hour = 12;
  mktime(&d);
  w.weekday = d.tm_wday;  // before readHourly: it needs the weekday for weekend run times
  readHourly(doc["hourly"], w);
  if (now) {  // the saved "current" reading is old: use what it forecast for this hour
    const Hour *h = findHour(0, w.hour);
    if (!h || h->temp <= -1000) return false;  // too old: it doesn't reach today
    w.temp = lroundf(h->temp);
    w.feels = lroundf(h->feels);
    w.code = h->code;
    w.isDay = h->isDay;
  }
  w.ok = true;
  return true;
}

// Download the forecast, trying up to 3 times. If that fails, use the last good one saved on the
// board (w.stale), so the screen keeps its weather instead of going blank.
Weather fetchWeather(bool haveTime, const struct tm &now) {
  Weather w;
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" + String(config.latitude, 2) +
               "&longitude=" + String(config.longitude, 2) +
               "&current=temperature_2m,apparent_temperature,weather_code,is_day"
               "&hourly=temperature_2m,apparent_temperature,precipitation_probability,precipitation,rain,"
               "showers,snowfall,weather_code,wind_speed_10m,wind_gusts_10m,dew_point_2m,uv_index,is_day"
               "&temperature_unit=fahrenheit&precipitation_unit=inch&wind_speed_unit=mph&timezone=auto"
               "&forecast_days=" + String(FORECAST_DAYS);
  bool storage = LittleFS.begin(true);  // true: set it up the first time
  if (!storage) Serial.println("Storage unavailable: can't save the forecast");

  for (int attempt = 1; attempt <= 3; attempt++) {
    WiFiClientSecure client;
    client.setInsecure();  // fine for public weather data
    HTTPClient http;
    http.setConnectTimeout(10000);
    http.setTimeout(15000);
    int status = http.begin(client, url) ? http.GET() : 0;
    String json = status == 200 ? http.getString() : String("");
    http.end();
    if (status == 200 && parseForecast(json, w, nullptr)) {
      if (storage) {  // write a new file, then swap it in, so a power cut can't leave half a forecast
        File f = LittleFS.open(FORECAST_TEMP, "w");
        bool written = f && f.print(json) == json.length();
        if (f) f.close();
        if (!written || !LittleFS.rename(FORECAST_TEMP, FORECAST_FILE)) Serial.println("Couldn't save the forecast");
      }
      return w;
    }
    Serial.printf("Weather download failed, try %d of 3 (status %d)\n", attempt, status);
    if (attempt < 3) delay(attempt * 5000);
  }

  w = Weather();
  w.stale = true;
  if (!storage || !LittleFS.exists(FORECAST_FILE)) return w;
  File f = LittleFS.open(FORECAST_FILE, "r");
  String json = f ? f.readString() : String("");
  if (f) f.close();
  if (!parseForecast(json, w, haveTime ? &now : nullptr)) w = Weather();
  w.stale = true;
  if (!w.ok) return w;
  // When it was saved: its own "current" time
  JsonDocument filter, doc;
  filter["current"]["time"] = true;
  deserializeJson(doc, json, DeserializationOption::Filter(filter));
  w.savedAt = clockLabel(doc["current"]["time"] | "", haveTime, now);
  Serial.println("Using the saved forecast from " + w.savedAt);
  return w;
}

// Copy the hourly forecast into hours[], and work out today's and tomorrow's numbers
void readHourly(JsonObject hourly, Weather &w) {
  JsonArray time = hourly["time"], temp = hourly["temperature_2m"];
  JsonArray chance = hourly["precipitation_probability"], total = hourly["precipitation"];
  JsonArray rain = hourly["rain"], showers = hourly["showers"], snow = hourly["snowfall"];
  JsonArray code = hourly["weather_code"], gust = hourly["wind_gusts_10m"];
  JsonArray feels = hourly["apparent_temperature"], wind = hourly["wind_speed_10m"];
  JsonArray dew = hourly["dew_point_2m"], uv = hourly["uv_index"], isDay = hourly["is_day"];
  float hiT = -1000, loT = 1000, tmrwHiT = -1000;
  String date;
  int day = -1;
  int lastChance = 0;  // fills gaps in the forecast, as the summary script does
  hourCount = 0;
  forecastStart = "";
  char today[11];
  snprintf(today, sizeof(today), "%04d-%02d-%02d", w.year, w.month, w.day);
  for (size_t i = 0; i < time.size(); i++) {
    String ts = time[i] | "";
    if (ts.length() < 13) continue;
    if (strcmp(ts.substring(0, 10).c_str(), today) < 0) continue;  // a saved forecast: days already over
    if (!forecastStart.length()) {
      if (ts.substring(0, 10) != today) return;  // doesn't cover today at all
      forecastStart = ts;
    }
    if (ts.substring(0, 10) != date) { date = ts.substring(0, 10); day++; }
    if (day >= FORECAST_DAYS) break;
    Hour &h = hours[hourCount++];
    h.day = day;
    h.hour = ts.substring(11, 13).toInt();
    lastChance = chance[i] | lastChance;
    h.chance = lastChance;
    h.code = code[i] | 0;
    h.amount = total[i] | 0.0f;
    h.rain = (rain[i] | 0.0f) + (showers[i] | 0.0f);
    h.snow = snow[i] | 0.0f;
    h.temp = temp[i] | -1000.0f;
    h.gust = gust[i] | 0.0f;
    h.feels = feels[i] | h.temp;
    h.wind = wind[i] | 0.0f;
    h.dew = dew[i] | -1000.0f;
    h.uv = uv[i] | 0.0f;
    h.isDay = (isDay[i] | (h.hour >= 7 && h.hour <= 17 ? 1 : 0)) == 1;

    if (h.temp > -1000 && day == 0) {
      hiT = max(hiT, h.temp);
      loT = min(loT, h.temp);
    }
    if (h.temp > -1000 && day == 1) tmrwHiT = max(tmrwHiT, h.temp);
  }
  w.daysAhead = hourCount ? hours[hourCount - 1].day + 1 : 0;
  if (hiT > -1000) { w.hi = lroundf(hiT); w.lo = lroundf(loT); }
  if (tmrwHiT > -1000) w.tmrwHi = lroundf(tmrwHiT);
  for (int d = 0; d < 2; d++) w.run[d] = runFor(d, isWeekend((w.weekday + d) % 7));
  findTonight(w);
  findStorm(w);
}

// The run on day d (0 today, 1 tomorrow). For a :30 start, temperatures are halfway between the
// hours either side. Rain comes from the next 2-3 entries (each covers the hour before its time).
Run runFor(int d, bool weekend) {
  Run r;
  r.hour = weekend ? WEEKEND_RUN_HOUR : WEEKDAY_RUN_HOUR;
  r.minute = weekend ? WEEKEND_RUN_MIN : WEEKDAY_RUN_MIN;
  const Hour *a = findHour(d, r.hour), *b = findHour(d, r.minute ? r.hour + 1 : r.hour);
  if (!a || !b) return r;
  r.temp = lroundf((a->temp + b->temp) / 2);
  r.feels = lroundf((a->feels + b->feels) / 2);
  r.wind = lroundf((a->wind + b->wind) / 2);
  r.code = b->code;
  if (a->dew > -1000 && b->dew > -1000) r.dew = lroundf((a->dew + b->dew) / 2);
  r.uv = lroundf(max(a->uv, b->uv));
  for (int hour = r.hour + 1; hour <= r.hour + (r.minute ? 3 : 2); hour++) {
    const Hour *h = findHour(d, hour);
    if (!h) continue;
    r.chance = max(r.chance, (int)h->chance);
    if (r.rainHour < 0 && isWet(*h)) r.rainHour = hour - 1;
    if (r.thunderHour < 0 && h->code >= 95) r.thunderHour = hour - 1;
  }
  return r;
}

// Tonight's low (and feels-like low): from now until 7 AM
void findTonight(Weather &w) {
  int untilDay = w.hour < 5 ? 0 : 1;
  float lo = 1000, feelsLo = 1000;
  for (int i = 0; i < hourCount; i++) {
    const Hour &h = hours[i];
    bool future = h.day > 0 || h.hour > w.hour;
    bool beforeMorning = h.day < untilDay || (h.day == untilDay && h.hour <= 7);
    if (!future || !beforeMorning || h.temp <= -1000) continue;
    lo = min(lo, h.temp);
    feelsLo = min(feelsLo, h.feels);
  }
  if (lo < 1000) { w.tonightLow = lroundf(lo); w.tonightFeels = lroundf(feelsLo); }
}

// Same rule as scripts/make_summary.py: measurable with a 30%+ chance, or a 70%+ chance
bool isWet(const Hour &h) {
  return (h.amount > 0 && h.chance >= 30) || h.chance >= 70;
}

// Part of the last storm shown, with some chance left
bool isLeftover(const Weather &w, const Hour &h) {
  if (h.chance < SMALL_CHANCE || !lastStormEnd || forecastTime(w, 0, w.hour) >= lastStormEnd) return false;
  time_t t = forecastTime(w, h.day, h.hour);
  return t > lastStormStart - 3 * 3600 && t <= lastStormEnd + 3 * 3600;
}

// The next wet hour between 5 AM and 8 PM, then stretch back and forward to the whole
// event, allowing dry gaps of up to 3 hours. Also in scripts/make_summary.py: keep them alike.
// (The script only looks for likely storms, not the overnight and "maybe" ones below.)
void findStorm(Weather &w) {
  w.storm = stormFrom(w, false, false);
  if (w.storm.found) return;
  w.overnight = stormFrom(w, true, false);
  w.storm = stormFrom(w, false, true);
  // Both: show the "maybe" one only if it's over before the likely overnight one starts
  const Storm &a = w.storm, &b = w.overnight;
  if (a.found && b.found && b.startDay * 24 + b.startHour <= a.endDay * 24 + a.endHour) w.storm = Storm();
}

// anyTime: also storms entirely between 8 PM and 5 AM. leftover: look for what's left of the last one.
Storm stormFrom(const Weather &w, bool anyTime, bool leftover) {
  Storm s;
  auto wet = [&](const Hour &h) { return isWet(h) || (leftover && isLeftover(w, h)); };
  int first = 0;  // first hour that hasn't finished yet
  while (first < hourCount && hours[first].day == 0 && hours[first].hour <= w.hour) first++;
  int trigger = first;
  while (trigger < hourCount &&
         !((anyTime || (hours[trigger].hour >= 6 && hours[trigger].hour <= 20)) && wet(hours[trigger]))) trigger++;
  if (trigger >= hourCount) return s;

  int start = trigger, end = trigger, dry = 0;
  for (int k = trigger - 1; k >= first; k--) {
    if (wet(hours[k])) { start = k; dry = 0; }
    else if (++dry > 3) break;
  }
  dry = 0;
  for (int k = trigger + 1; k < hourCount; k++) {
    if (wet(hours[k])) { end = k; dry = 0; }
    else if (++dry > 3) break;
  }

  s.found = true;
  s.maybe = leftover;
  s.startDay = hours[start].day;
  s.startHour = hours[start].hour - 1;  // the entry covers the hour before
  if (s.startHour < 0) { s.startHour = 23; s.startDay--; }
  s.endDay = hours[end].day;
  s.endHour = hours[end].hour;
  for (int k = start; k <= end; k++) {
    const Hour &h = hours[k];
    s.rain += h.rain;  // totals count every hour from start to end, even light ones
    s.snow += h.snow;
    if (!wet(h)) continue;
    s.chance = max(s.chance, (int)h.chance);
    s.gust = max(s.gust, (int)lroundf(h.gust));
    if (h.amount > s.peak) {
      s.peak = h.amount;
      s.peakDay = h.day;
      s.peakHour = h.hour - 1;
      if (s.peakHour < 0) { s.peakHour = 23; s.peakDay--; }
    }
    if (h.code >= 95) s.thunder = true;
    if (h.code == 56 || h.code == 57 || h.code == 66 || h.code == 67) s.ice = true;
    if ((h.code >= 71 && h.code <= 77) || h.code == 85 || h.code == 86) s.snowCode = true;
    if (h.temp > -1000) { s.tempSum += h.temp; s.hours++; }
  }
  return s;
}

// Air quality for today and tomorrow (Open-Meteo, free). Fills aqi[]; leaves aqCount 0 on failure.
void fetchAirQuality() {
  aqCount = 0;
  WiFiClientSecure client;
  client.setInsecure();  // fine for public data
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  String url = "https://air-quality-api.open-meteo.com/v1/air-quality?latitude=" + String(config.latitude, 2) +
               "&longitude=" + String(config.longitude, 2) +
               "&hourly=us_aqi,us_aqi_pm2_5,us_aqi_ozone&timezone=auto&forecast_days=2";
  if (!http.begin(client, url)) return;
  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      JsonArray all = doc["hourly"]["us_aqi"], pm = doc["hourly"]["us_aqi_pm2_5"], o3 = doc["hourly"]["us_aqi_ozone"];
      // Hour i here must be hour i of the forecast; if the first times differ, don't use it at all
      if (String(doc["hourly"]["time"][0] | "") != forecastStart) {
        Serial.println("Air quality hours don't line up with the forecast: skipping");
        http.end();
        return;
      }
      for (size_t i = 0; i < all.size() && aqCount < AQ_HOURS; i++, aqCount++) {
        aqi[aqCount] = all[i] | -1;
        aqiPm[aqCount] = pm[i] | -1;
        aqiOzone[aqCount] = o3[i] | -1;
      }
    }
  } else {
    Serial.println("Air quality download failed");
  }
  http.end();
}

// "2026-12-24T18:00:00-05:00" -> "Thu 6 PM" (or "6:15 PM" today), using the forecast's dates
String alertTime(const Weather &w, const char *iso) {
  int y, mo, d, h, mi;
  if (!iso || sscanf(iso, "%d-%d-%dT%d:%d", &y, &mo, &d, &h, &mi) != 5) return "";
  struct tm a = {}, b = {};
  a.tm_year = y - 1900; a.tm_mon = mo - 1; a.tm_mday = d; a.tm_hour = 12; a.tm_isdst = -1;
  b.tm_year = w.year - 1900; b.tm_mon = w.month - 1; b.tm_mday = w.day; b.tm_hour = 12; b.tm_isdst = -1;
  int day = lround(difftime(mktime(&a), mktime(&b)) / 86400.0);
  String clock = mi ? fmtClock(h, mi) : fmtHour(h);
  return day == 0 ? clock : dayLabel(w, day, true) + " " + clock;
}

// Official NWS alerts for this point (api.weather.gov, free, US only). Keeps the event name and
// times: "Winter Storm Warning from Thu 7 PM until Fri 6 AM". Only real, current alerts.
void fetchNwsAlerts(const Weather &w) {
  nwsCount = 0;
  if (!w.ok) return;
  WiFiClientSecure client;
  client.setInsecure();  // fine for public data
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  http.useHTTP10(true);  // plain (not chunked) reply, so it can be read as a stream
  String url = "https://api.weather.gov/alerts/active?status=actual&message_type=alert,update&point=" +
               String(config.latitude, 4) + "," + String(config.longitude, 4);
  if (!http.begin(client, url)) return;
  http.setUserAgent("inkdisplay-epaper");  // the NWS asks every client to name itself
  http.addHeader("Accept", "application/geo+json");
  if (http.GET() == 200) {
    JsonDocument filter;  // only keep these fields: alerts include long text we don't need
    JsonObject f = filter["features"][0]["properties"].to<JsonObject>();
    for (const char *k : {"event", "severity", "onset", "ends", "expires"}) f[k] = true;
    JsonDocument doc;
    if (!deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter))) {
      static const char *order[] = {"Extreme", "Severe", "Moderate", "Minor", "Unknown"};
      for (int level = 0; level < 5 && nwsCount < MAX_NWS; level++) {
        for (JsonObject a : doc["features"].as<JsonArray>()) {
          JsonObject p = a["properties"];
          if (nwsCount >= MAX_NWS || strcmp(p["severity"] | "Unknown", order[level]) != 0) continue;
          String event = p["event"] | "Weather alert";
          const char *onset = p["onset"].as<const char *>();
          // Only "ends" is when the hazard ends. ("expires" is just when the message is replaced,
          // so it isn't shown: no end time is better than a wrong one.)
          const char *ends = p["ends"].as<const char *>();
          time_t nowT = forecastTime(w, 0, w.hour) + w.minute * 60;
          time_t start = onset ? parseTime(String(onset)) : 0, end = ends ? parseTime(String(ends)) : 0;
          if (end && end <= nowT) continue;  // already over
          bool dup = false;                  // an update and its original: show it once
          for (int k = 0; k < nwsCount; k++) dup |= nwsText[k].startsWith(event);
          if (dup) continue;
          String text = event;
          if (start && start > nowT) text += " from " + alertTime(w, onset);
          if (end) text += " until " + alertTime(w, ends);
          nwsText[nwsCount++] = text;
        }
      }
    }
  } else {
    Serial.println("NWS alerts download failed");
  }
  http.end();
}

// Has it already frozen (32F or below) this autumn? Looks up the real daily lows for the past
// 92 days (Open-Meteo, 2 KB) and checks the days since August 1. Returns true if the download
// fails too: better to miss a "first freeze" alert than to show a wrong one.
bool alreadyFrozeThisSeason(const Weather &w) {
  if (!w.ok) return true;
  WiFiClientSecure client;
  client.setInsecure();  // fine for public data
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" + String(config.latitude, 2) +
               "&longitude=" + String(config.longitude, 2) +
               "&daily=temperature_2m_min&temperature_unit=fahrenheit&timezone=auto&past_days=92&forecast_days=1";
  bool froze = true;
  if (http.begin(client, url) && http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      int seasonYear = w.month >= 8 ? w.year : w.year - 1;
      char seasonStart[11], today[11];
      snprintf(seasonStart, sizeof(seasonStart), "%04d-08-01", seasonYear);
      snprintf(today, sizeof(today), "%04d-%02d-%02d", w.year, w.month, w.day);
      JsonArray days = doc["daily"]["time"], lows = doc["daily"]["temperature_2m_min"];
      froze = false;
      for (size_t i = 0; i < days.size(); i++) {
        const char *day = days[i] | "";
        // Days already over, since August 1 (dates like "2026-11-25" sort as text)
        if (strcmp(day, seasonStart) >= 0 && strcmp(day, today) < 0 && !lows[i].isNull() && lows[i].as<float>() <= 32) {
          froze = true;
          break;
        }
      }
    }
  } else {
    Serial.println("Past lows download failed: skipping the first-freeze alert");
  }
  http.end();
  return froze;
}

struct tm gradDate() {
  struct tm target = {};
  target.tm_year = config.gradYear - 1900;
  target.tm_mon = config.gradMonth - 1;
  target.tm_mday = config.gradDay;
  target.tm_hour = 12;
  target.tm_isdst = -1;
  return target;
}

// Whole days from today until graduation (noon-to-noon dodges DST issues)
long daysUntilGrad(struct tm now) {
  struct tm today = now;
  today.tm_hour = 12; today.tm_min = 0; today.tm_sec = 0; today.tm_isdst = -1;
  struct tm target = gradDate();
  return lround(difftime(mktime(&target), mktime(&today)) / 86400.0);
}

int textWidth(const String &s) {
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(s, 0, 100, &x1, &y1, &w, &h);
  return w;
}

// Draw text horizontally centered on cx, with baseline at y
void drawCentered(const String &s, int cx, int y) {
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(s, 0, y, &x1, &y1, &w, &h);
  display.setCursor(cx - w / 2 - x1, y);
  display.print(s);
}

// Use the big font if the text fits, else the small one, else cut it off with "..."
void drawFitted(String s, int cx, int y, int maxW, const GFXfont *big, const GFXfont *small) {
  display.setFont(big);
  if (textWidth(s) > maxW) {
    display.setFont(small);
    if (textWidth(s) > maxW) {
      while (s.length() && textWidth(s + "...") > maxW) s.remove(s.length() - 1);
      s += "...";
    }
  }
  drawCentered(s, cx, y);
}

// Word-wrap text onto up to n lines of the current font; "..." if it doesn't all fit.
// Returns false if it had to cut. (scripts/gfxfont.py wrap() does the same: keep them alike.)
bool wrapLines(const String &text, int maxW, String lines[], int n) {
  for (int k = 0; k < n; k++) lines[k] = "";
  int line = 0;
  int i = 0;
  while (i < (int)text.length()) {
    int sp = text.indexOf(' ', i);
    if (sp < 0) sp = text.length();
    String word = text.substring(i, sp);
    i = sp + 1;
    if (!word.length()) continue;
    String &cur = lines[line];
    String trial = cur.length() ? cur + " " + word : word;
    if (textWidth(trial) <= maxW) { cur = trial; continue; }
    if (line < n - 1 && cur.length() && textWidth(word) <= maxW) {  // start the next line
      lines[++line] = word;
      continue;
    }
    cur = trial;  // out of room: cut this line off
    while (cur.length() && textWidth(cur + "...") > maxW) cur.remove(cur.length() - 1);
    cur.trim();
    cur += "...";
    return false;
  }
  return true;
}

// Wrap text in the biggest font that fits: big font on up to nBig lines, else small on nSmall.
// Returns the font used; lines[] gets the text (cut with "..." only if even the small font fails).
const GFXfont* wrapFitted(const String &text, int maxW, String lines[],
                          const GFXfont *big, int nBig, const GFXfont *small, int nSmall) {
  display.setFont(big);
  if (wrapLines(text, maxW, lines, nBig)) return big;
  display.setFont(small);
  wrapLines(text, maxW, lines, nSmall);
  return small;
}

// 17, 5 -> "5:05 PM"
String fmtClock(int h, int m) {
  char out[12];
  snprintf(out, sizeof(out), "%d:%02d %s", h % 12 ? h % 12 : 12, m, h < 12 ? "AM" : "PM");
  return out;
}

// "2026-12-20T17:07..." (local) as "5:07 PM", or "Sat 5:07 PM" if it wasn't today
String clockLabel(const String &iso, bool haveTime, const struct tm &now) {
  int y, mo, d, h, mi;
  if (sscanf(iso.c_str(), "%d-%d-%dT%d:%d", &y, &mo, &d, &h, &mi) != 5) return "";
  String out = fmtClock(h, mi);
  if (haveTime && (y != now.tm_year + 1900 || mo != now.tm_mon + 1 || d != now.tm_mday)) {
    struct tm t = {};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = 12;
    mktime(&t);
    out = String(dayName(t.tm_wday, true)) + " " + out;
  }
  return out;
}

// 14 -> "2 PM"
String fmtHour(int h) {
  h = ((h % 24) + 24) % 24;
  int h12 = h % 12 ? h % 12 : 12;
  return String(h12) + (h < 12 ? " AM" : " PM");
}

// Draw text with its right edge at x, baseline at y
void drawRight(const String &s, int x, int y) {
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(s, 0, y, &x1, &y1, &w, &h);
  display.setCursor(x - w - x1, y);
  display.print(s);
}

const char* precipType(const Storm &s) {
  if (s.thunder) return "Storms";
  if (s.ice) return "Freezing rain";
  bool snow = s.snow >= 0.05 || s.snowCode;
  bool rain = s.rain >= 0.01;
  if (snow && rain) return "Rain & snow";
  if (snow) return "Snow";
  if (!rain && s.hours) {  // only a chance given, no amounts: go by temperature, and say so if unclear
    float avg = s.tempSum / s.hours;
    if (avg <= 28) return "Snow";
    if (avg <= 36) return "Rain or snow";
  }
  return "Rain";
}

// "0.35 in rain", "1.2 in snow", "1.72 in rain + 0.1 in snow", or "" if too little to measure
String precipAmount(const Storm &s) {
  String out;
  if (s.rain >= 0.01) out = String(s.rain, 2) + " in rain";
  if (s.snow >= 0.05) {
    if (out.length()) out += " + ";
    out += String(s.snow, 1) + " in snow";
  }
  return out;
}

const char* dayName(int weekday, bool shortName) {
  static const char* names[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
  static const char* shorts[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  int d = ((weekday % 7) + 7) % 7;
  return shortName ? shorts[d] : names[d];
}

// "Today", "Tomorrow", or "Wednesday" (short: "Wed")
String dayLabel(const Weather &w, int day, bool shortName) {
  if (day == 0) return "Today";
  if (day == 1) return shortName ? "Tmrw" : "Tomorrow";
  return dayName(w.weekday + day, shortName);
}

// Local time of a forecast day + hour, for comparing with the times in summary.json
time_t forecastTime(const Weather &w, int day, int hour) {
  struct tm t = {};
  t.tm_year = w.year - 1900; t.tm_mon = w.month - 1; t.tm_mday = w.day + day;
  t.tm_hour = hour; t.tm_isdst = -1;
  return mktime(&t);
}

time_t parseTime(const String &s) {  // "2026-12-23T19:00"
  struct tm t = {};
  if (sscanf(s.c_str(), "%d-%d-%dT%d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min) != 5) return 0;
  t.tm_year -= 1900; t.tm_mon -= 1; t.tm_isdst = -1;
  return mktime(&t);
}

// The AI write-up from summary.json, if it's about the same storm the board found
String stormTextFor(const Weather &w, const Summary &summary) {
  if (!w.ok || !w.storm.found || w.storm.maybe || !summary.stormText.length()) return "";
  time_t aiStart = parseTime(summary.stormStart), aiEnd = parseTime(summary.stormEnd);
  time_t start = forecastTime(w, w.storm.startDay, w.storm.startHour);
  time_t end = forecastTime(w, w.storm.endDay, w.storm.endHour);
  if (!aiStart || !aiEnd || aiStart >= end || start >= aiEnd) return "";  // no overlap
  return summary.stormText;
}

// ---------- Drawing ----------
// Fonts (fonts.h): HERO big numbers, TITLE the date, BODY/BODY_B text, SMALL/SMALL_B labels.
#define HERO    (&InterHero)
#define TITLE   (&InterTitle)
#define BODY    (&InterBody)
#define BODY_B  (&InterBodyBold)
#define SMALL   (&InterSmall)
#define SMALL_B (&InterSmallBold)
#define DEG      "`"  // drawn as a degree sign in the text fonts
#define HERO_DEG "/"  // and in the big-number font

// Card positions: two cards between the date line and the bottom text
const int CARD_Y = 46, CARD_H = 158, CARD_R = 10;
// Baselines and positions. scripts/preview.py has the same numbers: change both.
const int DATE_Y = 34, STAMP_Y = 31, STAMP1_Y = 19, STAMP2_Y = 39;
const int CPILL_Y = 9, CPILL_H = 30, CPILL_TEXT_Y = 31;  // the countdown pill on the date line
const int SPLIT = 222, ICON_X = 59, ICON_Y = 108, TEMP_Y = 130, DESC_Y = 166, HL_Y = 192;
const int ROW_Y = 94, ROW_STEP = 24, RUN_LABEL_Y = 168, RUN_Y = 193;
const int BAND_H = 32, HEAD_Y = 69, FACTS_Y = 102;
const int AI_BIG_Y = 127, LINE_BIG = 23, AI_SMALL_Y = 125, LINE_SMALL = 18;  // 4 big or 5 small lines
const int PILL_Y = 213, PILL_H = 26, PILL_TEXT_Y = 232, TEXT1_Y = 234, TEXT2_Y = 262;
const int BANNER_Y = 209;  // top of the black alert banner
const int NOTICE_Y = 267;  // "Weather update failed...", only when it did
const int WEA_X = 20, WEA_W = 334;   // weather
const int RAIN_X = 364, RAIN_W = 408;  // rain/snow (scripts/gfxfont.py STORM uses its inner width)
const int PAD = 14;                  // space inside a card
const int LABEL_Y = CARD_Y + 22;     // baseline of the small label at a card's top

void drawCard(int x, int w) {
  display.drawRoundRect(x, CARD_Y, w, CARD_H, CARD_R, GxEPD_BLACK);
  display.drawRoundRect(x + 1, CARD_Y + 1, w - 2, CARD_H - 2, CARD_R - 1, GxEPD_BLACK);
}

// Text at x (left edge), cut with "..." if wider than maxW
void drawLeft(String s, int x, int y, int maxW, const GFXfont *font) {
  display.setFont(font);
  if (textWidth(s) > maxW) {
    while (s.length() && textWidth(s + "...") > maxW) s.remove(s.length() - 1);
    s.trim();
    s += "...";
  }
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(s, 0, y, &x1, &y1, &w, &h);
  display.setCursor(x - x1, y);
  display.print(s);
}

void thickLine(int x0, int y0, int x1, int y1) {  // 3 px wide
  for (int dx = -1; dx <= 1; dx++)
    for (int dy = -1; dy <= 1; dy++) display.drawLine(x0 + dx, y0 + dy, x1 + dx, y1 + dy, GxEPD_BLACK);
}

// Simple outline icons, drawn with shapes. (cx, cy) is the middle, s the size.
void drawSun(int cx, int cy, int r) {
  display.fillCircle(cx, cy, r, GxEPD_BLACK);
  display.fillCircle(cx, cy, r - 3, GxEPD_WHITE);
  for (int i = 0; i < 8; i++) {
    float a = i * PI / 4;
    thickLine(cx + cosf(a) * (r + 5), cy + sinf(a) * (r + 5), cx + cosf(a) * (r + 10), cy + sinf(a) * (r + 10));
  }
}

void drawMoon(int cx, int cy, int r) {
  display.fillCircle(cx, cy, r, GxEPD_BLACK);
  display.fillCircle(cx + r * 2 / 5, cy - r * 2 / 5, r * 4 / 5, GxEPD_WHITE);
}

// A cloud outline: the shapes drawn black and a bit bigger, then white on top
void drawCloud(int cx, int cy, int w) {
  int big = w * 3 / 10, left = w / 5, right = w * 9 / 50;
  int bottom = cy + 2 + left;
  for (int pass = 0; pass < 2; pass++) {
    int t = pass == 0 ? 3 : 0;
    uint16_t c = pass == 0 ? GxEPD_BLACK : GxEPD_WHITE;
    display.fillCircle(cx - 2, cy - 6, big + t, c);
    display.fillCircle(cx - w * 13 / 50, cy + 2, left + t, c);
    display.fillCircle(cx + w * 6 / 25, bottom - right, right + t, c);
    display.fillRect(cx - w * 13 / 50, cy - 2 - t, w * 1 / 2, bottom - cy + 2 + 2 * t, c);
  }
}

void drawWeatherIcon(int code, bool day, int cx, int cy) {
  const int W = 52;  // cloud width
  if (code <= 1) {
    if (day) drawSun(cx, cy, 13); else drawMoon(cx, cy, 17);
  } else if (code == 2) {
    if (day) drawSun(cx - 9, cy - 10, 10); else drawMoon(cx - 9, cy - 10, 12);
    drawCloud(cx + 4, cy + 6, W - 8);
  } else if (code == 45 || code == 48) {  // fog
    for (int i = 0; i < 3; i++) {
      display.fillRoundRect(cx - 22 + (i % 2) * 6, cy - 12 + i * 11, 40, 4, 2, GxEPD_BLACK);
    }
  } else {
    bool wet = code >= 51;
    drawCloud(cx, wet ? cy - 7 : cy, W);
    if (!wet) return;  // just cloudy
    int top = cy + 12, x = cx - 12;
    bool snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
    if (code >= 95) {  // lightning bolt
      display.fillTriangle(cx + 2, top, cx - 8, top + 13, cx + 1, top + 13, GxEPD_BLACK);
      display.fillTriangle(cx - 1, top + 10, cx + 8, top + 10, cx - 4, top + 23, GxEPD_BLACK);
    } else {
      for (int i = 0; i < 3; i++, x += 12) {
        if (snow) display.fillCircle(x, top + 6 + (i % 2) * 6, 3, GxEPD_BLACK);
        else thickLine(x + 3, top + 2, x - 2, top + 14);
      }
    }
  }
}

const char* shortSky(int c) {  // for "41 deg clear"
  if (c <= 1) return "clear";
  if (c == 2) return "some sun";
  if (c == 3) return "cloudy";
  if (c == 45 || c == 48) return "fog";
  if (c >= 51 && c <= 57) return "drizzle";
  if (c >= 61 && c <= 67) return "rain";
  if (c >= 71 && c <= 77) return "snow";
  if (c >= 80 && c <= 82) return "showers";
  if (c == 85 || c == 86) return "snow";
  if (c >= 95) return "storms";
  return "";
}

String tempText(int t) { return t == NO_DATA ? String("--") : String(t) + DEG; }

String shortHour(int h) {  // 14 -> "2p"
  return String(h % 12 ? h % 12 : 12) + (h < 12 ? "a" : "p");
}

const Hour* findHour(int day, int hour) {
  for (int i = 0; i < hourCount; i++) {
    if (hours[i].day == day && hours[i].hour == hour) return &hours[i];
  }
  return nullptr;
}

// Small solid icons for the hour-by-hour column, about 20 px wide
void miniCloud(int cx, int cy) {
  display.fillCircle(cx - 5, cy + 1, 4, GxEPD_BLACK);
  display.fillCircle(cx + 1, cy - 2, 6, GxEPD_BLACK);
  display.fillCircle(cx + 6, cy + 1, 4, GxEPD_BLACK);
  display.fillRect(cx - 5, cy + 1, 11, 5, GxEPD_BLACK);
}

void drawMiniIcon(int code, bool day, int cx, int cy) {
  if (code <= 1) {
    if (day) {
      display.fillCircle(cx, cy, 4, GxEPD_BLACK);
      for (int i = 0; i < 8; i++) {
        float a = i * PI / 4;
        display.drawLine(cx + cosf(a) * 6, cy + sinf(a) * 6, cx + cosf(a) * 9, cy + sinf(a) * 9, GxEPD_BLACK);
      }
    } else {
      display.fillCircle(cx, cy, 7, GxEPD_BLACK);
      display.fillCircle(cx + 3, cy - 3, 6, GxEPD_WHITE);
    }
  } else if (code == 2) {
    if (day) display.fillCircle(cx - 4, cy - 4, 5, GxEPD_BLACK);
    else { display.fillCircle(cx - 4, cy - 4, 5, GxEPD_BLACK); display.fillCircle(cx - 2, cy - 6, 4, GxEPD_WHITE); }
    display.fillCircle(cx + 1, cy + 1, 7, GxEPD_WHITE);  // gap around the cloud
    miniCloud(cx + 2, cy + 3);
  } else if (code == 45 || code == 48) {
    for (int i = 0; i < 3; i++) display.fillRect(cx - 8 + (i % 2) * 2, cy - 5 + i * 5, 14, 2, GxEPD_BLACK);
  } else if (code < 51) {
    miniCloud(cx, cy);
  } else {
    miniCloud(cx, cy - 3);
    bool snow = (code >= 71 && code <= 77) || code == 85 || code == 86;
    for (int i = -1; i <= 1; i++) {
      int x = cx + i * 5;
      if (code >= 95 && i == 0) display.fillTriangle(x + 1, cy + 4, x - 3, cy + 10, x + 2, cy + 10, GxEPD_BLACK);
      else if (snow) display.fillCircle(x, cy + 8, 1, GxEPD_BLACK);
      else { display.drawLine(x + 1, cy + 5, x - 1, cy + 10, GxEPD_BLACK); display.drawLine(x + 2, cy + 5, x, cy + 10, GxEPD_BLACK); }
    }
  }
}

bool isSnowCode(int c) { return (c >= 71 && c <= 77) || c == 85 || c == 86; }

String runTime(const Run &r) {  // "2:30" or "9:00"
  char out[8];
  snprintf(out, sizeof(out), "%d:%02d", r.hour % 12 ? r.hour % 12 : 12, r.minute);
  return out;
}

void drawWeatherCard(const Weather &w) {
  drawCard(WEA_X, WEA_W);
  if (!w.ok) {
    drawLeft("Now", WEA_X + PAD, LABEL_Y, 100, SMALL_B);
    display.setFont(BODY);
    drawCentered("Weather unavailable", WEA_X + WEA_W / 2, CARD_Y + 86);
    return;
  }
  const int leftW = SPLIT - 12 - WEA_X - PAD;
  const int minutes = w.hour * 60 + w.minute;
  const bool evening = minutes >= 16 * 60 + 30 || w.hour < 5;

  // Left: "Now: Clear", icon and big temperature, feels-like, then today's high/low or tonight's low
  drawLeft(String("Now: ") + describeCode(w.code), WEA_X + PAD, LABEL_Y, leftW, SMALL_B);
  drawWeatherIcon(w.code, w.isDay, ICON_X, ICON_Y);
  display.setFont(HERO);
  String t = String(w.temp) + HERO_DEG;
  int tx = min(98, SPLIT - 10 - textWidth(t));
  int16_t x1, y1; uint16_t tw, th;
  display.getTextBounds(t, 0, TEMP_Y, &x1, &y1, &tw, &th);
  display.setCursor(tx - x1, TEMP_Y);
  display.print(t);

  String feels = "Feels like " + String(w.feels) + DEG;
  display.setFont(BODY_B);
  drawLeft(feels, WEA_X + PAD, DESC_Y, leftW, textWidth(feels) <= leftW ? BODY_B : SMALL_B);
  String hl = evening && w.tonightLow != NO_DATA ? "Low tonight " + String(w.tonightLow) + DEG
                                                 : "High " + String(w.hi) + DEG + "  Low " + String(w.lo) + DEG;
  display.setFont(BODY);
  drawLeft(hl, WEA_X + PAD, HL_Y, leftW, textWidth(hl) <= leftW ? BODY : SMALL);

  display.drawFastVLine(SPLIT, CARD_Y + 30, CARD_H - 44, GxEPD_BLACK);
  const int COL_L = SPLIT + 12, COL_R = WEA_X + WEA_W - 12;

  // Right column: before noon, the rest of today every 2 hours; after noon, tomorrow and its run
  // (2:30, or 9:00 when tomorrow is a weekend day)
  if (w.hour < 12) {
    drawLeft("Today", COL_L, LABEL_Y, COL_R - COL_L, SMALL_B);
    const int todayHours[] = {8, 10, 12, 14, 16, 18, 20};
    int row = 0;
    for (int k = 0; k < 7 && row < 5; k++) {
      int hour = todayHours[k];
      if (hour <= w.hour) continue;
      const Hour *h = findHour(0, hour);
      int y = ROW_Y + row * ROW_STEP;
      drawLeft(shortHour(hour), COL_L, y, 40, SMALL);
      if (h) drawMiniIcon(h->code, h->isDay, COL_L + 50, y - 6);
      display.setFont(BODY_B);
      drawRight(h && h->temp > -1000 ? tempText(lroundf(h->temp)) : String("--"), COL_R, y);
      row++;
    }
  } else {
    drawLeft("Tomorrow", COL_L, LABEL_Y, COL_R - COL_L, SMALL_B);
    const int tmrwHours[] = {7, 14, 17};
    for (int k = 0; k < 3; k++) {
      const Hour *h = findHour(1, tmrwHours[k]);
      int y = ROW_Y + k * ROW_STEP;
      drawLeft(shortHour(tmrwHours[k]), COL_L, y, 40, SMALL);
      if (h) drawMiniIcon(h->code, h->isDay, COL_L + 50, y - 6);
      display.setFont(BODY_B);
      drawRight(h && h->temp > -1000 ? tempText(lroundf(h->temp)) : String("--"), COL_R, y);
    }
    // Tomorrow's run: "Run 2:30" with a sky icon (or the rain chance), then "47 deg  feels 36 deg"
    const Run &r = w.run[1];
    drawLeft("Run " + runTime(r), COL_L, RUN_LABEL_Y, COL_R - COL_L, SMALL);
    if (r.chance >= 30) {
      display.setFont(SMALL_B);
      drawRight(String(r.chance) + "%", COL_R, RUN_LABEL_Y);
    } else {
      const Hour *runHour = findHour(1, r.hour);
      drawMiniIcon(r.code, runHour ? runHour->isDay : true, COL_R - 10, RUN_LABEL_Y - 6);
    }
    drawLeft(tempText(r.temp), COL_L, RUN_Y, 50, BODY_B);
    display.setFont(SMALL);
    drawRight("feels " + tempText(r.feels), COL_R, RUN_Y);
  }
}

// A graduation cap, 26 px wide, white on the black pill. x is its left edge, cy the pill's middle.
const int CAP_W = 26;
void drawGradCap(int x, int cy) {
  display.fillRoundRect(x + 7, cy - 2, 13, 9, 3, GxEPD_WHITE);  // the part that sits on the head
  // The flat top: a black diamond 2 px bigger first, so there's a gap between it and the part below
  display.fillTriangle(x - 1, cy - 4, x + 13, cy - 12, x + 27, cy - 4, GxEPD_BLACK);
  display.fillTriangle(x - 1, cy - 4, x + 13, cy + 4, x + 27, cy - 4, GxEPD_BLACK);
  display.fillTriangle(x + 1, cy - 4, x + 13, cy - 10, x + 25, cy - 4, GxEPD_WHITE);
  display.fillTriangle(x + 1, cy - 4, x + 13, cy + 2, x + 25, cy - 4, GxEPD_WHITE);
  // The tassel, hanging from the right corner
  display.drawFastVLine(x + 22, cy - 4, 10, GxEPD_WHITE);
  display.drawFastVLine(x + 23, cy - 4, 10, GxEPD_WHITE);
  display.fillRect(x + 21, cy + 5, 4, 4, GxEPD_WHITE);
}

// Countdown: a black pill on the date line, between the date and the update times, with a
// graduation cap when it's counting to graduation. Uses the longest wording that fits.
void drawCountdownPill(long d, int left, int right) {
  String label = config.label;
  String title = label;
  title.setCharAt(0, toupper(title.charAt(0)));
  String options[3];
  if (d > 0) {
    String days = String(d) + (d == 1 ? " day" : " days");
    options[0] = days + " to " + label;
    options[1] = days + " to go";
    options[2] = days;
  } else if (d == 0) {
    options[0] = title + " day!";
    options[1] = "Today!";
  } else if (label == "graduation") {
    options[0] = "Congrats, graduate!";
    options[1] = "Congrats!";
  } else {
    options[0] = title + " has passed";
    options[1] = "Passed";
  }
  bool cap = label == "graduation";
  int capSpace = cap ? CAP_W + 8 : 0;
  display.setFont(BODY_B);
  for (int i = 0; i < 3; i++) {
    if (!options[i].length()) continue;
    int tw = textWidth(options[i]);
    int pw = tw + 22 + capSpace;
    if (pw > right - left) continue;
    int px = (left + right - pw) / 2;
    display.fillRoundRect(px, CPILL_Y, pw, CPILL_H, CPILL_H / 2, GxEPD_BLACK);
    if (cap) drawGradCap(px + 12, CPILL_Y + CPILL_H / 2);
    display.setTextColor(GxEPD_WHITE);
    drawCentered(options[i], px + 11 + capSpace + tw / 2, CPILL_TEXT_Y);
    display.setTextColor(GxEPD_BLACK);
    return;
  }
}

// Nothing likely in the daytime: say what small chances there are, and only "dry" if it's all dry
void drawQuietForecast(const Weather &w, int cx, int maxW) {
  const Storm &n = w.overnight;
  if (n.found) {
    drawWeatherIcon(61, false, cx, 104);
    display.setFont(BODY_B);
    drawCentered(String(precipType(n)) + " at night", cx, 158);
    String when = timeLabel(w, n.startDay, n.startHour) + " - " + timeLabel(w, n.endDay, n.endHour);
    drawFitted(when + ", " + n.chance + "% chance", cx, 186, maxW, BODY, SMALL);
    return;
  }

  // Highest chance on each day. An entry covers the hour before it, so midnight's is the day before.
  int best[FORECAST_DAYS] = {}, top = 0;
  for (int i = 0; i < hourCount; i++) {
    const Hour &h = hours[i];
    if (h.day == 0 && h.hour <= w.hour) continue;
    int day = h.hour == 0 ? h.day - 1 : h.day;
    best[day] = max(best[day], (int)h.chance);
    top = max(top, (int)h.chance);
  }
  if (top < SMALL_CHANCE) {
    drawSun(cx, 106, 12);
    display.setFont(BODY_B);
    drawCentered(w.daysAhead >= FORECAST_DAYS ? "Dry all week" : "Dry for now", cx, 158);  // saved forecasts are shorter
    String days = w.daysAhead > 1 ? (w.daysAhead >= FORECAST_DAYS ? String("every day") : "for the next " + String(w.daysAhead) + " days") : String("today");
    drawFitted("Under a 20% chance " + days, cx, 186, maxW, BODY, SMALL);
    return;
  }
  drawWeatherIcon(2, true, cx, 104);
  display.setFont(BODY_B);
  drawCentered(top < 50 ? "No rain or snow likely" : "Rain or snow possible", cx, 158);
  // The days with the highest chances, in date order, as many as fit
  String line;
  display.setFont(BODY);
  for (int count = 3; count >= 1; count--) {
    bool used[FORECAST_DAYS] = {};
    for (int k = 0; k < count; k++) {
      int pick = -1;
      for (int d = 0; d < FORECAST_DAYS; d++) {
        if (!used[d] && best[d] >= SMALL_CHANCE && (pick < 0 || best[d] > best[pick])) pick = d;
      }
      if (pick >= 0) used[pick] = true;
    }
    line = top < 50 ? "Small chance: " : "Chance: ";
    bool any = false;
    for (int d = 0; d < FORECAST_DAYS; d++) {
      if (!used[d]) continue;
      if (any) line += ", ";
      line += dayLabel(w, d, true) + " " + best[d] + "%";
      any = true;
    }
    if (textWidth(line) <= maxW) break;
  }
  drawFitted(line, cx, 186, maxW, BODY, SMALL);
}

// Right card: the next rain or snow that touches 5 AM-8 PM, from start to finish.
// Black header with the whole time span; white panel with the numbers and the AI description.
void drawRainCard(const Weather &w, const String &aiText) {
  const int x = RAIN_X + PAD, maxW = RAIN_W - 2 * PAD, cx = RAIN_X + RAIN_W / 2;
  const Storm &s = w.storm;
  if (!w.ok || !s.found) {
    drawCard(RAIN_X, RAIN_W);
    drawLeft("Next rain", x, LABEL_Y, maxW, SMALL_B);
    display.setFont(BODY_B);
    if (!w.ok) { drawCentered("No forecast", cx, 130); return; }
    drawQuietForecast(w, cx, maxW);
    return;
  }

  display.fillRoundRect(RAIN_X, CARD_Y, RAIN_W, CARD_H, CARD_R, GxEPD_BLACK);
  display.fillRoundRect(RAIN_X + 2, CARD_Y + BAND_H, RAIN_W - 4, CARD_H - BAND_H - 2, CARD_R - 2, GxEPD_WHITE);

  // White on black: "Rain: Wed 7 PM - Fri 5 AM"
  bool now = s.startDay == 0 && s.startHour <= w.hour;
  String from = now ? String("now") : dayLabel(w, s.startDay, true) + " " + fmtHour(s.startHour);
  if (!now && s.startDay == 0) from = String("today ") + fmtHour(s.startHour);
  String to = fmtHour(s.endHour);
  if (s.endDay != s.startDay) to = dayLabel(w, s.endDay, true) + " " + to;
  String type = precipType(s);
  if (s.maybe) { type.toLowerCase(); type = "Maybe " + type; }
  String head = type + ": " + from + " - " + to;
  display.setTextColor(GxEPD_WHITE);
  display.setFont(BODY_B);
  drawLeft(head, x, HEAD_Y, maxW, textWidth(head) <= maxW ? BODY_B : SMALL_B);
  display.setTextColor(GxEPD_BLACK);

  // Black on white: how long, how much, chance
  int length = (s.endDay * 24 + s.endHour) - (s.startDay * 24 + s.startHour);
  String amount = precipAmount(s);
  String facts = String(length) + (length == 1 ? " hour, " : " hours, ") +
                 (amount.length() ? amount : String(s.maybe ? "little or none" : "light amounts")) + ", " + s.chance + "% chance";
  display.setFont(SMALL_B);
  if (textWidth(facts) > maxW) facts.replace("% chance", "%");  // rain + snow: a long line
  display.setFont(BODY_B);
  drawLeft(facts, x, FACTS_Y, maxW, textWidth(facts) <= maxW ? BODY_B : SMALL_B);

  // The AI description, in the biggest font that fits (or plain facts if there's none)
  String text = aiText;
  if (s.maybe) text = "Less certain than it was earlier. It may stay dry.";
  if (!text.length()) {
    if (s.peak >= 0.02) text = "Heaviest " + dayLabel(w, s.peakDay, true) + " " + fmtHour(s.peakHour) + ".";
    if (s.gust >= 25) text += " Gusts to " + String(s.gust) + " mph.";
    text.trim();
  }
  String lines[5];
  const GFXfont *font = wrapFitted(text, maxW, lines, BODY, 4, SMALL, 5);
  bool big = font == BODY;
  for (int k = 0; k < (big ? 4 : 5); k++) {
    drawLeft(lines[k], x, (big ? AI_BIG_Y : AI_SMALL_Y) + k * (big ? LINE_BIG : LINE_SMALL), maxW, font);
  }
}

// ---------- Alerts ----------
// Something notable coming? Returns a short warning for the bottom banner, or "" if nothing.
// Checked in this order, most important first; the banner shows the first two.
const float ALERT_STORM_RAIN = 0.5, ALERT_STORM_SNOW = 1.0;  // a storm worth a warning, inches
const float ALERT_HEAVY_RAIN = 1.0;   // inches of rain in the next 24 hours
const float ALERT_HEAVY_SNOW = 4.0;   // inches of snow in the next 24 hours
const int ALERT_GUST = 40;            // mph in the next 12 hours
const int ALERT_COLD = 10, ALERT_HEAT = 95;  // feels-like, F, in the next 12 hours
const int ALERT_VS_NORMAL = 12;       // degrees from the normal high for the date
const int ALERT_TOMORROW_CHANGE = 15; // degrees between today's and tomorrow's high
const float ALERT_SNOW_DAY = 2.0;     // inches overnight before a school day
const int ALERT_CRASH = 20;           // degrees the temperature falls within 6 hours
const int ALERT_DEW = 70;             // dew point at your run, F (muggy, hard to run)
const int ALERT_UV = 8;               // UV index at your run
const int ALERT_AQI = 101;            // US AQI: 101+ is unhealthy for sensitive groups (and runners)

String timeLabel(const Weather &w, int day, int hour) {  // "10 AM", "Thu 10 AM"
  return day == 0 ? fmtHour(hour) : dayLabel(w, day, true) + " " + fmtHour(hour);
}

String findAlert(const Weather &w, const Summary &summary, const AlertContext &ctx) {
  if (!w.ok) return "";
  String out[2];
  int n = 0;
  auto add = [&](const String &text) { if (n < 2 && text.length()) out[n++] = text; };

  int first = 0;  // first hour that hasn't finished yet
  while (first < hourCount && hours[first].day == 0 && hours[first].hour <= w.hour) first++;
  const int minutes = w.hour * 60 + w.minute;
  bool weekendTomorrow = isWeekend((w.weekday + 1) % 7);
  const Storm &s = w.storm;
  int hoursAway = (s.startDay * 24 + s.startHour) - w.hour;
  // Your next run: today's until it's over, then tomorrow's
  int runDay = minutes < w.run[0].hour * 60 + w.run[0].minute + 120 ? 0 : 1;
  const Run &run = w.run[runDay];
  String runName = (runDay == 0 ? String("your ") : String("tomorrow's ")) + runTime(run) + " run";

  // 1. Official National Weather Service warnings, watches and advisories
  for (int i = 0; i < nwsCount; i++) add(nwsText[i]);

  // 2. Snow day: lots of snow tonight before a school day (shown from noon on)
  if (!weekendTomorrow && w.hour >= 12) {
    float snow = 0;
    for (int i = first; i < hourCount; i++) {
      const Hour &h = hours[i];
      if (h.day > 1 || (h.day == 1 && h.hour > 7)) break;
      if (h.day == 1 || h.hour >= 18) snow += h.snow;
    }
    if (snow >= ALERT_SNOW_DAY) add("Possible snow day: about " + String(snow, 0) + " in of snow overnight");
  }

  // 3. A real storm starting within 12 hours (or going on now)
  bool stormAlert = s.found && !s.maybe && hoursAway <= 12 &&
                    (s.rain >= ALERT_STORM_RAIN || s.snow >= ALERT_STORM_SNOW || s.thunder || s.ice ||
                     s.gust >= ALERT_GUST);
  if (stormAlert) {
    bool now = s.startDay == 0 && s.startHour <= w.hour;
    String text = String(precipType(s)) + (now ? " now" : " from " + timeLabel(w, s.startDay, s.startHour)) +
                  " until " + timeLabel(w, s.endDay, s.endHour);
    String amount = precipAmount(s);
    if (amount.length()) text += ", " + amount;
    if (s.gust >= ALERT_GUST) text += ", gusts to " + String(s.gust) + " mph";
    add(text);
  }

  // 4. Thunderstorms during your next run
  if (run.thunderHour >= 0) add("Thunderstorms likely during " + runName + " (around " + fmtHour(run.thunderHour) + ")");

  // 5. Black ice: wet, then freezing, in the next 18 hours
  int wetUntil = -1, iceAt = -1, iceWet = -1;  // iceWet: the wet hour before that freeze
  for (int i = first; i < hourCount && i < first + 18; i++) {
    const Hour &h = hours[i];
    if ((isWet(h) || h.amount >= 0.01) && h.temp > 32) wetUntil = i;
    else if (wetUntil >= 0 && h.temp <= 32 && (iceAt < 0 || h.temp < hours[iceAt].temp)) { iceAt = i; iceWet = wetUntil; }
  }
  if (iceAt >= 0) {
    add("Icy roads possible: wet until " + timeLabel(w, hours[iceWet].day, hours[iceWet].hour) + ", then " +
        String(lroundf(hours[iceAt].temp)) + DEG + " by " + timeLabel(w, hours[iceAt].day, hours[iceAt].hour));
  }

  // 6. Temperature crash: 20 degrees or more within 6 hours, in the next 12
  int crashFrom = -1, crashTo = -1;
  float crash = 0;
  for (int i = first; i < hourCount && i < first + 12; i++) {
    for (int j = i + 1; j < hourCount && j <= i + 6; j++) {
      if (hours[i].temp - hours[j].temp > crash) { crash = hours[i].temp - hours[j].temp; crashFrom = i; crashTo = j; }
    }
  }
  if (crash >= ALERT_CRASH) {
    add("Temperature crash: " + String(lroundf(hours[crashFrom].temp)) + DEG + " to " + String(lroundf(hours[crashTo].temp)) +
        DEG + " by " + timeLabel(w, hours[crashTo].day, hours[crashTo].hour));
  }

  // 7-9. The next 12 hours (24 for rain): heavy rain, high winds, extreme feels-like
  float rain24 = 0, snow24 = 0;  // rain (liquid) and snowfall (depth) in the next 24 hours
  int gust = 0, gustAt = -1, coldAt = -1, hotAt = -1;
  float cold = 1000, hot = -1000;
  for (int i = first; i < hourCount && i < first + 24; i++) {
    const Hour &h = hours[i];
    rain24 += h.rain;
    snow24 += h.snow;
    if (i >= first + 12) continue;
    if (h.gust > gust) { gust = lroundf(h.gust); gustAt = i; }
    if (h.feels < cold) { cold = h.feels; coldAt = i; }
    if (h.feels > hot) { hot = h.feels; hotAt = i; }
  }
  if (!stormAlert && rain24 >= ALERT_HEAVY_RAIN) add("Heavy rain: " + String(rain24, 1) + " in in the next 24 hours");
  if (!stormAlert && snow24 >= ALERT_HEAVY_SNOW) add("Heavy snow: " + String(snow24, 1) + " in in the next 24 hours");
  if (gust >= ALERT_GUST && !(stormAlert && s.gust >= ALERT_GUST)) {
    add("High winds: gusts to " + String(gust) + " mph around " + timeLabel(w, hours[gustAt].day, hours[gustAt].hour));
  }
  if (coldAt >= 0 && cold <= ALERT_COLD) {
    add("Very cold: feels like " + String(lroundf(cold)) + DEG + " around " +
        timeLabel(w, hours[coldAt].day, hours[coldAt].hour) + " (real temp " + String(lroundf(hours[coldAt].temp)) + DEG + ")");
  }
  if (hotAt >= 0 && hot >= ALERT_HEAT) {
    add("Heat: feels like " + String(lroundf(hot)) + DEG + " around " +
        timeLabel(w, hours[hotAt].day, hours[hotAt].hour) + " (real temp " + String(lroundf(hours[hotAt].temp)) + DEG + ")");
  }

  // 10. Unhealthy air in the next 12 hours (smoke/haze or ozone)
  int worst = -1;
  for (int i = first; i < aqCount && i < first + 12; i++) {
    if (aqi[i] >= 0 && (worst < 0 || aqi[i] > aqi[worst])) worst = i;
  }
  if (worst >= 0 && aqi[worst] >= ALERT_AQI) {
    String cause = aqiPm[worst] >= aqiOzone[worst] ? "smoke or haze" : "ozone";
    add(String(aqi[worst] > 150 ? "Unhealthy air" : "Poor air for running") + ": AQI " + aqi[worst] +
        " around " + timeLabel(w, hours[worst].day, hours[worst].hour) + " (" + cause + ")");
  }

  // 11. Dense fog in the next morning (5-10 AM): today's before 10 AM, else tomorrow's
  int fogDay = w.hour < 10 ? 0 : 1, fogEnd = -1, fogHours = 0;
  for (int i = first; i < hourCount; i++) {
    const Hour &h = hours[i];
    if (h.day > fogDay) break;
    if (h.day == fogDay && h.hour >= 6 && h.hour <= 10 && (h.code == 45 || h.code == 48)) { fogHours++; fogEnd = h.hour; }
  }
  if (fogHours >= 2) add(String(fogDay == 0 ? "Dense fog" : "Dense fog tomorrow morning") + " until about " + fmtHour(fogEnd));

  // 12-13. Muggy air or strong sun for your next run
  if (run.dew != NO_DATA && run.dew >= ALERT_DEW) add("Very humid for " + runName + ": dew point " + String(run.dew) + DEG);
  if (run.uv >= ALERT_UV) add("UV " + String(run.uv) + " at " + runName + ": wear sunscreen");

  // 14. First freeze of the autumn tonight (Aug-Dec, from noon on)
  if (!ctx.firstFreezeDone && w.month >= 8 && w.hour >= 12 && w.tonightLow != NO_DATA && w.tonightLow <= 32) {
    add("First freeze of the season tonight: low " + String(w.tonightLow) + DEG);
  }

  // 15. Clocks change tonight (from noon the day before)
  if (ctx.clockOk && w.hour >= 12) {
    time_t now = time(nullptr);
    struct tm a, b;
    localtime_r(&now, &a);
    time_t later = now + 18 * 3600;
    localtime_r(&later, &b);
    if (a.tm_isdst != b.tm_isdst) {
      add(a.tm_isdst ? "Clocks go back an hour tonight at 2 AM: an extra hour of sleep"
                     : "Clocks go forward an hour tonight at 2 AM: an hour less sleep");
    }
  }

  // 16. Far from normal for the date (today's high before 4:30 PM, tomorrow's after)
  bool evening = minutes >= 16 * 60 + 30;
  int high = evening ? w.tmrwHi : w.hi;
  if (summary.normalHigh != -999 && high != NO_DATA) {
    int diff = high - summary.normalHigh;
    String when = evening ? "Tomorrow" : "Today";
    if (diff <= -ALERT_VS_NORMAL) add(when + " is much colder than normal: high " + high + DEG + ", normal " + summary.normalHigh + DEG);
    if (diff >= ALERT_VS_NORMAL) add(when + " is much warmer than normal: high " + high + DEG + ", normal " + summary.normalHigh + DEG);
  }

  // 17. A big change tomorrow (afternoon and evening)
  if (w.hour >= 12 && w.tmrwHi != NO_DATA) {
    int change = w.tmrwHi - w.hi;
    if (abs(change) >= ALERT_TOMORROW_CHANGE) {
      add("Tomorrow: " + String(abs(change)) + DEG + (change < 0 ? " colder" : " warmer") + ", high " + w.tmrwHi + DEG);
    }
  }

  // 18. Raining right now (if it isn't already covered by the storm warning)
  if (!stormAlert && first < hourCount && isWet(hours[first])) {
    int end = first;
    while (end + 1 < hourCount && isWet(hours[end + 1])) end++;
    add(String(isSnowCode(hours[first].code) ? "Snowing" : "Raining") + " now, until about " +
        timeLabel(w, hours[end].day, hours[end].hour));
  }

  if (!n) return "";
  return n == 1 ? out[0] : out[0] + ". " + out[1];
}

// Bottom banner, white on black, with a warning sign. `compact` leaves room for the notice line.
void drawAlertBanner(const String &alert, bool compact) {
  const int h = compact ? 41 : 272 - BANNER_Y - 2;
  display.fillRoundRect(20, BANNER_Y, 752, h, 10, GxEPD_BLACK);
  // Warning sign: a white triangle with a black "!"
  const int ix = 34, iy = BANNER_Y + (compact ? 7 : 12);
  display.fillTriangle(ix + 14, iy, ix, iy + 26, ix + 28, iy + 26, GxEPD_WHITE);
  display.fillRect(ix + 12, iy + 8, 4, 10, GxEPD_BLACK);
  display.fillRect(ix + 12, iy + 20, 4, 3, GxEPD_BLACK);
  const int x = 76, maxW = 772 - 14 - x;
  String lines[2];
  const GFXfont *font = wrapFitted(alert, maxW, lines, BODY_B, compact ? 1 : 2, SMALL_B, 2);
  display.setTextColor(GxEPD_WHITE);
  // One line: centre it in the banner. Two: the usual two baselines.
  if (font == BODY_B && compact) lines[1] = "";
  if (!lines[1].length()) {
    drawLeft(lines[0], x, BANNER_Y + (compact ? 27 : 38), maxW, font);
  } else {
    drawLeft(lines[0], x, BANNER_Y + (compact ? 17 : 26), maxW, font);
    drawLeft(lines[1], x, BANNER_Y + (compact ? 35 : 52), maxW, font);
  }
  display.setTextColor(GxEPD_BLACK);
}

void drawScreen(bool haveTime, struct tm now, const Weather &w, const String &boxLabel,
                const String &boxText, const String &stormText, const String &aiTime,
                const String &alert) {
  // If the weather couldn't be updated: a line at the very bottom saying so and how old it is.
  // Everything else at the bottom moves up a little to make room.
  String notice;
  if (w.stale) {
    notice = !w.ok ? String("Weather update failed. Trying again next hour.")
           : "Weather update failed. Showing the forecast from " + (w.savedAt.length() ? w.savedAt : String("earlier")) + ".";
  }
  const bool compact = notice.length();
  display.setRotation(0);  // 792 wide x 272 tall. Use 2 to flip 180 degrees.
  display.setTextWrap(false);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setTextSize(1);

    // Top line: the date, the countdown pill, and when the screen and AI summary were updated
    String date = "Date unavailable";
    if (haveTime) {
      char md[32];
      strftime(md, sizeof(md), "%A, %B", &now);  // e.g. "Saturday, December"
      date = String(md) + " " + now.tm_mday;
    }
    drawLeft(date, 20, DATE_Y, 470, TITLE);
    int dateRight = 20 + textWidth(date);

    String updated = haveTime ? "Updated " + fmtClock(now.tm_hour, now.tm_min) : String("");
    String ai = aiTime.length() ? "AI summary " + aiTime : String("");
    display.setFont(SMALL);
    int stampW = max(textWidth(updated), textWidth(ai));
    if (updated.length() && ai.length()) {
      drawRight(updated, 772, STAMP1_Y);
      drawRight(ai, 772, STAMP2_Y);
    } else {
      drawRight(updated.length() ? updated : ai, 772, STAMP_Y);
    }
    if (haveTime) drawCountdownPill(daysUntilGrad(now), dateRight + 12, 772 - stampW - 12);

    drawWeatherCard(w);
    drawRainCard(w, stormText);

    if (compact) drawLeft(notice, 20, NOTICE_Y, 752, SMALL_B);

    // Bottom: an alert banner if something notable is coming. Otherwise a black label pill
    // ("News 2/3", "Today"), then two lines in the biggest font that fits.
    if (alert.length()) {
      drawAlertBanner(alert, compact);
      continue;
    }
    int textX = 20;
    if (boxLabel.length()) {
      display.setFont(SMALL_B);
      int pw = textWidth(boxLabel) + 20;
      display.fillRoundRect(20, PILL_Y - (compact ? 4 : 0), pw, PILL_H, PILL_H / 2, GxEPD_BLACK);
      display.setTextColor(GxEPD_WHITE);
      drawCentered(boxLabel, 20 + pw / 2, PILL_TEXT_Y - (compact ? 4 : 0));
      display.setTextColor(GxEPD_BLACK);
      textX = 20 + pw + 12;
    }
    String lines[2];
    const GFXfont *font = compact ? SMALL : BODY;  // compact: always the small font, 2 lines
    if (compact) {
      display.setFont(SMALL);
      wrapLines(boxText, 772 - textX, lines, 2);
    } else {
      font = wrapFitted(boxText, 772 - textX, lines, BODY, 2, SMALL, 2);
    }
    drawLeft(lines[0], textX, compact ? 227 : TEXT1_Y, 772 - textX, font);
    drawLeft(lines[1], textX, compact ? 246 : TEXT2_Y, 772 - textX, font);
  } while (display.nextPage());
}

// Sleep until just after the next whole refresh period (on the hour, for 60 minutes), so the
// screen updates at 7:00, 8:00, ... instead of creeping later each time. The clock keeps running
// in deep sleep; without a clock it just sleeps one period.
void sleepUntilNextRefresh() {
  uint32_t period = config.refreshMinutes * 60;
  uint32_t secs = period;
  setenv("TZ", config.timezone.c_str(), 1);
  tzset();
  struct tm t;
  if (getLocalTime(&t, 0) && t.tm_year + 1900 > 2020) {
    uint32_t into = ((t.tm_hour * 60 + t.tm_min) * 60 + t.tm_sec) % period;
    secs = period - into + 20;           // 20 s past the hour
    if (secs < 600) secs += period;      // never two refreshes a few minutes apart
  }
  Serial.printf("Sleeping %u min\n", secs / 60);
  digitalWrite(EPD_ENABLE, LOW);
  esp_sleep_enable_timer_wakeup((uint64_t)secs * 1000000ULL);
  esp_deep_sleep_start();
}


void loadLastStorm() {
  Preferences prefs;
  if (!prefs.begin("grad", true)) return;
  lastStormStart = prefs.getLong64("stormStart", 0);
  lastStormEnd = prefs.getLong64("stormEnd", 0);
  prefs.end();
}

// A likely storm is remembered, a "maybe" one stays remembered, and anything else clears it
void saveLastStorm(const Weather &w) {
  if (!w.ok || w.stale || w.storm.maybe) return;
  time_t start = 0, end = 0;
  if (w.storm.found) {
    start = forecastTime(w, w.storm.startDay, w.storm.startHour);
    end = forecastTime(w, w.storm.endDay, w.storm.endHour);
  }
  if (start == lastStormStart && end == lastStormEnd) return;  // spare the flash
  Preferences prefs;
  if (!prefs.begin("grad", false)) return;
  prefs.putLong64("stormStart", start);
  prefs.putLong64("stormEnd", end);
  prefs.end();
}

void setup() {
  Serial.begin(115200);

  // If anything hangs for 5 minutes, restart (which also undoes a bad update)
  esp_timer_create_args_t watchdog = {};
  watchdog.callback = [](void *) { esp_restart(); };
  watchdog.name = "watchdog";
  esp_timer_handle_t timer;
  if (esp_timer_create(&watchdog, &timer) == ESP_OK) esp_timer_start_once(timer, 300ULL * 1000000ULL);

  pinMode(EPD_ENABLE, OUTPUT);
  digitalWrite(EPD_ENABLE, HIGH);  // powers the display circuitry
  delay(100);

  config = loadSavedConfig();

  if (!connectWiFi()) {
    Serial.println("Wi-Fi failed, trying again next hour (the screen keeps the last refresh)");
    sleepUntilNextRefresh();
  }

  updateConfig(config);  // before the time sync, since it can change the timezone

  struct tm now = {};
  bool haveTime = syncTime(now);
  checkForUpdate();  // restarts into the new firmware if there is one
  loadLastStorm();
  Weather w = fetchWeather(haveTime, now);
  saveLastStorm(w);
  Summary summary = fetchSummary();
  fetchAirQuality();
  fetchNwsAlerts(w);
  // Only needed for the "first freeze" alert, which can only happen August to December
  bool frozeAlready = !(w.ok && w.month >= 8) || alreadyFrozeThisSeason(w);
  WiFi.disconnect(true);

  // Backup: if the time servers failed, take today's date from the weather service
  if (!haveTime && w.ok && w.year > 2020) {
    now = {};
    now.tm_year = w.year - 1900;
    now.tm_mon = w.month - 1;
    now.tm_mday = w.day;
    now.tm_hour = w.hour;
    now.tm_min = w.minute;
    now.tm_isdst = -1;
    mktime(&now);  // fills in the weekday
    haveTime = true;
    Serial.println("Used date from weather service");
  }

  // Box text: your config.json message if set, else today's AI summary: the weather line
  // before noon, and after noon one of the news stories, a different one each refresh
  // The label pill beside it says which: "Note", "Today", or "News 2/3".
  // An alert replaces it for that refresh (and the news rotation waits).
  AlertContext ctx;
  ctx.clockOk = time(nullptr) > 1700000000;
  ctx.firstFreezeDone = frozeAlready;
  String alert = findAlert(w, summary, ctx);
  if (alert.length()) Serial.println("Alert: " + alert);
  // One hour on, one hour off: a new alert shows straight away, the next refresh shows the usual
  // text, then the alert again, and so on while it lasts. (The news only moves on when it's shown.)
  {
    Preferences prefs;
    if (prefs.begin("grad", false)) {
      bool shownLast = prefs.getBool("alertShown", false);
      bool showNow = alert.length() && !shownLast;
      if (showNow != shownLast) prefs.putBool("alertShown", showNow);
      prefs.end();
      if (!showNow) alert = "";
    }
  }
  String boxText = config.message, boxLabel = boxText.length() ? "Note" : "";
  if (!boxText.length() && haveTime) {
    char today[16];
    snprintf(today, sizeof(today), "%04d-%02d-%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    if (summary.date != today) {
      boxText = "Today's summary isn't ready yet";
    } else if (now.tm_hour < 12) {
      // The weather line is written once a day; never show yesterday's (wrong run time, old numbers)
      boxText = summary.morningDate == today ? summary.morning : String("Today's weather summary isn't ready yet");
      boxLabel = "Today";
    } else if (summary.newsCount && !alert.length()) {
      int i = nextNewsIndex(summary);
      boxText = summary.news[i];
      boxLabel = "News " + String(i + 1) + "/" + summary.newsCount;
    }
  }

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);

  drawScreen(haveTime, now, w, boxLabel, boxText, stormTextFor(w, summary),
             clockLabel(summary.generated, haveTime, now), alert);
  display.hibernate();
  esp_ota_mark_app_valid_cancel_rollback();  // got this far, so keep this firmware
  sleepUntilNextRefresh();
}

void loop() {}
