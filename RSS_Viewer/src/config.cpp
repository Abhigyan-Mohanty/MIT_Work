#include "config.h"

#include <ArduinoJson.h>
#include <LittleFS.h>

static const char *kConfigPath = "/config.json";

void loadSettings(Settings &settings) {
  settings = Settings(); // start from defaults

  if (!LittleFS.begin()) {
    return;
  }

  File f = LittleFS.open(kConfigPath, "r");
  if (!f) {
    return;
  }

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    return;
  }

  strlcpy(settings.wifiSsid, doc["wifiSsid"] | settings.wifiSsid, sizeof(settings.wifiSsid));
  strlcpy(settings.wifiPass, doc["wifiPass"] | settings.wifiPass, sizeof(settings.wifiPass));
  strlcpy(settings.feedUrl, doc["feedUrl"] | settings.feedUrl, sizeof(settings.feedUrl));
  strlcpy(settings.feedUrl2, doc["feedUrl2"] | settings.feedUrl2, sizeof(settings.feedUrl2));
  strlcpy(settings.feedUrl3, doc["feedUrl3"] | settings.feedUrl3, sizeof(settings.feedUrl3));
  settings.backlight = doc["backlight"] | settings.backlight;
  settings.contrast = doc["contrast"] | settings.contrast;
  settings.displaySeconds = doc["displaySeconds"] | settings.displaySeconds;
  settings.charLimit = doc["charLimit"] | settings.charLimit;
  settings.maxHeadlines = doc["maxHeadlines"] | settings.maxHeadlines;
  settings.refreshMinutes = doc["refreshMinutes"] | settings.refreshMinutes;
  settings.running = doc["running"] | settings.running;
}

bool saveSettings(const Settings &settings) {
  if (!LittleFS.begin()) {
    return false;
  }

  JsonDocument doc;
  doc["wifiSsid"] = settings.wifiSsid;
  doc["wifiPass"] = settings.wifiPass;
  doc["feedUrl"] = settings.feedUrl;
  doc["feedUrl2"] = settings.feedUrl2;
  doc["feedUrl3"] = settings.feedUrl3;
  doc["backlight"] = settings.backlight;
  doc["contrast"] = settings.contrast;
  doc["displaySeconds"] = settings.displaySeconds;
  doc["charLimit"] = settings.charLimit;
  doc["maxHeadlines"] = settings.maxHeadlines;
  doc["refreshMinutes"] = settings.refreshMinutes;
  doc["running"] = settings.running;

  File f = LittleFS.open(kConfigPath, "w");
  if (!f) {
    return false;
  }
  bool ok = serializeJson(doc, f) > 0;
  f.close();
  return ok;
}
