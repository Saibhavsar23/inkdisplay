// AI-written text from summary.json, made by a GitHub Action at 2 AM, 2 PM and 8 PM.
#pragma once

#include "config.h"

const char* const SUMMARY_URL =
    "https://raw.githubusercontent.com/Saibhavsar23/inkdisplay/main/summary.json";

const int MAX_NEWS = 3;

struct Summary {
  String date;       // "YYYY-MM-DD": the day it was written for
  String generated;  // changes every run; restarts the news rotation
  String morning;
  String morningDate;  // the day the weather line is for (it's only shown that day)
  String news[MAX_NEWS];
  int newsCount = 0;
  String stormStart, stormEnd, stormText;  // the next rain/snow event, times like "2026-12-23T19:00"
  int normalHigh = -999, normalLow = -999;  // normal for this date (10-year average); -999 = unknown
};

inline bool parseSummary(const String& json, Summary& s) {
  JsonDocument doc;
  if (deserializeJson(doc, json) || (doc["version"] | 0) != 1) return false;
  s.date = doc["date"] | "";
  s.generated = doc["generated"] | "";
  s.morning = toPrintable(doc["morning"] | "", 220);
  s.morningDate = doc["morning_date"] | s.date.c_str();  // older files: same as date
  s.newsCount = 0;
  for (JsonVariant story : doc["news"].as<JsonArray>()) {
    if (s.newsCount == MAX_NEWS) break;
    String text = toPrintable(story | "", 220);
    if (text.length()) s.news[s.newsCount++] = text;
  }
  if (!s.newsCount) {  // older summary.json with one news line
    String text = toPrintable(doc["afternoon"] | "", 220);
    if (text.length()) s.news[s.newsCount++] = text;
  }
  s.stormStart = doc["storm"]["start"] | "";
  s.stormEnd = doc["storm"]["end"] | "";
  s.stormText = toPrintable(doc["storm"]["text"] | "", 240);
  s.normalHigh = doc["normals"]["high"] | -999;
  s.normalLow = doc["normals"]["low"] | -999;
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

// Which news story to show this time: the first after each new summary, then the next one
// on every refresh (so hourly), wrapping back to the first.
inline int nextNewsIndex(const Summary& s) {
  if (s.newsCount <= 1) return 0;
  int idx = 0;
  Preferences prefs;
  if (prefs.begin("grad", false)) {
    if (prefs.getString("newsKey", "") == s.generated) {
      idx = (prefs.getInt("newsIdx", -1) + 1) % s.newsCount;
    } else {
      prefs.putString("newsKey", s.generated);
    }
    prefs.putInt("newsIdx", idx);
    prefs.end();
  }
  return idx;
}
