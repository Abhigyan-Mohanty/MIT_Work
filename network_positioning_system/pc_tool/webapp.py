#!/usr/bin/env python3
"""
webapp.py — phone-facing web UI for the WiFi indoor locator.

The laptop does all the work: it holds the serial/wireless link to the ESP, the
fingerprint database, the kNN estimator and the PCA projection. The phone is a
pure client — it renders state and issues commands over a small JSON API.

    ESP  --(USB or WiFi)-->  laptop  --(HTTP over the hotspot)-->  phone

Run it with:
    python wifi_locator.py --serve --wireless

Endpoints
---------
  GET  /                  the UI (static/index.html)
  GET  /api/state         link status, live scan, tracking state, last estimate
  GET  /api/projection    3D PCA point cloud of every stored fingerprint
  POST /api/log           {name, count}  start capturing samples
  POST /api/log/cancel    abort an in-progress capture
  POST /api/track         {on: bool}     continuous estimation on/off
  POST /api/predict       one-shot estimate
  POST /api/delete        {name}         drop a location's samples
  POST /api/display       {message}|{backlight: bool}  drive the LCD

Only the standard library is used, so the sole dependency stays pyserial.
"""

import csv
import io
import json
import math
import os
import random
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

from wifi_locator import (
    MISSING_RSSI, DEFAULT_K, DEFAULT_LOG_COUNT, WEB_PORT,
    predict, lan_addresses, lcd_safe,
)

STATIC_DIR = os.path.join(os.path.dirname(os.path.abspath(__file__)), "static")


# =============================================================================
# PCA — project the high-dimensional RSSI space down to 3D
# =============================================================================
#
# Each fingerprint lives in a space with one axis per access point: with 12 APs
# in range, every scan is a point in 12-dimensional space. That can't be drawn,
# so we find the 3 directions along which the fingerprints vary the most
# (the top 3 principal components) and project onto those. Distances in the
# resulting 3D plot approximate distances in the real high-dimensional space,
# which is exactly what kNN is measuring — so clusters you can see are clusters
# the classifier can separate.
#
# Implemented with power iteration + deflation to avoid a numpy dependency.

def _power_iteration(cov, dim, iters=180, seed=0):
    """Dominant eigenvector of a symmetric matrix, by repeated multiplication."""
    rng = random.Random(seed)          # fixed seed => stable plot across reloads
    v = [rng.random() - 0.5 for _ in range(dim)]
    norm = math.sqrt(sum(x * x for x in v)) or 1.0
    v = [x / norm for x in v]

    for _ in range(iters):
        w = [sum(cov[i][j] * v[j] for j in range(dim)) for i in range(dim)]
        norm = math.sqrt(sum(x * x for x in w))
        if norm < 1e-12:
            return v                    # degenerate (all samples identical)
        v = [x / norm for x in w]
    return v


def _rayleigh(cov, v, dim):
    """Eigenvalue matching eigenvector v."""
    Av = [sum(cov[i][j] * v[j] for j in range(dim)) for i in range(dim)]
    return sum(v[i] * Av[i] for i in range(dim))


def compute_pca(samples, bssids, rows=None):
    """Return (means, components, scale) for projecting into 3D.

    components is a list of 3 unit vectors over `bssids`. `rows` may be the
    database's already-densified vectors, avoiding a rebuild.
    """
    dim = len(bssids)
    n = len(samples)
    if n == 0 or dim == 0:
        return None

    if rows is None:
        rows = [[s["readings"].get(b, MISSING_RSSI) for b in bssids]
                for s in samples]
    means = [sum(r[j] for r in rows) / n for j in range(dim)]
    centered = [[r[j] - means[j] for j in range(dim)] for r in rows]

    # Covariance matrix (dim x dim). dim is the number of access points, so
    # this stays small for any realistic indoor environment.
    cov = [[0.0] * dim for _ in range(dim)]
    for r in centered:
        for i in range(dim):
            ri = r[i]
            if ri == 0.0:
                continue
            row = cov[i]
            for j in range(dim):
                row[j] += ri * r[j]
    denom = max(1, n - 1)
    for i in range(dim):
        for j in range(dim):
            cov[i][j] /= denom

    comps = []
    for c in range(3):
        if c >= dim:
            comps.append([0.0] * dim)   # fewer APs than 3 -> pad flat axes
            continue
        v = _power_iteration(cov, dim, seed=c)
        # Eigenvectors are sign-ambiguous; pin the sign so the plot doesn't
        # mirror itself every time the database changes.
        biggest = max(range(dim), key=lambda i: abs(v[i]))
        if v[biggest] < 0:
            v = [-x for x in v]
        comps.append(v)
        # Deflate so the next iteration finds the *next* strongest direction.
        lam = _rayleigh(cov, v, dim)
        for i in range(dim):
            for j in range(dim):
                cov[i][j] -= lam * v[i] * v[j]

    # Normalise so the cloud fits in a [-1, 1] box.
    scale = 1.0
    coords = [project_point(r, means, comps) for r in rows]
    peak = max((abs(c) for p in coords for c in p), default=0.0)
    if peak > 0:
        scale = 1.0 / peak
    return {"bssids": bssids, "means": means, "comps": comps, "scale": scale}


def project_point(vec, means, comps):
    """Project one raw feature vector into 3D."""
    centered = [vec[j] - means[j] for j in range(len(means))]
    return [sum(centered[j] * comp[j] for j in range(len(means)))
            for comp in comps]


def project_readings(readings, pca):
    """Project a live {bssid: rssi} scan using an existing PCA basis."""
    if not pca:
        return None
    vec = [readings.get(b, MISSING_RSSI) for b in pca["bssids"]]
    p = project_point(vec, pca["means"], pca["comps"])
    return [c * pca["scale"] for c in p]


# =============================================================================
# Shared application state
# =============================================================================

class AppState:
    """Everything the API reads and the worker thread writes."""

    def __init__(self, db, link):
        self.db = db
        self.link = link
        self.lock = threading.RLock()
        self.stop = threading.Event()

        self.tracking = False
        self.last_result = None      # {location, confidence, ranked}
        self.log_job = None          # {name, target, done, active}
        self.live_point = None       # live scan projected into 3D
        self.db_version = 0          # bumped on every write; UI refetches cloud
        self._pca = None
        self._pca_version = -1

    # -- PCA cache --

    def pca(self):
        """Recompute the projection only when the database actually changes."""
        with self.lock:
            if self._pca_version == self.db_version:
                return self._pca
            samples = list(self.db.samples)
            rows = self.db.vectors()
        # Same column order the database uses, so its cached rows apply as-is.
        bssids = list(self.db.bssid_index())
        pca = compute_pca(samples, bssids, rows) if samples else None
        with self.lock:
            self._pca = pca
            self._pca_version = self.db_version
        return pca

    def bump(self):
        with self.lock:
            self.db_version += 1

    # -- snapshot for the UI --

    def snapshot(self):
        link = self.link
        cur = link.latest() if link else None
        networks = []
        if cur:
            networks = sorted(cur[2], key=lambda n: n.get("rssi", -999),
                              reverse=True)
        # Per-location AP-count stats.
        #
        # `inconsistent` compares a location only against ITSELF: a room that
        # genuinely hears few APs is fine, but one whose samples swing wildly
        # was captured under changing scan conditions (mixed firmware, moved
        # router) and its samples no longer describe a single place. That is
        # what actually breaks kNN, and it is what is worth flagging.
        counts = {}
        for s in self.db.samples:
            counts.setdefault(s["location"], []).append(len(s["readings"]))
        loc_stats = {}
        for name, c in counts.items():
            avg = sum(c) / len(c)
            loc_stats[name] = {
                "count": len(c),
                "avg_aps": round(avg, 1),
                "min_aps": min(c),
                "max_aps": max(c),
                "inconsistent": len(c) > 3 and (max(c) - min(c)) > avg,
            }

        with self.lock:
            job = dict(self.log_job) if self.log_job else None
            return {
                "location_stats": loc_stats,
                "link": {
                    "kind": link.kind if link else "none",
                    "connected": bool(link and link.connected()),
                    "receiving": cur is not None,
                    "describe": link.describe() if link else "no link",
                },
                "networks": networks,
                "ap_count": len(networks),
                "tracking": self.tracking,
                "result": self.last_result,
                "log_job": job,
                "locations": self.db.locations(),
                "sample_count": len(self.db.samples),
                "db_version": self.db_version,
                "live_point": self.live_point,
            }


def worker(state):
    """Single consumer of the scan stream.

    One thread owns all scan-driven work so logging and tracking can't fight
    over the same reading or interleave writes to the database.
    """
    while not state.stop.is_set():
        link = state.link
        if link is None:
            time.sleep(0.3)
            continue

        readings = link.wait_fresh(timeout=6)
        if not readings:
            continue

        # Always keep the live 3D marker current.
        pca = state.pca()
        if pca:
            state.live_point = project_readings(readings, pca)

        with state.lock:
            job = state.log_job
            tracking = state.tracking

        # Logging takes priority over tracking.
        if job and job.get("active"):
            state.db.add(job["name"], readings, source=link.kind)
            state.bump()
            with state.lock:
                job["done"] += 1
                finished = job["done"] >= job["target"]
                if finished:
                    job["active"] = False
                done, target, name = job["done"], job["target"], job["name"]
            if finished:
                link.show_message("SAVED", f"{done} @ {name}")
            else:
                link.show_message(f"LOG {name}", f"{done}/{target}")
            continue

        if tracking:
            result = predict(state.db, readings, k=DEFAULT_K)
            if result:
                best, conf, ranked, neighbors = result
                with state.lock:
                    state.last_result = {
                        "location": best,
                        "confidence": conf,
                        "ranked": [{"location": l, "share": s} for l, s in ranked],
                        "neighbors": [{"distance": d, "location": l}
                                      for d, l in neighbors],
                        "ts": time.time(),
                    }
                link.show_location(best, conf)


# =============================================================================
# HTTP API
# =============================================================================

class Handler(BaseHTTPRequestHandler):
    state = None            # injected by serve()
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass                # keep the console clean for the app's own output

    # -- helpers --

    def _send(self, code, body, ctype="application/json"):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass            # phone navigated away mid-response

    def _json(self, obj, code=200):
        self._send(code, json.dumps(obj))

    def _body(self):
        try:
            length = int(self.headers.get("Content-Length", 0))
        except ValueError:
            return {}
        if not length:
            return {}
        try:
            return json.loads(self.rfile.read(length).decode("utf-8"))
        except (ValueError, UnicodeDecodeError):
            return {}

    # -- routes --

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        st = self.state

        if path in ("/", "/index.html"):
            return self._serve_static("index.html", "text/html; charset=utf-8")
        if path == "/api/state":
            return self._json(st.snapshot())
        if path == "/api/projection":
            return self._json(self._projection())
        if path == "/api/export.csv":
            return self._export_csv()
        if path == "/api/export.jsonl":
            return self._export_jsonl()
        return self._send(404, "not found", "text/plain")

    # -- data export: pull the collected data off the laptop from the phone --

    def _download(self, body, ctype, filename):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(200)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Content-Disposition",
                         f'attachment; filename="{filename}"')
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _stamp(self):
        return time.strftime("%Y%m%d-%H%M%S")

    def _export_csv(self):
        db = self.state.db
        bssids = sorted(db.all_bssids())
        out = io.StringIO()
        w = csv.writer(out)
        w.writerow(["location", "timestamp", "source"] + bssids)
        for s in db.samples:
            r = s["readings"]
            w.writerow([s.get("location", ""), s.get("ts", ""),
                        s.get("source", "")] + [r.get(b, "") for b in bssids])
        return self._download(out.getvalue(), "text/csv",
                              f"fingerprints-{self._stamp()}.csv")

    def _export_jsonl(self):
        body = "".join(json.dumps(s) + "\n" for s in self.state.db.samples)
        return self._download(body, "application/x-ndjson",
                              f"fingerprints-{self._stamp()}.jsonl")

    def do_POST(self):
        path = self.path.split("?", 1)[0]
        st = self.state
        body = self._body()
        link = st.link

        if path == "/api/log":
            name = str(body.get("name", "")).strip()
            if not name:
                return self._json({"error": "name required"}, 400)
            try:
                count = max(1, min(200, int(body.get("count", DEFAULT_LOG_COUNT))))
            except (TypeError, ValueError):
                count = DEFAULT_LOG_COUNT
            if not link:
                return self._json({"error": "no link to the ESP"}, 409)
            with st.lock:
                if st.log_job and st.log_job.get("active"):
                    return self._json({"error": "already logging"}, 409)
                st.log_job = {"name": name, "target": count,
                              "done": 0, "active": True}
            link.show_message(f"LOG {name}", f"0/{count}")
            return self._json({"ok": True, "job": st.log_job})

        if path == "/api/log/cancel":
            with st.lock:
                if st.log_job:
                    st.log_job["active"] = False
            return self._json({"ok": True})

        if path == "/api/track":
            on = bool(body.get("on", True))
            with st.lock:
                st.tracking = on
                if not on:
                    st.last_result = None
            if link and not on:
                link.show_message("tracking", "stopped")
            return self._json({"ok": True, "tracking": on})

        if path == "/api/predict":
            if not link:
                return self._json({"error": "no link to the ESP"}, 409)
            readings = link.wait_fresh(timeout=8)
            if not readings:
                return self._json({"error": "no scan received"}, 504)
            result = predict(st.db, readings, k=DEFAULT_K)
            if not result:
                return self._json({"error": "no fingerprints logged yet"}, 409)
            best, conf, ranked, neighbors = result
            payload = {
                "location": best,
                "confidence": conf,
                "ranked": [{"location": l, "share": s} for l, s in ranked],
                "neighbors": [{"distance": d, "location": l}
                              for d, l in neighbors],
                "ts": time.time(),
            }
            with st.lock:
                st.last_result = payload
            link.show_location(best, conf)
            return self._json(payload)

        if path == "/api/delete":
            name = str(body.get("name", "")).strip()
            removed = st.db.delete_location(name)
            st.bump()
            return self._json({"ok": True, "removed": removed})

        if path == "/api/display":
            if not link:
                return self._json({"error": "no link to the ESP"}, 409)
            if "backlight" in body:
                link.set_backlight(bool(body["backlight"]))
            if "message" in body:
                text = lcd_safe(body["message"], 28)
                link.show_message(text[:14], text[14:28])
            return self._json({"ok": True})

        return self._send(404, "not found", "text/plain")

    # -- payload builders --

    def _projection(self):
        st = self.state
        pca = st.pca()
        if not pca:
            return {"points": [], "centroids": [], "db_version": st.db_version,
                    "explain": "log at least one location to see the space"}

        scale = pca["scale"]
        points, sums = [], {}
        for vec, s in zip(st.db.vectors(), st.db.samples):
            p = [c * scale for c in project_point(vec, pca["means"], pca["comps"])]
            loc = s["location"]
            points.append({"x": p[0], "y": p[1], "z": p[2], "location": loc})
            acc = sums.setdefault(loc, [0.0, 0.0, 0.0, 0])
            for i in range(3):
                acc[i] += p[i]
            acc[3] += 1

        centroids = [{"location": loc,
                      "x": a[0] / a[3], "y": a[1] / a[3], "z": a[2] / a[3],
                      "count": a[3]}
                     for loc, a in sorted(sums.items())]

        return {
            "points": points,
            "centroids": centroids,
            "db_version": st.db_version,
            "ap_count": len(pca["bssids"]),
            "explain": (f"{len(points)} scans projected from "
                        f"{len(pca['bssids'])}-D signal space onto 3 axes"),
        }

    def _serve_static(self, name, ctype):
        path = os.path.join(STATIC_DIR, name)
        if not os.path.isfile(path):
            return self._send(404, "missing static file", "text/plain")
        with open(path, "rb") as f:
            return self._send(200, f.read(), ctype)


# =============================================================================
# Entry point
# =============================================================================

def serve(db, link, port=WEB_PORT):
    state = AppState(db, link)
    Handler.state = state

    t = threading.Thread(target=worker, args=(state,), daemon=True)
    t.start()

    httpd = ThreadingHTTPServer(("0.0.0.0", port), Handler)
    httpd.daemon_threads = True

    print()
    print("=" * 58)
    print("  Web UI running. Open one of these on your phone:")
    for ip in lan_addresses():
        print(f"     http://{ip}:{port}")
    print(f"     http://localhost:{port}   (this laptop)")
    print("=" * 58)
    print(f"  Link: {link.describe() if link else 'none'}")
    print("  Phone and laptop must be on the same network/hotspot.")
    print("  If the phone can't connect, allow Python through the")
    print("  Windows Firewall on private networks.")
    print("  Ctrl-C to stop.")
    print()

    if link:
        link.show_message("web ui up", f":{port}")

    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...")
    finally:
        state.stop.set()
        httpd.shutdown()
        if link:
            link.close()
