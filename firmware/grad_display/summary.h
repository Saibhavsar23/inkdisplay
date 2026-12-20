// The AI-written text for the box at the bottom, made once a day by a GitHub Action.
#pragma once

#include "config.h"

const char* const SUMMARY_URL =
    "https://raw.githubusercontent.com/Saibhavsar23/inkdisplay/main/summary.json";

struct Summary {
  String date;  // "YYYY-MM-DD": the day it was written for
  String morning, afternoon;
};

inline bool parseSummary(const String& json, Summary& s) {
  JsonDocument doc;
  if (deserializeJson(doc, json) || (doc["version"] | 0) != 1) return false;
  s.date = doc["date"] | "";
  s.morning = toPrintable(doc["morning"] | "", 160);
  s.afternoon = toPrintable(doc["afternoon"] | "", 160);
  return s.date.length() == 10;
}

// Download it, or use the last copy saved in flash if the download fails
inline Summary fetchSummary() {
  Summary s;
  String json;
  Preferences prefs;
  if (downloadText(SUMMARY_URL, json) && parseSummary(json, s)) {
    if (prefs.begin("grad", false)) {
      if (prefs.getString("summary", "") != json) prefs.putString("summary", json);
      prefs.end();
    }
    return s;
  }
  Serial.println("Summary: download failed, using saved copy");
  if (prefs.begin("grad", true)) {
    parseSummary(prefs.getString("summary", ""), s);
    prefs.end();
  }
  return s;
}
