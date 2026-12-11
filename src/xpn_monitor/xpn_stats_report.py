#!/usr/bin/env python3
#
#  Copyright 2020-2026 The Expand Team.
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
I/O profile of an application from the internal counters of Expand.

Every XPN process (clients and xpn_server) started with XPN_STATS_REPORT=<dir>
writes <dir>/xpn_stats.<host>.<role>.<pid>.json when it ends. This tool joins
the reports of all the nodes and prints:

  * what the application did inside XPN: operations, data, access pattern
    (sequential / strided / random), request sizes and alignment with the
    block size, blocks and servers per request, files, load of every server
  * its profile (I/O-bound, write-dominated, small requests, ...)
  * hints for the configuration file (block size, number of servers,
    replication, locality), with the reason for each one

  --json FILE  writes the features (a fixed set of numbers that describes the
               application), the profile and the hints: the input to build the
               configuration automatically in the future.
  --conf       prints the partition settings suggested by the hints.

It needs nothing from /proc or /sys: only the reports.

Usage:
    xpn_stats_report.py <dir or report files> [--json profile.json] [--conf]
"""

import argparse
import glob
import json
import math
import os
import sys

SIZE_BUCKETS = ("<=4K", "<=16K", "<=64K", "<=256K", "<=1M", "<=4M", "<=16M", ">16M")
BLOCK_BUCKETS = ("1", "2", "3-4", "5-8", "9-16", "17-64", "65-256", ">256")
SERVER_BUCKETS = ("1", "2", "3-4", "5-8", "9-16", "17-32", "33-64", ">64")
FILE_BUCKETS = ("<=4K", "<=64K", "<=1M", "<=16M", "<=256M", "<=4G", "<=64G", ">64G")
FILE_LIMITS = (4 << 10, 64 << 10, 1 << 20, 16 << 20, 256 << 20, 4 << 30, 64 << 30)
PATTERNS = ("first", "sequential", "strided", "forward", "backward")
KB, MB = 1024, 1024 * 1024


# ... Reading and joining the reports ..........................................

def load(paths):
    files = []
    for p in paths:
        if os.path.isdir(p):
            files += sorted(glob.glob(os.path.join(p, "xpn_stats.*.json")))
        else:
            files.append(p)
    reports = []
    for f in files:
        try:
            with open(f) as fh:
                r = json.load(fh)
        except (OSError, ValueError) as e:
            print("xpn_stats_report: %s: %s" % (f, e), file=sys.stderr)
            continue
        if r.get("type") == "xpn_stats":
            reports.append(r)
    return reports


def empty_access():
    return {"requests": 0, "bytes": 0, "min_size": None, "max_size": 0, "pattern": {p: 0 for p in PATTERNS},
            "jump_bytes": 0, "aligned": 0, "partial": 0, "smaller_than_block": 0, "blocks": 0, "servers": 0,
            "subrequests": 0, "blocks_hist": [0] * 8, "servers_hist": [0] * 8, "max_offset": 0}


def add_access(dst, src):
    for k in ("requests", "bytes", "jump_bytes", "aligned", "partial", "smaller_than_block", "blocks", "servers", "subrequests"):
        dst[k] += src.get(k, 0)
    for p in PATTERNS:
        dst["pattern"][p] += src.get("pattern", {}).get(p, 0)
    for h in ("blocks_hist", "servers_hist"):
        dst[h] = [a + b for a, b in zip(dst[h], src.get(h, [0] * 8))]
    if src.get("requests"):
        dst["min_size"] = src["min_size"] if dst["min_size"] is None else min(dst["min_size"], src["min_size"])
    dst["max_size"] = max(dst["max_size"], src.get("max_size", 0))
    dst["max_offset"] = max(dst["max_offset"], src.get("max_offset", 0))


def join(reports, role):
    rs = [r for r in reports if r["role"] == role]
    if not rs:
        return None
    j = {"nprocs": len(rs), "hosts": sorted({r["host"] for r in rs}), "names": sorted({r["name"] for r in rs}),
         "start": min(r["start"] for r in rs), "end": max(r["end"] for r in rs),
         "proc_s": sum(r["duration_s"] for r in rs), "busy_s": sum(r["busy_s"] for r in rs),
         "inflight_max": max(r.get("inflight_max", 0) for r in rs),
         "ops": {}, "read_sizes": [0] * 8, "write_sizes": [0] * 8, "layers": {}, "files": {}, "partitions": {}}
    for r in rs:
        for o in r.get("ops", []):
            d = j["ops"].setdefault(o["name"], {"kind": o["kind"], "count": 0, "errors": 0, "time_s": 0.0, "max_s": 0.0, "bytes": 0})
            for k in ("count", "errors", "time_s", "bytes"):
                d[k] += o[k]
            d["max_s"] = max(d["max_s"], o["max_s"])
        for k in ("read_sizes", "write_sizes"):
            j[k] = [a + b for a, b in zip(j[k], r.get(k, [0] * 8))]
        for name, l in r.get("layers", {}).items():
            d = j["layers"].setdefault(name, {"count": 0, "bytes": 0, "time_s": 0.0, "errors": 0})
            for k in d:
                d[k] += l.get(k, 0)
        for k, v in r.get("files", {}).items():
            if isinstance(v, list):
                j["files"][k] = [a + b for a, b in zip(j["files"].get(k, [0] * len(v)), v)]
            elif k in ("open_max", "max_file_size"):
                j["files"][k] = max(j["files"].get(k, 0), v)
            else:
                j["files"][k] = j["files"].get(k, 0) + v
        for p in r.get("partitions", []):
            d = j["partitions"].setdefault(p["name"], {
                "block_size": p["block_size"], "replication_level": p["replication_level"], "nservers": p["nservers"],
                "local_server": p.get("local_server", -1), "read": empty_access(), "write": empty_access(),
                "servers": [[0, 0, 0, 0] for _ in range(len(p.get("servers", [])))], "clients_with_locality": 0})
            add_access(d["read"], p["read"])
            add_access(d["write"], p["write"])
            if p.get("local_server", -1) >= 0:
                d["clients_with_locality"] += 1
            for i, s in enumerate(p.get("servers", [])):
                while i >= len(d["servers"]):
                    d["servers"].append([0, 0, 0, 0])
                d["servers"][i] = [a + b for a, b in zip(d["servers"][i], s)]
    return j


# ... Features ...................................................................

def pct(a, b):
    return 100.0 * a / b if b else 0.0


def ratio(a, b):
    return a / b if b else 0.0


def kind_total(j, kind, key):
    return sum(o[key] for o in j["ops"].values() if o["kind"] == kind) if j else 0


def access_features(a, block_size):
    n = a["requests"]
    pat = a["pattern"]
    non_first = n - pat["first"]
    return {
        "requests": n,
        "bytes": a["bytes"],
        "avg_size": ratio(a["bytes"], n),
        "min_size": a["min_size"] or 0,
        "max_size": a["max_size"],
        "sequential_pct": pct(pat["sequential"], non_first),
        "strided_pct": pct(pat["strided"], non_first),
        "forward_pct": pct(pat["forward"], non_first),
        "backward_pct": pct(pat["backward"], non_first),
        "random_pct": pct(pat["forward"] + pat["backward"], non_first),
        "avg_jump": ratio(a["jump_bytes"], pat["strided"] + pat["forward"] + pat["backward"]),
        "aligned_pct": pct(a["aligned"], n),
        "partial_pct": pct(a["partial"], n),
        "smaller_than_block_pct": pct(a["smaller_than_block"], n),
        "blocks_per_request": ratio(a["blocks"], n),
        "servers_per_request": ratio(a["servers"], n),
        "subrequests_per_request": ratio(a["subrequests"], n),
        "blocks_hist": a["blocks_hist"],
        "servers_hist": a["servers_hist"],
        "max_offset": a["max_offset"],
        "block_size": block_size,
    }


def hist_median(hist, labels):
    total = sum(hist)
    if not total:
        return None
    acc = 0
    for h, l in zip(hist, labels):
        acc += h
        if acc * 2 >= total:
            return l
    return labels[-1]


def features(reports):
    cli, srv = join(reports, "client"), join(reports, "server")
    main = cli or srv
    f = {"version": 1}

    f["app"] = {
        "client_procs": cli["nprocs"] if cli else 0,
        "client_hosts": len(cli["hosts"]) if cli else 0,
        "client_programs": cli["names"] if cli else [],
        "server_procs": srv["nprocs"] if srv else 0,
        "server_hosts": len(srv["hosts"]) if srv else 0,
        "wall_s": (main["end"] - main["start"]) if main else 0,
        "client_busy_pct": pct(cli["busy_s"], cli["proc_s"]) if cli else None,
        "server_busy_pct": pct(srv["busy_s"], srv["proc_s"]) if srv else None,
        "max_parallel_requests_per_client": cli["inflight_max"] if cli else 0,
        "shared_hosts": len(set(cli["hosts"]) & set(srv["hosts"])) if cli and srv else 0,
    }

    t = {k: kind_total(main, k, "time_s") for k in ("read", "write", "meta", "other")}
    c = {k: kind_total(main, k, "count") for k in ("read", "write", "meta", "other")}
    data_t = t["read"] + t["write"]
    f["operations"] = {
        "count": {k: c[k] for k in ("read", "write", "meta")},
        "time_s": t,
        "meta_time_pct": pct(t["meta"], sum(t.values())),
        "read_time_pct_of_data": pct(t["read"], data_t),
        "write_time_pct_of_data": pct(t["write"], data_t),
        "errors": sum(o["errors"] for o in main["ops"].values()) if main else 0,
        "per_type": {n: {"count": o["count"], "avg_us": 1e6 * ratio(o["time_s"], o["count"]), "max_us": 1e6 * o["max_s"]}
                     for n, o in sorted(main["ops"].items(), key=lambda kv: -kv[1]["time_s"])} if main else {},
    }

    rb, wb = kind_total(main, "read", "bytes"), kind_total(main, "write", "bytes")
    f["data"] = {"read_bytes": rb, "write_bytes": wb, "read_pct": pct(rb, rb + wb),
                 "read_sizes": main["read_sizes"] if main else [0] * 8, "write_sizes": main["write_sizes"] if main else [0] * 8}

    f["partitions"] = []
    for name, p in sorted((cli or {}).get("partitions", {}).items()):
        loads = [s[1] + s[3] for s in p["servers"][:p["nservers"]]] or [0]
        mean = sum(loads) / len(loads)
        sd = math.sqrt(sum((x - mean) ** 2 for x in loads) / len(loads))
        f["partitions"].append({
            "name": name, "block_size": p["block_size"], "replication_level": p["replication_level"], "nservers": p["nservers"],
            "clients_with_locality": p["clients_with_locality"],
            "read": access_features(p["read"], p["block_size"]),
            "write": access_features(p["write"], p["block_size"]),
            "server_bytes": loads,
            "servers_used": sum(1 for x in loads if x > 0),
            "load_cv": ratio(sd, mean),
            "load_max_over_mean": ratio(max(loads), mean),
        })

    fs = (cli or {}).get("files", {})
    sessions = sum(fs.get(k, 0) for k in ("sessions_none", "sessions_read", "sessions_write", "sessions_readwrite"))
    f["files"] = {
        "opens": fs.get("opens", 0), "creates": fs.get("creates", 0), "truncates": fs.get("truncates", 0),
        "appends": fs.get("appends", 0),
        "opens_per_client": ratio(fs.get("opens", 0), cli["nprocs"]) if cli else 0,
        "max_open": fs.get("open_max", 0),
        "read_only_sessions_pct": pct(fs.get("sessions_read", 0), sessions),
        "write_only_sessions_pct": pct(fs.get("sessions_write", 0), sessions),
        "read_write_sessions_pct": pct(fs.get("sessions_readwrite", 0), sessions),
        "size_at_close_hist": fs.get("size_at_close_hist", [0] * 8),
        "session_bytes_hist": fs.get("session_bytes_hist", [0] * 8),
        "median_file_size": hist_median(fs.get("size_at_close_hist", [0] * 8), FILE_BUCKETS),
        "max_file_size": fs.get("max_file_size", 0),
    }

    if srv:
        L = srv["layers"]
        st = sum(L.get(k, {}).get("time_s", 0) for k in ("storage_read", "storage_write", "storage_meta", "storage_sync"))
        nt = sum(L.get(k, {}).get("time_s", 0) for k in ("net_recv", "net_send"))
        f["server"] = {"storage_time_pct": pct(st, st + nt), "net_time_pct": pct(nt, st + nt),
                       "storage_write_bytes": L.get("storage_write", {}).get("bytes", 0),
                       "storage_read_bytes": L.get("storage_read", {}).get("bytes", 0),
                       "fsyncs": L.get("storage_sync", {}).get("count", 0),
                       "max_parallel_requests": srv["inflight_max"]}
    return f, cli, srv


# ... Profile and hints ..........................................................

def human(v, unit="B"):
    if v is None:
        return "-"
    for prefix in ("", "K", "M", "G", "T"):
        if abs(v) < 1024 or prefix == "T":
            return ("%.0f %s%s" if v == int(v) else "%.1f %s%s") % (v, prefix, unit)
        v /= 1024.0


def bsize_str(v):
    if v % MB == 0:
        return "%dm" % (v // MB)
    return "%dk" % (v // KB)


def pow2_floor(v):
    return 1 << max(0, int(math.floor(math.log2(max(v, 1)))))


def pow2_ceil(v):
    return 1 << max(0, int(math.ceil(math.log2(max(v, 1)))))


def profile(f):
    out = []
    app, ops, data = f["app"], f["operations"], f["data"]
    if app["client_busy_pct"] is not None:
        b = app["client_busy_pct"]
        why = "the clients spend %.0f%% of their time (from xpn_init) inside XPN calls" % b
        out.append(("I/O-bound" if b >= 60 else "Mixed I/O and compute" if b >= 25 else "Compute-bound", why))
    if ops["meta_time_pct"] >= 50:
        out.append(("Metadata-intensive", "%.0f%% of the XPN time is metadata" % ops["meta_time_pct"]))
    if data["read_bytes"] + data["write_bytes"] > 0:
        r = ops["read_time_pct_of_data"]
        if r >= 70:
            out.append(("Read-dominated", "reads take %.0f%% of the data time (%s read, %s written)" % (r, human(data["read_bytes"]), human(data["write_bytes"]))))
        elif r <= 30:
            out.append(("Write-dominated", "writes take %.0f%% of the data time (%s written, %s read)" % (100 - r, human(data["write_bytes"]), human(data["read_bytes"]))))
        else:
            out.append(("Mixed read/write", "reads %.0f%% / writes %.0f%% of the data time" % (r, 100 - r)))
    for p in f["partitions"]:
        for kind in ("read", "write"):
            a = p[kind]
            if not a["requests"]:
                continue
            if a["sequential_pct"] >= 70:
                pat = "sequential"
            elif a["strided_pct"] >= 50:
                pat = "strided"
            elif a["random_pct"] >= 50:
                pat = "random"
            else:
                pat = "mixed pattern"
            out.append(("%s %s, %s requests" % (kind.capitalize() + "s", pat, "small" if a["avg_size"] < 64 * KB else "large" if a["avg_size"] >= MB else "medium"),
                        "%s: %d requests of %s on average; sequential %.0f%%, strided %.0f%%, random %.0f%%; aligned to the block %.0f%%; %.1f blocks and %.1f servers per request"
                        % (p["name"], a["requests"], human(a["avg_size"]), a["sequential_pct"], a["strided_pct"], a["random_pct"],
                           a["aligned_pct"], a["blocks_per_request"], a["servers_per_request"])))
        if p["nservers"] > 1 and p["load_cv"] > 0.25:
            out.append(("Unbalanced servers", "%s: the busiest server gets %.1f times the average load (%d of %d servers used)"
                        % (p["name"], p["load_max_over_mean"], p["servers_used"], p["nservers"])))
    fl = f["files"]
    if fl["opens"]:
        out.append(("Many small files" if fl["median_file_size"] in ("<=4K", "<=64K") and fl["opens"] >= 100 else "Files: median size %s" % fl["median_file_size"],
                    "%d opens (%d creates), median size at close %s, largest %s"
                    % (fl["opens"], fl["creates"], fl["median_file_size"], human(fl["max_file_size"]))))
    if "server" in f and (f["server"]["storage_time_pct"] or f["server"]["net_time_pct"]):
        s = f["server"]
        if s["storage_time_pct"] >= 65:
            out.append(("Storage-bound servers", "xpn_server spends %.0f%% of its I/O time in the local storage" % s["storage_time_pct"]))
        elif s["net_time_pct"] >= 65:
            out.append(("Network-bound servers", "xpn_server spends %.0f%% of its I/O time in the network" % s["net_time_pct"]))
    if ops["errors"]:
        out.append(("Errors", "%d XPN operations failed" % ops["errors"]))
    return out


def hints(f):
    """Configuration hints: (setting, value or None, reason). Heuristics, to be checked with a run."""
    out = []
    app = f["app"]
    for p in f["partitions"]:
        bs, S, name = p["block_size"], max(1, p["nservers"]), p["name"]
        r, w = p["read"], p["write"]
        main = r if r["bytes"] > w["bytes"] else w
        # block size: every kind of request, the one with more data first (its suggestion is the one of --conf)
        for kind, a in sorted((("read", r), ("write", w)), key=lambda ka: -ka[1]["bytes"] - (ka[0] == "write")):
            if not a["requests"]:
                continue
            R = a["avg_size"]
            regular = a["sequential_pct"] + a["strided_pct"] >= 70
            pat = "sequential" if a["sequential_pct"] >= a["strided_pct"] else "strided"
            if regular and R >= bs:
                ideal = min(16 * MB, max(64 * KB, pow2_floor(R / S)))
                sub_per_server = a["subrequests_per_request"] / max(a["servers_per_request"], 1e-9)
                if ideal < bs and a["servers_per_request"] < 0.75 * S:
                    # block too large: the requests do not reach all the servers
                    out.append((name, "bsize", bsize_str(ideal),
                                "%s %s requests of %s reach %.1f of the %d servers: a block of %s spreads every request over all of them "
                                "(now %s, %.1f blocks per request)"
                                % (pat, kind, human(R), a["servers_per_request"], S, human(ideal), human(bs), a["blocks_per_request"])))
                elif ideal > bs and sub_per_server > 1.5:
                    # block too small: several requests to every server for each application request
                    out.append((name, "bsize", bsize_str(ideal),
                                "%s %s requests of %s send %.1f requests to every server: a block of %s sends one "
                                "(now %s, %.1f blocks per request)"
                                % (pat, kind, human(R), sub_per_server, human(ideal), human(bs), a["blocks_per_request"])))
                elif a["servers_per_request"] >= 0.75 * min(S, a["blocks_per_request"]) and a["servers_per_request"] >= 0.75 * S:
                    out.append((name, "bsize", None, "the block size %s fits the %s %s requests of %s: each one reaches the %d servers with %.1f requests per server"
                                % (human(bs), pat, kind, human(R), S, sub_per_server)))
                elif a["servers_per_request"] < 0.75 * S:
                    out.append((name, "requests", None,
                                "%s %s requests of %s use %.1f of the %d servers: requests of %s or more (application buffer) would use all of them in parallel; "
                                "a block smaller than 64 KB is not advisable" % (pat, kind, human(R), a["servers_per_request"], S, human(S * bs))))
                else:
                    out.append((name, "bsize", None, "the block size %s already matches the %s %s requests (%s over %d servers)" % (human(bs), pat, kind, human(R), S)))
            elif R < bs:
                if regular and S > 1 and R >= 2 * 64 * KB:
                    ideal = max(64 * KB, pow2_floor(R / S))
                    out.append((name, "bsize", bsize_str(ideal),
                                "%s %s requests of %s are smaller than the block (%s): each one goes to %.1f of the %d servers; "
                                "a block of %s spreads them over %d servers in parallel"
                                % (pat, kind, human(R), human(bs), a["servers_per_request"], S, human(ideal), min(S, int(R // ideal)))))
                elif (a["blocks_hist"][1] >= 0.3 * a["requests"] and a["partial_pct"] >= 50
                      and max(pow2_ceil(R), 4 * KB) != bs):
                    # small requests split in two blocks (two servers) because they are not aligned
                    out.append((name, "bsize", bsize_str(max(pow2_ceil(R), 4 * KB)),
                                "small %s requests (%s) cross a block boundary in %.0f%% of the cases (2 servers for one small request): "
                                "a block multiple of the request size keeps each one in a single server"
                                % (kind, human(R), 100.0 * a["blocks_hist"][1] / a["requests"])))
                else:
                    out.append((name, "bsize", None, "small %s requests (%s, %.0f%% random): each one goes to one server; the block size (%s) matters little, the number of servers and the latency do"
                                % (kind, human(R), a["random_pct"], human(bs))))
            elif a["servers_per_request"] < 0.75 * min(S, a["blocks_per_request"]):
                out.append((name, "bsize", None, "the %s requests (%s) touch %.1f blocks but only %.1f of the %d servers: check the distribution"
                            % (kind, human(R), a["blocks_per_request"], a["servers_per_request"], S)))

        # files smaller than the block: one server per file
        fl = f["files"]
        small_files = sum(fl["size_at_close_hist"][:2])
        if fl["opens"] and small_files * 2 >= sum(fl["size_at_close_hist"]) and fl["median_file_size"] in ("<=4K", "<=64K"):
            if fl["creates"] < S * 4:
                out.append((name, "bsize", None, "most files are <= 64 KB and fit in one block: with only %d files created, some of the %d servers stay idle; "
                            "a smaller block spreads each file" % (fl["creates"], S)))
            else:
                out.append((name, "servers", None, "many small files (%d created): each one lives in one server (chosen by its name), so the load spreads with the number of files; "
                            "metadata latency dominates" % fl["creates"]))

        # balance and servers
        if S > 1 and p["load_cv"] > 0.25:
            out.append((name, "servers", None, "unbalanced load (busiest server %.1fx the average, %d of %d used): few or small files, or requests smaller than the block"
                        % (p["load_max_over_mean"], p["servers_used"], S)))
        sb = app.get("server_busy_pct")
        if sb is not None and sb >= 70:
            out.append((name, "servers", "more", "the servers are busy %.0f%% of the time: more servers (or nodes) would share the load" % sb))
        elif sb is not None and sb < 10 and (app.get("client_busy_pct") or 0) >= 60:
            out.append((name, "servers", None, "the clients wait for XPN (%.0f%%) but the servers are idle (%.0f%%): latency-bound (small requests, metadata, network), "
                        "not capacity-bound" % (app["client_busy_pct"], sb)))

        # replication
        rp = f["operations"]["read_time_pct_of_data"]
        if p["replication_level"] > 0 and rp <= 30:
            out.append((name, "replication_level", "0 if fault tolerance is not needed",
                        "write-dominated application: replication level %d sends every write %d times" % (p["replication_level"], p["replication_level"] + 1)))
        elif p["replication_level"] == 0 and rp >= 70:
            out.append((name, "replication_level", "1 if fault tolerance is needed",
                        "read-dominated application: a replica costs little (data written once) and can be read from the local server with locality"))

        # locality
        if app["shared_hosts"] and rp >= 50 and p["clients_with_locality"] == 0:
            out.append((name, "XPN_LOCALITY", "1", "clients and servers share %d nodes and the application mostly reads: with locality the local server is read directly"
                        % app["shared_hosts"]))
    return out


# ... Output ....................................................................

def bar(hist, labels):
    total = sum(hist)
    if not total:
        return "-"
    return "  ".join("%s:%d%%" % (l, round(100.0 * h / total)) for h, l in zip(hist, labels) if h)


def print_report(f, prof, hs, cli, srv):
    app = f["app"]
    print("=" * 78)
    print("XPN I/O profile: %d client processes in %d nodes (%s), %d servers in %d nodes, %.1f s"
          % (app["client_procs"], app["client_hosts"], ", ".join(app["client_programs"][:4]) or "-",
             app["server_procs"], app["server_hosts"], app["wall_s"]))
    if app["client_busy_pct"] is not None:
        print("  clients inside XPN: %.0f%% of their time" % app["client_busy_pct"])
    if app["server_busy_pct"] is not None:
        print("  servers busy:       %.0f%% of their time" % app["server_busy_pct"])

    ops = f["operations"]
    print("\nOperations (%s):" % ("clients" if cli else "servers"))
    for n, o in list(ops["per_type"].items())[:12]:
        print("  %-24s %10d   avg %10.1f us   max %10.1f us" % (n, o["count"], o["avg_us"], o["max_us"]))
    d = f["data"]
    print("  data: %s read, %s written; metadata %.0f%% of the time" % (human(d["read_bytes"]), human(d["write_bytes"]), ops["meta_time_pct"]))

    for p in f["partitions"]:
        print("\nPartition %s: block %s, replication %d, %d servers" % (p["name"], human(p["block_size"]), p["replication_level"], p["nservers"]))
        for kind in ("read", "write"):
            a = p[kind]
            if not a["requests"]:
                continue
            print("  %-5s %8d requests, %s, avg %s (min %s, max %s)" % (kind, a["requests"], human(a["bytes"]), human(a["avg_size"]), human(a["min_size"]), human(a["max_size"])))
            print("        pattern: sequential %.0f%%  strided %.0f%%  forward %.0f%%  backward %.0f%%  (avg jump %s)"
                  % (a["sequential_pct"], a["strided_pct"], a["forward_pct"], a["backward_pct"], human(a["avg_jump"])))
            print("        blocks:  aligned %.0f%%  partial %.0f%%  smaller than the block %.0f%%;  %.2f blocks, %.2f servers, %.2f subrequests per request"
                  % (a["aligned_pct"], a["partial_pct"], a["smaller_than_block_pct"], a["blocks_per_request"], a["servers_per_request"], a["subrequests_per_request"]))
            print("        blocks per request:  %s" % bar(a["blocks_hist"], BLOCK_BUCKETS))
            print("        servers per request: %s" % bar(a["servers_hist"], SERVER_BUCKETS))
        loads = p["server_bytes"]
        if loads:
            m = max(loads) or 1
            print("  load per server (bytes read + written, replicas included): cv %.2f, max/avg %.2f" % (p["load_cv"], p["load_max_over_mean"]))
            for i, x in enumerate(loads[:32]):
                print("    %3d %10s %s" % (i, human(x), "#" * int(round(40.0 * x / m))))
            if len(loads) > 32:
                print("    ... %d more" % (len(loads) - 32))

    fl = f["files"]
    if fl["opens"]:
        print("\nFiles: %d opens (%d creates, %d truncates, %d appends), up to %d open at once"
              % (fl["opens"], fl["creates"], fl["truncates"], fl["appends"], fl["max_open"]))
        print("  sessions (open..close): read only %.0f%%, write only %.0f%%, read and write %.0f%%"
              % (fl["read_only_sessions_pct"], fl["write_only_sessions_pct"], fl["read_write_sessions_pct"]))
        print("  size at close:      %s" % bar(fl["size_at_close_hist"], FILE_BUCKETS))
        print("  bytes per session:  %s" % bar(fl["session_bytes_hist"], FILE_BUCKETS))
    if "server" in f:
        s = f["server"]
        print("\nServers: storage %.0f%% / network %.0f%% of the I/O time, %s written to disk, %s read, %d fsync, up to %d requests in parallel"
              % (s["storage_time_pct"], s["net_time_pct"], human(s["storage_write_bytes"]), human(s["storage_read_bytes"]), s["fsyncs"], s["max_parallel_requests"]))

    print("\nProfile:")
    for label, why in prof:
        print("  * %-36s %s" % (label, why))
    print("\nConfiguration hints (heuristics, check them with a run):")
    if not hs:
        print("  (none)")
    for part, setting, value, why in hs:
        print("  - [%s] %s%s: %s" % (part, setting, (" = " + value) if value else "", why))


def print_conf(f, hs):
    for p in f["partitions"]:
        sug = {}
        for part, setting, value, _ in hs:
            if part == p["name"] and value and setting not in sug:
                sug[setting] = value
        print("[partition]")
        print("partition_name = %s" % p["name"])
        rl = sug.get("replication_level", "")
        rl_value = rl.split()[0] if rl and rl[0].isdigit() else str(p["replication_level"])
        print("replication_level = %s%s" % (rl_value, "    # " + rl if rl else ""))
        print("bsize = %s%s" % (sug.get("bsize", bsize_str(p["block_size"])), "    # was " + bsize_str(p["block_size"]) if "bsize" in sug else ""))
        print("# server_url = ... (%d servers%s)" % (p["nservers"], "; " + sug["servers"] if "servers" in sug else ""))
        print()


def main():
    ap = argparse.ArgumentParser(description="I/O profile of an application from the XPN reports (XPN_STATS_REPORT)")
    ap.add_argument("paths", nargs="+", help="report directories or xpn_stats.*.json files")
    ap.add_argument("--json", metavar="FILE", help="write features, profile and hints as JSON")
    ap.add_argument("--conf", action="store_true", help="print the suggested partition settings")
    args = ap.parse_args()

    reports = load(args.paths)
    if not reports:
        print("xpn_stats_report: no reports found", file=sys.stderr)
        return 1
    f, cli, srv = features(reports)
    prof, hs = profile(f), hints(f)
    print_report(f, prof, hs, cli, srv)
    if args.conf:
        print("\nSuggested partition settings:\n")
        print_conf(f, hs)
    if args.json:
        with open(args.json, "w") as fh:
            json.dump({"features": f, "profile": [{"label": l, "reason": r} for l, r in prof],
                       "hints": [{"partition": p, "setting": s, "value": v, "reason": r} for p, s, v, r in hs]}, fh, indent=1)
        print("\nxpn_stats_report: %s written" % args.json)
    return 0


if __name__ == "__main__":
    sys.exit(main())
