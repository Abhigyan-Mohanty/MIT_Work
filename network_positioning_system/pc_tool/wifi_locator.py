#!/usr/bin/env python3
"""
wifi_locator.py — Indoor location logger & estimator via WiFi RSSI fingerprinting.

Pairs with the ESP8266 firmware in ../src/main.cpp, which streams WiFi scans
as JSON lines over USB serial. This tool lets you:

  * log     capture N scans at a spot and tag them with a location name
  * list    show every tagged location and how many samples it has
  * predict estimate your current location from a live scan (one shot)
  * track   estimate continuously, updating as you move
  * raw     print a live scan (sanity check the ESP link)
  * delete  remove a location's samples

How it works
------------
Each WiFi scan is a set of {BSSID -> RSSI}. Fixed access points around you
produce a characteristic pattern of signal strengths at each spot — a
"fingerprint". We store many fingerprint samples per named location, then
classify a live scan with k-Nearest-Neighbors: find the k stored samples whose
RSSI pattern is closest (Euclidean distance, with a floor value for APs that
are missing from one of the two scans) and let them vote.

Run interactively:
    python wifi_locator.py --port COM5
Or let it auto-detect the ESP:
    python wifi_locator.py

Data is stored as JSON-lines in fingerprints.jsonl (one sample per line).
"""

import argparse
import csv
import datetime
import heapq
import json
import math
import os
import shutil
import socket
import sys
import threading
import time
from collections import defaultdict, deque

try:
    import serial                       # pyserial
    from serial.tools import list_ports
except ImportError:
    serial = None
    list_ports = None

# --- Tunable constants -------------------------------------------------------

# dBm value assigned to an access point that appears in one scan but not the
# other. -100 dBm ~= "effectively not heard". Keeps distances well-defined.
MISSING_RSSI = -100.0

DEFAULT_K = 5          # neighbors to vote in kNN
DEFAULT_LOG_COUNT = 12 # scans captured per `log`
DEFAULT_BAUD = 115200

# Wireless pairing. Must match the constants in ../src/main.cpp.
DISCOVERY_PORT = 45678          # we listen here for the ESP's UDP beacon
TCP_PORT       = 45679          # we listen here for the ESP's data connection
DISCOVER_MSG   = b"WIFILOC-DISCOVER"

WEB_PORT = 8080                 # phone-facing web UI

DATA_DIR = os.path.dirname(os.path.abspath(__file__))
DB_DEFAULT = os.path.join(DATA_DIR, "fingerprints.jsonl")
RAW_DEFAULT = os.path.join(DATA_DIR, "scans_raw.jsonl")
BACKUP_DIR = os.path.join(DATA_DIR, "backups")

# Bumped when the on-disk record shape changes, so a future version can
# migrate old files instead of guessing. Records without it predate v1.
SCHEMA_VERSION = 1

RAW_MAX_BYTES = 20 * 1024 * 1024   # rotate the raw archive at 20 MB
RAW_KEEP = 3                       # ...keeping this many rotated files

# Nokia 5110 is 84x48 px; the default GFX font is 6x8, so 14 chars per line.
LCD_COLS = 14


def lcd_safe(text, limit):
    """Make `text` safe for the line-based PC->ESP protocol and the tiny LCD.

    Strips the '|' delimiter and any newlines, drops non-ASCII (the GFX font
    can't render it), and truncates to `limit` characters.
    """
    text = str(text).replace("|", "/").replace("\n", " ").replace("\r", " ")
    text = "".join(c for c in text if 32 <= ord(c) < 127)
    return text[:limit]


# =============================================================================
# Device link — transport-agnostic base, plus USB-serial and wireless variants
# =============================================================================

class DeviceLink:
    """Shared scan-parsing and command-sending logic for any ESP transport.

    Subclasses only have to feed bytes in (via `_feed`) and implement `_write`.
    Everything above that — JSON parsing, latest-scan tracking, the LCD command
    vocabulary — lives here so serial and wireless behave identically.
    """

    kind = "none"

    def __init__(self):
        self._latest = None            # (seq, readings, networks)
        self._seq = 0
        self._buf = b""
        self._lock = threading.Lock()
        self._write_lock = threading.Lock()
        self._stop = threading.Event()
        self._threads = []
        self.recent = deque(maxlen=20)
        # Optional sink for every scan received. Set by the app so the link
        # itself stays unaware of storage.
        self.on_scan = None

    # -- incoming --

    def _feed(self, chunk):
        """Accumulate bytes, splitting into lines. Handles partial TCP reads."""
        self._buf += chunk
        while b"\n" in self._buf:
            line, self._buf = self._buf.split(b"\n", 1)
            self._handle_line(line)
        # Don't let a peer that never sends a newline exhaust memory.
        if len(self._buf) > 65536:
            self._buf = b""

    def _handle_line(self, raw):
        try:
            obj = json.loads(raw.decode("utf-8", "ignore").strip())
        except (ValueError, UnicodeDecodeError):
            return  # boot messages, partial lines, noise
        if obj.get("type") != "scan":
            return
        readings = {}
        for net in obj.get("networks", []):
            bssid = net.get("bssid")
            rssi = net.get("rssi")
            if bssid and rssi is not None:
                # If the same BSSID appears twice, keep the stronger reading.
                readings[bssid] = max(readings.get(bssid, -999), rssi)
        networks = obj.get("networks", [])
        with self._lock:
            self._seq += 1
            self._latest = (self._seq, readings, networks)
            self.recent.append(self._latest)
        if self.on_scan:
            try:
                self.on_scan(networks)
            except Exception:
                pass   # archiving must never break the live link

    def latest(self):
        with self._lock:
            return self._latest

    def wait_fresh(self, timeout=8.0):
        """Block until a scan newer than 'now' arrives; return its readings."""
        start_seq = self._latest[0] if self._latest else 0
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self._stop.is_set():
                return None
            cur = self.latest()
            if cur and cur[0] > start_seq:
                return cur[1]
            time.sleep(0.05)
        return None

    def connected(self):
        return False

    # -- outgoing (rendered on the Nokia 5110) --

    def _write(self, data):
        raise NotImplementedError

    def send(self, line):
        """Write one command line to the ESP. Silently no-ops if disconnected."""
        try:
            with self._write_lock:
                self._write((line + "\n").encode("utf-8", "ignore"))
        except Exception:
            pass  # a dropped LCD update is not worth crashing over

    def show_location(self, name, confidence):
        """LOC|<name>|<0-100>"""
        self.send("LOC|{}|{}".format(lcd_safe(name, 28),
                                     int(round(confidence * 100))))

    def show_message(self, line1, line2=""):
        """MSG|<line1>|<line2>  — both trimmed to the 14-char LCD width."""
        self.send("MSG|{}|{}".format(lcd_safe(line1, 14), lcd_safe(line2, 14)))

    def set_backlight(self, on):
        self.send("BL|{}".format(1 if on else 0))

    # -- lifecycle --

    def _spawn(self, target):
        t = threading.Thread(target=target, daemon=True)
        t.start()
        self._threads.append(t)

    def close(self):
        self._stop.set()
        for t in self._threads:
            t.join(timeout=2)


class SerialLink(DeviceLink):
    """ESP over USB serial. Zero configuration, needs the cable attached."""

    kind = "serial"

    def __init__(self, port, baud=DEFAULT_BAUD):
        super().__init__()
        if serial is None:
            raise RuntimeError(
                "pyserial is not installed. Run:  pip install pyserial")
        self.port = port
        self.baud = baud
        self._ser = None

    def open(self):
        self._ser = serial.Serial(self.port, self.baud, timeout=1)
        # ESP resets when the port opens; wait it out and flush boot noise.
        time.sleep(1.5)
        self._ser.reset_input_buffer()
        self._spawn(self._reader)

    def _reader(self):
        while not self._stop.is_set():
            try:
                chunk = self._ser.read(1024) or self._ser.readline()
            except (serial.SerialException, OSError):
                break
            if chunk:
                self._feed(chunk)

    def connected(self):
        return self._ser is not None and self._ser.is_open

    def _write(self, data):
        if self._ser:
            self._ser.write(data)

    def describe(self):
        return f"USB serial {self.port} @ {self.baud}"

    def close(self):
        super().close()
        if self._ser:
            try:
                self._ser.close()
            except Exception:
                pass


class NetworkLink(DeviceLink):
    """ESP over WiFi. Zero configuration on both ends.

    Two sockets:
      * a UDP listener that answers the ESP's broadcast beacon — the reply's
        source address tells the ESP where we are, so no IP is ever typed in;
      * a TCP server carrying the actual scan stream and LCD commands.

    TCP (not UDP) carries the data so a scan with many APs can't be dropped for
    exceeding a datagram size limit.
    """

    kind = "network"

    def __init__(self, tcp_port=TCP_PORT, udp_port=DISCOVERY_PORT):
        super().__init__()
        self.tcp_port = tcp_port
        self.udp_port = udp_port
        self._client = None
        self._client_addr = None
        self._srv = None
        self._udp = None

    @staticmethod
    def _bind_exclusive(sock, port):
        """Bind so a second copy of this tool fails loudly instead of silently
        stealing the port.

        On Windows SO_REUSEADDR does *not* mean what it means on Unix: it lets
        another process bind a port already in use, after which datagrams are
        delivered to one socket or the other unpredictably. Two running copies
        then half-work in a way that's very hard to diagnose.
        """
        if os.name == "nt":
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        else:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind(("0.0.0.0", port))

    def open(self):
        self._udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self._udp.settimeout(0.5)

        self._srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._srv.settimeout(0.5)
        try:
            self._bind_exclusive(self._udp, self.udp_port)
            self._bind_exclusive(self._srv, self.tcp_port)
        except OSError as e:
            self._udp.close()
            self._srv.close()
            raise RuntimeError(
                f"ports {self.udp_port}/{self.tcp_port} are already in use — "
                f"another copy of this tool is probably running ({e})")
        self._srv.listen(1)

        self._spawn(self._discovery_loop)
        self._spawn(self._accept_loop)

    def _discovery_loop(self):
        """Answer ESP beacons. The payload is irrelevant — the reply's source
        address is the entire point."""
        while not self._stop.is_set():
            try:
                data, addr = self._udp.recvfrom(256)
            except socket.timeout:
                continue
            except OSError:
                break
            if DISCOVER_MSG in data:
                try:
                    self._udp.sendto(b"WIFILOC-SERVER", addr)
                except OSError:
                    pass

    def _accept_loop(self):
        while not self._stop.is_set():
            try:
                conn, addr = self._srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            # One ESP at a time; a new connection supersedes the old.
            if self._client:
                try:
                    self._client.close()
                except Exception:
                    pass
            conn.settimeout(0.5)
            with self._write_lock:
                self._client = conn
                self._client_addr = addr[0]
            # Greet on connect, not just at server start: an ESP that joins
            # later would otherwise never receive a message and its LCD would
            # sit on the stale "waiting for laptop" screen.
            self.show_message("linked", addr[0])
            self._read_client(conn)

    def _read_client(self, conn):
        while not self._stop.is_set():
            try:
                chunk = conn.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if not chunk:
                break  # peer closed
            self._feed(chunk)
        try:
            conn.close()
        except Exception:
            pass
        with self._write_lock:
            if self._client is conn:
                self._client = None
                self._client_addr = None

    def connected(self):
        return self._client is not None

    def _write(self, data):
        # Caller already holds _write_lock.
        if self._client:
            try:
                self._client.sendall(data)
            except OSError:
                self._client = None

    def describe(self):
        if self._client_addr:
            return f"wireless, ESP at {self._client_addr}"
        return f"wireless, waiting for ESP on ports {self.udp_port}/{self.tcp_port}"

    def close(self):
        super().close()
        for sock in (self._client, self._srv, self._udp):
            if sock:
                try:
                    sock.close()
                except Exception:
                    pass


# Backwards-compatible alias for the original name.
SerialScanner = SerialLink


# =============================================================================
# Fingerprint database
# =============================================================================

class FingerprintDB:
    """A list of samples, each: {location, ts, source, readings:{bssid:rssi}}."""

    def __init__(self, path):
        self.path = path
        self.samples = []
        # Derived views, rebuilt lazily after any write. Keeping them cached
        # matters because /api/state polls once a second and kNN touches every
        # sample on every estimate.
        self._index = None       # {bssid: column}
        self._vectors = None     # one dense RSSI row per sample
        self._locations = None   # {name: sample count}
        self.load()

    def _invalidate(self):
        self._index = self._vectors = self._locations = None

    def bssid_index(self):
        """Column position of every BSSID ever seen, built once per change."""
        if self._index is None:
            self._index = {b: i for i, b in enumerate(sorted(self.all_bssids()))}
        return self._index

    def vectors(self):
        """Dense RSSI rows aligned to bssid_index().

        Turning the sparse per-sample dicts into aligned lists once lets the
        distance computation be a straight numeric loop instead of rebuilding
        set unions for every candidate.
        """
        if self._vectors is None:
            idx = self.bssid_index()
            dim = len(idx)
            rows = []
            for s in self.samples:
                row = [MISSING_RSSI] * dim
                for b, r in s["readings"].items():
                    row[idx[b]] = r
                rows.append(row)
            self._vectors = rows
        return self._vectors

    def load(self):
        self.samples = []
        self.corrupt_lines = []      # kept, never silently discarded
        self._invalidate()
        if not os.path.exists(self.path):
            return
        with open(self.path, "r", encoding="utf-8") as f:
            for lineno, line in enumerate(f, 1):
                line = line.strip()
                if not line:
                    continue
                try:
                    rec = json.loads(line)
                except ValueError:
                    self.corrupt_lines.append((lineno, line))
                    continue
                if isinstance(rec, dict) and "readings" in rec:
                    self.samples.append(rec)
                else:
                    self.corrupt_lines.append((lineno, line))
        if self.corrupt_lines:
            print(f"  ! {len(self.corrupt_lines)} unreadable line(s) in "
                  f"{os.path.basename(self.path)} were skipped but left on "
                  f"disk (nothing was deleted).")

    def backup(self, tag="manual"):
        """Snapshot the database to backups/ and return the path (or None)."""
        if not os.path.exists(self.path):
            return None
        os.makedirs(BACKUP_DIR, exist_ok=True)
        stamp = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        dest = os.path.join(BACKUP_DIR, f"fingerprints-{stamp}-{tag}.jsonl")
        shutil.copy2(self.path, dest)
        return dest

    def _rewrite(self):
        """Replace the file atomically.

        Writing in place would leave nothing recoverable if the process died
        mid-write, so the new contents go to a temp file that is flushed and
        fsync'd, then swapped in with os.replace (atomic on Windows and POSIX).
        A pre-change snapshot is taken first.
        """
        self.backup(tag="pre-rewrite")
        tmp = self.path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            for s in self.samples:
                f.write(json.dumps(s) + "\n")
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, self.path)

    def add(self, location, readings, source="esp"):
        rec = {
            "v": SCHEMA_VERSION,
            "location": location,
            "ts": datetime.datetime.now().isoformat(timespec="seconds"),
            "source": source,
            "readings": readings,
        }
        self.samples.append(rec)
        self._invalidate()
        # Append-and-fsync per sample: samples cost a walk to collect, so each
        # one is on disk before the call returns rather than sitting in a
        # buffer that a crash would discard.
        with open(self.path, "a", encoding="utf-8") as f:
            f.write(json.dumps(rec) + "\n")
            f.flush()
            os.fsync(f.fileno())

    def locations(self):
        if self._locations is None:
            counts = defaultdict(int)
            for s in self.samples:
                counts[s["location"]] += 1
            self._locations = dict(sorted(counts.items()))
        return self._locations

    def delete_location(self, name):
        before = len(self.samples)
        self.samples = [s for s in self.samples if s["location"] != name]
        removed = before - len(self.samples)
        if removed:
            self._invalidate()
            self._rewrite()
        return removed

    def all_bssids(self):
        seen = set()
        for s in self.samples:
            seen.update(s["readings"].keys())
        return seen

    def export_csv(self, path):
        """Write the wide-format table: one row per sample, one column per AP.

        This is the shape pandas/Excel/scikit-learn expect, so the data stays
        usable even if this tool is never run again.
        """
        bssids = sorted(self.all_bssids())
        with open(path, "w", encoding="utf-8", newline="") as f:
            w = csv.writer(f)
            w.writerow(["location", "timestamp", "source"] + bssids)
            for s in self.samples:
                r = s["readings"]
                w.writerow([s.get("location", ""), s.get("ts", ""),
                            s.get("source", "")] +
                           [r.get(b, "") for b in bssids])
        return path


class RawScanLog:
    """Append-only archive of every scan received, tagged or not.

    Labelled fingerprints cost a walk through the building to collect; raw
    scans are free. Keeping them means a different labelling or feature scheme
    can be re-derived later without re-walking anything. Rotates so an
    always-on session can't fill the disk.
    """

    def __init__(self, path=RAW_DEFAULT, max_bytes=RAW_MAX_BYTES, keep=RAW_KEEP):
        self.path = path
        self.max_bytes = max_bytes
        self.keep = keep
        self.count = 0
        self._lock = threading.Lock()

    def append(self, networks):
        """Store one scan verbatim: BSSID, RSSI, channel and SSID."""
        rec = {
            "v": SCHEMA_VERSION,
            "ts": datetime.datetime.now().isoformat(timespec="seconds"),
            "aps": [[n.get("bssid"), n.get("rssi"), n.get("ch"), n.get("ssid")]
                    for n in networks if n.get("bssid")],
        }
        line = json.dumps(rec, separators=(",", ":")) + "\n"
        with self._lock:
            try:
                with open(self.path, "a", encoding="utf-8") as f:
                    f.write(line)
                self.count += 1
                # stat() on every scan would be wasteful; check periodically.
                if self.count % 200 == 0:
                    self._maybe_rotate()
            except OSError:
                pass   # archiving must never take down live tracking

    def _maybe_rotate(self):
        try:
            if os.path.getsize(self.path) < self.max_bytes:
                return
        except OSError:
            return
        oldest = f"{self.path}.{self.keep}"
        if os.path.exists(oldest):
            os.remove(oldest)
        for i in range(self.keep - 1, 0, -1):
            src, dst = f"{self.path}.{i}", f"{self.path}.{i + 1}"
            if os.path.exists(src):
                os.replace(src, dst)
        os.replace(self.path, f"{self.path}.1")


# =============================================================================
# k-Nearest-Neighbors estimator
# =============================================================================

def sample_distance(query, sample):
    """Euclidean RSSI distance over the union of BSSIDs in either scan.

    APs missing from one side are treated as MISSING_RSSI (very weak), so a
    strong AP present in one scan but absent in the other pushes them apart.
    """
    total = 0.0
    for bssid in set(query) | set(sample):
        a = query.get(bssid, MISSING_RSSI)
        b = sample.get(bssid, MISSING_RSSI)
        d = a - b
        total += d * d
    return math.sqrt(total)


def query_vector(db, query):
    """Densify a live scan against the database's BSSID columns.

    Returns (vector, extra). `extra` is the squared-distance contribution of
    access points the query saw but the database has never recorded. That term
    is identical for every stored sample, so it cannot change the ranking — but
    it is still added so reported distances stay true Euclidean distances.
    """
    idx = db.bssid_index()
    vec = [MISSING_RSSI] * len(idx)
    extra = 0.0
    for bssid, rssi in query.items():
        col = idx.get(bssid)
        if col is None:
            d = rssi - MISSING_RSSI
            extra += d * d
        else:
            vec[col] = rssi
    return vec, extra


def predict(db, query, k=DEFAULT_K):
    """Return (best_location, confidence, ranked_votes, neighbors) or None.

    confidence = winning location's share of the inverse-distance vote weight.
    ranked_votes = [(location, weight_fraction), ...] sorted best first.
    neighbors = [(distance, location), ...] the k closest samples.
    """
    if not db.samples or not query:
        return None

    qv, extra = query_vector(db, query)
    vectors = db.vectors()
    samples = db.samples

    # math.dist is implemented in C, so this beats any hand-rolled Python loop.
    # extra is a constant offset, folded back in under the square root.
    if extra:
        scored = [(math.sqrt(math.dist(qv, v) ** 2 + extra), s["location"])
                  for v, s in zip(vectors, samples)]
    else:
        scored = [(math.dist(qv, v), s["location"])
                  for v, s in zip(vectors, samples)]

    # Only the k smallest are needed, so avoid a full sort of every sample.
    if k < len(scored):
        neighbors = heapq.nsmallest(k, scored, key=lambda x: x[0])
    else:
        neighbors = sorted(scored, key=lambda x: x[0])

    weights = defaultdict(float)
    for dist, loc in neighbors:
        weights[loc] += 1.0 / (dist + 1e-6)   # closer -> larger vote
    total_w = sum(weights.values()) or 1.0

    ranked = sorted(
        ((loc, w / total_w) for loc, w in weights.items()),
        key=lambda x: -x[1],
    )
    best_loc, best_frac = ranked[0]
    return best_loc, best_frac, ranked, neighbors


# =============================================================================
# Port discovery
# =============================================================================

def find_ports():
    if list_ports is None:
        return []
    return list(list_ports.comports())


def auto_port():
    """Best-effort pick of the ESP's COM port. Returns device string or None."""
    ports = find_ports()
    if not ports:
        return None
    # Common USB-UART bridges on ESP dev boards.
    hints = ("cp210", "ch340", "ch910", "silicon labs", "usb-serial",
             "usb serial", "wch", "ftdi", "ft232")
    for p in ports:
        text = f"{p.description} {p.manufacturer or ''}".lower()
        if any(h in text for h in hints):
            return p.device
    if len(ports) == 1:
        return ports[0].device
    return None


# =============================================================================
# Interactive shell
# =============================================================================

HELP = """
Commands:
  ports                 list available serial ports
  connect [PORT]        connect over USB serial (auto-detect if omitted)
  connect wireless      connect over WiFi (ESP finds us automatically)
  serve [PORT]          start the phone web UI (default {web})
  raw                   show one live scan (networks + signal strength)
  log NAME [COUNT]      capture COUNT scans (default {log}) and tag as NAME
  list                  show tagged locations and sample counts
  stats                 dataset summary (samples, unique access points)
  predict [K]           estimate current location once (kNN, default k={k})
  track [K]             estimate continuously; Ctrl-C to stop
  delete NAME           remove all samples tagged NAME (snapshots first)
  export [PATH]         write a wide-format CSV of every fingerprint
  backup                snapshot the database into backups/
  msg TEXT              push text to the Nokia 5110 (wiring test)
  backlight on|off      toggle the LCD backlight
  help                  this help
  quit / exit           leave
""".format(log=DEFAULT_LOG_COUNT, k=DEFAULT_K, web=WEB_PORT)


class Shell:
    def __init__(self, db, scanner=None, baud=DEFAULT_BAUD):
        self.db = db
        self.scanner = scanner
        self.baud = baud

    # -- helpers --
    def need_scanner(self):
        if self.scanner is None:
            print("  Not connected. Use 'connect [PORT]' first.")
            return False
        return True

    def cmd_ports(self, _):
        ports = find_ports()
        if not ports:
            print("  No serial ports found (or pyserial missing).")
            return
        for p in ports:
            print(f"  {p.device:10s} {p.description}")

    def cmd_connect(self, args):
        """connect [wireless | COMx]"""
        wireless = bool(args) and args[0].lower() in ("wireless", "wifi", "net")
        port = None if wireless else (args[0] if args else None)
        if self.scanner:
            self.scanner.close()
            self.scanner = None
        try:
            link = open_link("wireless" if wireless else "serial",
                             port, self.baud)
        except Exception as e:
            print(f"  Failed to connect: {e}")
            return
        self.scanner = link
        print(f"  Link: {link.describe()}")
        if wireless:
            print("  Waiting for the ESP to find us (needs secrets.h set)...")
        if link.wait_fresh(timeout=25 if wireless else 10):
            print("  Receiving scans. Ready.")
        else:
            print("  Connected but no scans yet — check firmware/credentials.")

    def cmd_raw(self, _):
        if not self.need_scanner():
            return
        readings = self.scanner.wait_fresh(timeout=8)
        if not readings:
            print("  No scan received.")
            return
        cur = self.scanner.latest()
        nets = cur[2] if cur else []
        nets = sorted(nets, key=lambda n: n.get("rssi", -999), reverse=True)
        print(f"  {len(nets)} networks:")
        for n in nets:
            ssid = n.get("ssid") or "<hidden>"
            print(f"    {n.get('rssi'):>4} dBm  ch{n.get('ch'):>2}  "
                  f"{n.get('bssid')}  {ssid}")

    def cmd_log(self, args):
        if not args:
            print("  Usage: log NAME [COUNT]")
            return
        if not self.need_scanner():
            return
        # Location names routinely contain spaces ("bedroom tv table"), so
        # everything is the name except a trailing integer, which is the count.
        count = DEFAULT_LOG_COUNT
        if len(args) > 1 and args[-1].isdigit():
            count = int(args[-1])
            args = args[:-1]
        name = " ".join(args)
        if not name:
            print("  Usage: log NAME [COUNT]")
            return
        print(f"  Capturing {count} scans for '{name}'. Hold position...")
        captured = 0
        for i in range(count):
            self.scanner.show_message(f"LOG {name}", f"{captured}/{count}")
            readings = self.scanner.wait_fresh(timeout=8)
            if not readings:
                print("  ! Timed out waiting for a scan; stopping.")
                break
            self.db.add(name, readings, source="esp")
            captured += 1
            print(f"    [{captured}/{count}] {len(readings)} APs seen")
        self.scanner.show_message("SAVED", f"{captured} @ {name}")
        print(f"  Saved {captured} samples for '{name}'.")

    def cmd_list(self, _):
        locs = self.db.locations()
        if not locs:
            print("  No locations logged yet.")
            return
        print("  Location                 Samples")
        print("  ------------------------ -------")
        for name, cnt in locs.items():
            print(f"  {name:<24} {cnt:>7}")

    def cmd_stats(self, _):
        n = len(self.db.samples)
        locs = self.db.locations()
        aps = self.db.all_bssids()
        print(f"  Samples:            {n}")
        print(f"  Locations:          {len(locs)}")
        print(f"  Unique access pts:  {len(aps)}")
        print(f"  Database file:      {self.db.path}")

    def _predict_once(self, k):
        readings = self.scanner.wait_fresh(timeout=8)
        if not readings:
            return None, None
        return predict(self.db, readings, k=k), readings

    def cmd_predict(self, args):
        if not self.need_scanner():
            return
        if not self.db.samples:
            print("  No fingerprints logged yet. Use 'log NAME' first.")
            return
        k = self._parse_k(args)
        result, _ = self._predict_once(k)
        if result is None:
            print("  No scan received.")
            return
        best, conf, ranked, neighbors = result
        self.scanner.show_location(best, conf)
        print(f"  => {best}   (confidence {conf*100:.0f}%)")
        if len(ranked) > 1:
            others = ", ".join(f"{loc} {frac*100:.0f}%" for loc, frac in ranked[1:4])
            print(f"     also considered: {others}")
        near = ", ".join(f"{loc}({dist:.0f})" for dist, loc in neighbors)
        print(f"     nearest samples: {near}")

    def cmd_track(self, args):
        if not self.need_scanner():
            return
        if not self.db.samples:
            print("  No fingerprints logged yet. Use 'log NAME' first.")
            return
        k = self._parse_k(args)
        print("  Tracking... (Ctrl-C to stop)")
        try:
            last = None
            while True:
                result, _ = self._predict_once(k)
                if result is None:
                    continue
                best, conf, ranked, _ = result
                self.scanner.show_location(best, conf)
                line = f"  => {best:<20} {conf*100:>3.0f}%"
                # Only reprint when the estimate changes, else update in place.
                if best != last:
                    print(line)
                    last = best
                else:
                    sys.stdout.write("\r" + line + "   ")
                    sys.stdout.flush()
        except KeyboardInterrupt:
            print("\n  Stopped.")

    def cmd_delete(self, args):
        if not args:
            print("  Usage: delete NAME")
            return
        name = " ".join(args)          # names may contain spaces
        removed = self.db.delete_location(name)
        if removed:
            print(f"  Removed {removed} samples for '{name}'. "
                  f"A snapshot was saved to backups/ first.")
        else:
            print(f"  No samples tagged '{name}'. Known: "
                  f"{', '.join(self.db.locations()) or '(none)'}")

    def cmd_msg(self, args):
        """Push arbitrary text to the LCD — handy for testing the wiring."""
        if not self.need_scanner():
            return
        if not args:
            print("  Usage: msg TEXT")
            return
        text = " ".join(args)
        # Split across the LCD's two available message lines.
        self.scanner.show_message(text[:LCD_COLS], text[LCD_COLS:LCD_COLS * 2])
        print(f"  Sent to display: {text[:LCD_COLS * 2]}")

    def cmd_backlight(self, args):
        if not self.need_scanner():
            return
        on = not (args and args[0].lower() in ("off", "0", "false"))
        self.scanner.set_backlight(on)
        print(f"  Backlight {'on' if on else 'off'}.")

    def cmd_export(self, args):
        """export [PATH] — wide-format CSV of every stored fingerprint."""
        path = args[0] if args else os.path.join(
            DATA_DIR,
            "fingerprints-" +
            datetime.datetime.now().strftime("%Y%m%d-%H%M%S") + ".csv")
        if not self.db.samples:
            print("  Nothing to export yet.")
            return
        self.db.export_csv(path)
        print(f"  Exported {len(self.db.samples)} samples "
              f"({len(self.db.all_bssids())} AP columns) to:\n    {path}")

    def cmd_backup(self, _):
        dest = self.db.backup(tag="manual")
        if dest:
            print(f"  Snapshot saved to:\n    {dest}")
        else:
            print("  Nothing to back up yet.")

    def cmd_serve(self, args):
        """Hand control over to the phone web UI."""
        port = WEB_PORT
        if args:
            try:
                port = int(args[0])
            except ValueError:
                print("  PORT must be a number.")
                return
        import webapp
        webapp.serve(self.db, self.scanner, port)

    def _parse_k(self, args):
        if args:
            try:
                return max(1, int(args[0]))
            except ValueError:
                pass
        return DEFAULT_K

    # -- main loop --
    def run(self):
        print("WiFi indoor locator. Type 'help' for commands.")
        handlers = {
            "ports": self.cmd_ports, "connect": self.cmd_connect,
            "raw": self.cmd_raw, "log": self.cmd_log, "list": self.cmd_list,
            "stats": self.cmd_stats, "predict": self.cmd_predict,
            "track": self.cmd_track, "delete": self.cmd_delete,
            "msg": self.cmd_msg, "backlight": self.cmd_backlight,
            "serve": self.cmd_serve, "export": self.cmd_export,
            "backup": self.cmd_backup,
        }
        while True:
            try:
                # lstrip the BOM too, so piped command files still parse.
                raw = input("wifi> ").lstrip("﻿").strip()
            except (EOFError, KeyboardInterrupt):
                print()
                break
            if not raw:
                continue
            parts = raw.split()
            cmd, args = parts[0].lower(), parts[1:]
            if cmd in ("quit", "exit"):
                break
            if cmd == "help":
                print(HELP)
                continue
            handler = handlers.get(cmd)
            if handler:
                handler(args)
            else:
                print(f"  Unknown command '{cmd}'. Type 'help'.")
        if self.scanner:
            self.scanner.close()
        print("Bye.")


# =============================================================================
# Entry point
# =============================================================================

def lan_addresses():
    """Every IPv4 address this machine answers on — the hotspot interface is
    usually 192.168.137.1 on Windows."""
    addrs = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None,
                                       socket.AF_INET):
            addrs.add(info[4][0])
    except OSError:
        pass
    # Also ask the routing table which address would reach the outside world.
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        addrs.add(s.getsockname()[0])
    except OSError:
        pass
    finally:
        s.close()
    addrs.discard("127.0.0.1")
    return sorted(addrs)


def open_link(mode, port=None, baud=DEFAULT_BAUD):
    """Bring up a DeviceLink for `mode` ('wireless' | 'serial' | 'auto')."""
    if mode == "wireless":
        link = NetworkLink()
        link.open()
        return link

    resolved = port or auto_port()
    if serial is None:
        raise RuntimeError("pyserial is not installed. Run: pip install pyserial")
    if not resolved:
        raise RuntimeError("no serial port specified and none auto-detected")
    link = SerialLink(resolved, baud)
    link.open()
    return link


def main():
    ap = argparse.ArgumentParser(description="WiFi RSSI indoor locator")
    ap.add_argument("--port", help="serial port (e.g. COM5). Auto-detect if omitted.")
    ap.add_argument("--baud", type=int, default=DEFAULT_BAUD)
    ap.add_argument("--db", default=DB_DEFAULT, help="fingerprint database file")
    ap.add_argument("--wireless", action="store_true",
                    help="talk to the ESP over WiFi instead of USB serial")
    ap.add_argument("--serve", action="store_true",
                    help="run the phone web UI instead of the terminal shell")
    ap.add_argument("--web-port", type=int, default=WEB_PORT)
    ap.add_argument("--no-connect", action="store_true",
                    help="start without opening any link to the ESP")
    ap.add_argument("--raw-log", default=RAW_DEFAULT,
                    help="archive of every scan received (rotates at 20 MB)")
    ap.add_argument("--no-raw-log", action="store_true",
                    help="don't archive raw scans")
    args = ap.parse_args()

    db = FingerprintDB(args.db)
    print(f"Database: {args.db} ({len(db.samples)} samples, "
          f"{len(db.locations())} locations)")

    raw = None if args.no_raw_log else RawScanLog(args.raw_log)
    link = None
    mode = "wireless" if args.wireless else "serial"

    if not args.no_connect:
        try:
            link = open_link(mode, args.port, args.baud)
            if raw:
                link.on_scan = raw.append
                print(f"Raw archive: {args.raw_log}")
            print(f"Link: {link.describe()}")
        except Exception as e:
            print(f"Could not open {mode} link: {e}")
            print("Continuing without a link.")

    if args.serve:
        import webapp  # imported lazily so the shell works without it
        webapp.serve(db, link, args.web_port)
        if raw:
            print(f"Raw archive holds {raw.count} scans from this session.")
    else:
        Shell(db, link, args.baud).run()


if __name__ == "__main__":
    main()
