#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <Adafruit_PCD8544.h>
#include <ESP8266WiFi.h>

#include "config.h"
#include "headline_store.h"
#include "pins.h"
#include "rss.h"
#include "webportal.h"

// --- Timing ---------------------------------------------------------------
static const unsigned long kSetupWindowMs = 60UL * 1000UL; // AP up for 1 min after reset
static const unsigned long kWifiConnectTimeoutMs = 20UL * 1000UL;

// --- Display geometry (Nokia 5110, 6x8px glyphs) --------------------------
static const uint8_t kCharsPerLine = 14;
static const uint8_t kLinesPerPage = 6;
static const size_t kMaxPages = 8;
static const size_t kMaxWords = 48;

// --- Headline cache -------------------------------------------------------
// Headlines are stored on the ESP-12E's 4MB SPI flash (LittleFS) via
// headline_store, not in RAM, and streamed one at a time for display. So this
// cap is bounded by flash, not the ~80KB heap, and can be large. Fetching also
// writes straight to flash, so RAM use during a fetch stays flat regardless of
// how many headlines are cached.
static const size_t kMaxHeadlines = 300;

Adafruit_PCD8544 display(PIN_LCD_SCLK, PIN_LCD_DIN, PIN_LCD_DC, PIN_LCD_CS, PIN_LCD_RST);
Settings settings;

static size_t headlineCount = 0;
static size_t headlineIndex = 0;

static String pages[kMaxPages];
static size_t pageCount = 0;
static size_t pageIndex = 0;

static bool inSetup = true;
static bool previewMode = false; // true once a setup-window Test fetch has loaded headlines
static unsigned long setupEndsAtMs = 0;
static unsigned long lastSetupTickMs = 0;
static unsigned long nextFetchAtMs = 0;
static unsigned long nextPageAtMs = 0;
static bool idleShown = false;

// How long between WiFi wake-ups to refetch, from the user's "Refresh
// interval" setting (minutes). Clamped to >=1 minute so the run loop can't
// busy-fetch. No upper cap.
static unsigned long fetchIntervalMs() {
  unsigned long minutes = settings.refreshMinutes < 1 ? 1 : settings.refreshMinutes;
  return minutes * 60UL * 1000UL;
}

// --------------------------------------------------------------------------
// Display helpers
// --------------------------------------------------------------------------
static void applyDisplaySettings() {
  display.setContrast(settings.contrast);
  analogWrite(PIN_BACKLIGHT, map(settings.backlight, 0, 100, 0, 1023));
}

static void showLines(const String &text) {
  display.clearDisplay();
  display.setCursor(0, 0);
  display.setTextWrap(false); // lines are pre-wrapped at word boundaries
  display.print(text);
  display.display();
}

static void showSetupScreen(unsigned long secondsLeft) {
  display.clearDisplay();
  display.setCursor(0, 0);
  display.println("Setup mode");
  display.println("Join WiFi:");
  display.println("ThePoet-Setup");
  display.println("192.168.4.1");
  display.print("Closes ");
  display.print(secondsLeft);
  display.println("s");
  display.display();
}

static void showBusy(const char *line2) {
  display.clearDisplay();
  display.setCursor(0, 0);
  display.println("The Poet");
  display.println(line2);
  display.display();
}

static void showIdleScreen() {
  display.clearDisplay();
  display.setCursor(0, 0);
  display.println("The Poet");
  display.println("Stopped.");
  display.println("");
  display.println("Press RESET");
  display.println("to open setup");
  display.println("and Start.");
  display.display();
}

// --------------------------------------------------------------------------
// Word-boundary pagination
// --------------------------------------------------------------------------
static size_t splitWords(const String &text, String words[], size_t maxWords) {
  size_t count = 0;
  int i = 0;
  int len = text.length();
  while (i < len && count < maxWords) {
    while (i < len && text[i] == ' ') i++;
    int start = i;
    while (i < len && text[i] != ' ') i++;
    if (i > start) words[count++] = text.substring(start, i);
  }
  return count;
}

// Greedily packs words into <=kCharsPerLine lines, grouped into
// kLinesPerPage-line pages. Words are never split across lines/pages; only a
// single word longer than a whole line is hard-truncated.
static size_t paginate(const String &text, String outPages[], size_t maxPages) {
  String words[kMaxWords];
  size_t wordCount = splitWords(text, words, kMaxWords);

  size_t count = 0;
  String page;
  String line;
  uint8_t lineCount = 0;

  for (size_t w = 0; w < wordCount && count < maxPages; w++) {
    String word = words[w];
    if (word.length() > kCharsPerLine) word = word.substring(0, kCharsPerLine);

    size_t needed = line.length() == 0 ? word.length() : line.length() + 1 + word.length();
    if (needed > kCharsPerLine) {
      if (page.length() > 0) page += '\n';
      page += line;
      line = "";
      lineCount++;
      if (lineCount >= kLinesPerPage) {
        outPages[count++] = page;
        page = "";
        lineCount = 0;
        if (count >= maxPages) break;
      }
    }
    if (line.length() > 0) line += ' ';
    line += word;
  }

  if (count < maxPages && (line.length() > 0 || page.length() > 0)) {
    if (line.length() > 0) {
      if (page.length() > 0) page += '\n';
      page += line;
    }
    outPages[count++] = page;
  }

  if (count == 0) outPages[count++] = text; // fallback for empty input
  return count;
}

static void showCurrentHeadline() {
  String h;
  if (headlineCount == 0 || !hsGet(headlineIndex, h) || h.length() == 0) {
    h = "No headline yet...";
  }
  pageCount = paginate(h, pages, kMaxPages);
  pageIndex = 0;
  showLines(pages[0]);
  setCurrentHeadlineForWeb(h);
  nextPageAtMs = millis() + (unsigned long)settings.displaySeconds * 1000UL;
}

// --------------------------------------------------------------------------
// WiFi power management (modem sleep; deep sleep is unavailable because the
// display's RST uses GPIO16/D0, which doubles as the deep-sleep wake pin).
// --------------------------------------------------------------------------
static bool wifiWakeAndConnect() {
  WiFi.forceSleepWake();
  delay(1);
  WiFi.mode(WIFI_STA);
  WiFi.begin(settings.wifiSsid, settings.wifiPass);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < kWifiConnectTimeoutMs) {
    delay(100);
  }
  return WiFi.status() == WL_CONNECTED;
}

static void wifiSleep() {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  WiFi.forceSleepBegin();
  delay(1);
}

// Performs the actual fetch (WiFi must already be connected) and publishes
// the results + diagnostics to the web UI. Keeps any previously cached
// headlines if the fetch fails.
static void runFetch() {
  size_t want = settings.maxHeadlines;
  if (want > kMaxHeadlines) want = kMaxHeadlines;
  if (want == 0) want = 1;

  String error;
  size_t bytes = 0;
  size_t n = 0;

  if (hsBeginWrite()) {
    // Each parsed headline is written straight to flash via the sink, so RAM
    // never holds the whole batch.
    n = fetchHeadlines(settings, want, error, bytes, [](const String &h) { hsWrite(h); });
    headlineCount = hsFinish(); // commits the new batch, or keeps the old one on failure
  } else {
    error = "Flash open failed";
  }

  if (n > 0) {
    headlineIndex = 0;
    setLastFetchResultForWeb(true, "");
  } else {
    setLastFetchResultForWeb(false, error);
  }
  setFetchStatsForWeb(headlineCount, bytes);
}

// Run-phase fetch: wakes the radio, refills the cache, powers the radio back
// down. Blocks for a few seconds; runs at most once per fetchIntervalMs().
static void fetchCycle() {
  if (settings.wifiSsid[0] == '\0') {
    setLastFetchResultForWeb(false, "No WiFi configured");
    setFetchStatsForWeb(headlineCount, 0);
    return;
  }

  if (!wifiWakeAndConnect()) {
    setLastFetchResultForWeb(false, "WiFi connect failed");
    wifiSleep();
    setFetchStatsForWeb(headlineCount, 0);
    return;
  }

  runFetch();
  wifiSleep();
}

// Setup-phase test fetch: connects the station while keeping the AP up (so
// the browser stays connected) and shows the result live, then drops the
// station to save power. Enters preview mode so the LCD shows real headlines.
static void testFetchDuringSetup() {
  showBusy("Testing feed");

  if (settings.wifiSsid[0] == '\0') {
    setLastFetchResultForWeb(false, "No WiFi configured");
    setFetchStatsForWeb(headlineCount, 0);
    showBusy("Set WiFi first");
    return;
  }

  WiFi.mode(WIFI_AP_STA); // keep the setup AP up while we bring the station online
  WiFi.begin(settings.wifiSsid, settings.wifiPass);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < kWifiConnectTimeoutMs) {
    handleWebServer(); // keep the browser responsive while connecting
    delay(50);
  }

  if (WiFi.status() != WL_CONNECTED) {
    setLastFetchResultForWeb(false, "WiFi connect failed");
    setFetchStatsForWeb(headlineCount, 0);
    WiFi.mode(WIFI_AP);
    showBusy("WiFi failed");
    return;
  }

  runFetch();
  WiFi.mode(WIFI_AP); // drop the station (saves power); keep AP for the browser

  if (headlineCount > 0) {
    previewMode = true;
    headlineIndex = 0;
    showCurrentHeadline();
  } else {
    showBusy("No headlines");
  }
}

// --------------------------------------------------------------------------
// Phases
// --------------------------------------------------------------------------
static void endSetupWindow() {
  stopWebServer();
  setSetupSecondsLeftForWeb(-1);
  inSetup = false;
  idleShown = false;
  wifiSleep(); // radio off; fetchCycle() will wake it as needed

  // If a Test fetch already loaded fresh headlines this session, don't
  // immediately refetch on entering run phase — wait a full interval. Only do
  // an immediate fetch when we have nothing to show yet.
  bool haveFresh = previewMode && headlineCount > 0;
  previewMode = false;
  nextFetchAtMs = millis() + (haveFresh ? fetchIntervalMs() : 0);
}

void setup() {
  Serial.begin(115200);
  randomSeed(analogRead(A0) ^ micros());

  pinMode(PIN_BACKLIGHT, OUTPUT);

  display.begin();
  display.clearDisplay();
  display.display();

  loadSettings(settings);
  hsInit(); // load any headlines persisted on flash from a previous session
  headlineCount = hsCount();
  applyDisplaySettings();

  // Setup window: AP + web server up for one minute after this reset.
  WiFi.mode(WIFI_AP);
  startWebServer(settings, applyDisplaySettings);

  inSetup = true;
  setupEndsAtMs = millis() + kSetupWindowMs;
  lastSetupTickMs = 0;
  showSetupScreen(kSetupWindowMs / 1000);
}

static void loopSetup() {
  handleWebServer();

  unsigned long now = millis();

  // Any interaction (saving a field, running a test) keeps setup open, so
  // there's time to tune. It still auto-closes after a minute of no activity.
  if (takeActivityPing()) {
    setupEndsAtMs = now + kSetupWindowMs;
  }

  // "Clear headlines" from the web UI: wipe the flash cache and stop preview.
  if (takeClearRequest()) {
    hsClear();
    headlineCount = 0;
    headlineIndex = 0;
    previewMode = false;
    setFetchStatsForWeb(0, 0);
    setCurrentHeadlineForWeb("");
    showBusy("Cleared");
    return;
  }

  // "Test fetch" from the web UI: pull the feed now and preview it live.
  if (takeTestFetchRequest()) {
    testFetchDuringSetup();
    return;
  }

  long remainingMs = (long)(setupEndsAtMs - now);
  if (takeStartSignal() || remainingMs <= 0) {
    endSetupWindow();
    return;
  }
  unsigned long secondsLeft = (unsigned long)remainingMs / 1000;

  if (previewMode) {
    // Live preview: rotate the fetched headlines on the LCD. Changing
    // "seconds per page" (or backlight/contrast) in the web UI takes effect
    // immediately here.
    if ((long)(now - nextPageAtMs) >= 0) {
      if (pageIndex + 1 < pageCount) {
        pageIndex++;
        showLines(pages[pageIndex]);
        nextPageAtMs = now + (unsigned long)settings.displaySeconds * 1000UL;
      } else {
        if (headlineCount > 0) headlineIndex = (headlineIndex + 1) % headlineCount;
        showCurrentHeadline();
      }
    }
    if (now - lastSetupTickMs >= 1000) {
      lastSetupTickMs = now;
      setSetupSecondsLeftForWeb((int)secondsLeft);
    }
  } else if (now - lastSetupTickMs >= 1000) {
    lastSetupTickMs = now;
    setSetupSecondsLeftForWeb((int)secondsLeft);
    showSetupScreen(secondsLeft);
  }
}

static void loopRun() {
  unsigned long now = millis();

  if (!isRunningFromWeb()) {
    if (!idleShown) {
      showIdleScreen();
      idleShown = true;
    }
    return;
  }
  idleShown = false;

  // Time to refresh the cache (also the very first fetch on entry).
  if ((long)(now - nextFetchAtMs) >= 0) {
    fetchCycle();
    nextFetchAtMs = millis() + fetchIntervalMs();
    showCurrentHeadline();
    return;
  }

  // Rotate through cached headlines, one page at a time, from RAM.
  if ((long)(now - nextPageAtMs) >= 0) {
    if (pageIndex + 1 < pageCount) {
      pageIndex++;
      showLines(pages[pageIndex]);
      nextPageAtMs = now + (unsigned long)settings.displaySeconds * 1000UL;
    } else {
      if (headlineCount > 0) headlineIndex = (headlineIndex + 1) % headlineCount;
      showCurrentHeadline();
    }
  }
}

void loop() {
  if (inSetup) {
    loopSetup();
  } else {
    loopRun();
  }
}
