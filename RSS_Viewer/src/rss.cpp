#include "rss.h"

#include <ESP8266HTTPClient.h>
#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>

// The feed is streamed through a small sliding window rather than buffered
// whole, so we can scan a feed of any size while holding only a few KB at a
// time. These bound that window (a single <title> is tiny; the cap only
// guards against pathological feeds with no titles).
static const size_t kMaxWindowBytes = 4096;
static const size_t kWindowKeepTail = 16;
static const unsigned long kDownloadTimeoutMs = 20000; // per feed; fetch runs only every 15 min
// Stop collecting more headlines if free heap drops this low, so a large
// "Max headlines" x "Max headline length" combination can't exhaust RAM.
static const size_t kMinFreeHeapBytes = 12000;

// Nokia 5110's built-in font is ASCII-only; strip anything else and
// collapse whitespace/newlines so the headline lays out cleanly.
static String sanitizeForDisplay(const String &in, uint8_t charLimit) {
  String out;
  out.reserve(in.length());
  bool lastWasSpace = false;
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '\r') continue;
    if (c == '\n' || c == '\t') c = ' ';
    if ((uint8_t)c < 0x20 || (uint8_t)c > 0x7E) continue; // drop non-printable/non-ASCII
    if (c == ' ') {
      if (lastWasSpace) continue;
      lastWasSpace = true;
    } else {
      lastWasSpace = false;
    }
    out += c;
  }
  out.trim();

  if (out.length() > charLimit) {
    uint8_t cut = charLimit > 3 ? charLimit - 3 : charLimit;
    out = out.substring(0, cut) + "...";
  }
  return out;
}

static String decodeEntities(String s) {
  s.replace("&amp;", "&");
  s.replace("&lt;", "<");
  s.replace("&gt;", ">");
  s.replace("&quot;", "\"");
  s.replace("&apos;", "'");
  s.replace("&#39;", "'");
  return s;
}

static String stripCData(String s) {
  s.trim();
  if (s.startsWith("<![CDATA[") && s.endsWith("]]>")) {
    s = s.substring(9, s.length() - 3);
  }
  return s;
}

// Pulls scheme/host/port out of a URL for the TLS max-fragment-length probe.
static void parseUrl(const String &url, String &host, uint16_t &port, bool &isHttps) {
  int schemeEnd = url.indexOf("://");
  isHttps = url.startsWith("https://");
  port = isHttps ? 443 : 80;
  int hostStart = schemeEnd >= 0 ? schemeEnd + 3 : 0;
  int hostEnd = url.length();
  int slash = url.indexOf('/', hostStart);
  if (slash >= 0) hostEnd = slash;
  int colon = url.indexOf(':', hostStart);
  if (colon >= 0 && colon < hostEnd) {
    port = (uint16_t)url.substring(colon + 1, hostEnd).toInt();
    hostEnd = colon;
  }
  host = url.substring(hostStart, hostEnd);
}

// Consumes as many complete <title> values as possible from the front of
// `window`, emitting each sanitized headline to `sink` and erasing consumed
// bytes so memory stays bounded no matter how large the feed is.
// `itemsStarted` tracks whether we've reached the first <item>/<entry>, so
// the channel/feed-level <title> is skipped.
static void drainTitles(String &window, bool &itemsStarted, const Settings &settings,
                        const std::function<void(const String &)> &sink, size_t &count, size_t maxTitles) {
  while (count < maxTitles) {
    if (!itemsStarted) {
      int it = window.indexOf("<item");
      int en = window.indexOf("<entry");
      int first = it;
      if (en >= 0 && (first < 0 || en < first)) first = en;
      if (first < 0) {
        if (window.length() > kWindowKeepTail) {
          window.remove(0, window.length() - kWindowKeepTail);
        }
        return;
      }
      window.remove(0, first);
      itemsStarted = true;
    }

    int titleStart = window.indexOf("<title");
    if (titleStart < 0) {
      if (window.length() > kWindowKeepTail) {
        window.remove(0, window.length() - kWindowKeepTail);
      }
      return;
    }
    int tagEnd = window.indexOf('>', titleStart);
    if (tagEnd < 0) return;                     // wait for rest of opening tag
    int close = window.indexOf("</title>", tagEnd);
    if (close < 0) return;                       // wait for closing tag

    String title = decodeEntities(stripCData(window.substring(tagEnd + 1, close)));
    title.trim();
    String cleaned = sanitizeForDisplay(title, settings.charLimit);
    if (cleaned.length() > 0) {
      sink(cleaned);
      count++;
    }

    window.remove(0, close + 8); // 8 = strlen("</title>")
  }
}

// Issues one GET (no automatic redirect-following) against `url`. On a 3xx
// with a Location header, fills `outRedirectTo` and returns true with
// isRedirect=true; on 200, leaves the connection open in `https` for the
// caller to stream the body from. Each call gets its own MFLN probe against
// the URL's actual host, so a redirect to a different host is never handled
// with a TLS buffer size negotiated for the wrong server (a mismatch that can
// silently break the handshake on the redirect target).
static int fetchOneHop(const String &url, HTTPClient &https, BearSSL::WiFiClientSecure &secureClient,
                       WiFiClient &plainClient, String &outRedirectTo, String &outError) {
  String host;
  uint16_t port;
  bool isHttps;
  parseUrl(url, host, port, isHttps);

  if (host.length() == 0) {
    outError = "Invalid feed URL: \"" + url + "\"";
    return -1;
  }

  bool began;
  if (isHttps) {
    // Probe with a throwaway client, fully separate from the one that will
    // carry the real request/response. Reusing a single BearSSL client for
    // both the probe and the subsequent connection has been an intermittent
    // source of "could not open connection" on the ESP8266 core, so this
    // keeps the probe's connection lifecycle from ever touching the real one.
    bool smallFragmentOk;
    {
      BearSSL::WiFiClientSecure probeClient;
      probeClient.setInsecure();
      smallFragmentOk = probeClient.probeMaxFragmentLength(host, port, 512);
      probeClient.stop();
    }

    secureClient.setInsecure(); // ESP8266 lacks a practical cert store for arbitrary feed hosts
    // Negotiate a small TLS record where supported so we can shrink BearSSL's
    // ~16KB default RX/TX buffers; otherwise keep the default so servers that
    // send full-size records still complete the handshake. Probed fresh for
    // *this* host every hop.
    if (smallFragmentOk) {
      secureClient.setBufferSizes(512, 512);
    } else {
      secureClient.setBufferSizes(16384, 512); // full-size RX, small TX is always safe
    }
    began = https.begin(secureClient, url);
  } else {
    began = https.begin(plainClient, url);
  }
  if (!began) {
    outError = "Could not open connection to " + host;
    return -1;
  }

  https.useHTTP10(true); // HTTP/1.0 => no chunked framing, so the raw stream is clean body
  https.setUserAgent("ThePoet/1.0 (ESP8266)");
  // Some feed hosts content-negotiate and only serve XML when asked for it;
  // without this they may return HTML or a 404.
  https.addHeader("Accept", "application/rss+xml, application/atom+xml, application/xml;q=0.9, */*;q=0.8");
  static const char *kHeadersToCollect[] = {"Location"};
  https.collectHeaders(kHeadersToCollect, 1);

  int code = https.GET();
  if (code >= 300 && code < 400) {
    outRedirectTo = https.header("Location");
    https.end();
    if (outRedirectTo.length() == 0) {
      outError = "HTTP " + String(code) + " with no Location header";
      return -1;
    }
    return code;
  }
  if (code != HTTP_CODE_OK) {
    outError = code > 0 ? ("HTTP " + String(code)) : ("Request failed (" + String(code) + ")");
    https.end();
    return -1;
  }
  return code;
}

// Fetches headlines from a single feed URL, emitting each to `sink` and
// advancing `count` (shared across feeds) up to maxTitles, adding to
// outBytesRead. Returns false with outError set on connection/HTTP failure.
static bool fetchFromUrl(const String &url, const Settings &settings,
                         const std::function<void(const String &)> &sink,
                         size_t &count, size_t maxTitles, String &outError, size_t &outBytesRead) {
  HTTPClient https;
  BearSSL::WiFiClientSecure secureClient;
  WiFiClient plainClient;

  String currentUrl = url;
  static const int kMaxRedirects = 5;
  int code = -1;
  for (int hop = 0; hop <= kMaxRedirects; hop++) {
    String redirectTo;
    code = fetchOneHop(currentUrl, https, secureClient, plainClient, redirectTo, outError);
    if (code < 0) return false;
    if (code < 300 || code >= 400) break; // landed on a real response

    if (hop == kMaxRedirects) {
      outError = "Too many redirects";
      return false;
    }
    // Location may be relative (path-only); resolve against the current host.
    if (redirectTo.startsWith("/")) {
      int schemeEnd = currentUrl.indexOf("://");
      int hostEnd = currentUrl.indexOf('/', schemeEnd >= 0 ? schemeEnd + 3 : 0);
      currentUrl = (hostEnd >= 0 ? currentUrl.substring(0, hostEnd) : currentUrl) + redirectTo;
    } else {
      currentUrl = redirectTo;
    }
  }

  WiFiClient *stream = https.getStreamPtr();
  String window;
  window.reserve(kMaxWindowBytes + 64);
  bool itemsStarted = false;
  size_t totalRead = 0;
  char chunk[512];

  unsigned long start = millis();
  while (count < maxTitles && (millis() - start) < kDownloadTimeoutMs) {
    if (ESP.getFreeHeap() < kMinFreeHeapBytes) break; // headroom guard
    int avail = stream->available();
    if (avail > 0) {
      int want = avail < (int)sizeof(chunk) ? avail : (int)sizeof(chunk);
      int got = stream->readBytes(chunk, want);
      window.concat(chunk, got);
      totalRead += (size_t)got;
      drainTitles(window, itemsStarted, settings, sink, count, maxTitles);
      if (window.length() > kMaxWindowBytes) {
        window.remove(0, window.length() - kWindowKeepTail);
      }
    } else if (!https.connected()) {
      break;
    } else {
      delay(1);
    }
  }
  drainTitles(window, itemsStarted, settings, sink, count, maxTitles);
  https.end();

  outBytesRead += totalRead;
  if (totalRead == 0) {
    outError = "Empty response";
    return false;
  }
  outError = "";
  return true;
}

size_t fetchHeadlines(const Settings &settings, size_t maxTitles, String &outError,
                      size_t &outBytesRead, const std::function<void(const String &)> &sink) {
  outBytesRead = 0;
  if (WiFi.status() != WL_CONNECTED) {
    outError = "No WiFi connection";
    return 0;
  }
  if (maxTitles == 0) {
    outError = "maxTitles is 0";
    return 0;
  }

  const char *feeds[3] = {settings.feedUrl, settings.feedUrl2, settings.feedUrl3};
  size_t count = 0;
  bool anyFeed = false;
  String lastError;

  // Pull from each configured feed in turn, combining into one cache until it
  // is full or the feeds run out. Each feed uses its own connection, so memory
  // stays bounded regardless of how many feeds are set.
  for (int i = 0; i < 3 && count < maxTitles; i++) {
    if (feeds[i][0] == '\0') continue;
    anyFeed = true;
    String err;
    if (!fetchFromUrl(String(feeds[i]), settings, sink, count, maxTitles, err, outBytesRead)) {
      lastError = err; // remember, but keep trying the other feeds
    }
  }

  if (!anyFeed) {
    outError = "No feed URL set";
    return 0;
  }
  if (count == 0) {
    outError = lastError.length() > 0 ? lastError : "No headlines found in feed";
    return 0;
  }
  outError = "";
  return count;
}
