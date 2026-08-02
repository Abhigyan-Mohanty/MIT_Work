#pragma once

#include <Arduino.h>

// Persisted device configuration, editable from the setup hotspot web page.
struct Settings {
  char wifiSsid[33] = "";
  char wifiPass[65] = "";
  // Default science feeds (up to 3, combined). Overridden by anything saved in
  // the setup page. Chosen to work reliably over the ESP8266's TLS.
  char feedUrl[160] = "https://feeds.bbci.co.uk/news/science_and_environment/rss.xml";
  char feedUrl2[160] = "https://feeds.arstechnica.com/arstechnica/science";
  char feedUrl3[160] = "https://www.nature.com/nature.rss";
  uint8_t backlight = 60;       // 0-100 %
  uint8_t contrast = 55;        // PCD8544 contrast, 0-127
  uint16_t displaySeconds = 7;  // seconds each screenful ("page") of a headline stays up
  uint8_t charLimit = 140;      // max headline length before truncation; long ones are paginated
  uint16_t maxHeadlines = 30;   // how many headlines to cache per fetch (stored on flash)
  uint32_t refreshMinutes = 15; // how often to wake WiFi and refetch headlines (minutes)
  bool running = false;         // whether headline fetching is active (toggled from the web UI)
};

// Loads settings from LittleFS, falling back to defaults if none are saved.
void loadSettings(Settings &settings);

// Persists settings to LittleFS.
bool saveSettings(const Settings &settings);
