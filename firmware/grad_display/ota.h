// Over-the-air updates: install newer firmware from this repo's GitHub Releases.
#pragma once

#include <Arduino.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <NetworkClientSecure.h>
#include <Preferences.h>

#ifndef FW_VERSION
#define FW_VERSION 0  // USB uploads are version 0; GitHub builds number themselves
#endif

#define RELEASES_URL "https://github.com/Saibhavsar23/inkdisplay/releases/"

// Restarts the board if there is something newer. Otherwise just returns.
// Unlike the other downloads, this one checks GitHub's certificate.
inline void checkForUpdate() {
  int latest = 0;
  {
    NetworkClientSecure client;
    client.useBuiltinCACertBundle();
    client.setHandshakeTimeout(10);
    HTTPClient http;
    http.setConnectTimeout(5000);
    http.setTimeout(5000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    if (!http.begin(client, RELEASES_URL "latest/download/version.txt")) return;
    int status = http.GET();
    if (status == 200) latest = http.getString().toInt();
    else Serial.printf("Update check failed (%d)\n", status);
    http.end();
  }
  Serial.printf("Firmware: running %d, latest %d\n", FW_VERSION, latest);
  if (latest <= FW_VERSION) return;

  Preferences prefs;
  if (!prefs.begin("ota", false)) return;
  // We installed this one before and aren't running it, so it was rolled back.
  // Give it 3 tries (a power blip or RESET press during its first start counts as a fail).
  const int MAX_TRIES = 3;
  int tries = prefs.getInt("installed", 0) == latest ? prefs.getInt("tries", 0) : 0;
  if (tries >= MAX_TRIES) {
    prefs.end();
    Serial.printf("Version %d failed %d times, waiting for a newer one\n", latest, tries);
    return;
  }
  if (tries) Serial.printf("Version %d failed before, trying again (%d of %d)\n", latest, tries + 1, MAX_TRIES);

  NetworkClientSecure client;
  client.useBuiltinCACertBundle();
  client.setHandshakeTimeout(10);
  HTTPUpdate updater(15000);
  updater.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  updater.rebootOnUpdate(false);
  String url = String(RELEASES_URL "download/v") + latest + "/firmware.bin";
  if (updater.update(client, url) == HTTP_UPDATE_OK) {
    prefs.putInt("installed", latest);
    prefs.putInt("tries", tries + 1);
    prefs.end();
    Serial.println("Update installed, restarting");
    ESP.restart();
  }
  prefs.end();
  Serial.println("Update failed: " + updater.getLastErrorString());
}
