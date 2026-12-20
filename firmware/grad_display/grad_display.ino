// CrowPanel ESP32 5.79" E-Paper (792x272) - date, weather, graduation countdown, next rain/snow (v4)
// Libraries: GxEPD2, ArduinoJson (v7), Adafruit GFX.
// Board settings are in sketch.yaml. Wi-Fi goes in secrets.h. Settings: config.json.
// The text box at the bottom comes from summary.json, written daily by a GitHub Action.

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <SPI.h>
#include <GxEPD2_BW.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <Fonts/FreeSans18pt7b.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSansBold24pt7b.h>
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
  float amount, rain, snow, temp, gust;  // inches, inches, inches, F, mph
};
Hour hours[FORECAST_DAYS * 24];
int hourCount = 0;

// The next rain/snow event that touches 5 AM-8 PM, from its first to its last wet hour
struct Storm {
  bool found = false;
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

struct Weather {
  bool ok = false;
  int temp = 0, hi = 0, lo = 0, code = 0;
  int at7 = NO_DATA, at14 = NO_DATA, at17 = NO_DATA;  // today's temperature at 7 AM, 2 PM, 5 PM
  int runTemp = NO_DATA, runCode = 0, runChance = 0;  // tomorrow at 2:30 PM
  Storm storm;
  int weekday = 0;                        // today, 0 = Sunday
  // Local date and time as reported by the weather API (a backup for the time servers)
  int year = 0, month = 0, day = 0, hour = 12, minute = 0;
};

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

Weather fetchWeather() {
  Weather w;
  WiFiClientSecure client;
  client.setInsecure();  // fine for public weather data
  HTTPClient http;
  String url = "https://api.open-meteo.com/v1/forecast?latitude=" + String(config.latitude, 2) +
               "&longitude=" + String(config.longitude, 2) +
               "&current=temperature_2m,weather_code"
               "&hourly=temperature_2m,precipitation_probability,precipitation,rain,showers,snowfall,"
               "weather_code,wind_gusts_10m"
               "&temperature_unit=fahrenheit&precipitation_unit=inch&wind_speed_unit=mph&timezone=auto"
               "&forecast_days=" + String(FORECAST_DAYS);
  if (!http.begin(client, url)) return w;
  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      w.temp = lroundf(doc["current"]["temperature_2m"].as<float>());
      w.code = doc["current"]["weather_code"].as<int>();
      // Local date like "2026-12-19T23:00" - used as a backup if time servers fail
      const char* ts = doc["current"]["time"] | "";
      sscanf(ts, "%d-%d-%dT%d:%d", &w.year, &w.month, &w.day, &w.hour, &w.minute);
      readHourly(doc["hourly"], w);
      struct tm d = {};
      d.tm_year = w.year - 1900; d.tm_mon = w.month - 1; d.tm_mday = w.day; d.tm_hour = 12;
      mktime(&d);
      w.weekday = d.tm_wday;
      w.ok = true;
    }
  }
  http.end();
  return w;
}

// Copy the hourly forecast into hours[], and work out today's and tomorrow's numbers
void readHourly(JsonObject hourly, Weather &w) {
  JsonArray time = hourly["time"], temp = hourly["temperature_2m"];
  JsonArray chance = hourly["precipitation_probability"], total = hourly["precipitation"];
  JsonArray rain = hourly["rain"], showers = hourly["showers"], snow = hourly["snowfall"];
  JsonArray code = hourly["weather_code"], gust = hourly["wind_gusts_10m"];
  float hiT = -1000, loT = 1000, run14 = -1000, run15 = -1000;
  String date;
  int day = -1;
  hourCount = 0;
  for (size_t i = 0; i < time.size(); i++) {
    String ts = time[i] | "";
    if (ts.length() < 13) continue;
    if (ts.substring(0, 10) != date) { date = ts.substring(0, 10); day++; }
    if (day >= FORECAST_DAYS) break;
    Hour &h = hours[hourCount++];
    h.day = day;
    h.hour = ts.substring(11, 13).toInt();
    h.chance = chance[i] | 0;
    h.code = code[i] | 0;
    h.amount = total[i] | 0.0f;
    h.rain = (rain[i] | 0.0f) + (showers[i] | 0.0f);
    h.snow = snow[i] | 0.0f;
    h.temp = temp[i] | -1000.0f;
    h.gust = gust[i] | 0.0f;

    if (h.temp > -1000 && day == 0) {
      if (h.hour == 7) w.at7 = lroundf(h.temp);
      if (h.hour == 14) w.at14 = lroundf(h.temp);
      if (h.hour == 17) w.at17 = lroundf(h.temp);
      hiT = max(hiT, h.temp);
      loT = min(loT, h.temp);
    }
    if (day == 1) {  // tomorrow's 2:30 PM run
      if (h.hour == 14) run14 = h.temp;
      if (h.hour == 15) { run15 = h.temp; w.runCode = h.code; }
      if (h.hour >= 15 && h.hour <= 17) w.runChance = max(w.runChance, (int)h.chance);  // 2-5 PM
    }
  }
  if (hiT > -1000) { w.hi = lroundf(hiT); w.lo = lroundf(loT); }
  if (run14 > -1000 && run15 > -1000) w.runTemp = lroundf((run14 + run15) / 2);  // halfway = 2:30
  findStorm(w);
}

// Same rule as scripts/make_summary.py: measurable with a 30%+ chance, or a 70%+ chance
bool isWet(const Hour &h) {
  return (h.amount > 0 && h.chance >= 30) || h.chance >= 70;
}

// The next wet hour between 5 AM and 8 PM, then stretch back and forward to the whole
// event, allowing dry gaps of up to 3 hours. Also in scripts/make_summary.py: keep them alike.
void findStorm(Weather &w) {
  int first = 0;  // first hour that hasn't finished yet
  while (first < hourCount && hours[first].day == 0 && hours[first].hour <= w.hour) first++;
  int trigger = first;
  while (trigger < hourCount &&
         !(hours[trigger].hour >= 6 && hours[trigger].hour <= 20 && isWet(hours[trigger]))) trigger++;
  if (trigger >= hourCount) return;

  int start = trigger, end = trigger, dry = 0;
  for (int k = trigger - 1; k >= first; k--) {
    if (isWet(hours[k])) { start = k; dry = 0; }
    else if (++dry > 3) break;
  }
  dry = 0;
  for (int k = trigger + 1; k < hourCount; k++) {
    if (isWet(hours[k])) { end = k; dry = 0; }
    else if (++dry > 3) break;
  }

  Storm &s = w.storm;
  s.found = true;
  s.startDay = hours[start].day;
  s.startHour = hours[start].hour - 1;  // the entry covers the hour before
  if (s.startHour < 0) { s.startHour = 23; s.startDay--; }
  s.endDay = hours[end].day;
  s.endHour = hours[end].hour;
  for (int k = start; k <= end; k++) {
    const Hour &h = hours[k];
    if (!isWet(h)) continue;
    s.chance = max(s.chance, (int)h.chance);
    s.rain += h.rain;
    s.snow += h.snow;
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

// Word-wrap text onto up to n lines of the current font; "..." if it doesn't all fit
void wrapLines(const String &text, int maxW, String lines[], int n) {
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
    return;
  }
}

// 17, 5 -> "5:05 PM"
String fmtClock(int h, int m) {
  char out[12];
  snprintf(out, sizeof(out), "%d:%02d %s", h % 12 ? h % 12 : 12, m, h < 12 ? "AM" : "PM");
  return out;
}

// summary.json's "generated" time ("2026-12-20T17:07-05:00", local) as "5:07 PM",
// or "Sat 5:07 PM" if it wasn't today
String aiTimeLabel(const Summary &s, bool haveTime, struct tm now) {
  int y, mo, d, h, mi;
  if (sscanf(s.generated.c_str(), "%d-%d-%dT%d:%d", &y, &mo, &d, &h, &mi) != 5) return "";
  String out = fmtClock(h, mi);
  if (haveTime && (y != now.tm_year + 1900 || mo != now.tm_mon + 1 || d != now.tm_mday)) {
    struct tm t = {};
    t.tm_year = y - 1900; t.tm_mon = mo - 1; t.tm_mday = d; t.tm_hour = 12;
    mktime(&t);
    static const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    out = String(days[t.tm_wday]) + " " + out;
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
  if (!rain && s.hours && s.tempSum / s.hours <= 32) return "Snow";  // only a chance given: guess by temperature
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
  if (!w.ok || !w.storm.found || !summary.stormText.length()) return "";
  time_t aiStart = parseTime(summary.stormStart), aiEnd = parseTime(summary.stormEnd);
  time_t start = forecastTime(w, w.storm.startDay, w.storm.startHour);
  time_t end = forecastTime(w, w.storm.endDay, w.storm.endHour);
  if (!aiStart || !aiEnd || aiStart >= end || start >= aiEnd) return "";  // no overlap
  return summary.stormText;
}

// Right box: the next rain or snow that touches 5 AM-8 PM, from start to finish
void drawPrecip(const Weather &w, const String &aiText, int cx, int maxW) {
  if (!w.ok) {
    display.setFont(&FreeSans12pt7b);
    drawCentered("No forecast", cx, 130);
    return;
  }
  const Storm &s = w.storm;
  if (!s.found) {
    display.setFont(&FreeSansBold24pt7b);
    drawCentered("Dry", cx, 105);
    display.setFont(&FreeSans12pt7b);
    drawCentered("No rain or snow", cx, 145);
    drawCentered("in the next week", cx, 172);
    return;
  }

  // Line 1: what and which day. Line 2: from - to. Lines 3-4: how long, chance, how much.
  drawFitted(String(precipType(s)) + ", " + dayLabel(w, s.startDay, false), cx, 67, maxW,
             &FreeSansBold12pt7b, &FreeSansBold9pt7b);
  bool now = s.startDay == 0 && s.startHour <= w.hour;
  String from = now ? "Now" : fmtHour(s.startHour);
  String to = fmtHour(s.endHour);
  if (s.endDay != s.startDay) to = dayLabel(w, s.endDay, true) + " " + to;
  drawFitted(from + " - " + to, cx, 89, maxW, &FreeSans12pt7b, &FreeSans9pt7b);

  int length = (s.endDay * 24 + s.endHour) - (s.startDay * 24 + s.startHour);
  display.setFont(&FreeSans9pt7b);
  drawCentered(String(length) + (length == 1 ? " hour, " : " hours, ") + String(s.chance) + "% chance", cx, 108);
  String amount = precipAmount(s);
  drawFitted(amount.length() ? amount : String("Light amounts"), cx, 126, maxW, &FreeSans9pt7b, &FreeSans9pt7b);

  // Below: the AI description, or plain facts if there isn't one for this storm
  String lines[4];
  if (aiText.length()) {
    wrapLines(aiText, maxW, lines, 4);
  } else {
    if (s.peak >= 0.02) lines[0] = "Heaviest " + dayLabel(w, s.peakDay, true) + " " + fmtHour(s.peakHour);
    if (s.gust >= 25) lines[1] = "Gusts to " + String(s.gust) + " mph";
  }
  display.drawFastHLine(cx - 40, 134, 80, GxEPD_BLACK);
  for (int k = 0; k < 4; k++) drawCentered(lines[k], cx, 151 + k * 17);
}

void drawScreen(bool haveTime, struct tm now, const Weather &w, const String &boxText,
                const String &stormText, const String &aiTime) {
  // Three columns: weather 20-380, countdown 380-540, rain/snow 540-772
  const int WX = 125, WW = 210;        // weather: center and width of the left part
  const int CX = 460, CW = 150;        // countdown
  const int PX = 656, PW = 220;        // rain/snow
  const int DATE_Y = 34, RULE_Y = 44;
  const int BIG_Y = 124;  // temperature and day count
  const int MID_Y = 157, LOW_Y = 190;
  const int BOX_Y = 204;  // top edge of the text box

  display.setRotation(0);  // 792 wide x 272 tall. Use 2 to flip 180 degrees.
  display.setTextWrap(false);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setTextSize(1);

    // Date (top left), and on the right when the screen and the AI summary were last updated
    display.setFont(&FreeSansBold18pt7b);
    char buf[48];
    if (haveTime) {
      char md[32];
      strftime(md, sizeof(md), "%A, %B", &now);          // e.g. "Saturday, December"
      snprintf(buf, sizeof(buf), "%s %d", md, now.tm_mday);  // add the day number
    } else {
      strcpy(buf, "Date unavailable");
    }
    display.setCursor(20, DATE_Y);
    display.print(buf);
    display.setFont(&FreeSans9pt7b);
    if (haveTime) drawRight("Updated " + fmtClock(now.tm_hour, now.tm_min), 772, 18);
    if (aiTime.length()) drawRight("AI summary " + aiTime, 772, 38);
    display.drawFastHLine(20, RULE_Y, 752, GxEPD_BLACK);
    display.drawFastVLine(380, RULE_Y + 8, BOX_Y - RULE_Y - 16, GxEPD_BLACK);
    display.drawFastVLine(540, RULE_Y + 8, BOX_Y - RULE_Y - 16, GxEPD_BLACK);

    // Weather (left): big temperature; beside it 7 AM / 2 PM / 5 PM and tomorrow's run
    if (w.ok) {
      const int TEMP_CX = 120;
      display.setFont(&FreeSansBold24pt7b);
      display.setTextSize(2);
      String t = String(w.temp);
      int16_t x1, y1; uint16_t tw, th, fw, fh;
      display.getTextBounds(t, 0, BIG_Y, &x1, &y1, &tw, &th);
      int16_t fx1, fy1;
      display.getTextBounds("F", 0, BIG_Y, &fx1, &fy1, &fw, &fh);
      int totalW = tw + 18 + fw;
      int startX = TEMP_CX - totalW / 2;
      display.setCursor(startX - x1, BIG_Y);
      display.print(t);
      int degX = startX + tw + 9;
      display.drawCircle(degX, y1 + 10, 6, GxEPD_BLACK);  // degree sign (y1 = top of digits)
      display.drawCircle(degX, y1 + 10, 5, GxEPD_BLACK);
      display.setCursor(startX + tw + 18 - fx1, BIG_Y);
      display.print("F");
      display.setTextSize(1);

      const int COL_L = 232, COL_R = 372, COL_CX = 302;
      const int clock[3] = {7, 14, 17};
      const int temps[3] = {w.at7, w.at14, w.at17};
      for (int i = 0; i < 3; i++) {
        int y = 80 + i * 23;
        display.setFont(&FreeSans12pt7b);
        display.setCursor(COL_L, y);
        display.print(fmtHour(clock[i]));
        display.setFont(&FreeSansBold12pt7b);
        drawRight(temps[i] == NO_DATA ? String("--") : String(temps[i]) + "F", COL_R, y);
      }

      display.drawFastHLine(COL_L, 137, COL_R - COL_L, GxEPD_BLACK);
      display.setFont(&FreeSansBold9pt7b);
      drawCentered("Tomorrow's run", COL_CX, 156);
      display.setFont(&FreeSans12pt7b);
      display.setCursor(COL_L, 178);
      display.print("2:30 PM");
      display.setFont(&FreeSansBold12pt7b);
      drawRight(w.runTemp == NO_DATA ? String("--") : String(w.runTemp) + "F", COL_R, 178);
      bool snowy = (w.runCode >= 71 && w.runCode <= 77) || w.runCode == 85 || w.runCode == 86;
      String runSky = w.runChance >= 30 ? String(snowy ? "Snow " : "Rain ") + w.runChance + "%"
                                        : String(describeCode(w.runCode));
      drawFitted(runSky, COL_CX, 197, COL_R - COL_L, &FreeSans9pt7b, &FreeSans9pt7b);

      drawFitted(describeCode(w.code), WX, MID_Y, WW, &FreeSansBold18pt7b, &FreeSansBold12pt7b);
      drawFitted("High " + String(w.hi) + "  Low " + String(w.lo), WX, LOW_Y, WW,
                 &FreeSans18pt7b, &FreeSans12pt7b);
    } else {
      drawFitted("Weather unavailable", WX, BIG_Y, WW, &FreeSans18pt7b, &FreeSans12pt7b);
    }

    // Countdown (middle)
    if (haveTime) {
      long d = daysUntilGrad(now);
      String title = config.label;
      title.setCharAt(0, toupper(title.charAt(0)));
      if (d > 0) {
        display.setFont(&FreeSansBold24pt7b);
        display.setTextSize(2);
        if (textWidth(String(d)) > CW) display.setTextSize(1);
        drawCentered(String(d), CX, BIG_Y);
        display.setTextSize(1);
        display.setFont(&FreeSansBold12pt7b);
        drawCentered(d == 1 ? "day until" : "days until", CX, 150);
        drawFitted(config.label, CX, 174, CW, &FreeSansBold12pt7b, &FreeSans9pt7b);
        struct tm target = gradDate();
        char month[16], date[32];
        strftime(month, sizeof(month), "%B", &target);
        snprintf(date, sizeof(date), "%s %d, %d", month, config.gradDay, config.gradYear);
        drawFitted(date, CX, 196, CW, &FreeSans9pt7b, &FreeSans9pt7b);
      } else if (d == 0) {
        drawFitted(title, CX, BIG_Y - 20, CW, &FreeSansBold24pt7b, &FreeSansBold12pt7b);
        display.setFont(&FreeSansBold24pt7b);
        drawCentered("day!", CX, MID_Y - 7);
      } else if (config.label == "graduation") {
        drawFitted("Congrats,", CX, BIG_Y - 20, CW, &FreeSansBold24pt7b, &FreeSansBold18pt7b);
        drawFitted("graduate!", CX, MID_Y - 7, CW, &FreeSansBold24pt7b, &FreeSansBold18pt7b);
      } else {
        drawFitted(title, CX, BIG_Y - 20, CW, &FreeSansBold24pt7b, &FreeSansBold12pt7b);
        drawFitted("has passed", CX, MID_Y - 7, CW, &FreeSansBold24pt7b, &FreeSansBold18pt7b);
      }
    }

    // Rain/snow (right)
    drawPrecip(w, stormText, PX, PW);

    // Text box (bottom, full width)
    display.drawFastHLine(20, BOX_Y, 752, GxEPD_BLACK);

    display.setFont(&FreeSans12pt7b);
    String lines[2];
    wrapLines(boxText, 752, lines, 2);
    drawCentered(lines[0], 396, 230);
    drawCentered(lines[1], 396, 257);
  } while (display.nextPage());
}

void sleepMinutes(uint32_t minutes) {
  digitalWrite(EPD_ENABLE, LOW);
  esp_sleep_enable_timer_wakeup((uint64_t)minutes * 60ULL * 1000000ULL);
  esp_deep_sleep_start();
}

// Don't let the core approve new firmware at boot; setup() does it once a refresh works.
// (Kept below struct Weather, or Arduino's auto-prototypes end up above it.)
extern "C" bool verifyRollbackLater() { return true; }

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
    Serial.println("Wi-Fi failed, retrying in 10 min");
    sleepMinutes(10);
  }

  updateConfig(config);  // before the time sync, since it can change the timezone

  struct tm now = {};
  bool haveTime = syncTime(now);
  checkForUpdate();  // restarts into the new firmware if there is one
  Weather w = fetchWeather();
  Summary summary = fetchSummary();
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
  String boxText = config.message;
  if (!boxText.length() && haveTime) {
    char today[16];
    snprintf(today, sizeof(today), "%04d-%02d-%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    if (summary.date != today) boxText = "Today's summary isn't ready yet";
    else if (now.tm_hour < 12) boxText = summary.morning;
    else if (summary.newsCount) boxText = summary.news[nextNewsIndex(summary)];
  }

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);

  drawScreen(haveTime, now, w, boxText, stormTextFor(w, summary), aiTimeLabel(summary, haveTime, now));
  display.hibernate();
  esp_ota_mark_app_valid_cancel_rollback();  // got this far, so keep this firmware
  sleepMinutes(config.refreshMinutes);
}

void loop() {}
