# xpn_monitor

Per-node resource monitor for Expand. One `xpn_monitor` runs in every node and samples, every `-i` seconds, everything the kernel exposes in `/proc` and `/sys` while the application runs. 
Records are written as **JSON Lines** (one JSON object per line) and can also be sent by **UDP** to `xpn_monitor_viewer.py`.
The viewer shows them in real time in a web dashboard, or loads the saved files
later.

```
 node 1: xpn_monitor ──┐  -o <dir>/  (JSON Lines file, always)
 node 2: xpn_monitor ──┼──  -u viewer:9999 (UDP, optional) ──> xpn_monitor_viewer.py ──> http://viewer:8080/
 node N: xpn_monitor ──┘                                          └─ --save <dir> (collected copy)
```

* `xpn_monitor` is a C program that only depends on libc. You can copy it to any Linux node, or build it with `gcc -O2 -o xpn_monitor xpn_monitor.c -lm`. At 1 sample/s it uses about 0.5% of one core (0.7% when it also tracks processes, with ~400 processes in the node) and 7 MB of RAM.
* `xpn_monitor_viewer.py` needs only the Python 3 standard library.
* `xpn_monitor_dashboard.html` is the dashboard. It is served by the viewer, but you can also open it directly in a browser and drag `.jsonl` files onto it, with no server. It has a light and a dark theme (by default it follows the system; the "Theme" selector forces one and is remembered by the browser). The CPU card of a node shows either the breakdown (user / system / I/O wait / steal) or a per-core heatmap with every core of the node ("Per core").

## XPN internal counters

Besides the node resources, the monitor reads the **internal counters of
Expand**: what `xpn_server` and every process that uses the XPN client library (`xpn_*` API, bypass, `cp-local2xpn`, …) are doing inside XPN. 
They answer questions the kernel counters cannot: is the application I/O-bound or compute-bound? read or write dominated? metadata-intensive? are its requests small? does the server wait for the disk or for the network?

How they work (`include/base/xpn_stats.h`, `src/base/xpn_stats.c`):

* Every XPN process keeps its counters in a shared memory segment,
  `$XPN_STATS_DIR/xpn_stats.<server|client>.<pid>` (`/dev/shm` by default).
  All of them are **unsigned 64-bit** values updated with relaxed atomic
  additions: no locks, no system calls, no extra thread. An operation costs a
  few atomic additions and two `clock_gettime(CLOCK_MONOTONIC)` (vDSO). The
  measured overhead is below the noise (< 0.5%).
* `xpn_monitor` maps the segments **read-only**: reading them costs nothing to
  the server, and the server does not know whether it is being monitored.
* Counted per process: operations started, in progress (and maximum),
  **busy time** (time with at least one operation in progress), and per
  operation (OPEN, READ, WRITE, STAT, MKDIR, READDIR, …) count, errors, total
  and maximum time, and bytes. Also a histogram of the request sizes
  (≤4K ≤16K ≤64K ≤256K ≤1M ≤4M ≤16M >16M), and the time and bytes of the
  layers below: storage (`read`, `write`, metadata, `fsync` of the local
  filesystem) and network (data sent / received).
* The client also counts **how the data is accessed and distributed**, per
  partition and per kind (read / write), in `xpn_pread`/`xpn_pwrite` and
  `xpn_sread`/`xpn_swrite`:
  * requests, bytes, minimum and maximum size;
  * pattern, compared with the previous request of the same open file:
    first, **sequential** (starts where the previous one ended), **strided**
    (same forward jump as the previous one), other forward jumps, backward;
    sum of the jumps;
  * requests **aligned** to the block size, with **partial** blocks, and
    smaller than the block;
  * **blocks, servers and requests sent to the servers** per request (sums and
    histograms: 1, 2, 3-4, 5-8, …);
  * per server: requests and bytes read and written (replicas included), the
    load balance;
  * the configuration of the partition: block size, replication level,
    number of servers, local server.
* And the **files**: opens, creates, truncates, appends, open mode, files open
  at once; what every open–close session did (nothing / read / write / both)
  and how many bytes; size of the files when opened and when closed
  (≤4K ≤64K ≤1M ≤16M ≤256M ≤4G ≤64G >64G).
* A process that ends marks its segment as `exited` and records its end time.
  While an `xpn_monitor` runs (it leaves a mark `xpn_monitor.<pid>` in the same
  directory) the segment is kept, so the monitor also gets the final values
  of processes shorter than its interval, and then removes it. With no monitor
  the process removes it. Segments of processes killed by a signal are removed
  by the next XPN process or monitor of the node.
* `XPN_STATS=0` disables them in a process. `xpn_monitor -X` does not read them.
* `XPN_STATS_DIR=none` keeps the counters in private memory (no segment, no
  monitor); if the directory cannot be used the same is done.
  `XPN_STATS_DIR` must be the same for XPN and the monitor.

In every sample the `xpn` key holds:

| key | content |
|---|---|
| `procs[]` | per XPN process: `pid`, `role`, `name` (server name or program), `busy_pct`, `alive_s`, `inflight`, `ops_per_s`, `read/write_Bps`, `state: "exited"` in its last sample |
| `server`, `client` | aggregate of the role: `nprocs`, `busy_pct` (of the time the processes were alive since `xpn_init`), `inflight(_max)`, `ops_per_s`, `read/write/meta_ops_per_s`, `read/write_Bps`, `read/write/meta_lat_us`, `time_read/write/meta_pct`, `errors_per_s` |
| | `time_s`: seconds of the interval (`procs` alive, `busy`, `read`, `write`, `meta`, `other`, `storage`, `net`), to aggregate a whole run |
| | `ops[]`: per operation `name`, `kind`, `per_s`, `lat_us`, `max_lat_us`, `Bps`, `errors_per_s` |
| | `storage`: `read/write_Bps`, `read/write/meta/sync_per_s` and latencies, `time_pct`; `net`: `rx/tx_Bps`, `time_pct` |
| | `read_sizes[8]`, `write_sizes[8]` (requests in the interval), `totals` (operations and bytes since the monitor started) |
| | clients: `access.read` / `access.write`: `requests` (exact), `requests_per_s`, `Bps`, `avg_size`, `sequential/strided/forward/backward/first_pct`, `aligned_pct`, `partial_pct`, `smaller_than_block_pct`, `blocks/servers/subreqs_per_req`, `blocks_hist`, `servers_hist` |
| | clients: `files` (`opens/creates/closes_per_s`, `open_now`), `partitions[]` (`name`, `block_size`, `replication_level`, `nservers`, `server_read_Bps[]`, `server_write_Bps[]`) |

Processes started after the monitor are counted from zero (the totals are
exact); the ones that already existed, from the first sample.

**Profile of the application.** `xpn_monitor_viewer.py --summary` and the
"XPN profile" block of the dashboard (for the node or all nodes, in the time
window shown) classify the run with these rules:

| label | rule |
|---|---|
| I/O-bound / mixed / compute-bound | XPN clients inside XPN calls ≥ 60% / 25–60% / < 25% of their life |
| metadata-intensive | metadata ≥ 50% of the XPN time |
| write- / read-dominated, mixed | writes (reads) ≥ 70% of the data time |
| small / medium / large requests | average request < 64 KB / 64 KB–1 MB / ≥ 1 MB |
| storage- / network-bound, balanced | storage (network) ≥ 65% of the server's I/O time |

The dashboard of a node also has the XPN charts: time inside XPN, data
throughput of server and clients, server operations by kind and per type,
latency, storage vs network time, access pattern of the clients, servers per
request and load per server.

## Profiling an application in a supercomputer

In a supercomputer `/proc` and `/sys` may not be readable, and a monitor per
node may not be wanted. The internal counters need neither:

```bash
# every XPN process (clients and servers) writes its counters when it ends
export XPN_STATS_REPORT=$HOME/xpn-reports/$SLURM_JOB_ID     # a shared directory
export XPN_STATS_DIR=none                                   # optional: no shared memory segment
mkdir -p $XPN_STATS_REPORT
srun ... xpn_server ... &
srun ... ./app                                              # XPN API or bypass

# afterwards, anywhere
xpn_stats_report.py $HOME/xpn-reports/$SLURM_JOB_ID                     # profile and hints
xpn_stats_report.py $HOME/xpn-reports/$SLURM_JOB_ID --json app.json     # features for the future
xpn_stats_report.py $HOME/xpn-reports/$SLURM_JOB_ID --conf              # suggested [partition] settings
```

* `XPN_STATS_REPORT=<dir>`: when a process ends (`xpn_destroy`, `exit`, end of
  `xpn_server`) it writes `<dir>/xpn_stats.<host>.<role>.<pid>.json` with all
  its counters (written to a temporary file and renamed: a reader never sees
  half a report). Nothing is written while the application runs. A process
  killed by a signal (`SIGKILL`, or `SIGTERM` without handler) writes no report.
* `xpn_monitor -x` gives the same counters as a **time series** (phases of the
  application) without reading anything from `/proc` or `/sys`; the dashboard
  then shows only the XPN charts.

`xpn_stats_report.py` (Python 3 standard library) joins the reports of all the
nodes and prints:

* clients and servers, time of the clients inside XPN and busy time of the
  servers;
* the operations used (count, average and maximum latency) and the data;
* per partition and kind: requests, sizes, pattern (sequential, strided,
  forward, backward, average jump), alignment with the block, blocks, servers
  and requests to the servers per request, and the load of every server;
* the files: opens, creates, sessions, size at close, bytes per session;
* the profile (I/O- or compute-bound, read / write dominated,
  metadata-intensive, sequential / strided / random, small / large requests,
  unbalanced servers, many small files, storage- or network-bound servers);
* **configuration hints** with their reason (heuristics, to be checked with a
  run):

| hint | when |
|---|---|
| smaller `bsize` = request / servers | large regular requests that reach fewer than ¾ of the servers because the block is too large |
| larger `bsize` | large regular requests that send several requests to every server |
| larger application requests | regular requests of one block: each one uses a single server (a block < 64 KB is not advisable) |
| `bsize` multiple of the request | small requests split in two blocks (two servers) because they are not aligned |
| block size matters little | small requests that fit in a block: latency and the number of servers matter |
| more servers | servers busy ≥ 70% of the time |
| latency-bound | clients inside XPN ≥ 60% while the servers are idle (< 10%) |
| unbalanced servers | busiest server > 1.25 × the average (few or small files, requests smaller than the block) |
| `replication_level` | the cost (writes × (r + 1)) for write-dominated applications, or a cheap replica for read-dominated ones |
| `XPN_LOCALITY=1` | clients and servers share nodes and the application mostly reads |

`--json FILE` writes `features` (a fixed set of numbers that describes the
application: `app`, `operations`, `data`, `partitions[]` with `read` / `write`
access features and `server_bytes`, `files`, `server`), `profile` and `hints`.
These features are meant to be the input to build the configuration file
automatically from the application in the future (rules or a model trained
with runs of several configurations).

## Why JSON Lines

* Appending a sample is one `write`. The file is valid after every line, so a
  crash or a `kill -9` loses at most the last line.
* It can be followed while it grows (`tail -f`, the viewer) and sent as-is by
  UDP (one record = one datagram).
* One sample is about 3 KB. XML would be about 3 times larger and is not
  appendable (it needs a closing root element).
* Any tool reads it: `jq`, `pandas.read_json(f, lines=True)`, Spark, Elastic, …
  The viewer also exports a CSV (`--csv`) for spreadsheets.

## Usage

```bash
# monitor the node until Ctrl-C / SIGTERM, tracking the XPN servers
xpn_monitor -i 0.5 -n xpn_server -d /tmp/xpn -o /shared/run1/

# launch and monitor an application; it ends when the application ends
# and returns its exit code
xpn_monitor -o run1/%h.jsonl -n xpn_server -- mpiexec -np 8 ./app

# whole cluster: one monitor per node (ssh, srun or mpiexec), live dashboard
xpn_monitor_viewer.py --udp 9999 --save results/run1 &            # in the login node
scripts/execute/xpn_monitor.sh start -f hostfile -o /tmp/ -u login01:9999 -- -n xpn_server -d /tmp/xpn
...run the application...
scripts/execute/xpn_monitor.sh stop -f hostfile

# afterwards
xpn_monitor_viewer.py results/run1/*.jsonl              # dashboard
xpn_monitor_viewer.py --summary results/run1/*.jsonl    # text summary per node
xpn_monitor_viewer.py --csv run1.csv results/run1/*.jsonl
```

Options of `xpn_monitor` (`-h`):

| option | |
|---|---|
| `-i <sec>` | sampling interval (default 1, fractions allowed) |
| `-t <sec>` | stop after `<sec>` seconds |
| `-o <path>` | output file, or a directory (→ `<dir>/xpn_monitor-<host>.jsonl`). `%h` is replaced by the hostname; `-` means stdout |
| `-a` | append instead of truncating |
| `-u <host:port>` | also send every record by UDP to the viewer |
| `-p <pid>` | track this process and its descendants (repeatable) |
| `-n <name>` | track the processes with this name and their descendants, e.g. `xpn_server` (repeatable) |
| `-d <path>` | report the filesystem of `<path>`, e.g. the XPN storage directory (repeatable) |
| `-F` / `-D` / `-L` / `-c` | only `-d` filesystems / also partitions / skip `lo` / skip per-core CPU |
| `-X` | do not read the XPN internal counters |
| `-x` | only the XPN internal counters: nothing is read from `/proc` or `/sys` |
| `-T key=value` | tag stored in the meta record (`SLURM_JOB_ID`, `PBS_JOBID`, … are added automatically) |
| `-- cmd args` | launch and monitor `cmd` (group named after the command) |

Viewer options: `--udp PORT`, `--save DIR`, `--dir DIR` (follow the `*.jsonl` of
a shared directory), `--http PORT` (8080), `--bind ADDR`, `--summary`, `--csv FILE`.
The dashboard listens on all interfaces by default and has no authentication,
so use `--bind 127.0.0.1` plus an ssh tunnel on shared machines.

## Records

Every record has `type`, `host`, `ts` (epoch, s) and `t` (s since the monitor started).

* `meta` (first line): `interval`, `kernel`, `machine`, `ncpus`, `mem_total`,
  `argv`, `cmd`, `cmd_pid`, `tags`.
* `sample`: `dt` is the real time since the previous sample, used for all the
  rates. Rates are per second (`_Bps` = bytes/s). Sizes are in bytes.
  | key | content |
  |---|---|
  | `cpu` | `usage_pct`, `user_pct`, `system_pct`, `iowait_pct`, `steal_pct`, `idle_pct`, `freq_mhz_avg/max`, `cores_pct[]` |
  | `sys` | `load1/5/15`, `procs_running`, `procs_blocked`, `threads`, `ctxt_per_s`, `intr_per_s`, `forks_per_s`, `open_files`, `uptime_s` |
  | `mem` | `total`, `used`, `used_pct`, `available`, `free`, `buffers`, `cached`, `dirty`, `writeback`, `shmem`, `slab`, `swap_used`, … |
  | `vm` | `pagein_Bps`, `pageout_Bps`, `swapin/out_per_s`, `faults_per_s`, `majfaults_per_s`, `oom_kills` |
  | `psi` | pressure stall `some/full_avg10` of `cpu`, `memory`, `io` (Linux ≥ 4.20) |
  | `disks[]` | per device: `read/write_Bps`, `read/write_iops`, `util_pct`, `await_ms`, `queue`, `in_flight`, bytes since start |
  | `fs[]` | per filesystem (`-d` paths first): `total`, `used`, `avail`, `used_pct`, inodes |
  | `net[]` | per interface: `rx/tx_Bps`, `rx/tx_pps`, `errs_per_s`, `drops_per_s`, `speed_mbps`, `util_pct`, bytes since start |
  | `ib[]` | InfiniBand / Omni-Path ports: `rx/tx_Bps`, `rx/tx_pps` |
  | `tcp` | `established`, `activeopens/passiveopens/insegs/outsegs/retranssegs_per_s`, … |
  | `thermal[]` | `zone`, `type`, `temp_c` |
  | `procs[]` | tracked processes: `pid`, `ppid`, `name`, `group`, `state`, `cpu_pct`, `rss`, `vsize`, `threads`, `fds`, faults and context switches/s, `read/write_Bps` (storage), `rchar/wchar_Bps` (`read()`/`write()` incl. sockets), `syscr/syscw_per_s` |
  | `groups[]` | per group (`-n` name, `pid:N`, command): `nprocs`, `threads`, `cpu_pct`, `rss` and the I/O rates of all its processes |
* `end` (last line): `reason` (`signal`, `duration`, `command_exit`),
  `samples`, `monitor_cpu_s`, and for a launched command its `exit_code` and
  `cmd_rusage` (CPU, max RSS and block I/O totals).

### Process accounting

The `groups` totals are exact even for processes that live less than one
interval (for example every `cp` of a script). Linux adds the counters of a
reaped child to its parent (`cutime/cstime` and `/proc/<pid>/io`). The monitor
therefore uses those cumulative counters and, when a tracked process
disappears, it subtracts what it had already counted for that process from the
parent's next increase, so nothing is counted twice.

Processes created after the monitor started are counted from zero. Processes
that already existed, such as an `xpn_server` started before the monitor, are
counted from the moment they are first seen.

The values in `procs[]` of a parent also include its reaped children.
`/proc/<pid>/io` is only readable for processes of the same user, or by root.

For XPN, `rchar/wchar` of `xpn_server` is the data it receives and sends
through its sockets and files. `read/write_Bps` is what really reaches the disk.

## Test

`test/integrity/xpn_monitor/test-xpn-monitor.sh` launches a workload with known
I/O and checks:

* that all records are valid;
* the exit code of the command;
* that the bytes written by the group equal the real ones (error < 2%);
* that the CPU of the group matches `rusage`;
* that the UDP copy is identical to the file;
* the web API, `--summary` and `--csv`.

`test/integrity/xpn_monitor/test-xpn-stats.sh` starts a local `xpn_server`,
copies 64 MiB to XPN and back under the monitor, and checks that the bytes and
operations counted by the server and the clients are exact, that the
short-lived clients are seen, that no segment is left, and the profile. Then it
runs `xpn-stats-patterns.c` (known sequential, strided, backward, large and
small-file accesses) on a partition of 4 servers (the same server with 4
directories) under `xpn_monitor -x` with `XPN_STATS_REPORT`, and checks the
exact pattern, alignment, blocks, servers, files and load per server of the
report, the time series of `-x`, and `xpn_stats_report.py`.
