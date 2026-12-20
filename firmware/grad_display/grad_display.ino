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

// Rain/snow during one day's daytime hours (5 AM to 8 PM)
struct Precip {
  bool found = false;
  int startHour = 0, endHour = 0;  // clock hours, e.g. 14 and 16 means 2 PM to 4 PM
  int chance = 0;                  // highest chance in that window, %
  float rain = 0, snow = 0;        // inches
  bool storm = false, ice = false, snowCode = false;
  float tempSum = 0;
  int hours = 0;
};

const int FORECAST_DAYS = 7;

struct Weather {
  bool ok = false;
  int temp = 0, hi = 0, lo = 0, code = 0;
  int hiHour = 0, loHour = 0;             // when today's high and low happen
  int at7 = -999, at14 = -999, at17 = -999;  // today's temperature at 7 AM, 2 PM, 5 PM
  Precip days[FORECAST_DAYS];             // [0] = rest of today, [1] = tomorrow, ...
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
               "&hourly=temperature_2m,precipitation_probability,precipitation,rain,showers,snowfall,weather_code"
               "&temperature_unit=fahrenheit&precipitation_unit=inch&timezone=auto"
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

// Each hourly value covers the hour BEFORE its time (the 3 PM value is 2-3 PM rain).
void readHourly(JsonObject hourly, Weather &w) {
  JsonArray time = hourly["time"], temp = hourly["temperature_2m"];
  JsonArray chance = hourly["precipitation_probability"], total = hourly["precipitation"];
  JsonArray rain = hourly["rain"], showers = hourly["showers"], snow = hourly["snowfall"];
  JsonArray code = hourly["weather_code"];
  float hiT = -1000, loT = 1000;
  String date;
  int day = -1;
  for (size_t i = 0; i < time.size(); i++) {
    String ts = time[i] | "";
    if (ts.length() < 13) continue;
    if (ts.substring(0, 10) != date) { date = ts.substring(0, 10); day++; }
    if (day >= FORECAST_DAYS) break;
    int hour = ts.substring(11, 13).toInt();
    float t = temp[i] | -1000.0f;

    if (day == 0 && t > -1000) {
      if (hour == 7) w.at7 = lroundf(t);
      if (hour == 14) w.at14 = lroundf(t);
      if (hour == 17) w.at17 = lroundf(t);
      if (t > hiT) { hiT = t; w.hiHour = hour; }
      if (t < loT) { loT = t; w.loHour = hour; }
    }

    // Daytime is 5 AM to 8 PM; today, only hours that haven't finished yet
    if (hour < 6 || hour > 20 || (day == 0 && hour <= w.hour)) continue;
    int pct = chance[i] | 0;
    float amount = total[i] | 0.0f;
    bool wet = (amount > 0 && pct >= 30) || pct >= 70;
    if (!wet) continue;
    Precip &p = w.days[day];
    if (!p.found) { p.found = true; p.startHour = hour - 1; }
    p.endHour = hour;
    p.chance = max(p.chance, pct);
    p.rain += (rain[i] | 0.0f) + (showers[i] | 0.0f);
    p.snow += snow[i] | 0.0f;
    int c = code[i] | 0;
    if (c >= 95) p.storm = true;
    if (c == 56 || c == 57 || c == 66 || c == 67) p.ice = true;
    if ((c >= 71 && c <= 77) || c == 85 || c == 86) p.snowCode = true;
    if (t > -1000) { p.tempSum += t; p.hours++; }
  }
  if (hiT > -1000) { w.hi = lroundf(hiT); w.lo = lroundf(loT); }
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

// Word-wrap text onto two lines of the current font; "..." if it doesn't all fit
void splitTwoLines(const String &text, int maxW, String &l1, String &l2) {
  l1 = ""; l2 = "";
  String *cur = &l1;
  int i = 0;
  while (i < (int)text.length()) {
    int sp = text.indexOf(' ', i);
    if (sp < 0) sp = text.length();
    String word = text.substring(i, sp);
    i = sp + 1;
    if (!word.length()) continue;
    String trial = cur->length() ? *cur + " " + word : word;
    if (textWidth(trial) <= maxW) { *cur = trial; continue; }
    if (cur == &l1 && l1.length()) {  // start the second line
      cur = &l2;
      trial = word;
      if (textWidth(word) <= maxW) { l2 = word; continue; }
    }
    *cur = trial;  // out of room: cut this line off
    while (cur->length() && textWidth(*cur + "...") > maxW) cur->remove(cur->length() - 1);
    cur->trim();
    *cur += "...";
    return;
  }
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

const char* precipType(const Precip &p) {
  if (p.storm) return "Storms";
  if (p.ice) return "Freezing rain";
  bool snow = p.snow >= 0.05 || p.snowCode;
  bool rain = p.rain >= 0.01;
  if (snow && rain) return "Rain & snow";
  if (snow) return "Snow";
  if (!rain && p.hours && p.tempSum / p.hours <= 32) return "Snow";  // only a chance given: guess by temperature
  return "Rain";
}

// "0.35 in", "1.2 in snow", "0.20 in + 1.0 in snow", or "" if too little to measure
String precipAmount(const Precip &p) {
  String s;
  if (p.rain >= 0.01) s = String(p.rain, 2) + " in";
  if (p.snow >= 0.05) {
    if (s.length()) s += " + ";
    s += String(p.snow, 1) + " in snow";
  }
  return s;
}

const char* dayName(int weekday) {
  static const char* names[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
  return names[((weekday % 7) + 7) % 7];
}

// Right box: the next rain or snow between 5 AM and 8 PM, with details
void drawPrecip(const Weather &w, int cx, int maxW) {
  if (!w.ok) {
    display.setFont(&FreeSans12pt7b);
    drawCentered("No forecast", cx, 130);
    return;
  }
  int day = 0;
  while (day < FORECAST_DAYS && !w.days[day].found) day++;
  if (day == FORECAST_DAYS) {
    display.setFont(&FreeSansBold24pt7b);
    drawCentered("Dry", cx, 105);
    display.setFont(&FreeSans12pt7b);
    drawCentered("No rain or snow", cx, 145);
    drawCentered("in the next week", cx, 172);
    return;
  }
  const Precip &p = w.days[day];
  drawFitted(precipType(p), cx, 84, maxW, &FreeSansBold18pt7b, &FreeSansBold12pt7b);
  display.setFont(&FreeSansBold12pt7b);
  drawCentered(day == 0 ? "Today" : day == 1 ? "Tomorrow" : dayName(w.weekday + day), cx, 111);
  String from = (day == 0 && p.startHour <= w.hour) ? "Now" : fmtHour(p.startHour);
  display.setFont(&FreeSans12pt7b);
  drawCentered(from + " - " + fmtHour(p.endHour), cx, 136);

  String amount = precipAmount(p);
  if (day == 0) {
    // Today's details on one line, then two small lines about tomorrow
    String line = String(p.chance) + "% chance";
    if (amount.length()) {
      line = String(p.chance) + "%, " + amount;
      display.setFont(&FreeSans9pt7b);
      if (textWidth(line) > maxW) line = amount;  // rain + snow: amounts matter more
    }
    drawFitted(line, cx, 158, maxW, &FreeSans12pt7b, &FreeSans9pt7b);
    const Precip &t = w.days[1];
    display.setFont(&FreeSans9pt7b);
    if (t.found) {
      String type = precipType(t);
      type.toLowerCase();
      drawFitted("Tomorrow: " + type + ", " + String(t.chance) + "%", cx, 180, maxW, &FreeSans9pt7b, &FreeSans9pt7b);
      String more = fmtHour(t.startHour) + " - " + fmtHour(t.endHour);
      String tAmount = precipAmount(t);
      if (tAmount.length() && textWidth(more + ", " + tAmount) <= maxW) more += ", " + tAmount;
      drawCentered(more, cx, 198);
    } else {
      drawCentered("Tomorrow: dry", cx, 185);
    }
  } else {
    drawCentered(String(p.chance) + "% chance", cx, 161);
    if (amount.length()) drawFitted(amount + " total", cx, 186, maxW, &FreeSans12pt7b, &FreeSans9pt7b);
  }
}

void drawScreen(bool haveTime, struct tm now, const Weather &w, const String &boxText) {
  // Three columns: weather 20-380, countdown 380-576, rain/snow 576-772
  const int WX = 200, WW = 350;        // weather center and usable width
  const int CX = 478, CW = 180;        // countdown
  const int PX = 674, PW = 184;        // rain/snow
  const int DATE_Y = 38, RULE_Y = 52;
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

    // Date (top, full width)
    display.setFont(&FreeSansBold24pt7b);
    char buf[48];
    if (haveTime) {
      char md[32];
      strftime(md, sizeof(md), "%A, %B", &now);          // e.g. "Saturday, December"
      snprintf(buf, sizeof(buf), "%s %d", md, now.tm_mday);  // add the day number
    } else {
      strcpy(buf, "Date unavailable");
    }
    drawCentered(buf, 396, DATE_Y);
    display.drawFastHLine(20, RULE_Y, 752, GxEPD_BLACK);
    display.drawFastVLine(380, RULE_Y + 8, BOX_Y - RULE_Y - 16, GxEPD_BLACK);
    display.drawFastVLine(576, RULE_Y + 8, BOX_Y - RULE_Y - 16, GxEPD_BLACK);

    // Weather (left): big temperature, and 7 AM / 2 PM / 5 PM beside it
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

      const int hours[3] = {7, 14, 17};
      const int temps[3] = {w.at7, w.at14, w.at17};
      for (int i = 0; i < 3; i++) {
        int y = 80 + i * 23;
        display.setFont(&FreeSans12pt7b);
        display.setCursor(240, y);
        display.print(fmtHour(hours[i]));
        display.setFont(&FreeSansBold12pt7b);
        drawRight(temps[i] == -999 ? String("--") : String(temps[i]) + "F", 362, y);
      }

      drawFitted(describeCode(w.code), WX, MID_Y, WW, &FreeSansBold18pt7b, &FreeSansBold12pt7b);
      drawFitted("High " + String(w.hi) + " (" + fmtHour(w.hiHour) + ")  Low " +
                 String(w.lo) + " (" + fmtHour(w.loHour) + ")",
                 WX, LOW_Y, WW, &FreeSans12pt7b, &FreeSans9pt7b);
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
        display.setFont(&FreeSans9pt7b);
        drawCentered(date, CX, 196);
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
    drawPrecip(w, PX, PW);

    // Text box (bottom, full width), with the update time on its top edge
    int ruleEnd = 772;
    if (haveTime) {
      char updated[32];
      int h12 = now.tm_hour % 12 ? now.tm_hour % 12 : 12;
      snprintf(updated, sizeof(updated), "Updated %d:%02d %s", h12, now.tm_min,
               now.tm_hour < 12 ? "AM" : "PM");
      display.setFont(&FreeSans9pt7b);
      int uw = textWidth(updated);
      display.setCursor(772 - uw, BOX_Y + 5);
      display.print(updated);
      ruleEnd = 772 - uw - 10;
    }
    display.drawFastHLine(20, BOX_Y, ruleEnd - 20, GxEPD_BLACK);

    display.setFont(&FreeSans12pt7b);
    String line1, line2;
    splitTwoLines(boxText, 752, line1, line2);
    drawCentered(line1, 396, 230);
    drawCentered(line2, 396, 257);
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

  // Box text: your config.json message if set, else today's AI summary (weather before noon, news after)
  String boxText = config.message;
  if (!boxText.length() && haveTime) {
    char today[16];
    snprintf(today, sizeof(today), "%04d-%02d-%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    if (summary.date == today) boxText = now.tm_hour < 12 ? summary.morning : summary.afternoon;
    else boxText = "Today's summary isn't ready yet";
  }

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.init(115200);

  drawScreen(haveTime, now, w, boxText);
  display.hibernate();
  esp_ota_mark_app_valid_cancel_rollback();  // got this far, so keep this firmware
  sleepMinutes(config.refreshMinutes);
}

void loop() {}
