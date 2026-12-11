
/*
 *  Copyright 2020-2026 The Expand Team.
 *
 *  This file is part of Expand.
 *
 *  Expand is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU Lesser General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  Expand is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public License
 *  along with Expand.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#ifndef _XPN_STATS_H_
#define _XPN_STATS_H_

#ifdef __cplusplus
extern "C" {
#endif

/*
 *  Internal counters of Expand (xpn_server and the XPN client library).
 *
 *  Every process keeps its counters in a shared memory segment
 *  ($XPN_STATS_DIR/xpn_stats.<role>.<pid>, /dev/shm by default) that
 *  xpn_monitor maps read-only: exporting them costs nothing to the process.
 *  When the process ends the segment is marked as 'exited'. If an xpn_monitor
 *  is running (mark $XPN_STATS_DIR/xpn_monitor.<pid>) it is kept, so the
 *  monitor also gets the processes shorter than its sampling interval, and the
 *  monitor removes it after reading it; otherwise the process removes it. The
 *  segments of processes killed by a signal are removed by the next XPN
 *  process (or xpn_monitor) of the node.
 *
 *  All the counters are unsigned 64-bit values updated with relaxed atomic
 *  operations (no locks): an operation costs a few atomic additions and two
 *  clock_gettime(CLOCK_MONOTONIC) calls (vDSO, ~20 ns each).
 *
 *  XPN_STATS=0 disables them (every hook becomes a NULL pointer test).
 *
 *  XPN_STATS_REPORT=<dir>: every process also writes all its counters in
 *  <dir>/xpn_stats.<host>.<role>.<pid>.json when it ends (one file write at
 *  the end, nothing during the execution). It needs neither xpn_monitor nor
 *  /proc: it is the way to profile an application in a supercomputer.
 *  XPN_STATS_DIR=none keeps the counters in private memory (no segment).
 *
 *  The layout is described by XPN_STATS_VERSION: any change of the structure
 *  must increase it (xpn_monitor checks version and size).
 */

/* ... Include / Inclusion ........................................... */

#include <stdint.h>
#include <time.h>

/* ... Const / Const ................................................. */

#define XPN_STATS_MAGIC    0x3153544154534e58ULL  // "XNSTATS1"
#define XPN_STATS_VERSION  2

#define XPN_STATS_NOPS     96   // operation ids 0..95 (xpn_server op codes)
#define XPN_STATS_NAMELEN  32
#define XPN_STATS_NSIZES   8    // size histogram: <=4K <=16K <=64K <=256K <=1M <=4M <=16M >16M
#define XPN_STATS_NHIST    8    // other histograms (see below)
#define XPN_STATS_NPARTS   4    // partitions with their own counters (more: added to the last one)
#define XPN_STATS_NSERV    256  // servers per partition with their own counters (more: added to the last one)

// role of the process
#define XPN_STATS_ROLE_SERVER  1
#define XPN_STATS_ROLE_CLIENT  2

// kind of operation
#define XPN_STATS_KIND_OTHER   0
#define XPN_STATS_KIND_READ    1   // data read
#define XPN_STATS_KIND_WRITE   2   // data write
#define XPN_STATS_KIND_META    3   // metadata (open, close, stat, mkdir, readdir, ...)

// histograms (XPN_STATS_NHIST buckets)
//   blocks per request:   1, 2, 3-4, 5-8, 9-16, 17-64, 65-256, >256
//   servers per request:  1, 2, 3-4, 5-8, 9-16, 17-32, 33-64, >64
//   file sizes, bytes per open-close session: <=4K <=64K <=1M <=16M <=256M <=4G <=64G >64G

// layers below the operations
#define XPN_STATS_FS_READ    0     // storage: read()
#define XPN_STATS_FS_WRITE   1     // storage: write()
#define XPN_STATS_FS_META    2     // storage: open/close/stat/mkdir/readdir/unlink/rename/...
#define XPN_STATS_FS_SYNC    3     // storage: fsync()
#define XPN_STATS_NET_RECV   4     // network: data received
#define XPN_STATS_NET_SEND   5     // network: data sent
#define XPN_STATS_NLAYERS    6

// client operations that have no xpn_server code
#define XPN_STATS_CLI_LSEEK     30
#define XPN_STATS_CLI_TRUNCATE  31
#define XPN_STATS_CLI_DUP       32
#define XPN_STATS_CLI_CHDIR     33
#define XPN_STATS_CLI_INIT      90
#define XPN_STATS_CLI_DESTROY   91

// access pattern of a request, compared with the previous one of the same kind in the same open file
#define XPN_STATS_PAT_FIRST       0   // first request of the open file
#define XPN_STATS_PAT_SEQUENTIAL  1   // starts where the previous one ended
#define XPN_STATS_PAT_STRIDED     2   // forward jump equal to the previous jump (e.g. N-1 strided)
#define XPN_STATS_PAT_FORWARD     3   // other forward jumps
#define XPN_STATS_PAT_BACKWARD    4   // backwards (re-read / re-write, random)
#define XPN_STATS_NPAT            5

/* ... Data structures / Estructuras de datos ........................ */

struct xpn_stats_op {
    uint64_t count;     // operations finished
    uint64_t errors;    // operations failed
    uint64_t time_ns;   // time inside the operation
    uint64_t max_ns;    // slowest operation
    uint64_t bytes;     // data bytes (read/write operations)
};

struct xpn_stats_layer {
    uint64_t count;
    uint64_t bytes;
    uint64_t time_ns;
    uint64_t errors;
};

// data requests (read or write) of the client, as XPN distributes them
struct xpn_stats_access {
    uint64_t requests;
    uint64_t bytes;
    uint64_t min_size, max_size;
    uint64_t pattern[XPN_STATS_NPAT];   // XPN_STATS_PAT_*
    uint64_t jump_bytes;                // sum of the jumps of the non sequential requests
    uint64_t aligned;                   // offset and size multiple of the block size
    uint64_t partial;                   // first or last block only partially accessed
    uint64_t smaller_than_block;        // size < block size
    uint64_t blocks;                    // blocks accessed (sum)
    uint64_t servers;                   // servers accessed (sum, replicas included)
    uint64_t subrequests;               // requests sent to the servers (sum)
    uint64_t blocks_hist[XPN_STATS_NHIST];
    uint64_t servers_hist[XPN_STATS_NHIST];
    uint64_t max_offset;                // highest offset accessed (end of the request)
};

// requests sent by the client to one server
struct xpn_stats_server {
    uint64_t read_reqs, read_bytes;
    uint64_t write_reqs, write_bytes;   // replicas included
};

// partition used by the client: configuration and load
struct xpn_stats_part {
    char     name[64];
    uint64_t id;                        // partition id + 1 (0: free slot)
    uint64_t block_size;
    uint64_t replication_level;
    uint64_t nservers;
    uint64_t locality;                  // local server (-1 / none: 0, else index + 1)
    struct xpn_stats_access access[2];  // 0: read, 1: write
    struct xpn_stats_server server[XPN_STATS_NSERV];
};

// files opened by the client
struct xpn_stats_files {
    uint64_t opens, creates, truncates, appends;
    uint64_t rdonly, wronly, rdwr;
    uint64_t closes, open_now, open_max;
    uint64_t sessions_none, sessions_read, sessions_write, sessions_readwrite;  // what was done between open and close
    uint64_t size_at_open_hist[XPN_STATS_NHIST];   // existing size when opened
    uint64_t size_at_close_hist[XPN_STATS_NHIST];
    uint64_t session_bytes_hist[XPN_STATS_NHIST];  // bytes read + written between open and close
    uint64_t max_file_size;
};

// state of an open file (kept in the file descriptor of the client)
struct xpn_stats_fd {
    uint64_t last_end[2];    // end of the previous request (read, write); UINT64_MAX: none
    int64_t  last_jump[2];
    uint64_t rbytes, wbytes;
};

struct xpn_stats {
    // header (written once)
    uint64_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t role;
    uint32_t pid;
    uint64_t start_mono_ns;   // CLOCK_MONOTONIC when started
    uint64_t start_real_ns;   // CLOCK_REALTIME when started
    char     name[64];
    uint64_t exited;          // 1: the process has finished, the counters are final
    uint64_t end_mono_ns;     // CLOCK_MONOTONIC when finished
    char     host[64];

    // activity
    uint64_t requests;        // operations started
    uint64_t inflight;        // operations in progress now
    uint64_t inflight_max;
    uint64_t busy_ns;         // time with at least one operation in progress
    uint64_t busy_since_ns;   // (internal) start of the current busy period

    // operations
    char     op_name[XPN_STATS_NOPS][XPN_STATS_NAMELEN];
    uint8_t  op_kind[XPN_STATS_NOPS];
    struct xpn_stats_op op[XPN_STATS_NOPS];

    // size of the data requests
    uint64_t read_sizes[XPN_STATS_NSIZES];
    uint64_t write_sizes[XPN_STATS_NSIZES];

    // storage and network
    struct xpn_stats_layer layer[XPN_STATS_NLAYERS];

    // client: how the data is accessed and distributed
    struct xpn_stats_files files;
    struct xpn_stats_part  part[XPN_STATS_NPARTS];
};

/* ... Functions / Funciones ......................................... */

extern struct xpn_stats* xpn_stats_shm;   // NULL when disabled

int  xpn_stats_init(int role, const char* name);      // idempotent
void xpn_stats_set_op(int op, const char* name, int kind);
void xpn_stats_finalize(void);

// client hooks (called with the XPN API lock held)
void xpn_stats_file_open(struct xpn_stats_fd* f, int flags, int is_dir, uint64_t size);
void xpn_stats_file_close(struct xpn_stats_fd* f, uint64_t size);
void xpn_stats_partition(int id, const char* name, uint64_t block_size, int replication_level, int nservers, int local_serv);
//   a data request (kind XPN_STATS_KIND_READ/WRITE) and the requests sent to the servers for it
struct xpn_stats_sub {
    int      server;     // index of the server in the partition
    uint64_t bytes;
    uint64_t reqs;
};
void xpn_stats_access(int part_id, int kind, struct xpn_stats_fd* f, uint64_t offset, uint64_t size, uint64_t block_size,
                      int nsub, const struct xpn_stats_sub* sub);

static inline uint64_t xpn_stats_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

#define XPN_STATS_ADD(field, v) __atomic_fetch_add(&(field), (uint64_t)(v), __ATOMIC_RELAXED)

static inline void xpn_stats_max(uint64_t* field, uint64_t v)
{
    uint64_t cur = __atomic_load_n(field, __ATOMIC_RELAXED);
    while (v > cur && !__atomic_compare_exchange_n(field, &cur, v, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

// start of an operation: returns the start time (0 when disabled)
static inline uint64_t xpn_stats_begin(void)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL) {
        return 0;
    }

    uint64_t t0 = xpn_stats_now();
    XPN_STATS_ADD(st->requests, 1);
    uint64_t n = __atomic_add_fetch(&st->inflight, 1, __ATOMIC_RELAXED);
    if (n == 1) {
        __atomic_store_n(&st->busy_since_ns, t0, __ATOMIC_RELAXED);
    }
    xpn_stats_max(&st->inflight_max, n);
    return t0;
}

void xpn_stats_size(int kind, uint64_t bytes);

// end of an operation started with xpn_stats_begin()
static inline void xpn_stats_end(int op, uint64_t t0, uint64_t bytes, int failed)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL || t0 == 0) {
        return;
    }

    uint64_t t1 = xpn_stats_now();
    uint64_t dt = t1 - t0;
    if (op >= 0 && op < XPN_STATS_NOPS) {
        struct xpn_stats_op* o = &st->op[op];
        XPN_STATS_ADD(o->count, 1);
        XPN_STATS_ADD(o->time_ns, dt);
        XPN_STATS_ADD(o->bytes, bytes);
        if (failed) {
            XPN_STATS_ADD(o->errors, 1);
        }
        xpn_stats_max(&o->max_ns, dt);
        if (st->op_kind[op] == XPN_STATS_KIND_READ || st->op_kind[op] == XPN_STATS_KIND_WRITE) {
            xpn_stats_size(st->op_kind[op], bytes);
        }
    }
    if (__atomic_sub_fetch(&st->inflight, 1, __ATOMIC_RELAXED) == 0) {
        uint64_t since = __atomic_load_n(&st->busy_since_ns, __ATOMIC_RELAXED);
        if (t1 > since) {
            XPN_STATS_ADD(st->busy_ns, t1 - since);
        }
    }
}

// time of a layer call (storage / network): t0 = xpn_stats_t0()
static inline uint64_t xpn_stats_t0(void)
{
    return (xpn_stats_shm != NULL) ? xpn_stats_now() : 0;
}

static inline void xpn_stats_layer(int layer, uint64_t t0, int64_t ret, uint64_t bytes)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL || t0 == 0) {
        return;
    }

    struct xpn_stats_layer* l = &st->layer[layer];
    XPN_STATS_ADD(l->count, 1);
    XPN_STATS_ADD(l->time_ns, xpn_stats_now() - t0);
    if (ret < 0) {
        XPN_STATS_ADD(l->errors, 1);
    } else {
        XPN_STATS_ADD(l->bytes, bytes);
    }
}

/* ................................................................... */

#ifdef __cplusplus
}
#endif

#endif
