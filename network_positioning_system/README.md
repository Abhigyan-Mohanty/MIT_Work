# WiFi RSSI Indoor Locator

Track indoor location from the **fingerprint of nearby WiFi signal strengths**.
An ESP8266 scans the WiFi around it; the laptop matches that scan against
fingerprints you've logged and names the place. A phone web UI drives the whole
thing remotely and shows the fingerprint space in 3D.

No GPS, no internet. It works purely from the *pattern* of access-point signal
strengths, which is stable and distinctive per room indoors.

```
                  USB serial  ─┐
   ESP8266 ────────────────────┼──▶  LAPTOP  ──── HTTP ────▶  PHONE
   + Nokia 5110 LCD            │    (all compute)            (UI only)
                  WiFi/TCP  ───┘     · fingerprint DB
        ▲                            · kNN estimator
        └───── location name ────────┘ · PCA projection
```

The laptop does **all** the computation. The phone is a thin client and the LCD
is a remote display — both just render what the laptop decides.

---

## 1. Wiring — Nokia 5110 (PCD8544) LCD

| LCD pin | NodeMCU | GPIO | Notes |
|---|---|---|---|
| RST    | D0  | 16 | reset |
| CE/CS  | D1  | 5  | chip select |
| DC     | D2  | 4  | data/command |
| CLK    | D5  | 14 | hardware SPI clock |
| DIN    | D7  | 13 | hardware SPI MOSI |
| BL/LED | D6  | 12 | backlight |
| VCC    | 3V3 | —  | **3.3 V only** |
| GND    | GND | —  | |

> **Backlight shares a pin with SPI.** `BL` sits on D6/GPIO12, which is also
> the ESP8266's hardware-SPI **MISO** line. `SPI.begin()` (called inside
> `display.begin()`) runs `pinMode(12, SPECIAL)` and hands the pin to the SPI
> peripheral — after which `digitalWrite()` on it does nothing at all. The
> PCD8544 is write-only, so the firmware claims GPIO12 back *after*
> `display.begin()`. Keep that ordering if you edit `setup()`.
>
> If the backlight is inverted, set `BL_ACTIVE_LOW = true` in
> [src/main.cpp](src/main.cpp).
> **Contrast** varies per panel — if the screen is blank or all-black, adjust
> `LCD_CONTRAST` (try 40–70).

## 2. Wireless setup (optional but recommended)

Copy [include/secrets.h.example](include/secrets.h.example) to
`include/secrets.h` and fill in the network **the laptop is on**:

```c
#define WIFI_SSID "your-network-name"
#define WIFI_PASS "your-password"
```

Typically that's the laptop's **Windows Mobile Hotspot** (Settings → Network →
Mobile hotspot), which the phone also joins — one network for all three devices.

`secrets.h` is git-ignored. Leave `WIFI_SSID` empty to stay USB-only; the
firmware builds and runs either way.

### How the ESP finds the laptop

Nothing is configured by hand — no IP addresses anywhere:

```
ESP  ── UDP broadcast "WIFILOC-DISCOVER" :45678 ──▶  (whole subnet)
ESP  ◀───────────── UDP reply ──────────────────── laptop
ESP  ──────── TCP connect :45679 ───────────────▶  laptop
ESP  ═══ scan JSON lines  /  LCD commands  ═════▶  laptop
```

The reply's **source address is the answer**. TCP (not UDP) carries the data so
a scan with many APs can't be lost to datagram size limits.

USB serial stays active in parallel the whole time, so it's always the fallback
if credentials are wrong.

## 3. Flash the ESP8266

```powershell
pio run --target upload
```

Libraries (Adafruit PCD8544 / GFX / BusIO) are declared in `platformio.ini` and
fetch on first build. Firmware: [src/main.cpp](src/main.cpp).

## 4. Set up the PC tool

Python 3.8+ and one dependency:

```powershell
cd pc_tool
pip install -r requirements.txt
```

> No system Python? PlatformIO ships one at
> `C:\Users\<you>\.platformio\penv\Scripts\python.exe`.

## 5. Run

**Phone UI (the main way):**

```powershell
python wifi_locator.py --serve --wireless      # ESP over WiFi
python wifi_locator.py --serve                 # ESP over USB
```

It prints the URLs to open on your phone:

```
  Web UI running. Open one of these on your phone:
     http://192.168.137.1:8080
```

**Terminal shell (alternative):**

```powershell
python wifi_locator.py               # USB, auto-detects the port
python wifi_locator.py --wireless    # WiFi
```

Only one program can own the COM port — close any serial monitor first, and
don't run two copies of the tool at once.

## 6. Use it

1. Walk to a spot with the ESP.
2. On the phone, type a name (`kitchen`) and tap **Capture samples**.
   The LCD shows `LOG kitchen 3/12`; hold still.
3. Repeat for every place you care about — at least two.
4. Tap **Start tracking** and walk around. The phone and the LCD both update.

## The 3D fingerprint space

With 12 access points in range, every scan is a point in **12-dimensional**
space — one axis per AP. That can't be drawn, so the laptop computes the 3
directions along which your fingerprints vary most (the top 3 principal
components) and projects onto those.

Reading the plot:
- **Each dot is one logged scan**, coloured by location.
- **Large ringed dots** are each location's centroid, labelled.
- **The white pulsing dot** is where the ESP is right now.
- **Tight, well-separated clusters** mean kNN will classify reliably.
  Overlapping clusters are exactly the rooms it will confuse — the plot shows
  you the problem before the accuracy numbers do.
- Drag to rotate, pinch/scroll to zoom. The wireframe cube is a fixed reference
  frame so the rotation stays legible.

PCA is implemented with power iteration + deflation in pure Python — no numpy.

## Phone UI reference

| Panel | What it does |
|---|---|
| Estimated location | live name, confidence bar, runners-up; start/stop tracking; one-shot estimate |
| Fingerprint space | the 3D view described above |
| Log this place | name + sample count, capture with progress, cancel |
| Live signal strengths | every visible AP with a dBm meter |
| Saved locations | sample counts, delete |
| ESP display | push text to the LCD, toggle backlight |

## Terminal shell reference

| Command | What it does |
|---|---|
| `ports` | list serial ports |
| `connect [PORT]` / `connect wireless` | pick a transport |
| `serve [PORT]` | start the phone web UI |
| `raw` | print one live scan |
| `log NAME [COUNT]` | capture COUNT scans (default 12), tag as NAME |
| `list` / `stats` | dataset overview |
| `predict [K]` / `track [K]` | estimate once / continuously |
| `delete NAME` | remove a location's samples |
| `msg TEXT` / `backlight on\|off` | drive the LCD |

## Protocols

**ESP → laptop**, one JSON line per scan:

```json
{"type":"scan","t":48213,"networks":[{"bssid":"AA:BB:CC:DD:EE:FF","rssi":-52,"ssid":"MyWiFi","ch":6}]}
```

**laptop → ESP**, one command per line:

| Line | Effect |
|---|---|
| `LOC\|<name>\|<0-100>` | show location + confidence bar |
| `MSG\|<line1>\|<line2>` | two-line status message |
| `BL\|<0\|1>` | backlight off / on |

Names are sanitised laptop-side (`\|`, newlines and non-ASCII stripped,
truncated to the LCD's 14-character width) so a stray character can't corrupt
the protocol.

**Web API**: `GET /api/state`, `GET /api/projection`, `POST /api/log`,
`/api/log/cancel`, `/api/track`, `/api/predict`, `/api/delete`, `/api/display`.

## How the estimate works

Each scan is a set of `{BSSID → RSSI}`. To compare a live scan against a stored
sample, take the Euclidean distance over every AP seen in either scan; an AP
missing from one side counts as `-100 dBm` ("not heard"). kNN picks the `k`
closest stored samples and lets them vote, weighted by closeness; the winner's
share of the vote is the confidence.

It's a *lazy* model — adding a location is just logging samples, no retraining.

## Data & durability

Fingerprints cost a walk through the building to collect, so they are treated
as the one thing that must never be lost.

| File | What it is |
|---|---|
| `pc_tool/fingerprints.jsonl` | **the master record** — one labelled sample per line |
| `pc_tool/backups/` | timestamped snapshots, taken automatically before any destructive change |
| `pc_tool/scans_raw.jsonl` | every scan received, tagged or not (rotates at 20 MB, keeps 3) |

```json
{"v":1,"location":"kitchen","ts":"2026-07-25T14:03:11","source":"network","readings":{"AA:BB:CC:DD:EE:FF":-52}}
```

What protects the data:

- **Immediate durability.** Each sample is appended, flushed and `fsync`'d
  before the call returns — a crash or unplugged laptop can't lose it.
- **Atomic rewrites.** `delete` writes a temp file, fsyncs, then `os.replace`s
  it in. The old file is never truncated in place, so an interrupted delete
  leaves the original intact.
- **Automatic snapshots.** Every destructive change copies the database into
  `backups/` first, so a wrong `delete` is always recoverable.
- **Nothing is silently dropped.** Unreadable lines are reported and *left on
  disk* rather than discarded, so a partial write can be repaired by hand.
- **Schema versioning.** Records carry `"v"`, so a future format change can
  migrate old files instead of guessing.
- **Raw archive.** Every scan is kept, so a different labelling or feature
  scheme can be re-derived later without re-walking the building. Disable with
  `--no-raw-log`.

### Getting the data out

| How | What you get |
|---|---|
| **Phone → "Your data" card** | download CSV or JSONL straight to the phone |
| `GET /api/export.csv` | wide table: one row per sample, one column per AP |
| `GET /api/export.jsonl` | the tool's own format |
| shell `export [PATH]` | writes the CSV locally |
| shell `backup` | manual snapshot into `backups/` |

The CSV is the standard fingerprint-dataset shape, so the data stays usable in
Excel, pandas or scikit-learn even if this tool is never run again.

Everything here is git-ignored: BSSIDs map your physical space. Durability
comes from `backups/`, not from version control.

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `Access is denied` on COM port | another program owns it — close the serial monitor or the other tool instance |
| Phone can't reach the laptop | allow Python through Windows Firewall on **private** networks; confirm both are on the same hotspot |
| LCD blank / all black | adjust `LCD_CONTRAST` |
| Backlight never responds | the pin must be claimed *after* `display.begin()` — see note below |
| Backlight inverted (on when it should be off) | set `BL_ACTIVE_LOW = true` in [src/main.cpp](src/main.cpp) |
| ESP never connects wirelessly | check `include/secrets.h`; watch the LCD header — `U` = USB only, `.` = WiFi joined but no laptop found, `W` = wireless link up |
| Estimates flicker between rooms | log more samples, or those rooms genuinely overlap — check the 3D view |

## Performance

**Scan rate (ESP).** A full sweep dwells on all 14 channels at the SDK's
~120 ms each, so it costs ~2 s even though most channels are empty. Access
points don't move, so after one full sweep the firmware remembers which
channels are actually occupied and visits only those — typically 2–4 of 14.
A full sweep still runs every 12th scan, and immediately whenever a targeted
scan comes back empty, so new APs are never missed for long. Tune with
`FULL_SCAN_EVERY` in [src/main.cpp](src/main.cpp).

This is safe for fingerprinting because the channel set is stable and APs
missing from a scan are already handled as `-100 dBm`.

**kNN (laptop).** Samples are kept as dense RSSI rows aligned to a shared BSSID
index, rebuilt only when the database changes. Distance then uses `math.dist`
(C-implemented) instead of rebuilding a set union per candidate, and only the
`k` smallest are selected rather than sorting everything. Measured **8.4x
faster** (1.56 → 0.18 ms/query over 300 samples × 40 APs) with numerically
identical results.

APs present in a live scan but absent from the database add a constant to every
distance, so they cannot change the ranking — that term is computed once and
folded back in so reported distances stay true Euclidean distances.

## Accuracy notes

- **Room-level** accuracy is realistic; sub-meter is not.
- More *spatially separated* access points = better separation. Several APs in
  one spot mostly encode "distance from that spot".
- Scanning while connected makes the radio leave its channel for ~2 s each
  cycle, so the wireless link stalls briefly between scans. TCP retransmits
  cover it; this is why scans are a bit slower over WiFi than USB.
- If the laptop runs the hotspot, its AP appears in every scan — keep the
  laptop **stationary**, or that dimension becomes noise.
- Natural next steps: average several scans before predicting; weight APs by
  how consistently they appear; or embed the fingerprints on the ESP so it can
  localize with no laptop at all.
