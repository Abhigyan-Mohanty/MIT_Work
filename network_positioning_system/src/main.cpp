/*
 * WiFi RSSI Fingerprint Scanner  —  ESP8266 (NodeMCU v2) + Nokia 5110 LCD
 * ------------------------------------------------------------------------
 * Scans nearby WiFi access points and streams each scan to the laptop, which
 * matches it against logged fingerprints (k-Nearest-Neighbors) and sends back
 * the estimated location to show on the LCD.
 *
 * TWO TRANSPORTS, BOTH ALWAYS ACTIVE
 * ----------------------------------
 *  1. USB serial  — always on. Works with no configuration; also the fallback
 *     when WiFi credentials are wrong.
 *  2. Wireless    — if WIFI_SSID is set in include/secrets.h, the ESP joins
 *     that network and finds the laptop with zero configuration:
 *
 *        ESP  --UDP broadcast "WIFILOC-DISCOVER" :45678-->  (whole subnet)
 *        ESP  <--------------- UDP reply --------------  laptop
 *        ESP  --------- TCP connect :45679 ------------>  laptop
 *        ESP  ====== scan JSON lines / command lines ==>  laptop
 *
 *     No IP address is configured on either side: the ESP learns the laptop's
 *     address from the source of the discovery reply. TCP (not UDP) carries the
 *     data so large scans can't be lost to datagram size limits.
 *
 * ESP -> laptop, one JSON line per scan:
 *   {"type":"scan","t":12345,"networks":[
 *       {"bssid":"AA:BB:CC:DD:EE:FF","rssi":-52,"ssid":"MyWiFi","ch":6}, ...]}
 *
 * laptop -> ESP, one command per line:
 *   LOC|<name>|<confidence 0-100>   show estimated location
 *   MSG|<line1>|<line2>             show a status message
 *   BL|<0|1>                        backlight off / on
 *
 * Wiring — Nokia 5110 (PCD8544) on hardware SPI:
 *   RST -> D0 (GPIO16)   CE/CS -> D1 (GPIO5)   DC  -> D2 (GPIO4)
 *   CLK -> D5 (GPIO14)   DIN   -> D7 (GPIO13)  BL  -> D6 (GPIO12)
 *   VCC -> 3V3           GND   -> GND
 *
 * NOTE ON SCANNING WHILE CONNECTED: a WiFi scan sweeps every channel, so the
 * radio leaves its home channel for ~2 s and the TCP link stalls briefly each
 * cycle. TCP retransmits handle it, and sleep mode is disabled below to keep
 * the association stable, but this is why scans are a little slower over WiFi.
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <WiFiUdp.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_PCD8544.h>

#if __has_include("secrets.h")
#include "secrets.h"
#endif

// Build cleanly even with no secrets.h — empty SSID means "serial only".
#ifndef WIFI_SSID
#define WIFI_SSID "hifiwifi307"
#define WIFI_PASS "Mama2773"
#endif

// --- Pin map -----------------------------------------------------------------
static const uint8_t PIN_RST = 16;  // D0
static const uint8_t PIN_CS  = 5;   // D1
static const uint8_t PIN_DC  = 4;   // D2
static const uint8_t PIN_BL  = 12;  // D6 — also hardware-SPI MISO, see applyBacklight()

// Most 5110 breakouts light up when BL is driven HIGH. A few wire the LED so
// it needs LOW instead. Set this true if the backlight is dark when it should
// be lit (and lit when it should be dark).
static const bool BL_ACTIVE_LOW = false;

// --- Network -----------------------------------------------------------------
static const uint16_t DISCOVERY_PORT = 45678;  // laptop listens for beacons
static const uint16_t ESP_UDP_PORT   = 45677;  // we listen here for the reply
static const uint16_t TCP_PORT       = 45679;  // laptop's data server
static const char     DISCOVER_MSG[] = "WIFILOC-DISCOVER";

static const unsigned long DISCOVER_INTERVAL = 3000;   // ms between beacons
static const unsigned long WIFI_RETRY_MS     = 15000;  // re-attempt join

// --- Display -----------------------------------------------------------------
Adafruit_PCD8544 display(PIN_DC, PIN_CS, PIN_RST);

static const uint8_t LCD_W = 84;
static const uint8_t CHAR_W = 6;
static const uint8_t CHAR_H = 8;
static const uint8_t LCD_CONTRAST = 60;   // panel-dependent; try 40-70

// --- Timing ------------------------------------------------------------------
// Scans are the bottleneck, so the idle gap between them is kept minimal —
// just enough to service pending commands.
static const unsigned long SCAN_GAP_MS  = 50;
static const unsigned long LINK_TIMEOUT = 20000;

// --- State -------------------------------------------------------------------
static String headerText = "SCANNING";
static String locName    = "";
static String msgLine1   = "starting";
static String msgLine2   = "up...";
static int    locConf    = -1;
static int    apCount    = 0;
static bool   showingMsg = true;
static bool   backlight  = true;
static unsigned long lastLocMs = 0;
static bool   needsRedraw = true;

static WiFiUDP    udp;
static WiFiClient tcp;
static IPAddress  serverIP;
static bool       haveServer  = false;
static bool       wifiEnabled = (sizeof(WIFI_SSID) > 1);  // non-empty literal
static unsigned long lastDiscover = 0;
static unsigned long lastWifiTry  = 0;

// =============================================================================
// JSON helpers
// =============================================================================

// Append `s` as a JSON string value, escaping backslash/quote and dropping
// control characters. SSIDs are arbitrary bytes, so this matters.
static void appendJsonString(String &out, const String &s) {
  out += '"';
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (c >= 0 && c < 0x20) {
      continue;
    } else {
      out += c;
    }
  }
  out += '"';
}

// =============================================================================
// Display
// =============================================================================

static void drawCentered(const String &s, int16_t y, uint8_t size) {
  int16_t w = (int16_t)s.length() * CHAR_W * size;
  int16_t x = (LCD_W - w) / 2;
  if (x < 0) x = 0;
  display.setTextSize(size);
  display.setCursor(x, y);
  display.print(s);
}

// Draw the location name as large as it will fit.
static void drawLocation(int16_t y) {
  if (locName.length() == 0) {
    drawCentered("--", y + 4, 2);
    return;
  }
  if (locName.length() * CHAR_W * 2 <= LCD_W) {
    drawCentered(locName, y + 2, 2);
  } else if (locName.length() <= LCD_W / CHAR_W) {
    drawCentered(locName, y + 6, 1);
  } else {
    const uint8_t maxChars = LCD_W / CHAR_W;
    String l2 = locName.substring(maxChars);
    if (l2.length() > maxChars) l2 = l2.substring(0, maxChars);
    drawCentered(locName.substring(0, maxChars), y, 1);
    drawCentered(l2, y + CHAR_H + 1, 1);
  }
}

static void drawConfidenceBar(int16_t y) {
  if (locConf < 0) return;
  int conf = constrain(locConf, 0, 100);
  display.drawRect(0, y, LCD_W, 7, BLACK);
  int fill = ((LCD_W - 4) * conf) / 100;
  if (fill > 0) display.fillRect(2, y + 2, fill, 3, BLACK);
}

// One-character link indicator in the header: W = wireless, U = USB only.
static char linkGlyph() {
  if (tcp.connected()) return 'W';
  if (wifiEnabled && WiFi.status() == WL_CONNECTED) return '.';
  return 'U';
}

static void renderScreen() {
  display.clearDisplay();

  display.fillRect(0, 0, LCD_W, 9, BLACK);
  display.setTextColor(WHITE);
  drawCentered(headerText, 1, 1);
  // Link status sits in the header's right corner.
  display.setTextSize(1);
  display.setCursor(LCD_W - CHAR_W, 1);
  display.print(linkGlyph());

  display.setTextColor(BLACK);

  if (showingMsg) {
    drawCentered(msgLine1, 16, 1);
    drawCentered(msgLine2, 26, 1);
  } else {
    drawLocation(13);
    if (locConf >= 0) {
      display.setTextSize(1);
      display.setCursor(0, 32);
      display.print(String(locConf) + "%");
    }
    drawConfidenceBar(40);
  }

  String ap = "AP" + String(apCount);
  display.setTextSize(1);
  display.setCursor(LCD_W - ap.length() * CHAR_W, 32);
  display.print(ap);

  display.display();
}

static void applyBacklight() {
  // Re-assert ownership every time. PIN_BL is GPIO12, which doubles as the
  // hardware-SPI MISO line: SPI.begin() runs pinMode(12, SPECIAL) and hands the
  // pin to the SPI peripheral, after which digitalWrite() on it does nothing.
  // The PCD8544 is write-only so MISO is never needed — claim it back.
  pinMode(PIN_BL, OUTPUT);
  digitalWrite(PIN_BL, (backlight != BL_ACTIVE_LOW) ? HIGH : LOW);
}

// =============================================================================
// Commands (laptop -> ESP), transport-agnostic
// =============================================================================

static void handleCommand(const String &s) {
  if (s.startsWith("LOC|")) {
    int p1 = s.indexOf('|');
    int p2 = s.indexOf('|', p1 + 1);
    if (p2 < 0) {
      locName = s.substring(p1 + 1);
      locConf = -1;
    } else {
      locName = s.substring(p1 + 1, p2);
      locConf = s.substring(p2 + 1).toInt();
    }
    headerText  = "LOCATION";
    showingMsg  = false;
    lastLocMs   = millis();
    needsRedraw = true;

  } else if (s.startsWith("MSG|")) {
    int p1 = s.indexOf('|');
    int p2 = s.indexOf('|', p1 + 1);
    if (p2 < 0) {
      msgLine1 = s.substring(p1 + 1);
      msgLine2 = "";
    } else {
      msgLine1 = s.substring(p1 + 1, p2);
      msgLine2 = s.substring(p2 + 1);
    }
    headerText  = "STATUS";
    showingMsg  = true;
    lastLocMs   = millis();
    needsRedraw = true;

  } else if (s.startsWith("BL|")) {
    backlight = s.substring(3).toInt() != 0;
    applyBacklight();
  }
}

// Accumulate bytes from one transport into its own line buffer, dispatching
// each complete line. Separate buffers so the two streams can't interleave.
static void feedLine(char c, char *buf, uint8_t &len, uint8_t cap) {
  if (c == '\n' || c == '\r') {
    if (len) {
      buf[len] = '\0';
      handleCommand(String(buf));
      len = 0;
    }
  } else if (len < cap - 1) {
    buf[len++] = c;
  }
}

static void pumpSerial() {
  static char buf[128];
  static uint8_t len = 0;
  while (Serial.available()) feedLine((char)Serial.read(), buf, len, sizeof(buf));
}

static void pumpTcp() {
  static char buf[128];
  static uint8_t len = 0;
  while (tcp.connected() && tcp.available())
    feedLine((char)tcp.read(), buf, len, sizeof(buf));
}

static void pumpAll() {
  pumpSerial();
  pumpTcp();
}

static void delayPumping(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    pumpAll();
    delay(5);
  }
}

// =============================================================================
// Networking
// =============================================================================

static void startWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);  // keep the association alive across scans
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  lastWifiTry = millis();
}

// Broadcast a discovery beacon and check for the laptop's reply. The reply's
// source address IS the answer — nothing needs to be configured by hand.
static void discoverServer() {
  if (millis() - lastDiscover < DISCOVER_INTERVAL) return;
  lastDiscover = millis();

  udp.beginPacket(IPAddress(255, 255, 255, 255), DISCOVERY_PORT);
  udp.write(DISCOVER_MSG);
  udp.endPacket();

  // Give the laptop a moment, then look for a reply.
  unsigned long deadline = millis() + 300;
  while (millis() < deadline) {
    if (udp.parsePacket() > 0) {
      serverIP   = udp.remoteIP();
      haveServer = true;
      while (udp.available()) udp.read();  // drain payload; we only wanted the IP
      return;
    }
    delay(10);
  }
}

static void maintainLink() {
  if (!wifiEnabled) return;

  if (WiFi.status() != WL_CONNECTED) {
    haveServer = false;
    if (tcp.connected()) tcp.stop();
    if (millis() - lastWifiTry > WIFI_RETRY_MS) startWifi();
    return;
  }

  if (tcp.connected()) return;

  if (!haveServer) {
    discoverServer();
    return;
  }

  if (tcp.connect(serverIP, TCP_PORT)) {
    tcp.setNoDelay(true);
    // Say so on the LCD immediately. The laptop only pushes a message when
    // something happens (logging, tracking), so without this the screen would
    // still read "waiting for laptop" on a perfectly healthy link.
    headerText  = "LINKED";
    msgLine1    = "laptop";
    msgLine2    = serverIP.toString();
    showingMsg  = true;
    lastLocMs   = millis();
    needsRedraw = true;
  } else {
    haveServer = false;  // stale address, discover again
  }
}

// Send one line on every transport that's currently up. Built as a single
// String and written once: with TCP_NODELAY set, printing field-by-field would
// put each fragment in its own packet.
static void broadcastLine(const String &line) {
  Serial.println(line);
  if (tcp.connected()) {
    tcp.print(line);
    tcp.print('\n');
  }
}

// =============================================================================
// Scanning
// =============================================================================
//
// A full sweep dwells on all 14 channels (~120 ms each in the SDK default),
// so it costs ~2 s even though most channels are empty. Access points are
// stationary, so after one full sweep we know which channels are actually
// occupied and can visit only those — typically 2-4 of 14, which is where the
// speedup comes from.
//
// A full sweep still runs periodically (and whenever a targeted scan comes up
// empty) so newly appearing APs are not missed forever.

// MEASURED TRADEOFF — leave this false unless you know you want it.
//
// Scanning only the occupied channels is ~3x faster, but it measurably wrecks
// accuracy: the channel plan is built from a single full sweep, so a weak AP
// that flickers out during that one sweep loses its channel from the plan and
// then cannot reappear for the next FULL_SCAN_EVERY rounds. The loss is
// self-reinforcing, and weak intermittent APs are precisely what separates
// nearby rooms.
//
// Observed on a real 5-room dataset: average APs per scan fell from ~7.5 to
// ~5.0, and a location logged entirely in fast mode scored 56.7% in
// leave-one-out testing versus 96-100% for locations logged with full sweeps.
static const bool     FAST_CHANNEL_SCAN = false;
static const uint16_t FULL_SCAN_EVERY   = 12;

static uint8_t  chanList[14];
static uint8_t  chanCount = 0;
static uint16_t scansSinceFull = 0;

// Append the results of the scan currently held by the WiFi driver, recording
// which channels were occupied. Always releases the driver's result buffer.
static int emitNetworks(String &out, bool &first, int n, uint16_t &mask) {
  if (n < 0) n = 0;
  for (int i = 0; i < n; i++) {
    if (!first) out += ',';
    first = false;
    out += "{\"bssid\":";
    appendJsonString(out, WiFi.BSSIDstr(i));
    out += ",\"rssi\":";
    out += WiFi.RSSI(i);
    out += ",\"ssid\":";
    appendJsonString(out, WiFi.SSID(i));
    out += ",\"ch\":";
    uint8_t ch = WiFi.channel(i);
    out += ch;
    out += '}';
    if (ch >= 1 && ch <= 14) mask |= (uint16_t)(1u << ch);
  }
  WiFi.scanDelete();
  return n;
}

// Produce one complete scan line. Returns the number of APs found.
static int runScan(String &out) {
  bool     first = true;
  int      total = 0;
  uint16_t mask  = 0;

  bool full = !FAST_CHANNEL_SCAN || (chanCount == 0) ||
              (scansSinceFull >= FULL_SCAN_EVERY);

  out = "";
  out.reserve(512);
  out += "{\"type\":\"scan\",\"t\":";
  out += millis();
  out += ",\"networks\":[";

  if (full) {
    scansSinceFull = 0;
    total += emitNetworks(out, first, WiFi.scanNetworks(false, true), mask);
    // Rebuild the channel plan from what we just saw.
    chanCount = 0;
    for (uint8_t c = 1; c <= 14; c++) {
      if (mask & (uint16_t)(1u << c)) chanList[chanCount++] = c;
    }
  } else {
    scansSinceFull++;
    for (uint8_t i = 0; i < chanCount; i++) {
      total += emitNetworks(out, first,
                            WiFi.scanNetworks(false, true, chanList[i]), mask);
      pumpAll();   // stay responsive to commands between channels
    }
    // Everything vanished from the known channels — re-sweep next time.
    if (total == 0) scansSinceFull = FULL_SCAN_EVERY;
  }

  out += "]}";
  return total;
}

// =============================================================================
// Setup / loop
// =============================================================================

void setup() {
  Serial.begin(115200);
  delay(200);

  // Order matters: display.begin() calls SPI.begin(), which reassigns GPIO12
  // (the backlight pin) to the SPI peripheral as MISO. Claim the pin back
  // afterwards, or the backlight silently never responds.
  display.begin();
  display.setContrast(LCD_CONTRAST);

  applyBacklight();
  renderScreen();

  if (wifiEnabled) {
    msgLine1 = "joining";
    msgLine2 = "wifi...";
    renderScreen();
    startWifi();
    // Brief wait so the first scan usually already has a link.
    unsigned long deadline = millis() + 8000;
    while (WiFi.status() != WL_CONNECTED && millis() < deadline) delay(200);
    udp.begin(ESP_UDP_PORT);
  } else {
    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
  }

  msgLine1 = "waiting for";
  msgLine2 = "laptop...";
  renderScreen();

  String hello = "{\"type\":\"ready\",\"fw\":\"wifi-fingerprint-net-1\",\"ip\":\"";
  hello += wifiEnabled ? WiFi.localIP().toString() : String("serial");
  hello += "\"}";
  broadcastLine(hello);
}

void loop() {
  pumpAll();
  maintainLink();

  // show_hidden=true so APs that don't broadcast an SSID still contribute
  // their BSSID as an anchor. Reuses one String across iterations so the heap
  // isn't churned every cycle.
  static String out;
  int n = runScan(out);

  broadcastLine(out);   // runScan already released the driver's result buffer

  if (n != apCount) {
    apCount = n;
    needsRedraw = true;
  }

  // Fall back to a "link lost" screen if the laptop has gone quiet.
  if (lastLocMs != 0 && millis() - lastLocMs > LINK_TIMEOUT && !showingMsg) {
    headerText  = "SCANNING";
    msgLine1    = "laptop link";
    msgLine2    = "lost";
    showingMsg  = true;
    needsRedraw = true;
  }

  if (needsRedraw) {
    renderScreen();
    needsRedraw = false;
  }

  delayPumping(SCAN_GAP_MS);
}
