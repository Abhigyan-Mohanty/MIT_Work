#include "webportal.h"

#include <ArduinoJson.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>

#include "headline_store.h"

static const char *kApSsid = "ThePoet-Setup";
static const char *kApPassword = "poetsetup1"; // WPA2 min length 8

static ESP8266WebServer server(80);
static Settings *gSettings = nullptr;
static std::function<void()> gOnSettingsChanged;
static bool gRunning = false;
static bool gStartSignal = false;
static bool gTestRequested = false;
static bool gClearRequested = false;
static bool gActivityPing = false;
static String gHeadline;
static String gLastError;
static size_t gHeadlineCount = 0;
static size_t gBytesDownloaded = 0;

// Static control page: all live data (settings, status) is fetched/pushed
// via JS so the HTML itself never needs to be rebuilt.
static const char kPage[] PROGMEM = R"HTML(<!DOCTYPE html>
<html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>The Poet - Setup</title>
<style>
body{font-family:sans-serif;max-width:420px;margin:1em auto;padding:0 1em}
label{display:block;margin-top:0.8em;font-weight:bold}
input{width:100%;box-sizing:border-box;padding:0.4em;margin-top:0.2em}
.row{display:flex;gap:0.5em;align-items:center;margin-top:0.2em}
.row input[type=range]{flex:1}
.row span{min-width:2.5em;text-align:right}
button{margin-top:1em;padding:0.6em 1.2em;font-size:1em;border:none;border-radius:4px;color:#fff}
#startBtn{background:#2e7d32}
#stopBtn{background:#b71c1c}
#testBtn{background:#1565c0}
#saveBtn{background:#37474f}
#clearBtn{background:#8d6e63}
button:disabled{opacity:0.4}
.banner{background:#fff3cd;border:1px solid #ffe08a;padding:0.6em;border-radius:4px;font-size:0.9em}
.status{background:#eef;padding:0.6em;border-radius:4px;margin-top:1em;font-size:0.9em}
.diag{background:#f2f7f2;border:1px solid #cfe3cf;padding:0.6em;border-radius:4px;margin-top:1em;font-size:0.9em}
.bar{height:10px;background:#ddd;border-radius:5px;overflow:hidden;margin:0.4em 0}
.bar>div{height:100%;background:#2e7d32;width:0}
#headlines{list-style:decimal;padding-left:1.6em;margin:0.4em 0 0;max-height:40vh;overflow:auto}
#headlines li{margin:0.15em 0;font-size:0.85em}
.saved{color:#2e7d32;font-size:0.85em;margin-left:0.5em;opacity:0;transition:opacity 0.3s}
.saved.show{opacity:1}
small{color:#555}
</style>
</head><body>
<h2>The Poet</h2>

<div class="banner" id="banner">Setup mode is open. Configure below, then press Start.</div>
<div class="status" id="status">Loading status...</div>
<button id="startBtn" onclick="setRunning(true)">Start</button>
<button id="stopBtn" onclick="setRunning(false)">Stop</button>
<button id="testBtn" onclick="testFetch()">Test fetch</button>
<button id="clearBtn" onclick="clearHeadlines()">Clear headlines</button>

<div class="diag">
  <b>Storage / data diagnostics</b>
  <div id="diagText">Press "Test fetch" to pull the feed now and see how it fills up.</div>
  <div class="bar"><div id="cacheBar"></div></div>
  <div class="bar"><div id="heapBar" style="background:#1565c0"></div></div>
  <ol id="headlines"></ol>
</div>

<h3>Settings <span class="saved" id="saved">Saved</span></h3>
<button id="saveBtn" onclick="saveAll()">Save settings</button>

<label>WiFi SSID</label>
<input id="wifiSsid" data-key="wifiSsid" maxlength="32">

<label>WiFi Password</label>
<input id="wifiPass" data-key="wifiPass" type="password" maxlength="64">

<label>RSS/Atom feed URL</label>
<input id="feedUrl" data-key="feedUrl" maxlength="159">

<label>Feed URL 2 (optional &mdash; combined for more headlines)</label>
<input id="feedUrl2" data-key="feedUrl2" maxlength="159">

<label>Feed URL 3 (optional)</label>
<input id="feedUrl3" data-key="feedUrl3" maxlength="159">

<label>Backlight (0-100)</label>
<div class="row"><input id="backlight" data-key="backlight" type="range" min="0" max="100"><span id="backlightVal"></span></div>

<label>Contrast (0-127)</label>
<div class="row"><input id="contrast" data-key="contrast" type="range" min="0" max="127"><span id="contrastVal"></span></div>

<label>Seconds per screen ("page")</label>
<input id="displaySeconds" data-key="displaySeconds" type="number" min="2" max="60">

<label>Max headline length (long ones are split into pages)</label>
<input id="charLimit" data-key="charLimit" type="number" min="20" max="240">

<label>Max headlines to cache per fetch (stored on flash)</label>
<input id="maxHeadlines" data-key="maxHeadlines" type="number" min="5" max="300">

<label>Refresh interval (minutes) &mdash; how often to fetch new headlines</label>
<input id="refreshMinutes" data-key="refreshMinutes" type="number" min="1">

<p><small>To save power the WiFi turns off when setup closes and only wakes
briefly every "Refresh interval" minutes to fetch new headlines. Press the
RESET button on the device to open setup again.</small></p>

<script>
let saveTimer = null;

function escapeHtml(s) {
  var d = document.createElement('div');
  d.textContent = s;
  return d.innerHTML;
}

function fmtStatus(s) {
  var wifi = s.wifiConnected ? ('WiFi: connected (' + s.wifiIp + ')') : 'WiFi: not connected';
  var running = s.running ? 'Running' : 'Stopped';
  var headline = s.headline ? escapeHtml(s.headline) : '(none yet)';
  var out = wifi + ' | ' + running + '<br>Headline: ' + headline;
  if (s.lastError) {
    out += '<br><span style="color:#b71c1c">Last fetch failed: ' + escapeHtml(s.lastError) + '</span>';
  }
  if (typeof s.freeHeap === 'number') {
    out += '<br><small>Free memory: ' + s.freeHeap + ' bytes</small>';
  }
  return out;
}

function applyStatusToForm(s) {
  ['wifiSsid','wifiPass','feedUrl','feedUrl2','feedUrl3','displaySeconds','charLimit','maxHeadlines','refreshMinutes'].forEach(function(key) {
    var el = document.getElementById(key);
    if (el !== document.activeElement) el.value = s[key];
  });
  var bl = document.getElementById('backlight');
  var ct = document.getElementById('contrast');
  if (bl !== document.activeElement) bl.value = s.backlight;
  if (ct !== document.activeElement) ct.value = s.contrast;
  document.getElementById('backlightVal').textContent = s.backlight;
  document.getElementById('contrastVal').textContent = s.contrast;
  document.getElementById('startBtn').disabled = s.running;
  document.getElementById('stopBtn').disabled = !s.running;
  if (typeof s.setupSecondsLeft === 'number') {
    document.getElementById('banner').textContent =
      'Setup closes in ' + s.setupSecondsLeft + 's (resets when you change something). ' +
      'Configure, Test fetch, then Start.';
  }
  document.getElementById('status').innerHTML = fmtStatus(s);
  applyDiag(s);
  // A successful status poll means the device isn't mid-fetch: re-enable Test.
  if (!testPending) document.getElementById('testBtn').disabled = false;
}

var totalHeap = 0;
var lastSeq = -1;
var testPending = false;

function applyDiag(s) {
  var cap = Number(s.maxHeadlines) || 40;
  var have = Number(s.headlineCount) || 0;
  var bytes = Number(s.bytesDownloaded) || 0;
  var heap = Number(s.freeHeap) || 0;
  if (heap > totalHeap) totalHeap = heap; // best estimate of "full" for the bar

  document.getElementById('cacheBar').style.width = Math.min(100, cap ? have / cap * 100 : 0) + '%';
  document.getElementById('heapBar').style.width = (totalHeap ? (heap / totalHeap * 100) : 0) + '%';
  document.getElementById('diagText').innerHTML =
    'Headlines cached: <b>' + have + '</b> / ' + cap +
    ' &middot; Data read last fetch: <b>' + bytes + '</b> bytes' +
    ' &middot; Free memory: <b>' + heap + '</b> bytes';

  // fetchSeq increments each time a fetch completes (success or failure), so
  // this fires exactly once per completed fetch: reload the list and free the
  // Test button.
  var seq = Number(s.fetchSeq) || 0;
  if (lastSeq !== -1 && seq !== lastSeq) {
    testPending = false;
    loadHeadlines();
  }
  lastSeq = seq;
}

function loadHeadlines() {
  fetch('/api/headlines').then(function(r) { return r.json(); }).then(function(list) {
    var ol = document.getElementById('headlines');
    ol.innerHTML = '';
    list.forEach(function(h) {
      var li = document.createElement('li');
      li.textContent = h;
      ol.appendChild(li);
    });
  }).catch(function() {});
}

function clearHeadlines() {
  fetch('/api/clear', {method: 'POST'})
    .then(function(r) { return r.json(); }).then(function(s) {
      applyStatusToForm(s);
      loadHeadlines();
    });
}

function testFetch() {
  var btn = document.getElementById('testBtn');
  btn.disabled = true;
  testPending = true;
  document.getElementById('diagText').textContent =
    'Testing... connecting WiFi and reading the feed (up to ~30s). The device pauses while it fetches.';
  fetch('/api/test', {method: 'POST'})
    .then(function(r) { return r.json(); }).then(applyStatusToForm)
    .catch(function() {});
}

function refreshStatus() {
  fetch('/api/status').then(function(r) { return r.json(); }).then(applyStatusToForm)
    .catch(function() { document.getElementById('status').textContent = 'Cannot reach device (setup may have closed)'; });
}

function showSaved() {
  var el = document.getElementById('saved');
  el.classList.add('show');
  clearTimeout(el._t);
  el._t = setTimeout(function() { el.classList.remove('show'); }, 1200);
}

function saveField(key, value) {
  var body = {};
  body[key] = value;
  fetch('/api/save', {
    method: 'POST',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify(body)
  }).then(function(r) { return r.json(); }).then(function(s) {
    applyStatusToForm(s);
    showSaved();
  });
}

function setRunning(run) {
  fetch(run ? '/api/start' : '/api/stop', {method: 'POST'})
    .then(function(r) { return r.json(); }).then(applyStatusToForm);
}

// Saves every field at once (handy for fields still focused, or if you'd
// rather not rely on the per-field auto-save).
function saveAll() {
  var body = {};
  document.querySelectorAll('[data-key]').forEach(function(el) {
    var v = el.value;
    if (el.type === 'number' || el.type === 'range') v = Number(v);
    body[el.dataset.key] = v;
  });
  fetch('/api/save', {
    method: 'POST',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify(body)
  }).then(function(r) { return r.json(); }).then(function(s) {
    applyStatusToForm(s);
    showSaved();
  });
}

document.querySelectorAll('[data-key]').forEach(function(el) {
  var isLive = el.type === 'range';
  el.addEventListener(isLive ? 'input' : 'change', function() {
    if (isLive) document.getElementById(el.id + 'Val').textContent = el.value;
    clearTimeout(saveTimer);
    saveTimer = setTimeout(function() {
      var val = el.value;
      if (el.type === 'number' || el.type === 'range') val = Number(val);
      saveField(el.dataset.key, val);
    }, isLive ? 250 : 0);
  });
});

refreshStatus();
setInterval(refreshStatus, 2000);
</script>
</body></html>
)HTML";

// Seconds remaining in the setup window, published to the web UI. Negative
// means "not tracked" so the banner keeps its static text.
static int gSetupSecondsLeft = -1;

// Increments each time a fetch completes, so the web UI can detect exactly
// one "fetch finished" event (whether it found headlines or not).
static uint32_t gFetchSeq = 0;

static void buildStatusJson(JsonDocument &doc) {
  doc["running"] = gRunning;
  doc["wifiConnected"] = WiFi.status() == WL_CONNECTED;
  doc["wifiIp"] = WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString() : "";
  doc["headline"] = gHeadline;
  doc["lastError"] = gLastError;
  doc["freeHeap"] = ESP.getFreeHeap();
  doc["headlineCount"] = gHeadlineCount;
  doc["bytesDownloaded"] = gBytesDownloaded;
  doc["fetchSeq"] = gFetchSeq;
  if (gSetupSecondsLeft >= 0) doc["setupSecondsLeft"] = gSetupSecondsLeft;
  doc["wifiSsid"] = gSettings->wifiSsid;
  doc["wifiPass"] = gSettings->wifiPass;
  doc["feedUrl"] = gSettings->feedUrl;
  doc["feedUrl2"] = gSettings->feedUrl2;
  doc["feedUrl3"] = gSettings->feedUrl3;
  doc["backlight"] = gSettings->backlight;
  doc["contrast"] = gSettings->contrast;
  doc["displaySeconds"] = gSettings->displaySeconds;
  doc["charLimit"] = gSettings->charLimit;
  doc["maxHeadlines"] = gSettings->maxHeadlines;
  doc["refreshMinutes"] = gSettings->refreshMinutes;
}

static void sendStatus() {
  JsonDocument doc;
  buildStatusJson(doc);
  String out;
  serializeJson(doc, out);
  server.send(200, "application/json", out);
}

// Browser copy/paste (especially on mobile) very commonly leaves a leading
// or trailing space/newline on a pasted URL, which makes the HTTP client's
// URL parser fail outright ("Could not open connection") on every fetch.
// Trim before storing so that class of failure can't happen.
static void strlcpyTrimmed(char *dst, const char *src, size_t dstSize) {
  String s(src);
  s.trim();
  strlcpy(dst, s.c_str(), dstSize);
}

static void handleSave() {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (!err) {
    if (!doc["wifiSsid"].isNull()) {
      strlcpyTrimmed(gSettings->wifiSsid, doc["wifiSsid"].as<const char *>(), sizeof(gSettings->wifiSsid));
    }
    if (!doc["wifiPass"].isNull()) {
      strlcpy(gSettings->wifiPass, doc["wifiPass"].as<const char *>(), sizeof(gSettings->wifiPass));
    }
    if (!doc["feedUrl"].isNull()) {
      strlcpyTrimmed(gSettings->feedUrl, doc["feedUrl"].as<const char *>(), sizeof(gSettings->feedUrl));
    }
    if (!doc["feedUrl2"].isNull()) {
      strlcpyTrimmed(gSettings->feedUrl2, doc["feedUrl2"].as<const char *>(), sizeof(gSettings->feedUrl2));
    }
    if (!doc["feedUrl3"].isNull()) {
      strlcpyTrimmed(gSettings->feedUrl3, doc["feedUrl3"].as<const char *>(), sizeof(gSettings->feedUrl3));
    }
    if (!doc["backlight"].isNull()) {
      gSettings->backlight = (uint8_t)constrain((int)doc["backlight"], 0, 100);
    }
    if (!doc["contrast"].isNull()) {
      gSettings->contrast = (uint8_t)constrain((int)doc["contrast"], 0, 127);
    }
    if (!doc["displaySeconds"].isNull()) {
      gSettings->displaySeconds = (uint16_t)constrain((int)doc["displaySeconds"], 2, 60);
    }
    if (!doc["charLimit"].isNull()) {
      gSettings->charLimit = (uint8_t)constrain((int)doc["charLimit"], 20, 240);
    }
    if (!doc["maxHeadlines"].isNull()) {
      gSettings->maxHeadlines = (uint16_t)constrain((int)doc["maxHeadlines"], 5, 300);
    }
    if (!doc["refreshMinutes"].isNull()) {
      long v = doc["refreshMinutes"].as<long>(); // no upper cap; just keep it >= 1
      if (v < 1) v = 1;
      gSettings->refreshMinutes = (uint32_t)v;
    }

    saveSettings(*gSettings);
    if (gOnSettingsChanged) gOnSettingsChanged();
  }
  gActivityPing = true; // keep the setup window open while the user is tuning
  sendStatus();
}

static void handleTest() {
  gTestRequested = true;
  gActivityPing = true;
  sendStatus();
}

static String jsonEscape(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') o += '\\';
    o += c;
  }
  return o;
}

// Streams the cached headlines from flash as a JSON array using chunked
// transfer, so we never build a large document in RAM.
static void handleClear() {
  gClearRequested = true;
  gActivityPing = true;
  sendStatus();
}

static void handleHeadlines() {
  static const size_t kListLimit = 150; // cap the UI list; the device may hold more

  server.setContentLength(CONTENT_LENGTH_UNKNOWN);
  server.send(200, "application/json", "[");

  File f = hsOpenForRead();
  String buf;
  bool first = true;
  size_t n = 0;
  if (f) {
    while (f.available() && n < kListLimit) {
      String line = f.readStringUntil('\n');
      line.trim();
      if (line.length() == 0) continue;
      if (!first) buf += ",";
      buf += "\"" + jsonEscape(line) + "\"";
      first = false;
      n++;
      if (buf.length() > 400) {
        server.sendContent(buf);
        buf = "";
      }
    }
    f.close();
  }
  buf += "]";
  server.sendContent(buf);
  server.sendContent(""); // terminate the chunked response
}

static void handleStart() {
  gRunning = true;
  gStartSignal = true; // tells main() to close the setup window early
  gSettings->running = true;
  saveSettings(*gSettings);
  sendStatus();
}

static void handleStop() {
  gRunning = false;
  gSettings->running = false;
  saveSettings(*gSettings);
  sendStatus();
}

void startWebServer(Settings &settings, std::function<void()> onSettingsChanged) {
  gSettings = &settings;
  gOnSettingsChanged = onSettingsChanged;
  gRunning = settings.running; // resume automatically if it was running before the reset

  WiFi.softAP(kApSsid, kApPassword);

  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", kPage); });
  server.on("/api/status", HTTP_GET, sendStatus);
  server.on("/api/save", HTTP_POST, handleSave);
  server.on("/api/start", HTTP_POST, handleStart);
  server.on("/api/stop", HTTP_POST, handleStop);
  server.on("/api/test", HTTP_POST, handleTest);
  server.on("/api/clear", HTTP_POST, handleClear);
  server.on("/api/headlines", HTTP_GET, handleHeadlines);

  server.begin();
}

void handleWebServer() {
  server.handleClient();
}

void stopWebServer() {
  server.stop();
  WiFi.softAPdisconnect(true);
}

bool isRunningFromWeb() {
  return gRunning;
}

bool takeStartSignal() {
  bool s = gStartSignal;
  gStartSignal = false;
  return s;
}

bool takeTestFetchRequest() {
  bool s = gTestRequested;
  gTestRequested = false;
  return s;
}

bool takeClearRequest() {
  bool s = gClearRequested;
  gClearRequested = false;
  return s;
}

bool takeActivityPing() {
  bool s = gActivityPing;
  gActivityPing = false;
  return s;
}

void setFetchStatsForWeb(size_t headlineCount, size_t bytesDownloaded) {
  gHeadlineCount = headlineCount;
  gBytesDownloaded = bytesDownloaded;
  gFetchSeq++;
}

void setCurrentHeadlineForWeb(const String &headline) {
  gHeadline = headline;
}

void setLastFetchResultForWeb(bool ok, const String &error) {
  gLastError = ok ? "" : error;
}

void setSetupSecondsLeftForWeb(int secondsLeft) {
  gSetupSecondsLeft = secondsLeft;
}
