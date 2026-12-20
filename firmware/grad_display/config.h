// Settings that can be changed from config.json on GitHub.
// Order of priority: fresh download > last good copy saved in flash > defaults below.
#pragma once

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Preferences.h>

const char* const CONFIG_URL =
    "https://raw.githubusercontent.com/Saibhavsar23/inkdisplay/main/config.json";

struct Config {
  int gradYear = 2027, gradMonth = 6, gradDay = 11;
  String label = "graduation";
  String locationName = "Green Brook, NJ";  // for your reference, not drawn
  float latitude = 40.61;
  float longitude = -74.49;
  String timezone = "EST5EDT,M3.2.0,M11.1.0";
  uint32_t refreshMinutes = 60;
  String message = "";
};

// The screen fonts only have plain ASCII, so swap anything else for '?'
inline String toPrintable(const char* s, size_t maxLen) {
  String out;
  for (; *s && out.length() < maxLen; s++) {
    uint8_t c = *s;
    if (c >= 0x80 && c <= 0xBF) continue;  // rest of a multi-byte character
    if (c == '\n' || c == '\t') out += ' ';
    else if (c >= 32 && c <= 126) out += (char)c;
    else out += '?';
  }
  return out;
}

// Copy each valid field from the JSON into cfg. Missing or bad fields are left alone.
inline bool applyConfig(const String& json, Config& cfg) {
  JsonDocument doc;
  if (deserializeJson(doc, json)) return false;
  if ((doc["version"] | 0) != 1) return false;

  const char* date = doc["graduation"]["date"] | "";
  int y = 0, m = 0, d = 0;
  if (sscanf(date, "%d-%d-%d", &y, &m, &d) == 3 &&
      y >= 2024 && y <= 2100 && m >= 1 && m <= 12 && d >= 1 && d <= 31) {
    cfg.gradYear = y;
    cfg.gradMonth = m;
    cfg.gradDay = d;
  }

  const char* label = doc["graduation"]["label"] | "";
  if (*label) cfg.label = toPrintable(label, 40);

  JsonVariant loc = doc["location"];
  if (loc["name"].is<const char*>()) cfg.locationName = toPrintable(loc["name"], 40);

  // Latitude and longitude only change together
  if (loc["latitude"].is<float>() && loc["longitude"].is<float>()) {
    float lat = loc["latitude"], lon = loc["longitude"];
    if (lat >= -90 && lat <= 90 && lon >= -180 && lon <= 180) {
      cfg.latitude = lat;
      cfg.longitude = lon;
    }
  }

  const char* tz = loc["timezone_posix"] | "";
  if (*tz && strlen(tz) <= 48) cfg.timezone = tz;

  if (doc["refresh_minutes"].is<int>()) {
    int r = doc["refresh_minutes"];
    if (r >= 15 && r <= 1440) cfg.refreshMinutes = r;
  }

  // An empty string is valid here: it removes the message
  if (doc["message"].is<const char*>()) cfg.message = toPrintable(doc["message"], 80);
  return true;
}

inline String configToJson(const Config& cfg) {
  JsonDocument doc;
  char date[16];
  snprintf(date, sizeof(date), "%04d-%02d-%02d", cfg.gradYear, cfg.gradMonth, cfg.gradDay);
  doc["version"] = 1;
  doc["graduation"]["date"] = date;
  doc["graduation"]["label"] = cfg.label;
  doc["location"]["name"] = cfg.locationName;
  doc["location"]["latitude"] = cfg.latitude;
  doc["location"]["longitude"] = cfg.longitude;
  doc["location"]["timezone_posix"] = cfg.timezone;
  doc["refresh_minutes"] = cfg.refreshMinutes;
  doc["message"] = cfg.message;
  String out;
  serializeJson(doc, out);
  return out;
}

// Call before Wi-Fi: defaults plus whatever was saved last time
inline Config loadSavedConfig() {
  Config cfg;
  Preferences prefs;
  if (prefs.begin("grad", true)) {
    String saved = prefs.getString("config", "");
    prefs.end();
    if (saved.length()) applyConfig(saved, cfg);
  }
  return cfg;
}

// Short timeouts so a bad network can't keep the board awake
inline bool downloadText(const char* url, String& out) {
  WiFiClientSecure client;
  client.setInsecure();  // OK while this only changes what's on screen. NOT OK for OTA.
  client.setHandshakeTimeout(10);  // seconds
  HTTPClient http;
  http.setConnectTimeout(5000);  // milliseconds
  http.setTimeout(5000);
  if (!http.begin(client, url)) return false;
  int status = http.GET();
  if (status == 200) out = http.getString();
  else Serial.printf("Download failed (%d): %s\n", status, url);
  http.end();
  return status == 200;
}

// Call after Wi-Fi connects. On any failure cfg is left as it was.
inline void updateConfig(Config& cfg) {
  String json;
  if (downloadText(CONFIG_URL, json)) {
    String before = configToJson(cfg);
    if (applyConfig(json, cfg)) {
      String after = configToJson(cfg);
      Serial.println("Config: " + after);
      if (after != before) {  // only write flash when something changed
        Preferences prefs;
        if (prefs.begin("grad", false)) {
          prefs.putString("config", after);
          prefs.end();
        }
      }
    } else {
      Serial.println("Config: bad JSON or version, keeping old settings");
    }
  }
}
