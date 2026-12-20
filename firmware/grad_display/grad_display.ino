// CrowPanel ESP32 5.79" E-Paper (792x272) - date, weather, graduation countdown (v3)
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

struct Weather {
  bool ok = false;
  int temp = 0, hi = 0, lo = 0, code = 0;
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
               "&daily=temperature_2m_max,temperature_2m_min"
               "&temperature_unit=fahrenheit&timezone=auto&forecast_days=1";
  if (!http.begin(client, url)) return w;
  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      w.temp = lroundf(doc["current"]["temperature_2m"].as<float>());
      w.code = doc["current"]["weather_code"].as<int>();
      w.hi = lroundf(doc["daily"]["temperature_2m_max"][0].as<float>());
      w.lo = lroundf(doc["daily"]["temperature_2m_min"][0].as<float>());
      // Local date like "2026-12-19T23:00" - used as a backup if time servers fail
      const char* ts = doc["current"]["time"] | "";
      sscanf(ts, "%d-%d-%dT%d:%d", &w.year, &w.month, &w.day, &w.hour, &w.minute);
      w.ok = true;
    }
  }
  http.end();
  return w;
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

void drawScreen(bool haveTime, struct tm now, const Weather &w, const String &boxText) {
  const int LEFT_CX = 198, RIGHT_CX = 594, HALF_W = 376;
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
    display.drawFastVLine(396, RULE_Y + 8, BOX_Y - RULE_Y - 16, GxEPD_BLACK);

    // Weather (left half)
    if (w.ok) {
      display.setFont(&FreeSansBold24pt7b);
      display.setTextSize(2);
      String t = String(w.temp);
      int16_t x1, y1; uint16_t tw, th, fw, fh;
      display.getTextBounds(t, 0, BIG_Y, &x1, &y1, &tw, &th);
      int16_t fx1, fy1;
      display.getTextBounds("F", 0, BIG_Y, &fx1, &fy1, &fw, &fh);
      int totalW = tw + 18 + fw;
      int startX = LEFT_CX - totalW / 2;
      display.setCursor(startX - x1, BIG_Y);
      display.print(t);
      int degX = startX + tw + 9;
      display.drawCircle(degX, y1 + 10, 6, GxEPD_BLACK);  // degree sign (y1 = top of digits)
      display.drawCircle(degX, y1 + 10, 5, GxEPD_BLACK);
      display.setCursor(startX + tw + 18 - fx1, BIG_Y);
      display.print("F");
      display.setTextSize(1);

      display.setFont(&FreeSansBold18pt7b);
      drawCentered(describeCode(w.code), LEFT_CX, MID_Y);
      display.setFont(&FreeSans18pt7b);
      drawCentered("High " + String(w.hi) + "   Low " + String(w.lo), LEFT_CX, LOW_Y);
    } else {
      display.setFont(&FreeSans18pt7b);
      drawCentered("Weather unavailable", LEFT_CX, BIG_Y);
    }

    // Countdown (right half)
    if (haveTime) {
      long d = daysUntilGrad(now);
      String title = config.label;
      title.setCharAt(0, toupper(title.charAt(0)));
      if (d > 0) {
        display.setFont(&FreeSansBold24pt7b);
        display.setTextSize(2);
        drawCentered(String(d), RIGHT_CX, BIG_Y);
        display.setTextSize(1);
        drawFitted(String(d == 1 ? "day until " : "days until ") + config.label,
                   RIGHT_CX, MID_Y, HALF_W, &FreeSansBold18pt7b, &FreeSansBold12pt7b);
        struct tm target = gradDate();
        char month[16], date[32];
        strftime(month, sizeof(month), "%B", &target);
        snprintf(date, sizeof(date), "%s %d, %d", month, config.gradDay, config.gradYear);
        display.setFont(&FreeSans18pt7b);
        drawCentered(date, RIGHT_CX, LOW_Y);
      } else if (d == 0) {
        drawFitted(title, RIGHT_CX, BIG_Y - 20, HALF_W, &FreeSansBold24pt7b, &FreeSansBold18pt7b);
        display.setFont(&FreeSansBold24pt7b);
        drawCentered("day!", RIGHT_CX, MID_Y - 7);
      } else if (config.label == "graduation") {
        display.setFont(&FreeSansBold24pt7b);
        drawCentered("Congrats,", RIGHT_CX, BIG_Y - 20);
        drawCentered("graduate!", RIGHT_CX, MID_Y - 7);
      } else {
        drawFitted(title, RIGHT_CX, BIG_Y - 20, HALF_W, &FreeSansBold24pt7b, &FreeSansBold18pt7b);
        display.setFont(&FreeSansBold24pt7b);
        drawCentered("has passed", RIGHT_CX, MID_Y - 7);
      }
    }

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
