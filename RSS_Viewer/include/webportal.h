#pragma once

#include <Arduino.h>
#include <functional>

#include "config.h"

// Brings up the "ThePoet-Setup" AP and a web server for a one-time setup
// window after each reset. The user configures WiFi/feed/display settings
// and presses Start here; once the window closes the radio is powered down
// and headlines run from a RAM cache (see main.cpp). `onSettingsChanged`
// fires whenever settings are saved so the caller can re-apply them live.
void startWebServer(Settings &settings, std::function<void()> onSettingsChanged);

// Services pending HTTP requests. Call while the setup window is open.
void handleWebServer();

// Tears down the AP and web server when the setup window ends.
void stopWebServer();

// True when the user wants headlines running (persisted across resets, and
// toggled by Start/Stop during the setup window).
bool isRunningFromWeb();

// Returns true (and clears the flag) if the user pressed Start during this
// session, so the caller can close the setup window early and begin.
bool takeStartSignal();

// Returns true (and clears the flag) if the user pressed "Test fetch" in the
// setup UI, so the caller can run a live fetch and report the results.
bool takeTestFetchRequest();

// Returns true (and clears the flag) if the user pressed "Clear headlines",
// so the caller can wipe the flash cache and reset its state.
bool takeClearRequest();

// Returns true (and clears the flag) if the user interacted with the setup
// page (saved a field or ran a test) since the last call, so the caller can
// extend the setup window while the user is actively configuring.
bool takeActivityPing();

// Publishes the outcome of the most recent fetch for the live diagnostics
// panel: how many headlines are cached and how many body bytes were read.
void setFetchStatsForWeb(size_t headlineCount, size_t bytesDownloaded);

// Lets the web UI report the headline currently shown on the display.
void setCurrentHeadlineForWeb(const String &headline);

// Reports the outcome of the most recent fetch attempt. `error` should be
// empty on success; the web UI shows it otherwise so failures aren't silent.
void setLastFetchResultForWeb(bool ok, const String &error);

// Feeds the setup-window countdown (seconds) into the status JSON. Pass a
// negative value to hide it.
void setSetupSecondsLeftForWeb(int secondsLeft);
