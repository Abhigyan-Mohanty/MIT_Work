#pragma once

#include <Arduino.h>
#include <functional>

#include "config.h"

// Fetches up to `maxTitles` headlines from the configured feed(s) in one pass,
// invoking `sink` once per headline (already sanitized and truncated to
// settings.charLimit). The sink decides where they go — e.g. a flash file —
// so nothing accumulates in RAM. Returns the number emitted; 0 on failure with
// a short reason in `outError`. `outBytesRead` receives the total body bytes
// streamed. WiFi must already be connected.
size_t fetchHeadlines(const Settings &settings, size_t maxTitles, String &outError,
                      size_t &outBytesRead, const std::function<void(const String &)> &sink);
