#!/usr/bin/env python3
#
#  Copyright 2000-2026 The Expand Team.
#
#  This file is part of Expand.
#
#  Expand is free software: you can redistribute it and/or modify
#  it under the terms of the GNU Lesser General Public License as published by
#  the Free Software Foundation, either version 3 of the License, or
#  (at your option) any later version.
#
#  Expand is distributed in the hope that it will be useful,
#  but WITHOUT ANY WARRANTY; without even the implied warranty of
#  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
#  GNU Lesser General Public License for more details.
#
#  You should have received a copy of the GNU Lesser General Public License
#  along with Expand.  If not, see <http://www.gnu.org/licenses/>.
#

"""
xpn_monitor_viewer.py: real-time and offline viewer of xpn_monitor records.

Only uses the Python standard library. It collects the JSON Lines records of
the xpn_monitor of every node and serves a web dashboard
(xpn_monitor_dashboard.html) that is updated in real time.

  Real time, the monitors send their records by UDP (-u <viewer>:9999):
      xpn_monitor_viewer.py --udp 9999 --save results/run1
  Real time, the monitors write in a shared directory (-o /shared/run1/):
      xpn_monitor_viewer.py --dir /shared/run1
  Offline, saved files:
      xpn_monitor_viewer.py results/run1/*.jsonl
  Text summary / CSV, without web server:
      xpn_monitor_viewer.py --summary results/run1/*.jsonl
      xpn_monitor_viewer.py --csv run1.csv results/run1/*.jsonl

Then open http://<viewer host>:8080/ in a browser.
"""

import argparse
import csv
import glob
import json
import math
import os
import re
import socket
import sys
import threading
import time
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

DASHBOARD = "xpn_monitor_dashboard.html"


# ... Records store ..........................................................

class Store:
    """In memory records of every host, plus an event log for the live clients."""

    def __init__(self, max_samples):
        self.max_samples = max_samples
        self.cond = threading.Condition()
        self.hosts = {}
        self.log = deque(maxlen=100000)
        self.seq = 0

    def add(self, rec):
        if not isinstance(rec, dict) or "host" not in rec or "type" not in rec:
            return False
        with self.cond:
            h = self.hosts.get(rec["host"])
            if h is None:
                h = {"meta": None, "end": None, "samples": deque(maxlen=self.max_samples)}
                self.hosts[rec["host"]] = h
            kind = rec["type"]
            if kind == "meta":
                old = h["meta"]
                if old is not None and old.get("pid") == rec.get("pid") and old.get("ts") == rec.get("ts"):
                    return False     # meta resent by UDP
                h["meta"] = rec
                h["end"] = None
            elif kind == "sample":
                h["samples"].append(rec)
            elif kind == "end":
                h["end"] = rec
            else:
                return False
            self.seq += 1
            self.log.append((self.seq, rec))
            self.cond.notify_all()
            return True

    def snapshot(self, max_points):
        with self.cond:
            out = {}
            for host, h in self.hosts.items():
                samples = list(h["samples"])
                if max_points and len(samples) > max_points:
                    step = math.ceil(len(samples) / max_points)
                    samples = samples[::step] + ([samples[-1]] if (len(samples) - 1) % step else [])
                out[host] = {"meta": h["meta"], "end": h["end"], "samples": samples}
            return {"seq": self.seq, "hosts": out}

    def events_after(self, seq, timeout):
        with self.cond:
            self.cond.wait_for(lambda: self.seq > seq, timeout=timeout)
            return [(s, r) for (s, r) in self.log if s > seq]


# ... Inputs: files and UDP ..................................................

def parse_lines(data):
    for line in data.split(b"\n"):
        line = line.strip()
        if not line:
            continue
        try:
            yield json.loads(line.decode("utf-8", errors="replace"))
        except ValueError:
            pass       # truncated / corrupted line


class FileFollower:
    """Reads JSON Lines files (and the *.jsonl of some directories) and follows their growth."""

    def __init__(self, store, files, dirs):
        self.store = store
        self.files = list(files)
        self.dirs = list(dirs)
        self.state = {}

    def paths(self):
        paths = set(self.files)
        for d in self.dirs:
            paths.update(glob.glob(os.path.join(d, "*.jsonl")))
        return sorted(paths)

    def poll(self):
        for path in self.paths():
            st = self.state.setdefault(path, {"off": 0, "buf": b""})
            try:
                size = os.path.getsize(path)
                if size < st["off"]:              # truncated: read it again
                    st["off"], st["buf"] = 0, b""
                if size == st["off"]:
                    continue
                with open(path, "rb") as f:
                    f.seek(st["off"])
                    data = f.read()
            except OSError:
                continue
            st["off"] += len(data)
            data = st["buf"] + data
            cut = data.rfind(b"\n")
            st["buf"] = data[cut + 1:]
            for rec in parse_lines(data[:cut + 1]):
                self.store.add(rec)

    def follow(self, period=0.5):
        while True:
            time.sleep(period)
            self.poll()


class Saver:
    """Saves the records received by UDP in <dir>/xpn_monitor-<host>.jsonl"""

    def __init__(self, directory):
        self.dir = directory
        self.files = {}
        os.makedirs(directory, exist_ok=True)

    def write(self, rec, raw):
        host = re.sub(r"[^A-Za-z0-9._-]", "_", str(rec.get("host", "unknown")))
        f = self.files.get(host)
        if f is None:
            f = open(os.path.join(self.dir, "xpn_monitor-%s.jsonl" % host), "ab")
            self.files[host] = f
        f.write(raw.rstrip(b"\n") + b"\n")
        f.flush()


def udp_listener(store, port, saver):
    sock = socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)
    try:
        sock.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)   # IPv4 too
    except OSError:
        pass
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8 << 20)
    sock.bind(("::", port))
    while True:
        data, _ = sock.recvfrom(65535)
        for rec in parse_lines(data):
            fresh = store.add(rec)
            if saver is not None and (fresh or rec.get("type") != "meta"):
                saver.write(rec, data)


# ... Web server .............................................................

def find_dashboard():
    here = os.path.dirname(os.path.realpath(__file__))
    for path in (os.path.join(here, DASHBOARD),
                 os.path.join(here, "..", "share", "expand", DASHBOARD)):
        if os.path.exists(path):
            return path
    sys.exit("xpn_monitor_viewer: %s not found next to the script" % DASHBOARD)


def make_handler(store, dashboard):

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            pass

        def send_body(self, code, ctype, body):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            url = urlparse(self.path)
            qs = parse_qs(url.query)

            if url.path in ("/", "/index.html"):
                with open(dashboard, "rb") as f:
                    self.send_body(200, "text/html; charset=utf-8", f.read())

            elif url.path == "/api/snapshot":
                max_points = int(qs.get("max", ["20000"])[0])
                body = json.dumps(store.snapshot(max_points), separators=(",", ":")).encode()
                self.send_body(200, "application/json", body)

            elif url.path == "/api/events":
                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-store")
                self.send_header("Connection", "close")
                self.end_headers()
                self.close_connection = True
                seq = int(qs.get("since", ["0"])[0])
                try:
                    while True:
                        events = store.events_after(seq, timeout=15)
                        if not events:
                            self.wfile.write(b": ping\n\n")
                        for s, rec in events:
                            seq = s
                            self.wfile.write(b"id: %d\ndata: %s\n\n" % (s, json.dumps(rec, separators=(",", ":")).encode()))
                        self.wfile.flush()
                except (BrokenPipeError, ConnectionResetError):
                    pass

            else:
                self.send_body(404, "text/plain", b"not found\n")

    return Handler


# ... Offline: summary and CSV ................................................

def load_files(paths):
    store = Store(max_samples=None)
    follower = FileFollower(store, paths, [])
    follower.poll()
    return store


def flat(s):
    """Main metrics of a sample as a flat dict."""
    disks = s.get("disks") or []
    nets = [n for n in (s.get("net") or []) if n.get("name") != "lo"]
    lo = [n for n in (s.get("net") or []) if n.get("name") == "lo"]
    psi = s.get("psi") or {}

    def total(items, key):
        return sum((i.get(key) or 0) for i in items)

    return {
        "cpu_pct": (s.get("cpu") or {}).get("usage_pct"),
        "iowait_pct": (s.get("cpu") or {}).get("iowait_pct"),
        "load1": (s.get("sys") or {}).get("load1"),
        "mem_used": (s.get("mem") or {}).get("used"),
        "mem_used_pct": (s.get("mem") or {}).get("used_pct"),
        "swap_used": (s.get("mem") or {}).get("swap_used"),
        "disk_read_Bps": total(disks, "read_Bps"),
        "disk_write_Bps": total(disks, "write_Bps"),
        "disk_util_max_pct": max([d.get("util_pct") or 0 for d in disks] or [0]),
        "net_rx_Bps": total(nets, "rx_Bps"),
        "net_tx_Bps": total(nets, "tx_Bps"),
        "lo_Bps": total(lo, "rx_Bps"),
        "psi_io_pct": (psi.get("io") or {}).get("some_avg10"),
    }


def human(v, unit="B"):
    if v is None:
        return "-"
    for prefix in ("", "k", "M", "G", "T", "P"):
        if abs(v) < 1000:
            return "%.1f %s%s" % (v, prefix, unit)
        v /= 1000.0
    return "%.1f E%s" % (v, unit)


def summary(paths):
    store = load_files(paths)
    for host, h in sorted(store.hosts.items()):
        samples = [s for s in h["samples"] if s.get("dt")]
        print("=" * 78)
        meta = h["meta"] or {}
        print("%s   kernel %s, %s cpus, %s RAM" % (host, meta.get("kernel", "?"), meta.get("ncpus", "?"), human(meta.get("mem_total"))))
        if not samples:
            print("  no samples")
            continue
        dur = samples[-1]["ts"] - samples[0]["ts"] + samples[0]["dt"]
        start = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(samples[0]["ts"] - samples[0]["dt"]))
        print("  %d samples, %.1f s from %s" % (len(samples), dur, start))
        end = h["end"]
        if end:
            extra = ""
            if "exit_code" in end:
                extra = ", command exit code %s" % end["exit_code"]
            print("  end: %s%s (monitor used %.2f s of CPU)" % (end.get("reason"), extra, end.get("monitor_cpu_s", 0)))

        rows = [flat(s) for s in samples]
        dts = [s["dt"] for s in samples]

        def stat(key, unit, rate=False):
            vals = [(r[key], dt) for r, dt in zip(rows, dts) if r[key] is not None]
            if not vals:
                return
            avg = sum(v * dt for v, dt in vals) / sum(dt for _, dt in vals)
            mx = max(v for v, _ in vals)
            line = "  %-20s avg %14s   max %14s" % (key, human(avg, unit), human(mx, unit))
            if rate:
                line += "   total %12s" % human(sum(v * dt for v, dt in vals), "B")
            print(line)

        stat("cpu_pct", "%")
        stat("iowait_pct", "%")
        stat("load1", "")
        stat("mem_used", "B")
        stat("mem_used_pct", "%")
        stat("swap_used", "B")
        stat("disk_read_Bps", "B/s", True)
        stat("disk_write_Bps", "B/s", True)
        stat("disk_util_max_pct", "%")
        stat("net_rx_Bps", "B/s", True)
        stat("net_tx_Bps", "B/s", True)
        stat("lo_Bps", "B/s", True)
        stat("psi_io_pct", "%")

        groups = {}
        for s in samples:
            for g in s.get("groups") or []:
                acc = groups.setdefault(g["name"], {"cpu": [], "rss": 0, "read": 0, "write": 0, "rchar": 0, "wchar": 0, "procs": 0})
                acc["cpu"].append(g.get("cpu_pct") or 0)
                acc["rss"] = max(acc["rss"], g.get("rss") or 0)
                acc["procs"] = max(acc["procs"], g.get("nprocs") or 0)
                for k in ("read", "write", "rchar", "wchar"):
                    acc[k] += (g.get(k + "_Bps") or 0) * s["dt"]
        for name, acc in groups.items():
            print("  process group '%s': up to %d procs, cpu avg %.1f%% max %.1f%%, max rss %s" %
                  (name, acc["procs"], sum(acc["cpu"]) / len(acc["cpu"]), max(acc["cpu"]), human(acc["rss"])))
            print("      disk read %s, disk write %s, read() %s, write() %s" %
                  (human(acc["read"]), human(acc["write"]), human(acc["rchar"]), human(acc["wchar"])))

        xpn_summary(samples)


# ... XPN internal counters: profile of the application .......................

SIZE_BUCKETS = ("<=4K", "<=16K", "<=64K", "<=256K", "<=1M", "<=4M", "<=16M", ">16M")


def xpn_aggregate(samples, role):
    """Totals of the 'xpn' section of a role ('server' / 'client') over a run."""
    acc = None
    for s in samples:
        x = (s.get("xpn") or {}).get(role)
        if not x:
            continue
        dt = s["dt"]
        if acc is None:
            acc = {"time": {}, "ops": {}, "read_bytes": 0.0, "write_bytes": 0.0, "errors": 0.0,
                   "read_sizes": [0] * 8, "write_sizes": [0] * 8, "storage": {}, "net": {}, "names": set(),
                   "inflight_max": 0, "samples": 0}
        acc["samples"] += 1
        for k, v in (x.get("time_s") or {}).items():
            acc["time"][k] = acc["time"].get(k, 0) + (v or 0)
        acc["read_bytes"] += (x.get("read_Bps") or 0) * dt
        acc["write_bytes"] += (x.get("write_Bps") or 0) * dt
        acc["errors"] += (x.get("errors_per_s") or 0) * dt
        acc["inflight_max"] = max(acc["inflight_max"], x.get("inflight_max") or 0)
        for i in range(8):
            acc["read_sizes"][i] += (x.get("read_sizes") or [0] * 8)[i]
            acc["write_sizes"][i] += (x.get("write_sizes") or [0] * 8)[i]
        for o in x.get("ops") or []:
            n = (o.get("per_s") or 0) * dt
            e = acc["ops"].setdefault(o["name"], {"kind": o.get("kind"), "count": 0, "time": 0, "bytes": 0, "max_us": 0})
            e["count"] += n
            e["time"] += n * (o.get("lat_us") or 0) / 1e6
            e["bytes"] += (o.get("Bps") or 0) * dt
            e["max_us"] = max(e["max_us"], o.get("max_lat_us") or 0)
        for part in ("storage", "net"):
            for k, v in (x.get(part) or {}).items():
                if k.endswith("_Bps") or k.endswith("_per_s"):
                    acc[part][k] = acc[part].get(k, 0) + (v or 0) * dt
        acc["totals"] = x.get("totals")
    for s in samples:
        for p in (s.get("xpn") or {}).get("procs") or []:
            if acc is not None and p.get("role") == role:
                acc["names"].add(p.get("name"))
    return acc


def share(part, whole):
    return 100.0 * part / whole if whole else 0.0


def xpn_profile(cli, srv):
    """Classification of the application from the XPN counters: list of (label, reason)."""
    out = []
    main = cli or srv
    t = main["time"]

    # 1) how much of its life the application spends inside XPN
    if cli and cli["time"].get("procs"):
        busy = share(cli["time"].get("busy", 0), cli["time"]["procs"])
        if busy >= 60:
            out.append(("I/O-bound", "the XPN clients spend %.0f%% of their time inside XPN calls" % busy))
        elif busy >= 25:
            out.append(("mixed I/O and compute", "the XPN clients spend %.0f%% of their time inside XPN calls" % busy))
        else:
            out.append(("compute-bound", "the XPN clients spend only %.0f%% of their time inside XPN calls" % busy))
    elif srv and srv["time"].get("procs"):
        busy = share(srv["time"].get("busy", 0), srv["time"]["procs"])
        out.append(("server busy %.0f%%" % busy, "no XPN client in this node: load of the xpn_server (busy = with requests in progress)"))

    # 2) read / write / metadata
    rt, wt, mt = t.get("read", 0), t.get("write", 0), t.get("meta", 0)
    op_time = rt + wt + mt + t.get("other", 0)
    rb, wb = main["read_bytes"], main["write_bytes"]
    if op_time > 0:
        if share(mt, op_time) >= 50:
            out.append(("metadata-intensive", "%.0f%% of the XPN time is metadata (open, close, stat, mkdir, readdir, ...)" % share(mt, op_time)))
        if share(wt, rt + wt) >= 70:
            out.append(("write-dominated", "writes take %.0f%% of the data time (%s written, %s read)" % (share(wt, rt + wt), human(wb), human(rb))))
        elif share(rt, rt + wt) >= 70:
            out.append(("read-dominated", "reads take %.0f%% of the data time (%s read, %s written)" % (share(rt, rt + wt), human(rb), human(wb))))
        elif rt + wt > 0:
            out.append(("mixed read/write", "reads %.0f%% / writes %.0f%% of the data time (%s read, %s written)" % (share(rt, rt + wt), share(wt, rt + wt), human(rb), human(wb))))

    # 3) size of the requests
    nreq = sum(main["read_sizes"]) + sum(main["write_sizes"])
    if nreq:
        avg = (rb + wb) / nreq
        small = share(sum(main["read_sizes"][:3]) + sum(main["write_sizes"][:3]), nreq)
        if avg < 64 * 1024:
            out.append(("small requests", "average request %s, %.0f%% of the requests <= 64 KB" % (human(avg), small)))
        elif avg >= 1024 * 1024:
            out.append(("large requests", "average request %s" % human(avg)))
        else:
            out.append(("medium requests", "average request %s" % human(avg)))

    # 4) where the server spends its time: storage or network
    if srv:
        st, nt = srv["time"].get("storage", 0), srv["time"].get("net", 0)
        if st + nt > 0:
            if share(st, st + nt) >= 65:
                out.append(("storage-bound", "the xpn_server spends %.0f%% of its I/O time in the local storage" % share(st, st + nt)))
            elif share(nt, st + nt) >= 65:
                out.append(("network-bound", "the xpn_server spends %.0f%% of its I/O time in the network" % share(nt, st + nt)))
            else:
                out.append(("storage and network balanced", "xpn_server: storage %.0f%%, network %.0f%% of its I/O time" % (share(st, st + nt), share(nt, st + nt))))

    errors = (cli or {}).get("errors", 0) + (srv or {}).get("errors", 0)
    if errors >= 1:
        out.append(("errors", "%d XPN operations failed" % round(errors)))
    return out


def xpn_summary(samples):
    srv, cli = xpn_aggregate(samples, "server"), xpn_aggregate(samples, "client")
    if not srv and not cli:
        return
    print("  XPN internal counters")
    for role, acc in (("client", cli), ("server", srv)):
        if not acc:
            continue
        t = acc["time"]
        print("    %s (%s): busy %.0f%%, %s read, %s written, max %d operations in parallel" %
              (role, ", ".join(sorted(n for n in acc["names"] if n)) or "?", share(t.get("busy", 0), t.get("procs", 0)),
               human(acc["read_bytes"]), human(acc["write_bytes"]), acc["inflight_max"]))
        busy = t.get("busy", 0)
        print("      time: read %.0f%%, write %.0f%%, metadata %.0f%% | storage %.0f%%, network %.0f%% (of the busy time)" %
              tuple(share(t.get(k, 0), busy) for k in ("read", "write", "meta", "storage", "net")))
        ops = sorted(acc["ops"].items(), key=lambda kv: -kv[1]["time"])
        for name, o in ops[:8]:
            if o["count"] < 0.5:
                continue
            print("      %-22s %8d ops  avg %9.1f us  max %9.1f us  %10s" %
                  (name, round(o["count"]), 1e6 * o["time"] / o["count"], o["max_us"], human(o["bytes"]) if o["bytes"] else ""))
        for kind in ("read", "write"):
            h = acc[kind + "_sizes"]
            if sum(h):
                print("      %-5s sizes  %s" % (kind, "  ".join("%s:%d" % (b, n) for b, n in zip(SIZE_BUCKETS, h) if n)))
    print("  Profile:")
    for label, why in xpn_profile(cli, srv):
        print("    * %-28s %s" % (label, why))


def to_csv(paths, out):
    store = load_files(paths)
    fields = ["host", "ts", "t", "dt"] + list(flat({}).keys())
    with open(out, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        for host, h in sorted(store.hosts.items()):
            for s in h["samples"]:
                row = {"host": host, "ts": s.get("ts"), "t": s.get("t"), "dt": s.get("dt")}
                row.update(flat(s))
                w.writerow(row)
    print("xpn_monitor_viewer: %s written" % out)


# ... Main ...................................................................

def main():
    ap = argparse.ArgumentParser(description="Real-time / offline viewer of xpn_monitor records.",
                                 epilog="Open http://<host>:<http port>/ in a browser.")
    ap.add_argument("files", nargs="*", help="xpn_monitor .jsonl files to load (and follow)")
    ap.add_argument("--dir", action="append", default=[], help="directory whose *.jsonl are loaded and followed (repeatable)")
    ap.add_argument("--udp", type=int, metavar="PORT", help="receive the records sent by xpn_monitor -u <host>:PORT")
    ap.add_argument("--save", metavar="DIR", help="save the records received by UDP in DIR/xpn_monitor-<host>.jsonl")
    ap.add_argument("--http", type=int, default=8080, metavar="PORT", help="web server port (default 8080)")
    ap.add_argument("--bind", default="0.0.0.0", help="web server address (default 0.0.0.0)")
    ap.add_argument("--max-samples", type=int, default=100000, help="samples kept per host (default 100000)")
    ap.add_argument("--summary", action="store_true", help="print a summary of the files and exit")
    ap.add_argument("--csv", metavar="FILE", help="write the main metrics of the files as CSV and exit")
    args = ap.parse_args()

    if args.summary or args.csv:
        if not args.files:
            ap.error("--summary/--csv need some .jsonl files")
        if args.csv:
            to_csv(args.files, args.csv)
        if args.summary:
            summary(args.files)
        return

    if not args.files and not args.dir and args.udp is None:
        ap.error("nothing to show: give .jsonl files, --dir or --udp")

    store = Store(args.max_samples)
    follower = FileFollower(store, args.files, args.dir)
    follower.poll()
    threading.Thread(target=follower.follow, daemon=True).start()

    if args.udp is not None:
        saver = Saver(args.save) if args.save else None
        threading.Thread(target=udp_listener, args=(store, args.udp, saver), daemon=True).start()
        print("xpn_monitor_viewer: listening UDP port %d%s" % (args.udp, (", saving in " + args.save) if args.save else ""))

    server = ThreadingHTTPServer((args.bind, args.http), make_handler(store, find_dashboard()))
    server.daemon_threads = True
    print("xpn_monitor_viewer: %d host(s) loaded, dashboard at http://%s:%d/" %
          (len(store.hosts), socket.gethostname() if args.bind == "0.0.0.0" else args.bind, args.http))
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
