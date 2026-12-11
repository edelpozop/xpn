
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

/* ... Include / Inclusion ........................................... */

#include "base/xpn_stats.h"

#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* ... Variables ..................................................... */

struct xpn_stats* xpn_stats_shm = NULL;

static char            xpn_stats_path[PATH_MAX];
static char            xpn_stats_dir[PATH_MAX];
static pthread_mutex_t xpn_stats_mutex = PTHREAD_MUTEX_INITIALIZER;

/* ... Functions / Funciones ......................................... */

// pid of a file "<prefix>.<...>.<pid>" of the statistics directory, 0 if not ours
static int xpn_stats_file_pid(const char* name)
{
    if (strncmp(name, "xpn_stats.", 10) != 0 && strncmp(name, "xpn_monitor.", 12) != 0) {
        return 0;
    }
    const char* dot = strrchr(name, '.');
    return (dot != NULL) ? atoi(dot + 1) : 0;
}

static int xpn_stats_alive(int pid)
{
    return kill(pid, 0) == 0 || errno != ESRCH;
}

static int xpn_stats_monitor_running(void);

/*
 *  Remove the segments (and xpn_monitor marks) of processes that are gone
 *  (kill -9, crash). Not while an xpn_monitor is running: it has to read the
 *  final values of the processes that have just finished, and it removes them.
 */
static void xpn_stats_clean_stale(const char* dir)
{
    if (xpn_stats_monitor_running()) {
        return;
    }

    DIR* d = opendir(dir);
    if (d == NULL) {
        return;
    }

    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        int pid = xpn_stats_file_pid(e->d_name);
        if (pid <= 0 || pid == (int)getpid() || xpn_stats_alive(pid)) {
            continue;                  // alive (or not ours to check)
        }

        char path[PATH_MAX];
        struct stat sb;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (stat(path, &sb) == 0 && sb.st_uid == getuid()) {
            unlink(path);
        }
    }
    closedir(d);
}

int xpn_stats_init(int role, const char* name)
{
    pthread_mutex_lock(&xpn_stats_mutex);

    if (xpn_stats_shm != NULL) {   // already initialized
        pthread_mutex_unlock(&xpn_stats_mutex);
        return 0;
    }

    const char* env = getenv("XPN_STATS");
    if (env != NULL && (strcmp(env, "0") == 0 || strcasecmp(env, "off") == 0 || strcasecmp(env, "no") == 0)) {
        pthread_mutex_unlock(&xpn_stats_mutex);
        return 0;
    }

    const char* dir = getenv("XPN_STATS_DIR");
    if (dir == NULL || dir[0] == '\0') {
        dir = "/dev/shm";
    }

    // shared segment, read by xpn_monitor
    struct xpn_stats* st = MAP_FAILED;
    xpn_stats_path[0] = '\0';
    xpn_stats_dir[0] = '\0';
    if (strcmp(dir, "none") != 0) {
        snprintf(xpn_stats_dir, sizeof(xpn_stats_dir), "%s", dir);
        xpn_stats_clean_stale(dir);
        snprintf(xpn_stats_path, sizeof(xpn_stats_path), "%s/xpn_stats.%s.%d", dir,
                 (role == XPN_STATS_ROLE_SERVER) ? "server" : "client", (int)getpid());

        int fd = open(xpn_stats_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0) {
            if (ftruncate(fd, sizeof(struct xpn_stats)) == 0) {
                st = mmap(NULL, sizeof(struct xpn_stats), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            }
            close(fd);
            if (st == MAP_FAILED) {
                unlink(xpn_stats_path);
            }
        }
        if (st == MAP_FAILED) {
            xpn_stats_path[0] = '\0';
        }
    }

    // no shared directory (or XPN_STATS_DIR=none): private memory, still good for XPN_STATS_REPORT
    if (st == MAP_FAILED) {
        st = mmap(NULL, sizeof(struct xpn_stats), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (st == MAP_FAILED) {
            pthread_mutex_unlock(&xpn_stats_mutex);
            return -1;             // no statistics, but the process goes on
        }
    }

    // header (the file is zero-filled by ftruncate)
    struct timespec ts;
    st->version = XPN_STATS_VERSION;
    st->size = sizeof(struct xpn_stats);
    st->role = (uint32_t)role;
    st->pid = (uint32_t)getpid();
    st->start_mono_ns = xpn_stats_now();
    clock_gettime(CLOCK_REALTIME, &ts);
    st->start_real_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    snprintf(st->name, sizeof(st->name), "%s", (name != NULL) ? name : "");
    gethostname(st->host, sizeof(st->host) - 1);
    for (int i = 0; i < XPN_STATS_NPARTS; i++) {
        for (int k = 0; k < 2; k++) {
            st->part[i].access[k].min_size = UINT64_MAX;
        }
    }

    // layer names are fixed; operation names are given with xpn_stats_set_op()
    __atomic_store_n(&st->magic, XPN_STATS_MAGIC, __ATOMIC_RELEASE);   // valid from now on
    xpn_stats_shm = st;

    pthread_mutex_unlock(&xpn_stats_mutex);
    atexit(xpn_stats_finalize);
    return 0;
}

void xpn_stats_set_op(int op, const char* name, int kind)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL || op < 0 || op >= XPN_STATS_NOPS) {
        return;
    }
    snprintf(st->op_name[op], XPN_STATS_NAMELEN, "%s", name);
    st->op_kind[op] = (uint8_t)kind;
}

void xpn_stats_size(int kind, uint64_t bytes)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL) {
        return;
    }

    int b = 0;
    uint64_t limit = 4096;
    while (b < XPN_STATS_NSIZES - 1 && bytes > limit) {
        b++;
        limit *= 4;
    }
    if (kind == XPN_STATS_KIND_READ) {
        XPN_STATS_ADD(st->read_sizes[b], 1);
    } else {
        XPN_STATS_ADD(st->write_sizes[b], 1);
    }
}

// is an xpn_monitor running in the node? (it leaves a mark xpn_monitor.<pid> in the directory)
static int xpn_stats_monitor_running(void)
{
    if (xpn_stats_dir[0] == '\0') {
        return 0;
    }
    DIR* d = opendir(xpn_stats_dir);
    if (d == NULL) {
        return 0;
    }

    int found = 0;
    struct dirent* e;
    while (!found && (e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "xpn_monitor.", 12) == 0) {
            int pid = xpn_stats_file_pid(e->d_name);
            found = (pid > 0 && xpn_stats_alive(pid));
        }
    }
    closedir(d);
    return found;
}

/* ... Client: access pattern, partitions and files ................. */

static const uint64_t xpn_stats_lim_blocks[XPN_STATS_NHIST - 1]  = {1, 2, 4, 8, 16, 64, 256};
static const uint64_t xpn_stats_lim_servers[XPN_STATS_NHIST - 1] = {1, 2, 4, 8, 16, 32, 64};
static const uint64_t xpn_stats_lim_fsize[XPN_STATS_NHIST - 1]   = {
    4ULL << 10, 64ULL << 10, 1ULL << 20, 16ULL << 20, 256ULL << 20, 4ULL << 30, 64ULL << 30};

static int xpn_stats_bucket(uint64_t v, const uint64_t* lim)
{
    int b = 0;
    while (b < XPN_STATS_NHIST - 1 && v > lim[b]) {
        b++;
    }
    return b;
}

static void xpn_stats_min(uint64_t* field, uint64_t v)
{
    uint64_t cur = __atomic_load_n(field, __ATOMIC_RELAXED);
    while (v < cur && !__atomic_compare_exchange_n(field, &cur, v, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
}

// slot of a partition (the last one gets the partitions that do not fit)
static struct xpn_stats_part* xpn_stats_part_slot(struct xpn_stats* st, int id)
{
    uint64_t key = (uint64_t)id + 1;
    for (int i = 0; i < XPN_STATS_NPARTS; i++) {
        uint64_t cur = __atomic_load_n(&st->part[i].id, __ATOMIC_ACQUIRE);
        if (cur == key) {
            return &st->part[i];
        }
        if (cur == 0) {
            uint64_t zero = 0;
            if (__atomic_compare_exchange_n(&st->part[i].id, &zero, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
                zero == key) {
                return &st->part[i];
            }
        }
    }
    return &st->part[XPN_STATS_NPARTS - 1];
}

void xpn_stats_partition(int id, const char* name, uint64_t block_size, int replication_level, int nservers, int local_serv)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL) {
        return;
    }
    struct xpn_stats_part* p = xpn_stats_part_slot(st, id);
    if (p->name[0] == '\0') {
        snprintf(p->name, sizeof(p->name), "%s", (name != NULL) ? name : "");
        p->block_size = block_size;
        p->replication_level = (uint64_t)replication_level;
        p->nservers = (uint64_t)nservers;
        p->locality = (local_serv >= 0) ? (uint64_t)local_serv + 1 : 0;
    }
}

void xpn_stats_file_open(struct xpn_stats_fd* f, int flags, int is_dir, uint64_t size)
{
    if (f != NULL) {
        memset(f, 0, sizeof(*f));
        f->last_end[0] = f->last_end[1] = UINT64_MAX;
    }
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL || is_dir) {
        return;
    }

    struct xpn_stats_files* fs = &st->files;
    XPN_STATS_ADD(fs->opens, 1);
    if (flags & O_CREAT) XPN_STATS_ADD(fs->creates, 1);
    if (flags & O_TRUNC) XPN_STATS_ADD(fs->truncates, 1);
    if (flags & O_APPEND) XPN_STATS_ADD(fs->appends, 1);
    switch (flags & O_ACCMODE) {
        case O_RDONLY: XPN_STATS_ADD(fs->rdonly, 1); break;
        case O_WRONLY: XPN_STATS_ADD(fs->wronly, 1); break;
        default:       XPN_STATS_ADD(fs->rdwr, 1);   break;
    }
    xpn_stats_max(&fs->open_max, __atomic_add_fetch(&fs->open_now, 1, __ATOMIC_RELAXED));
    XPN_STATS_ADD(fs->size_at_open_hist[xpn_stats_bucket(size, xpn_stats_lim_fsize)], 1);
    xpn_stats_max(&fs->max_file_size, size);
}

void xpn_stats_file_close(struct xpn_stats_fd* f, uint64_t size)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL || f == NULL) {
        return;
    }

    struct xpn_stats_files* fs = &st->files;
    XPN_STATS_ADD(fs->closes, 1);
    uint64_t now = __atomic_load_n(&fs->open_now, __ATOMIC_RELAXED);
    while (now > 0 && !__atomic_compare_exchange_n(&fs->open_now, &now, now - 1, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
    }
    if (f->rbytes && f->wbytes) XPN_STATS_ADD(fs->sessions_readwrite, 1);
    else if (f->rbytes)         XPN_STATS_ADD(fs->sessions_read, 1);
    else if (f->wbytes)         XPN_STATS_ADD(fs->sessions_write, 1);
    else                        XPN_STATS_ADD(fs->sessions_none, 1);
    XPN_STATS_ADD(fs->session_bytes_hist[xpn_stats_bucket(f->rbytes + f->wbytes, xpn_stats_lim_fsize)], 1);
    XPN_STATS_ADD(fs->size_at_close_hist[xpn_stats_bucket(size, xpn_stats_lim_fsize)], 1);
    xpn_stats_max(&fs->max_file_size, size);
}

void xpn_stats_access(int part_id, int kind, struct xpn_stats_fd* f, uint64_t offset, uint64_t size, uint64_t block_size,
                      int nsub, const struct xpn_stats_sub* sub)
{
    struct xpn_stats* st = xpn_stats_shm;
    if (st == NULL || size == 0) {
        return;
    }

    int k = (kind == XPN_STATS_KIND_WRITE) ? 1 : 0;
    struct xpn_stats_part* p = xpn_stats_part_slot(st, part_id);
    struct xpn_stats_access* a = &p->access[k];

    XPN_STATS_ADD(a->requests, 1);
    XPN_STATS_ADD(a->bytes, size);
    xpn_stats_min(&a->min_size, size);
    xpn_stats_max(&a->max_size, size);
    xpn_stats_max(&a->max_offset, offset + size);

    // pattern, compared with the previous request of the same kind in this open file
    int pat = XPN_STATS_PAT_FIRST;
    if (f != NULL && f->last_end[k] != UINT64_MAX) {
        int64_t jump = (int64_t)offset - (int64_t)f->last_end[k];
        if (jump == 0) {
            pat = XPN_STATS_PAT_SEQUENTIAL;
        } else {
            pat = (jump < 0) ? XPN_STATS_PAT_BACKWARD : (jump == f->last_jump[k]) ? XPN_STATS_PAT_STRIDED : XPN_STATS_PAT_FORWARD;
            XPN_STATS_ADD(a->jump_bytes, (uint64_t)(jump < 0 ? -jump : jump));
        }
        f->last_jump[k] = jump;
    }
    XPN_STATS_ADD(a->pattern[pat], 1);
    if (f != NULL) {
        f->last_end[k] = offset + size;
        if (k) f->wbytes += size;
        else   f->rbytes += size;
    }

    // blocks
    if (block_size > 0) {
        uint64_t first = offset / block_size, last = (offset + size - 1) / block_size;
        int head = (offset % block_size) != 0, tail = ((offset + size) % block_size) != 0;
        if (!head && !tail) XPN_STATS_ADD(a->aligned, 1);
        else                XPN_STATS_ADD(a->partial, 1);
        if (size < block_size) XPN_STATS_ADD(a->smaller_than_block, 1);
        XPN_STATS_ADD(a->blocks, last - first + 1);
        XPN_STATS_ADD(a->blocks_hist[xpn_stats_bucket(last - first + 1, xpn_stats_lim_blocks)], 1);
    }

    // servers (a server may appear several times in sub: counted once)
    uint64_t nserv = 0, nreq = 0;
    for (int i = 0; i < nsub; i++) {
        int s = sub[i].server, seen = 0;
        if (s < 0 || (sub[i].bytes == 0 && sub[i].reqs == 0)) {
            continue;
        }
        for (int j = 0; j < i && j < 16 && !seen; j++) {
            seen = (sub[j].server == s);
        }
        nserv += !seen;
        nreq += sub[i].reqs;
        struct xpn_stats_server* sv = &p->server[(s < XPN_STATS_NSERV) ? s : XPN_STATS_NSERV - 1];
        if (k) { XPN_STATS_ADD(sv->write_reqs, sub[i].reqs); XPN_STATS_ADD(sv->write_bytes, sub[i].bytes); }
        else   { XPN_STATS_ADD(sv->read_reqs, sub[i].reqs);  XPN_STATS_ADD(sv->read_bytes, sub[i].bytes); }
    }
    if (nserv > 0) {
        XPN_STATS_ADD(a->servers, nserv);
        XPN_STATS_ADD(a->subrequests, nreq);
        XPN_STATS_ADD(a->servers_hist[xpn_stats_bucket(nserv, xpn_stats_lim_servers)], 1);
    }
}

/* ... Report (XPN_STATS_REPORT) .................................... */

static void xpn_stats_json_str(FILE* f, const char* s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
        else if (c < 0x20)        fprintf(f, "\\u%04x", c);
        else                      fputc(c, f);
    }
    fputc('"', f);
}

static void xpn_stats_json_arr(FILE* f, const char* key, const uint64_t* v, int n)
{
    fprintf(f, "\"%s\":[", key);
    for (int i = 0; i < n; i++) {
        fprintf(f, "%s%llu", i ? "," : "", (unsigned long long)v[i]);
    }
    fputc(']', f);
}

#define XS_U64(f, key, v) fprintf(f, "\"%s\":%llu", key, (unsigned long long)(v))

static void xpn_stats_json_access(FILE* f, const char* key, const struct xpn_stats_access* a)
{
    static const char* pat[XPN_STATS_NPAT] = {"first", "sequential", "strided", "forward", "backward"};
    fprintf(f, "\"%s\":{", key);
    XS_U64(f, "requests", a->requests);                 fputc(',', f);
    XS_U64(f, "bytes", a->bytes);                       fputc(',', f);
    XS_U64(f, "min_size", a->requests ? a->min_size : 0); fputc(',', f);
    XS_U64(f, "max_size", a->max_size);                 fputc(',', f);
    fprintf(f, "\"pattern\":{");
    for (int i = 0; i < XPN_STATS_NPAT; i++) {
        fprintf(f, "%s\"%s\":%llu", i ? "," : "", pat[i], (unsigned long long)a->pattern[i]);
    }
    fprintf(f, "},");
    XS_U64(f, "jump_bytes", a->jump_bytes);             fputc(',', f);
    XS_U64(f, "aligned", a->aligned);                   fputc(',', f);
    XS_U64(f, "partial", a->partial);                   fputc(',', f);
    XS_U64(f, "smaller_than_block", a->smaller_than_block); fputc(',', f);
    XS_U64(f, "blocks", a->blocks);                     fputc(',', f);
    XS_U64(f, "servers", a->servers);                   fputc(',', f);
    XS_U64(f, "subrequests", a->subrequests);           fputc(',', f);
    xpn_stats_json_arr(f, "blocks_hist", a->blocks_hist, XPN_STATS_NHIST);   fputc(',', f);
    xpn_stats_json_arr(f, "servers_hist", a->servers_hist, XPN_STATS_NHIST); fputc(',', f);
    XS_U64(f, "max_offset", a->max_offset);
    fputc('}', f);
}

/*
 *  XPN_STATS_REPORT=<dir>: all the counters in <dir>/xpn_stats.<host>.<role>.<pid>[.<n>].json
 *  (written in a temporary file and renamed, so a reader never sees half a report).
 */
static void xpn_stats_write_report(struct xpn_stats* st)
{
    const char* dir = getenv("XPN_STATS_REPORT");
    if (dir == NULL || dir[0] == '\0') {
        return;
    }

    const char* role = (st->role == XPN_STATS_ROLE_SERVER) ? "server" : "client";
    char path[PATH_MAX], tmp[PATH_MAX + 8];
    for (int n = 0; n < 1000; n++) {    // a process may call xpn_init / xpn_destroy several times
        if (n == 0) snprintf(path, sizeof(path), "%s/xpn_stats.%s.%s.%u.json", dir, st->host, role, st->pid);
        else        snprintf(path, sizeof(path), "%s/xpn_stats.%s.%s.%u.%d.json", dir, st->host, role, st->pid, n);
        if (access(path, F_OK) != 0) break;
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE* f = fopen(tmp, "we");
    if (f == NULL) {
        return;
    }

    double dur = (st->end_mono_ns - st->start_mono_ns) / 1e9;
    fprintf(f, "{\"type\":\"xpn_stats\",\"version\":%d,\"role\":\"%s\",\"name\":", XPN_STATS_VERSION, role);
    xpn_stats_json_str(f, st->name);
    fprintf(f, ",\"host\":");
    xpn_stats_json_str(f, st->host);
    fprintf(f, ",\"pid\":%u,\"start\":%.3f,\"end\":%.3f,\"duration_s\":%.6f,\"busy_s\":%.6f,",
            st->pid, st->start_real_ns / 1e9, st->start_real_ns / 1e9 + dur, dur, st->busy_ns / 1e9);
    XS_U64(f, "requests", st->requests);         fputc(',', f);
    XS_U64(f, "inflight_max", st->inflight_max); fputc(',', f);

    static const char* kinds[4] = {"other", "read", "write", "meta"};
    fprintf(f, "\"ops\":[");
    int first = 1;
    for (int o = 0; o < XPN_STATS_NOPS; o++) {
        const struct xpn_stats_op* op = &st->op[o];
        if (op->count == 0) continue;
        char name[XPN_STATS_NAMELEN + 1];
        memcpy(name, st->op_name[o], XPN_STATS_NAMELEN);
        name[XPN_STATS_NAMELEN] = '\0';
        fprintf(f, "%s{\"name\":", first ? "" : ",");
        xpn_stats_json_str(f, name[0] ? name : "?");
        fprintf(f, ",\"kind\":\"%s\",\"count\":%llu,\"errors\":%llu,\"time_s\":%.6f,\"max_s\":%.6f,\"bytes\":%llu}",
                kinds[st->op_kind[o] & 3], (unsigned long long)op->count, (unsigned long long)op->errors,
                op->time_ns / 1e9, op->max_ns / 1e9, (unsigned long long)op->bytes);
        first = 0;
    }
    fprintf(f, "],");
    xpn_stats_json_arr(f, "read_sizes", st->read_sizes, XPN_STATS_NSIZES);   fputc(',', f);
    xpn_stats_json_arr(f, "write_sizes", st->write_sizes, XPN_STATS_NSIZES); fputc(',', f);

    static const char* layers[XPN_STATS_NLAYERS] = {"storage_read", "storage_write", "storage_meta", "storage_sync", "net_recv", "net_send"};
    fprintf(f, "\"layers\":{");
    for (int l = 0; l < XPN_STATS_NLAYERS; l++) {
        const struct xpn_stats_layer* y = &st->layer[l];
        fprintf(f, "%s\"%s\":{\"count\":%llu,\"bytes\":%llu,\"time_s\":%.6f,\"errors\":%llu}", l ? "," : "", layers[l],
                (unsigned long long)y->count, (unsigned long long)y->bytes, y->time_ns / 1e9, (unsigned long long)y->errors);
    }
    fprintf(f, "},");

    const struct xpn_stats_files* fs = &st->files;
    fprintf(f, "\"files\":{");
    XS_U64(f, "opens", fs->opens);         fputc(',', f);
    XS_U64(f, "creates", fs->creates);     fputc(',', f);
    XS_U64(f, "truncates", fs->truncates); fputc(',', f);
    XS_U64(f, "appends", fs->appends);     fputc(',', f);
    XS_U64(f, "rdonly", fs->rdonly);       fputc(',', f);
    XS_U64(f, "wronly", fs->wronly);       fputc(',', f);
    XS_U64(f, "rdwr", fs->rdwr);           fputc(',', f);
    XS_U64(f, "closes", fs->closes);       fputc(',', f);
    XS_U64(f, "open_max", fs->open_max);   fputc(',', f);
    XS_U64(f, "sessions_none", fs->sessions_none);           fputc(',', f);
    XS_U64(f, "sessions_read", fs->sessions_read);           fputc(',', f);
    XS_U64(f, "sessions_write", fs->sessions_write);         fputc(',', f);
    XS_U64(f, "sessions_readwrite", fs->sessions_readwrite); fputc(',', f);
    xpn_stats_json_arr(f, "size_at_open_hist", fs->size_at_open_hist, XPN_STATS_NHIST);   fputc(',', f);
    xpn_stats_json_arr(f, "size_at_close_hist", fs->size_at_close_hist, XPN_STATS_NHIST); fputc(',', f);
    xpn_stats_json_arr(f, "session_bytes_hist", fs->session_bytes_hist, XPN_STATS_NHIST); fputc(',', f);
    XS_U64(f, "max_file_size", fs->max_file_size);
    fprintf(f, "},");

    fprintf(f, "\"partitions\":[");
    first = 1;
    for (int i = 0; i < XPN_STATS_NPARTS; i++) {
        const struct xpn_stats_part* p = &st->part[i];
        if (p->id == 0) continue;
        fprintf(f, "%s{\"name\":", first ? "" : ",");
        xpn_stats_json_str(f, p->name);
        fprintf(f, ",\"block_size\":%llu,\"replication_level\":%llu,\"nservers\":%llu,\"local_server\":%lld,",
                (unsigned long long)p->block_size, (unsigned long long)p->replication_level,
                (unsigned long long)p->nservers, (long long)p->locality - 1);
        xpn_stats_json_access(f, "read", &p->access[0]);  fputc(',', f);
        xpn_stats_json_access(f, "write", &p->access[1]); fputc(',', f);
        int ns = (int)p->nservers;
        if (ns > XPN_STATS_NSERV) ns = XPN_STATS_NSERV;
        fprintf(f, "\"servers\":[");
        for (int j = 0; j < ns; j++) {
            const struct xpn_stats_server* sv = &p->server[j];
            fprintf(f, "%s[%llu,%llu,%llu,%llu]", j ? "," : "", (unsigned long long)sv->read_reqs,
                    (unsigned long long)sv->read_bytes, (unsigned long long)sv->write_reqs, (unsigned long long)sv->write_bytes);
        }
        fprintf(f, "]}");
        first = 0;
    }
    fprintf(f, "]}\n");

    if (fclose(f) == 0) {
        rename(tmp, path);
    } else {
        unlink(tmp);
    }
}

/*
 *  The segment is marked as finished. If an xpn_monitor is running it is
 *  kept, and the monitor reads the final values and removes it; otherwise it
 *  is removed now (xpn_stats_clean_stale() of the next process removes the
 *  ones of processes killed by a signal).
 */
void xpn_stats_finalize(void)
{
    pthread_mutex_lock(&xpn_stats_mutex);

    struct xpn_stats* st = xpn_stats_shm;
    if (st != NULL) {
        xpn_stats_shm = NULL;
        st->end_mono_ns = xpn_stats_now();
        __atomic_store_n(&st->exited, 1, __ATOMIC_RELEASE);
        xpn_stats_write_report(st);
        // not unmapped: other threads may still be finishing an operation
        if (xpn_stats_path[0] != '\0' && !xpn_stats_monitor_running()) {
            unlink(xpn_stats_path);
        }
    }

    pthread_mutex_unlock(&xpn_stats_mutex);
}

/* ................................................................... */
