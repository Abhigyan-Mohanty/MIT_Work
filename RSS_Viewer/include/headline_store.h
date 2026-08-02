#pragma once

#include <Arduino.h>
#include <FS.h>

// A headline cache backed by the ESP8266's SPI flash (LittleFS) instead of
// RAM, so it can hold far more headlines than the ~80KB of RAM allows. Each
// headline is one line in a file; reads stream a single line at a time, so the
// per-headline RAM cost is ~zero. A new batch is written to a temp file and
// swapped in atomically, so a failed fetch keeps the previous headlines.

// Mounts the filesystem and loads any headlines persisted from a previous
// session (so a reboot with a failed fetch still shows the last batch). Call
// once at startup.
void hsInit();

// Opens the store to receive a fresh batch (into a temp file). Returns false
// if the filesystem or file can't be opened.
bool hsBeginWrite();

// Appends one headline to the batch in progress.
void hsWrite(const String &line);

// Commits the batch: if any headlines were written they replace the previous
// set; otherwise the previous set is kept. Returns the committed count.
size_t hsFinish();

// Deletes all stored headlines (and any temp file) and resets the count.
void hsClear();

// Number of headlines currently stored.
size_t hsCount();

// Reads the headline at `index` into `out`. Returns false if out of range.
bool hsGet(size_t index, String &out);

// Opens the store file for sequential reading (one headline per line). The
// caller must close the returned File. Returns an invalid File if none exists.
File hsOpenForRead();
