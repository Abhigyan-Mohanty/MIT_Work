#include "headline_store.h"

#include <LittleFS.h>

static const char *kPath = "/headlines.txt";
static const char *kTmpPath = "/headlines.tmp";

// Byte offset of each headline's line, so hsGet() is an O(1) seek instead of
// an O(n) scan. Sized to the firmware's headline cap; any beyond it fall back
// to a scan (shouldn't happen in practice).
static const size_t kMaxIndexed = 300;
static uint32_t gOffsets[kMaxIndexed];
static size_t gIndexed = 0;

static File gWriteFile;
static size_t gWriteCount = 0;
static size_t gCount = 0;

// Scans the committed file to (re)build the line-offset index and count.
static void rebuildIndex() {
  gCount = 0;
  gIndexed = 0;

  File f = LittleFS.open(kPath, "r");
  if (!f) return;

  size_t i = 0;
  while (f.available()) {
    uint32_t pos = f.position();
    f.readStringUntil('\n'); // consume the line, tracking where it started
    if (i < kMaxIndexed) gOffsets[i] = pos;
    i++;
  }
  f.close();

  gCount = i;
  gIndexed = i < kMaxIndexed ? i : kMaxIndexed;
}

void hsInit() {
  if (!LittleFS.begin()) return;
  rebuildIndex(); // pick up any headlines persisted from a previous session
}

bool hsBeginWrite() {
  if (!LittleFS.begin()) return false;
  gWriteFile = LittleFS.open(kTmpPath, "w");
  gWriteCount = 0;
  return (bool)gWriteFile;
}

void hsWrite(const String &line) {
  if (!gWriteFile) return;
  // Headlines are sanitized to single-line printable ASCII upstream, so a
  // newline is a safe record separator.
  gWriteFile.print(line);
  gWriteFile.print('\n');
  gWriteCount++;
}

size_t hsFinish() {
  if (gWriteFile) {
    gWriteFile.close();
  }

  if (gWriteCount > 0) {
    LittleFS.remove(kPath);
    LittleFS.rename(kTmpPath, kPath);
    rebuildIndex(); // refresh count + offsets for the new batch
  } else {
    LittleFS.remove(kTmpPath); // nothing fetched; keep the previous batch
  }
  return gCount;
}

void hsClear() {
  if (!LittleFS.begin()) return;
  LittleFS.remove(kPath);
  LittleFS.remove(kTmpPath);
  gCount = 0;
  gIndexed = 0;
}

size_t hsCount() {
  return gCount;
}

bool hsGet(size_t index, String &out) {
  if (index >= gCount) return false;
  File f = LittleFS.open(kPath, "r");
  if (!f) return false;

  bool found = false;
  if (index < gIndexed && f.seek(gOffsets[index], SeekSet)) {
    String line = f.readStringUntil('\n');
    line.trim();
    out = line;
    found = true;
  } else {
    // Fallback: sequential scan (only for indices past the indexed range).
    f.seek(0, SeekSet);
    size_t i = 0;
    while (f.available()) {
      String line = f.readStringUntil('\n');
      if (i == index) {
        line.trim();
        out = line;
        found = true;
        break;
      }
      i++;
    }
  }

  f.close();
  return found;
}

File hsOpenForRead() {
  if (!LittleFS.begin()) return File();
  return LittleFS.open(kPath, "r");
}
