
  /*
   *  Copyright 2000-2026 The Expand Team.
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

/*
 *  xpn_monitor: per-node resource monitor.
 *
 *  It samples /proc and /sys every <interval> seconds (CPU, memory, VM, PSI,
 *  disks, filesystems, network, InfiniBand, TCP, thermal and the processes
 *  being tracked: xpn_server, the application, ...) and writes one JSON object
 *  per line (JSON Lines). Optionally every record is also sent by UDP to
 *  xpn_monitor_viewer.py for real-time visualization.
 *
 *  It only depends on libc, so it can be copied to and run in any Linux node.
 *  See README.md in this directory for the record format.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <math.h>
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/socket.h>
#include <sys/mman.h>


/* ... Constants ........................................................... */

#define XPNMON_VERSION   "1.0"
#define XPNMON_SCHEMA    1

#define NAME_LEN         64
#define MAX_LIST         64        /* -p, -n, -d, -T */
#define MAX_CTR          20        /* counters per named entry */
#define UDP_MAX          65000
#define META_RESEND      60        /* resend meta by UDP every N samples */


/* ... Small helpers ....................................................... */

static double now_mono ( void )
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double now_real ( void )
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

// read a whole (small) file into buf, returns length or -1
static ssize_t read_file ( const char *path, char *buf, size_t size )
{
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return -1;
  }

  size_t  len = 0;
  ssize_t n;
  while (len < size - 1 && (n = read(fd, buf + len, size - 1 - len)) > 0) {
    len += n;
  }
  close(fd);
  buf[len] = '\0';
  return (ssize_t) len;
}

static int read_ull ( const char *path, unsigned long long *val )
{
  char buf[64];
  if (read_file(path, buf, sizeof(buf)) <= 0) {
    return -1;
  }
  char *end;
  errno = 0;
  *val = strtoull(buf, &end, 10);
  return (errno != 0 || end == buf) ? -1 : 0;
}

static void strip_nl ( char *s )
{
  size_t n = strlen(s);
  while (n > 0 && (s[n-1] == '\n' || s[n-1] == ' ')) {
    s[--n] = '\0';
  }
}


/* ... JSON writer ......................................................... */

typedef struct {
  char  *s;
  size_t len, cap;
  int    depth;
  int    need_comma[32];
} jbuf_t;

static void jb_reserve ( jbuf_t *j, size_t n )
{
  if (j->len + n + 1 <= j->cap) {
    return;
  }
  size_t c = (j->cap > 0) ? j->cap : 16384;
  while (j->len + n + 1 > c) {
    c *= 2;
  }
  char *p = realloc(j->s, c);
  if (p == NULL) {
    perror("xpn_monitor: realloc");
    exit(1);
  }
  j->s   = p;
  j->cap = c;
}

static void jb_raw ( jbuf_t *j, const char *s, size_t n )
{
  jb_reserve(j, n);
  memcpy(j->s + j->len, s, n);
  j->len += n;
  j->s[j->len] = '\0';
}

static void jb_printf ( jbuf_t *j, const char *fmt, ... )
{
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  jb_reserve(j, n);
  vsnprintf(j->s + j->len, n + 1, fmt, ap2);
  va_end(ap2);
  j->len += n;
}

static void jb_reset ( jbuf_t *j )
{
  j->len   = 0;
  j->depth = 0;
  j->need_comma[0] = 0;
  jb_reserve(j, 0);
  j->s[0] = '\0';
}

static void jb_strval ( jbuf_t *j, const char *s )
{
  jb_raw(j, "\"", 1);
  for (const unsigned char *p = (const unsigned char *) s; *p; p++)
  {
    if      (*p == '"')  jb_raw(j, "\\\"", 2);
    else if (*p == '\\') jb_raw(j, "\\\\", 2);
    else if (*p == '\n') jb_raw(j, "\\n", 2);
    else if (*p == '\t') jb_raw(j, "\\t", 2);
    else if (*p <  0x20 || *p == 0x7f) jb_printf(j, "\\u%04x", *p);
    else    jb_raw(j, (const char *) p, 1);
  }
  jb_raw(j, "\"", 1);
}

// comma + "key": (key == NULL for array elements)
static void jb_key ( jbuf_t *j, const char *k )
{
  if (j->need_comma[j->depth]) {
    jb_raw(j, ",", 1);
  }
  j->need_comma[j->depth] = 1;
  if (k != NULL) {
    jb_strval(j, k);
    jb_raw(j, ":", 1);
  }
}

static void jb_open ( jbuf_t *j, const char *k, char c )
{
  jb_key(j, k);
  jb_raw(j, &c, 1);
  j->depth++;
  j->need_comma[j->depth] = 0;
}

static void jb_close ( jbuf_t *j, char c )
{
  j->depth--;
  jb_raw(j, &c, 1);
}

#define jb_obj(j,k)   jb_open((j),(k),'{')
#define jb_arr(j,k)   jb_open((j),(k),'[')
#define jb_oend(j)    jb_close((j),'}')
#define jb_aend(j)    jb_close((j),']')

static void jb_str ( jbuf_t *j, const char *k, const char *v )
{
  jb_key(j, k);
  jb_strval(j, v);
}

static void jb_u64 ( jbuf_t *j, const char *k, unsigned long long v )
{
  jb_key(j, k);
  jb_printf(j, "%llu", v);
}

static void jb_i64 ( jbuf_t *j, const char *k, long long v )
{
  jb_key(j, k);
  jb_printf(j, "%lld", v);
}

// number with <prec> decimals, NaN/Inf -> null; trailing zeros removed
static void jb_num ( jbuf_t *j, const char *k, double v, int prec )
{
  jb_key(j, k);
  if (!isfinite(v)) {
    jb_raw(j, "null", 4);
    return;
  }

  char buf[64];
  int n = snprintf(buf, sizeof(buf), "%.*f", prec, v);
  if (prec > 0) {
    while (n > 1 && buf[n-1] == '0') n--;
    if (buf[n-1] == '.') n--;
  }
  if (n == 2 && buf[0] == '-' && buf[1] == '0') {   // "-0"
    buf[0] = '0';
    n = 1;
  }
  jb_raw(j, buf, n);
}


/* ... Named counter tables (deltas between samples) ....................... */

typedef struct {
  char               name[NAME_LEN];
  unsigned long long v[MAX_CTR];      // last value
  unsigned long long base[MAX_CTR];   // value when first seen
  int                n;
} ctr_t;

typedef struct {
  ctr_t *e;
  int    n, cap;
} ctrtab_t;

static ctr_t *ctr_find ( ctrtab_t *t, const char *name, int *is_new )
{
  for (int i = 0; i < t->n; i++) {
    if (strcmp(t->e[i].name, name) == 0) {
      *is_new = 0;
      return &t->e[i];
    }
  }

  if (t->n == t->cap) {
    t->cap = (t->cap > 0) ? t->cap * 2 : 32;
    t->e   = realloc(t->e, t->cap * sizeof(ctr_t));
    if (t->e == NULL) {
      perror("xpn_monitor: realloc");
      exit(1);
    }
  }
  ctr_t *c = &t->e[t->n++];
  memset(c, 0, sizeof(*c));
  snprintf(c->name, sizeof(c->name), "%s", name);
  *is_new = 1;
  return c;
}

/*
 *  Stores the new values of entry <name> and returns in d[] the increments
 *  since the previous sample. Returns 0 when it is the first time (no deltas).
 */
static int ctr_update ( ctrtab_t *t, const char *name, const unsigned long long *v, int n, unsigned long long *d )
{
  int is_new;
  ctr_t *c = ctr_find(t, name, &is_new);

  for (int i = 0; i < n; i++)
  {
    if (is_new) {
      c->base[i] = v[i];
      d[i] = 0;
    } else {
      d[i] = (v[i] >= c->v[i]) ? v[i] - c->v[i] : 0;   // counter reset/wrap -> 0
      if (v[i] < c->base[i]) c->base[i] = v[i];
    }
    c->v[i] = v[i];
  }
  c->n = n;
  return !is_new;
}

static unsigned long long ctr_since_start ( ctrtab_t *t, const char *name, int i )
{
  int is_new;
  ctr_t *c = ctr_find(t, name, &is_new);
  return is_new ? 0 : c->v[i] - c->base[i];
}

// rate of a single named counter
static ctrtab_t scalars;

static double scalar_rate ( const char *name, unsigned long long v, double dt )
{
  unsigned long long d;
  if (!ctr_update(&scalars, name, &v, 1, &d) || dt <= 0) {
    return NAN;
  }
  return d / dt;
}


/* ... Options ............................................................. */

static struct {
  double  interval;
  double  duration;
  char   *output;
  int     append;
  char   *udp;
  int     quiet;
  int     per_core;
  int     all_disks;
  int     only_paths;
  int     no_lo;
  int     no_xpn;
  int     xpn_only;
  pid_t   pids[MAX_LIST];   int npids;
  char   *names[MAX_LIST];  int nnames;
  char   *paths[MAX_LIST];  int npaths;
  char   *tags[MAX_LIST];   int ntags;
  char  **cmd;
} opt = {
  .interval = 1.0,
  .per_core = 1,
};

static char   hostname[256];
static long   clk_tck;
static long   page_size;
static int    ncpus;
static pid_t  self_pid;
static pid_t  child_pid = 0;
static char   child_group[NAME_LEN];

static volatile sig_atomic_t stop_signal = 0;
static volatile sig_atomic_t child_event = 0;


/* ... CPU / system ........................................................ */

typedef struct { unsigned long long v[8]; int valid; } cpuctr_t;
static cpuctr_t *cpu_prev;    // [0] = total, [1+i] = cpu i
static int       cpu_slots;

static void cpu_json ( jbuf_t *j, const char *k, const unsigned long long *cur, cpuctr_t *prev, int full )
{
  // user nice system idle iowait irq softirq steal
  unsigned long long d[8], tot = 0;
  for (int i = 0; i < 8; i++) {
    d[i] = (prev->valid && cur[i] >= prev->v[i]) ? cur[i] - prev->v[i] : 0;
    tot += d[i];
    prev->v[i] = cur[i];
  }
  int ok = prev->valid && tot > 0;
  prev->valid = 1;

  double busy = ok ? 100.0 * (tot - d[3] - d[4]) / tot : NAN;
  if (!full) {
    jb_num(j, k, busy, 1);
    return;
  }

  jb_obj(j, k);
  jb_num(j, "usage_pct",   busy, 2);
  jb_num(j, "user_pct",    ok ? 100.0 * (d[0] + d[1]) / tot : NAN, 2);
  jb_num(j, "system_pct",  ok ? 100.0 * (d[2] + d[5] + d[6]) / tot : NAN, 2);
  jb_num(j, "iowait_pct",  ok ? 100.0 * d[4] / tot : NAN, 2);
  jb_num(j, "steal_pct",   ok ? 100.0 * d[7] / tot : NAN, 2);
  jb_num(j, "idle_pct",    ok ? 100.0 * d[3] / tot : NAN, 2);
}

static void collect_cpu_sys ( jbuf_t *j, double dt )
{
  static char buf[1 << 20];
  if (read_file("/proc/stat", buf, sizeof(buf)) <= 0) {
    return;
  }

  unsigned long long total[8] = {0};
  unsigned long long ctxt = 0, intr = 0, forks = 0, running = 0, blocked = 0;
  unsigned long long *core = calloc((size_t) cpu_slots * 8, sizeof(unsigned long long));
  char *present = calloc(cpu_slots, 1);
  int maxcpu = -1;

  for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n"))
  {
    unsigned long long v[8] = {0};
    int id;

    if (strncmp(line, "cpu ", 4) == 0) {
      sscanf(line + 4, "%llu %llu %llu %llu %llu %llu %llu %llu", &total[0], &total[1], &total[2], &total[3], &total[4], &total[5], &total[6], &total[7]);
    }
    else if (strncmp(line, "cpu", 3) == 0 &&
             sscanf(line + 3, "%d %llu %llu %llu %llu %llu %llu %llu %llu", &id, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) >= 5) {
      if (id >= 0 && id < cpu_slots - 1) {
        memcpy(&core[id * 8], v, sizeof(v));
        present[id] = 1;
        if (id > maxcpu) maxcpu = id;
      }
    }
    else if (strncmp(line, "intr ", 5) == 0)          sscanf(line + 5,  "%llu", &intr);
    else if (strncmp(line, "ctxt ", 5) == 0)          sscanf(line + 5,  "%llu", &ctxt);
    else if (strncmp(line, "processes ", 10) == 0)    sscanf(line + 10, "%llu", &forks);
    else if (strncmp(line, "procs_running ", 14) == 0) sscanf(line + 14, "%llu", &running);
    else if (strncmp(line, "procs_blocked ", 14) == 0) sscanf(line + 14, "%llu", &blocked);
  }

  cpu_json(j, "cpu", total, &cpu_prev[0], 1);

  // average / max frequency
  double fsum = 0, fmax = 0;
  int    fn = 0;
  for (int i = 0; i <= maxcpu; i++) {
    char path[128];
    unsigned long long khz;
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", i);
    if (present[i] && read_ull(path, &khz) == 0) {
      fsum += khz / 1000.0;
      if (khz / 1000.0 > fmax) fmax = khz / 1000.0;
      fn++;
    }
  }
  if (fn > 0) {
    jb_num(j, "freq_mhz_avg", fsum / fn, 0);
    jb_num(j, "freq_mhz_max", fmax, 0);
  }

  if (opt.per_core)
  {
    jb_arr(j, "cores_pct");
    for (int i = 0; i <= maxcpu; i++) {
      if (present[i]) cpu_json(j, NULL, &core[i * 8], &cpu_prev[1 + i], 0);
      else            jb_num(j, NULL, NAN, 0);
    }
    jb_aend(j);
  }
  jb_oend(j);   // cpu

  // system
  char la[256];
  double l1 = NAN, l5 = NAN, l15 = NAN;
  int nrun = 0, nthreads = 0;
  if (read_file("/proc/loadavg", la, sizeof(la)) > 0) {
    sscanf(la, "%lf %lf %lf %d/%d", &l1, &l5, &l15, &nrun, &nthreads);
  }

  jb_obj(j, "sys");
  jb_num(j, "load1",  l1,  2);
  jb_num(j, "load5",  l5,  2);
  jb_num(j, "load15", l15, 2);
  jb_u64(j, "procs_running", running);
  jb_u64(j, "procs_blocked", blocked);
  jb_i64(j, "threads", nthreads);
  jb_num(j, "ctxt_per_s",  scalar_rate("ctxt",  ctxt,  dt), 0);
  jb_num(j, "intr_per_s",  scalar_rate("intr",  intr,  dt), 0);
  jb_num(j, "forks_per_s", scalar_rate("forks", forks, dt), 1);

  char fnr[128];
  unsigned long long fa = 0, ff = 0, fm = 0;
  if (read_file("/proc/sys/fs/file-nr", fnr, sizeof(fnr)) > 0 && sscanf(fnr, "%llu %llu %llu", &fa, &ff, &fm) == 3) {
    jb_u64(j, "open_files", fa - ff);
    jb_u64(j, "max_files",  fm);
  }

  double up = NAN;
  if (read_file("/proc/uptime", fnr, sizeof(fnr)) > 0) {
    sscanf(fnr, "%lf", &up);
  }
  jb_num(j, "uptime_s", up, 0);
  jb_oend(j);   // sys

  free(core);
  free(present);
}


/* ... Memory / VM / pressure .............................................. */

static void collect_mem ( jbuf_t *j, double dt )
{
  static const char *keys[] = {
    "MemTotal", "MemFree", "MemAvailable", "Buffers", "Cached", "SwapCached",
    "Active", "Inactive", "Dirty", "Writeback", "Shmem", "Slab", "SReclaimable",
    "SwapTotal", "SwapFree", "Committed_AS", "Mapped", "AnonPages", NULL
  };
  unsigned long long val[32] = {0};
  char buf[8192];

  if (read_file("/proc/meminfo", buf, sizeof(buf)) > 0)
  {
    for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n")) {
      for (int i = 0; keys[i] != NULL; i++) {
        size_t kl = strlen(keys[i]);
        if (strncmp(line, keys[i], kl) == 0 && line[kl] == ':') {
          val[i] = strtoull(line + kl + 1, NULL, 10) * 1024ULL;   // kB -> bytes
        }
      }
    }
  }

  #define MV(name) val[ ({ int _i = 0; while (strcmp(keys[_i], name) != 0) _i++; _i; }) ]
  unsigned long long total = MV("MemTotal");
  unsigned long long avail = MV("MemAvailable");
  unsigned long long used  = (total > avail) ? total - avail : 0;
  unsigned long long swapu = MV("SwapTotal") - MV("SwapFree");

  jb_obj(j, "mem");
  jb_u64(j, "total",        total);
  jb_u64(j, "used",         used);
  jb_num(j, "used_pct",     total ? 100.0 * used / total : NAN, 2);
  jb_u64(j, "free",         MV("MemFree"));
  jb_u64(j, "available",    avail);
  jb_u64(j, "buffers",      MV("Buffers"));
  jb_u64(j, "cached",       MV("Cached"));
  jb_u64(j, "active",       MV("Active"));
  jb_u64(j, "inactive",     MV("Inactive"));
  jb_u64(j, "anon",         MV("AnonPages"));
  jb_u64(j, "mapped",       MV("Mapped"));
  jb_u64(j, "shmem",        MV("Shmem"));
  jb_u64(j, "slab",         MV("Slab"));
  jb_u64(j, "slab_reclaimable", MV("SReclaimable"));
  jb_u64(j, "dirty",        MV("Dirty"));
  jb_u64(j, "writeback",    MV("Writeback"));
  jb_u64(j, "committed",    MV("Committed_AS"));
  jb_u64(j, "swap_total",   MV("SwapTotal"));
  jb_u64(j, "swap_used",    swapu);
  jb_u64(j, "swap_cached",  MV("SwapCached"));
  jb_oend(j);
  #undef MV

  // VM events
  static const char *vmkeys[] = { "pgpgin", "pgpgout", "pswpin", "pswpout", "pgfault", "pgmajfault", "oom_kill", NULL };
  static char vbuf[65536];
  unsigned long long vv[8] = {0};
  int found[8] = {0};
  if (read_file("/proc/vmstat", vbuf, sizeof(vbuf)) > 0)
  {
    for (char *line = strtok(vbuf, "\n"); line != NULL; line = strtok(NULL, "\n")) {
      for (int i = 0; vmkeys[i] != NULL; i++) {
        size_t kl = strlen(vmkeys[i]);
        if (strncmp(line, vmkeys[i], kl) == 0 && line[kl] == ' ') {
          vv[i] = strtoull(line + kl + 1, NULL, 10);
          found[i] = 1;
        }
      }
    }
  }

  jb_obj(j, "vm");
  // pgpgin/pgpgout are in KiB
  jb_num(j, "pagein_Bps",     found[0] ? scalar_rate("pgpgin",  vv[0], dt) * 1024 : NAN, 0);
  jb_num(j, "pageout_Bps",    found[1] ? scalar_rate("pgpgout", vv[1], dt) * 1024 : NAN, 0);
  jb_num(j, "swapin_per_s",   found[2] ? scalar_rate("pswpin",  vv[2], dt) : NAN, 1);
  jb_num(j, "swapout_per_s",  found[3] ? scalar_rate("pswpout", vv[3], dt) : NAN, 1);
  jb_num(j, "faults_per_s",   found[4] ? scalar_rate("pgfault", vv[4], dt) : NAN, 0);
  jb_num(j, "majfaults_per_s",found[5] ? scalar_rate("pgmajfault", vv[5], dt) : NAN, 1);
  if (found[6]) jb_u64(j, "oom_kills", vv[6]);
  jb_oend(j);

  // Pressure Stall Information (Linux >= 4.20)
  static const char *psi[] = { "cpu", "memory", "io", NULL };
  int opened = 0;
  for (int i = 0; psi[i] != NULL; i++)
  {
    char path[64], pb[512];
    snprintf(path, sizeof(path), "/proc/pressure/%s", psi[i]);
    if (read_file(path, pb, sizeof(pb)) <= 0) {
      continue;
    }
    if (!opened) {
      jb_obj(j, "psi");
      opened = 1;
    }

    double some = NAN, full = NAN;
    char *p;
    if ((p = strstr(pb, "some avg10=")) != NULL) some = atof(p + 11);
    if ((p = strstr(pb, "full avg10=")) != NULL) full = atof(p + 11);

    jb_obj(j, psi[i]);
    jb_num(j, "some_avg10", some, 2);
    if (!isnan(full)) jb_num(j, "full_avg10", full, 2);
    jb_oend(j);
  }
  if (opened) jb_oend(j);
}


/* ... Disks ............................................................... */

static ctrtab_t disks;

static int disk_wanted ( const char *name )
{
  if (strncmp(name, "loop", 4) == 0 || strncmp(name, "ram", 3) == 0) {
    return 0;
  }
  if (opt.all_disks) {
    return 1;
  }

  // whole devices only (/sys/block/<name>), '/' is written as '!' in sysfs
  char path[PATH_MAX], sys[NAME_LEN];
  snprintf(sys, sizeof(sys), "%s", name);
  for (char *p = sys; *p; p++) if (*p == '/') *p = '!';
  snprintf(path, sizeof(path), "/sys/block/%s", sys);
  return access(path, F_OK) == 0;
}

static void collect_disks ( jbuf_t *j, double dt )
{
  static char buf[1 << 18];
  jb_arr(j, "disks");
  if (read_file("/proc/diskstats", buf, sizeof(buf)) <= 0) {
    jb_aend(j);
    return;
  }

  for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n"))
  {
    unsigned int major, minor;
    char name[NAME_LEN];
    // rd_ios rd_merges rd_sectors rd_ticks wr_ios wr_merges wr_sectors wr_ticks in_flight io_ticks time_in_queue
    unsigned long long v[11] = {0}, d[11];

    int n = sscanf(line, "%u %u %63s %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &major, &minor, name, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10]);
    if (n < 14 || !disk_wanted(name)) {
      continue;
    }
    if (v[0] + v[4] == 0) {   // never used
      continue;
    }

    int ok = ctr_update(&disks, name, v, 11, d) && dt > 0;
    double ms  = dt * 1000.0;
    double ios = (double) d[0] + d[4];

    jb_obj(j, NULL);
    jb_str(j, "name", name);
    jb_num(j, "read_Bps",   ok ? d[2] * 512.0 / dt : NAN, 0);
    jb_num(j, "write_Bps",  ok ? d[6] * 512.0 / dt : NAN, 0);
    jb_num(j, "read_iops",  ok ? d[0] / dt : NAN, 1);
    jb_num(j, "write_iops", ok ? d[4] / dt : NAN, 1);
    jb_num(j, "util_pct",   ok ? fmin(100.0, 100.0 * d[9] / ms) : NAN, 1);
    jb_num(j, "await_ms",   ok ? (ios > 0 ? (d[3] + d[7]) / ios : 0) : NAN, 2);
    jb_num(j, "queue",      ok ? d[10] / ms : NAN, 2);
    jb_u64(j, "in_flight",  v[8]);
    jb_u64(j, "read_bytes",  ctr_since_start(&disks, name, 2) * 512ULL);
    jb_u64(j, "write_bytes", ctr_since_start(&disks, name, 6) * 512ULL);
    jb_oend(j);
  }
  jb_aend(j);
}


/* ... Filesystems ......................................................... */

static void unescape_mount ( char *s )   // "\040" -> ' '
{
  char *w = s;
  for (char *r = s; *r; ) {
    if (r[0] == '\\' && isdigit((unsigned char) r[1]) && isdigit((unsigned char) r[2]) && isdigit((unsigned char) r[3])) {
      *w++ = (char) ((r[1] - '0') * 64 + (r[2] - '0') * 8 + (r[3] - '0'));
      r += 4;
    } else {
      *w++ = *r++;
    }
  }
  *w = '\0';
}

static int fs_type_wanted ( const char *src, const char *type )
{
  static const char *net[] = { "nfs", "nfs4", "lustre", "gpfs", "beegfs", "cifs", "smb3", "ceph", "glusterfs", "orangefs", "pvfs2", NULL };

  for (int i = 0; net[i] != NULL; i++) {
    if (strcmp(type, net[i]) == 0) return 1;
  }
  if (strncmp(type, "fuse.", 5) == 0) {
    return strcmp(type, "fuse.portal") != 0 && strcmp(type, "fuse.gvfsd-fuse") != 0;
  }
  if (strcmp(type, "squashfs") == 0) {
    return 0;
  }
  return src[0] == '/' && strncmp(src, "/dev/loop", 9) != 0;
}

static void fs_json ( jbuf_t *j, const char *path, const char *dev, const char *type )
{
  struct statvfs s;
  if (statvfs(path, &s) != 0 || s.f_blocks == 0) {
    return;
  }

  unsigned long long bs    = s.f_frsize ? s.f_frsize : s.f_bsize;
  unsigned long long total = s.f_blocks * bs;
  unsigned long long avail = s.f_bavail * bs;
  unsigned long long used  = (s.f_blocks - s.f_bfree) * bs;

  jb_obj(j, NULL);
  jb_str(j, "path", path);
  if (dev  != NULL) jb_str(j, "dev",  dev);
  if (type != NULL) jb_str(j, "type", type);
  jb_u64(j, "total", total);
  jb_u64(j, "used",  used);
  jb_u64(j, "avail", avail);
  jb_num(j, "used_pct", (used + avail) ? 100.0 * used / (used + avail) : NAN, 2);
  if (s.f_files > 0) {
    jb_u64(j, "inodes_total", s.f_files);
    jb_u64(j, "inodes_used",  s.f_files - s.f_ffree);
  }
  jb_oend(j);
}

static void collect_fs ( jbuf_t *j )
{
  jb_arr(j, "fs");

  for (int i = 0; i < opt.npaths; i++) {
    fs_json(j, opt.paths[i], NULL, NULL);
  }

  if (!opt.only_paths)
  {
    FILE *f = fopen("/proc/self/mounts", "re");
    static char seen[64][1024];
    int   nseen = 0;
    char  line[4096];

    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
    {
      char src[1024], mnt[1024], type[128];
      if (sscanf(line, "%1023s %1023s %127s", src, mnt, type) != 3 || !fs_type_wanted(src, type)) {
        continue;
      }
      unescape_mount(mnt);

      int dup = 0;   // same device mounted several times (bind mounts, btrfs subvolumes)
      for (int k = 0; k < nseen; k++) {
        if (strcmp(seen[k], src) == 0) dup = 1;
      }
      if (dup) {
        continue;
      }
      if (nseen < 64) {
        snprintf(seen[nseen++], sizeof(seen[0]), "%s", src);
      }
      fs_json(j, mnt, src, type);
    }
    if (f != NULL) fclose(f);
  }

  jb_aend(j);
}


/* ... Network ............................................................. */

static ctrtab_t nets;
static ctrtab_t ibs;

static void collect_net ( jbuf_t *j, double dt )
{
  char buf[65536];
  jb_arr(j, "net");

  if (read_file("/proc/net/dev", buf, sizeof(buf)) > 0)
  {
    int lineno = 0;
    for (char *line = strtok(buf, "\n"); line != NULL; line = strtok(NULL, "\n"))
    {
      if (lineno++ < 2) {
        continue;
      }
      char *colon = strchr(line, ':');
      if (colon == NULL) {
        continue;
      }
      *colon = '\0';
      char *name = line;
      while (*name == ' ') name++;
      if (opt.no_lo && strcmp(name, "lo") == 0) {
        continue;
      }

      // rx: bytes packets errs drop fifo frame compressed multicast | tx: bytes packets errs drop fifo colls carrier compressed
      unsigned long long v[16] = {0}, d[16];
      if (sscanf(colon + 1, "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                 &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11], &v[12], &v[13], &v[14], &v[15]) != 16) {
        continue;
      }
      if (v[1] + v[9] == 0) {   // never used
        continue;
      }

      int ok = ctr_update(&nets, name, v, 16, d) && dt > 0;

      jb_obj(j, NULL);
      jb_str(j, "name", name);
      jb_num(j, "rx_Bps",   ok ? d[0] / dt : NAN, 0);
      jb_num(j, "tx_Bps",   ok ? d[8] / dt : NAN, 0);
      jb_num(j, "rx_pps",   ok ? d[1] / dt : NAN, 1);
      jb_num(j, "tx_pps",   ok ? d[9] / dt : NAN, 1);
      jb_num(j, "errs_per_s",  ok ? (d[2] + d[10]) / dt : NAN, 2);
      jb_num(j, "drops_per_s", ok ? (d[3] + d[11]) / dt : NAN, 2);
      jb_u64(j, "rx_bytes", ctr_since_start(&nets, name, 0));
      jb_u64(j, "tx_bytes", ctr_since_start(&nets, name, 8));

      char path[PATH_MAX];
      unsigned long long speed;
      snprintf(path, sizeof(path), "/sys/class/net/%s/speed", name);
      if (read_ull(path, &speed) == 0 && speed > 0 && speed < 10000000ULL) {
        jb_u64(j, "speed_mbps", speed);
        jb_num(j, "util_pct", ok ? 100.0 * fmax(d[0], d[8]) * 8 / dt / (speed * 1e6) : NAN, 2);
      }
      jb_oend(j);
    }
  }
  jb_aend(j);

  // InfiniBand / Omni-Path (counters in units of 4 bytes)
  DIR *ib = opendir("/sys/class/infiniband");
  if (ib != NULL)
  {
    jb_arr(j, "ib");
    struct dirent *dev;
    while ((dev = readdir(ib)) != NULL)
    {
      if (dev->d_name[0] == '.') continue;

      char pdir[PATH_MAX];
      snprintf(pdir, sizeof(pdir), "/sys/class/infiniband/%s/ports", dev->d_name);
      DIR *ports = opendir(pdir);
      struct dirent *port;
      while (ports != NULL && (port = readdir(ports)) != NULL)
      {
        if (port->d_name[0] == '.') continue;

        static const char *cn[] = { "port_rcv_data", "port_xmit_data", "port_rcv_packets", "port_xmit_packets" };
        unsigned long long v[4] = {0}, d[4];
        int nok = 0;
        for (int k = 0; k < 4; k++) {
          char path[PATH_MAX + 128];
          snprintf(path, sizeof(path), "%.3800s/%.200s/counters/%s", pdir, port->d_name, cn[k]);
          if (read_ull(path, &v[k]) == 0) nok++;
        }
        if (nok == 0) continue;

        char name[NAME_LEN];
        snprintf(name, sizeof(name), "%.40s:%.16s", dev->d_name, port->d_name);
        int ok = ctr_update(&ibs, name, v, 4, d) && dt > 0;

        jb_obj(j, NULL);
        jb_str(j, "name", name);
        jb_num(j, "rx_Bps", ok ? d[0] * 4.0 / dt : NAN, 0);
        jb_num(j, "tx_Bps", ok ? d[1] * 4.0 / dt : NAN, 0);
        jb_num(j, "rx_pps", ok ? d[2] / dt : NAN, 1);
        jb_num(j, "tx_pps", ok ? d[3] / dt : NAN, 1);
        jb_oend(j);
      }
      if (ports != NULL) closedir(ports);
    }
    closedir(ib);
    jb_aend(j);
  }

  // TCP
  char snmp[16384];
  if (read_file("/proc/net/snmp", snmp, sizeof(snmp)) > 0)
  {
    char *hdr = strstr(snmp, "\nTcp: ");
    char *val = (hdr != NULL) ? strstr(hdr + 1, "\nTcp: ") : NULL;
    if (hdr != NULL && val != NULL)
    {
      char *hend = strchr(hdr + 1, '\n');
      char *vend = strchr(val + 1, '\n');
      if (hend) *hend = '\0';
      if (vend) *vend = '\0';

      char *hs, *vs;
      char *h = strtok_r(hdr + 6, " ", &hs);
      char *v = strtok_r(val + 6, " ", &vs);

      jb_obj(j, "tcp");
      while (h != NULL && v != NULL)
      {
        unsigned long long x = strtoull(v, NULL, 10);
        char key[64];
        if (strcmp(h, "CurrEstab") == 0) {
          jb_u64(j, "established", x);
        } else if (strcmp(h, "ActiveOpens") == 0 || strcmp(h, "PassiveOpens") == 0 || strcmp(h, "InSegs") == 0 ||
                   strcmp(h, "OutSegs") == 0 || strcmp(h, "RetransSegs") == 0 || strcmp(h, "InErrs") == 0 ||
                   strcmp(h, "EstabResets") == 0) {
          snprintf(key, sizeof(key), "tcp_%s", h);
          char out[64];
          snprintf(out, sizeof(out), "%s_per_s", h);
          for (char *p = out; *p; p++) *p = (char) tolower((unsigned char) *p);
          jb_num(j, out, scalar_rate(key, x, dt), 1);
        }
        h = strtok_r(NULL, " ", &hs);
        v = strtok_r(NULL, " ", &vs);
      }
      jb_oend(j);
    }
  }
}


/* ... Thermal ............................................................. */

static void collect_thermal ( jbuf_t *j )
{
  DIR *d = opendir("/sys/class/thermal");
  if (d == NULL) {
    return;
  }

  int opened = 0;
  struct dirent *e;
  while ((e = readdir(d)) != NULL)
  {
    if (strncmp(e->d_name, "thermal_zone", 12) != 0) continue;

    char path[PATH_MAX], type[64] = "";
    unsigned long long mc;
    snprintf(path, sizeof(path), "/sys/class/thermal/%s/temp", e->d_name);
    if (read_ull(path, &mc) != 0) continue;
    snprintf(path, sizeof(path), "/sys/class/thermal/%s/type", e->d_name);
    read_file(path, type, sizeof(type));
    strip_nl(type);

    if (!opened) {
      jb_arr(j, "thermal");
      opened = 1;
    }
    jb_obj(j, NULL);
    jb_str(j, "zone", e->d_name);
    jb_str(j, "type", type);
    jb_num(j, "temp_c", mc / 1000.0, 1);
    jb_oend(j);
  }
  closedir(d);
  if (opened) jb_aend(j);
}


/* ... Processes ........................................................... */

typedef struct {
  pid_t  pid, ppid;
  char   comm[32];
  char   state;
  unsigned long long minflt, majflt, utime, stime, cutime, cstime, starttime, vsize, rss, threads;
  int    group;    // index in groups[], -1 = not tracked
} pinfo_t;

static char groups[MAX_LIST * 2 + 1][NAME_LEN];
static int  ngroups = 0;

static int group_id ( const char *name )
{
  for (int i = 0; i < ngroups; i++) {
    if (strcmp(groups[i], name) == 0) return i;
  }
  if (ngroups == (int) (sizeof(groups) / sizeof(groups[0]))) {
    return ngroups - 1;
  }
  snprintf(groups[ngroups], NAME_LEN, "%s", name);
  return ngroups++;
}

static int parse_stat ( pid_t pid, pinfo_t *p )
{
  char path[64], buf[2048];
  snprintf(path, sizeof(path), "/proc/%d/stat", (int) pid);
  if (read_file(path, buf, sizeof(buf)) <= 0) {
    return -1;
  }

  char *l = strchr(buf, '(');
  char *r = strrchr(buf, ')');
  if (l == NULL || r == NULL || r < l) {
    return -1;
  }

  memset(p, 0, sizeof(*p));
  p->pid = pid;
  size_t cl = (size_t) (r - l - 1);
  if (cl >= sizeof(p->comm)) cl = sizeof(p->comm) - 1;
  memcpy(p->comm, l + 1, cl);
  p->comm[cl] = '\0';

  int ppid;
  long long threads, rss, cutime, cstime;
  int n = sscanf(r + 2,
                 "%c %d %*d %*d %*d %*d %*u %llu %*u %llu %*u %llu %llu %lld %lld %*d %*d %lld %*d %llu %llu %lld",
                 &p->state, &ppid, &p->minflt, &p->majflt, &p->utime, &p->stime, &cutime, &cstime, &threads, &p->starttime, &p->vsize, &rss);
  if (n != 12) {
    return -1;
  }
  p->cutime  = (cutime > 0) ? (unsigned long long) cutime : 0;
  p->cstime  = (cstime > 0) ? (unsigned long long) cstime : 0;
  p->ppid    = ppid;
  p->threads = (unsigned long long) threads;
  p->rss     = (rss > 0) ? (unsigned long long) rss * page_size : 0;
  p->group   = -1;
  return 0;
}

static int name_matches ( const pinfo_t *p, const char *name )
{
  if (strcmp(p->comm, name) == 0) {
    return 1;
  }

  // comm is truncated to 15 chars: check argv[0] when the prefix matches
  if (strlen(name) >= 15 && strncmp(p->comm, name, 15) == 0)
  {
    char path[64], buf[4096];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int) p->pid);
    if (read_file(path, buf, sizeof(buf)) > 0) {
      const char *base = strrchr(buf, '/');
      return strcmp(base ? base + 1 : buf, name) == 0;
    }
  }
  return 0;
}

static int count_fds ( pid_t pid )
{
  char path[64];
  snprintf(path, sizeof(path), "/proc/%d/fd", (int) pid);
  DIR *d = opendir(path);
  if (d == NULL) {
    return -1;
  }
  int n = 0;
  struct dirent *e;
  while ((e = readdir(d)) != NULL) {
    if (e->d_name[0] != '.') n++;
  }
  closedir(d);
  return n;
}

/*
 *  Accounting of the tracked processes.
 *
 *  The per-group rates must include the processes that live less than one
 *  interval and must not count twice the children: when a process waits for a
 *  child, Linux adds the child's totals to the parent's cutime/cstime and to
 *  the parent's /proc/<pid>/io. So for every process we use cumulative counters
 *  (own + reaped children) and, when a tracked process disappears, what was
 *  already counted for it is discounted from the next jump of its parent.
 *  Processes created after the monitor started are counted from zero.
 */

#define PC_CPU     0     // utime+stime+cutime+cstime (ticks)
#define PC_RCHAR   1
#define PC_WCHAR   2
#define PC_SYSCR   3
#define PC_SYSCW   4
#define PC_RBYTES  5
#define PC_WBYTES  6
#define PC_CUM     7     // the ones above are cumulative with the reaped children
#define PC_OWNCPU  7     // utime+stime (ticks)
#define PC_VCTX    8
#define PC_NVCTX   9
#define PC_MINFLT  10
#define PC_MAJFLT  11
#define PC_N       12

typedef struct {
  pid_t  pid, ppid;
  unsigned long long starttime;
  unsigned long long last[PC_N];
  unsigned long long pending[PC_CUM];   // already counted, to discount from the parent
  int    has_io;
  int    alive;
} ptrack_t;

static ptrack_t *ptab  = NULL;
static int       nptab = 0, captab = 0;
static unsigned long long mon_start_ticks = 0;

static ptrack_t *ptrack_find ( pid_t pid, unsigned long long starttime )
{
  for (int i = 0; i < nptab; i++) {
    if (ptab[i].pid == pid && ptab[i].starttime == starttime) return &ptab[i];
  }
  return NULL;
}

static ptrack_t *ptrack_find_pid ( pid_t pid )
{
  for (int i = 0; i < nptab; i++) {
    if (ptab[i].pid == pid) return &ptab[i];
  }
  return NULL;
}

typedef struct {
  int    nprocs, nthreads;
  double rss;
  unsigned long long inc[PC_CUM];
} gsum_t;

static void collect_procs ( jbuf_t *j, double dt )
{
  if (opt.npids == 0 && opt.nnames == 0 && child_pid <= 0) {
    return;
  }

  char ub[128];
  double uptime = 0;
  if (read_file("/proc/uptime", ub, sizeof(ub)) > 0) {
    uptime = atof(ub);
  }

  // 1) all the processes of the node
  static pinfo_t *all = NULL;
  static int      cap = 0;
  int n = 0;

  DIR *d = opendir("/proc");
  struct dirent *e;
  while (d != NULL && (e = readdir(d)) != NULL)
  {
    if (!isdigit((unsigned char) e->d_name[0])) continue;
    if (n == cap) {
      cap = (cap > 0) ? cap * 2 : 1024;
      all = realloc(all, cap * sizeof(pinfo_t));
      if (all == NULL) {
        perror("xpn_monitor: realloc");
        exit(1);
      }
    }
    if (parse_stat((pid_t) atoi(e->d_name), &all[n]) == 0) n++;
  }
  if (d != NULL) closedir(d);

  // 2) roots: launched command, -p PIDs, -n names
  for (int i = 0; i < n; i++)
  {
    pinfo_t *p = &all[i];
    if (p->pid == self_pid) continue;

    char g[NAME_LEN];
    if (child_pid > 0 && p->pid == child_pid) {
      p->group = group_id(child_group);
      continue;
    }
    for (int k = 0; k < opt.npids && p->group < 0; k++) {
      if (p->pid == opt.pids[k]) {
        snprintf(g, sizeof(g), "pid:%d", (int) p->pid);
        p->group = group_id(g);
      }
    }
    for (int k = 0; k < opt.nnames && p->group < 0; k++) {
      if (name_matches(p, opt.names[k])) {
        p->group = group_id(opt.names[k]);
      }
    }
  }

  // 3) descendants inherit the group of their parent
  for (int changed = 1; changed; )
  {
    changed = 0;
    for (int i = 0; i < n; i++) {
      if (all[i].group >= 0 || all[i].pid == self_pid) continue;
      for (int k = 0; k < n; k++) {
        if (all[k].group >= 0 && all[k].pid == all[i].ppid) {
          all[i].group = all[k].group;
          changed = 1;
          break;
        }
      }
    }
  }

  // 4) tracked processes that are gone: what was counted for them is
  //    discounted from the parent, which receives their totals when it reaps them
  for (int i = 0; i < nptab; i++) ptab[i].alive = 0;
  for (int i = 0; i < n; i++) {
    if (all[i].group < 0) continue;
    ptrack_t *t = ptrack_find(all[i].pid, all[i].starttime);
    if (t != NULL) t->alive = 1;
  }
  for (int i = 0; i < nptab; )
  {
    if (ptab[i].alive) { i++; continue; }
    ptrack_t *parent = ptrack_find_pid(ptab[i].ppid);
    if (parent != NULL && parent->alive) {
      for (int k = 0; k < PC_CUM; k++) parent->pending[k] += ptab[i].last[k];
    }
    ptab[i] = ptab[--nptab];
  }

  // 5) details of the tracked processes
  gsum_t sum[MAX_LIST * 2 + 1];
  memset(sum, 0, sizeof(sum));

  jb_arr(j, "procs");
  for (int i = 0; i < n; i++)
  {
    pinfo_t *p = &all[i];
    if (p->group < 0) continue;

    // rchar wchar syscr syscw read_bytes write_bytes (needs same user or root)
    unsigned long long io[6] = {0};
    int has_io = 0;
    char path[64], buf[4096];
    snprintf(path, sizeof(path), "/proc/%d/io", (int) p->pid);
    if (read_file(path, buf, sizeof(buf)) > 0) {
      static const char *k[] = { "rchar: ", "wchar: ", "syscr: ", "syscw: ", "read_bytes: ", "write_bytes: " };
      for (int x = 0; x < 6; x++) {
        char *s = strstr(buf, k[x]);
        if (s != NULL && (s == buf || s[-1] == '\n')) io[x] = strtoull(s + strlen(k[x]), NULL, 10);
      }
      has_io = 1;
    }

    unsigned long long vctx = 0, nvctx = 0;
    snprintf(path, sizeof(path), "/proc/%d/status", (int) p->pid);
    if (read_file(path, buf, sizeof(buf)) > 0) {
      char *s;
      if ((s = strstr(buf, "\nvoluntary_ctxt_switches:"))    != NULL) vctx  = strtoull(s + 25, NULL, 10);
      if ((s = strstr(buf, "\nnonvoluntary_ctxt_switches:")) != NULL) nvctx = strtoull(s + 28, NULL, 10);
    }

    unsigned long long cur[PC_N] = {
      p->utime + p->stime + p->cutime + p->cstime,
      io[0], io[1], io[2], io[3], io[4], io[5],
      p->utime + p->stime, vctx, nvctx, p->minflt, p->majflt
    };

    // previous values: last sample, zero for a new process, or itself for a
    // process that already existed when the monitor started (no rates yet)
    unsigned long long prev[PC_N];
    double pdt = dt;
    int    ok  = (dt > 0);
    ptrack_t *t = ptrack_find(p->pid, p->starttime);

    if (t == NULL)
    {
      if (nptab == captab) {
        captab = (captab > 0) ? captab * 2 : 256;
        ptab   = realloc(ptab, captab * sizeof(ptrack_t));
        if (ptab == NULL) {
          perror("xpn_monitor: realloc");
          exit(1);
        }
      }
      t = &ptab[nptab++];
      memset(t, 0, sizeof(*t));
      t->pid       = p->pid;
      t->starttime = p->starttime;
      t->alive     = 1;

      double age = uptime - (double) p->starttime / clk_tck;
      if (mon_start_ticks > 0 && p->starttime >= mon_start_ticks && dt > 0) {
        memset(prev, 0, sizeof(prev));          // born after the monitor: count everything
        if (age < pdt) pdt = (age > 1.0 / clk_tck) ? age : 1.0 / clk_tck;
      } else {
        memcpy(prev, cur, sizeof(prev));        // baseline
        ok = 0;
      }
    }
    else
    {
      memcpy(prev, t->last, sizeof(prev));
      if (!has_io) {                           // io not readable (e.g. zombie): keep the last values
        for (int x = PC_RCHAR; x <= PC_WBYTES; x++) cur[x] = t->last[x];
      }
    }
    t->ppid = p->ppid;

    unsigned long long dd[PC_N];
    for (int x = 0; x < PC_N; x++) dd[x] = (cur[x] >= prev[x]) ? cur[x] - prev[x] : 0;
    memcpy(t->last, cur, sizeof(cur));
    t->has_io |= has_io;

    // group increments, without what was already counted for reaped children
    gsum_t *s = &sum[p->group];
    for (int x = 0; x < PC_CUM; x++) {
      unsigned long long take = (t->pending[x] < dd[x]) ? t->pending[x] : dd[x];
      t->pending[x] -= take;
      if (ok) s->inc[x] += dd[x] - take;
    }
    s->nprocs++;
    s->nthreads += (int) p->threads;
    s->rss      += p->rss;

    jb_obj(j, NULL);
    jb_i64(j, "pid",  p->pid);
    jb_i64(j, "ppid", p->ppid);
    jb_str(j, "name", p->comm);
    jb_str(j, "group", groups[p->group]);
    jb_key(j, "state");
    jb_printf(j, "\"%c\"", isalpha((unsigned char) p->state) ? p->state : '?');
    jb_num(j, "cpu_pct", ok ? 100.0 * dd[PC_OWNCPU] / clk_tck / pdt : NAN, 1);
    jb_u64(j, "rss",     p->rss);
    jb_u64(j, "vsize",   p->vsize);
    jb_u64(j, "threads", p->threads);
    int fds = count_fds(p->pid);
    if (fds >= 0) jb_i64(j, "fds", fds);
    jb_num(j, "minflt_per_s", ok ? dd[PC_MINFLT] / pdt : NAN, 0);
    jb_num(j, "majflt_per_s", ok ? dd[PC_MAJFLT] / pdt : NAN, 1);
    jb_num(j, "vctx_per_s",   ok ? dd[PC_VCTX]   / pdt : NAN, 0);
    jb_num(j, "nvctx_per_s",  ok ? dd[PC_NVCTX]  / pdt : NAN, 0);
    if (has_io)   // these include the reaped children of the process
    {
      jb_num(j, "read_Bps",    ok ? dd[PC_RBYTES] / pdt : NAN, 0);   // storage level
      jb_num(j, "write_Bps",   ok ? dd[PC_WBYTES] / pdt : NAN, 0);
      jb_num(j, "rchar_Bps",   ok ? dd[PC_RCHAR]  / pdt : NAN, 0);   // read()/recv() level (files + sockets)
      jb_num(j, "wchar_Bps",   ok ? dd[PC_WCHAR]  / pdt : NAN, 0);
      jb_num(j, "syscr_per_s", ok ? dd[PC_SYSCR]  / pdt : NAN, 0);
      jb_num(j, "syscw_per_s", ok ? dd[PC_SYSCW]  / pdt : NAN, 0);
      jb_u64(j, "read_bytes",  io[4]);
      jb_u64(j, "write_bytes", io[5]);
      jb_u64(j, "rchar",       io[0]);
      jb_u64(j, "wchar",       io[1]);
    }
    jb_oend(j);
  }
  jb_aend(j);

  // per group: every process of the group, the short-lived ones included
  jb_arr(j, "groups");
  for (int g = 0; g < ngroups; g++)
  {
    int ok = (dt > 0);
    jb_obj(j, NULL);
    jb_str(j, "name", groups[g]);
    jb_i64(j, "nprocs",      sum[g].nprocs);
    jb_i64(j, "threads",     sum[g].nthreads);
    jb_num(j, "cpu_pct",     ok ? 100.0 * sum[g].inc[PC_CPU] / clk_tck / dt : NAN, 1);
    jb_num(j, "rss",         sum[g].rss, 0);
    jb_num(j, "read_Bps",    ok ? sum[g].inc[PC_RBYTES] / dt : NAN, 0);
    jb_num(j, "write_Bps",   ok ? sum[g].inc[PC_WBYTES] / dt : NAN, 0);
    jb_num(j, "rchar_Bps",   ok ? sum[g].inc[PC_RCHAR]  / dt : NAN, 0);
    jb_num(j, "wchar_Bps",   ok ? sum[g].inc[PC_WCHAR]  / dt : NAN, 0);
    jb_num(j, "syscr_per_s", ok ? sum[g].inc[PC_SYSCR]  / dt : NAN, 0);
    jb_num(j, "syscw_per_s", ok ? sum[g].inc[PC_SYSCW]  / dt : NAN, 0);
    jb_oend(j);
  }
  jb_aend(j);
}


/* ... XPN internal counters ................................................. */

/*
 *  xpn_server and the XPN client library keep their internal counters in
 *  shared memory ($XPN_STATS_DIR/xpn_stats.<role>.<pid>, /dev/shm by default).
 *  They are mapped read-only here: reading them costs nothing to Expand.
 *
 *  The layout is the one of include/base/xpn_stats.h (only its structures
 *  and constants are used: the monitor still depends only on libc). The
 *  version and the size are checked.
 */

#include "../../include/base/xpn_stats.h"

#define XS_MAGIC     XPN_STATS_MAGIC
#define XS_VERSION   XPN_STATS_VERSION
#define XS_NOPS      XPN_STATS_NOPS
#define XS_NAMELEN   XPN_STATS_NAMELEN
#define XS_NSIZES    XPN_STATS_NSIZES
#define XS_NLAYERS   XPN_STATS_NLAYERS
#define XS_NPARTS    8                  // partitions aggregated per role

enum { XS_KIND_OTHER = XPN_STATS_KIND_OTHER, XS_KIND_READ = XPN_STATS_KIND_READ,
       XS_KIND_WRITE = XPN_STATS_KIND_WRITE, XS_KIND_META = XPN_STATS_KIND_META };
enum { XS_FS_READ = XPN_STATS_FS_READ, XS_FS_WRITE = XPN_STATS_FS_WRITE, XS_FS_META = XPN_STATS_FS_META,
       XS_FS_SYNC = XPN_STATS_FS_SYNC, XS_NET_RECV = XPN_STATS_NET_RECV, XS_NET_SEND = XPN_STATS_NET_SEND };

typedef struct {
  char        path[PATH_MAX];
  const volatile struct xpn_stats *map;
  struct xpn_stats prev;
  double      prev_busy;     // busy seconds (including the current busy period)
  int         has_prev;
  int         seen;
} xsproc_t;

static xsproc_t *xsp = NULL;
static int       nxsp = 0, capxsp = 0;
static double    mon_start_mono = 0;

typedef struct {
  int      nprocs;
  double   alive, busy, inflight, inflight_max;   // alive: process-seconds in the interval
  uint64_t cnt[XS_NOPS], err[XS_NOPS], tns[XS_NOPS], bytes[XS_NOPS], maxns[XS_NOPS];
  char     names[XS_NOPS][XS_NAMELEN];
  uint8_t  kinds[XS_NOPS];
  uint64_t lc[XS_NLAYERS], lb[XS_NLAYERS], lt[XS_NLAYERS], le[XS_NLAYERS];
  uint64_t rs[XS_NSIZES], ws[XS_NSIZES];
  // client: access pattern, files, partitions (load per server)
  struct xpn_stats_access acc[2];
  uint64_t opens, creates, closes, open_now;
  int      nparts;
  struct {
    char     name[64];
    uint64_t block_size, replication_level, nservers;
    uint64_t rb[XPN_STATS_NSERV], wb[XPN_STATS_NSERV];
  } part[XS_NPARTS];
} xsagg_t;

// delta of the counters of an access structure
static void xs_acc_add ( struct xpn_stats_access *d, const struct xpn_stats_access *c, const struct xpn_stats_access *p )
{
  #define A(f) d->f += (c->f >= p->f) ? c->f - p->f : 0
  A(requests); A(bytes); A(jump_bytes); A(aligned); A(partial); A(smaller_than_block);
  A(blocks); A(servers); A(subrequests);
  for (int i = 0; i < XPN_STATS_NPAT;  i++) A(pattern[i]);
  for (int i = 0; i < XPN_STATS_NHIST; i++) { A(blocks_hist[i]); A(servers_hist[i]); }
  #undef A
}

static void xs_access_json ( jbuf_t *j, const char *key, const struct xpn_stats_access *x, double dt )
{
  double n = (double) x->requests;
  #define PCTN(v) (n > 0 ? 100.0 * (double)(v) / n : NAN)
  #define PER(v)  (n > 0 ? (double)(v) / n : NAN)
  jb_obj(j, key);
  jb_u64(j, "requests",        x->requests);      // in the interval (exact)
  jb_num(j, "requests_per_s",  n / dt, 2);
  jb_num(j, "Bps",             x->bytes / dt, 0);
  jb_num(j, "avg_size",        PER(x->bytes), 0);
  jb_num(j, "sequential_pct",  PCTN(x->pattern[XPN_STATS_PAT_SEQUENTIAL]), 1);
  jb_num(j, "strided_pct",     PCTN(x->pattern[XPN_STATS_PAT_STRIDED]), 1);
  jb_num(j, "forward_pct",     PCTN(x->pattern[XPN_STATS_PAT_FORWARD]), 1);
  jb_num(j, "backward_pct",    PCTN(x->pattern[XPN_STATS_PAT_BACKWARD]), 1);
  jb_num(j, "first_pct",       PCTN(x->pattern[XPN_STATS_PAT_FIRST]), 1);
  jb_num(j, "aligned_pct",     PCTN(x->aligned), 1);
  jb_num(j, "partial_pct",     PCTN(x->partial), 1);
  jb_num(j, "smaller_than_block_pct", PCTN(x->smaller_than_block), 1);
  jb_num(j, "blocks_per_req",  PER(x->blocks), 2);
  jb_num(j, "servers_per_req", PER(x->servers), 2);
  jb_num(j, "subreqs_per_req", PER(x->subrequests), 2);
  jb_arr(j, "blocks_hist");
  for (int i = 0; i < XPN_STATS_NHIST; i++) jb_u64(j, NULL, x->blocks_hist[i]);
  jb_aend(j);
  jb_arr(j, "servers_hist");
  for (int i = 0; i < XPN_STATS_NHIST; i++) jb_u64(j, NULL, x->servers_hist[i]);
  jb_aend(j);
  jb_oend(j);
  #undef PCTN
  #undef PER
}

// totals since the monitor started, per role (1 server, 2 client)
static struct { uint64_t ops, rops, wops, mops, rbytes, wbytes; } xstot[3];

static const char *xs_dir ( void )
{
  const char *d = getenv("XPN_STATS_DIR");
  return (d != NULL && d[0] != '\0') ? d : "/dev/shm";
}

// mark xpn_monitor.<pid>: while it exists, the XPN processes keep their segment when they end
static char xs_mark[PATH_MAX];

static void xs_mark_create ( void )
{
  snprintf(xs_mark, sizeof(xs_mark), "%s/xpn_monitor.%d", xs_dir(), (int)getpid());
  int fd = open(xs_mark, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) xs_mark[0] = '\0';
  else close(fd);
}

static void xs_mark_remove ( void )
{
  if (xs_mark[0] != '\0') unlink(xs_mark);
}

static void xs_scan ( void )
{
  DIR *d = opendir(xs_dir());
  if (d == NULL) {
    return;
  }

  struct dirent *e;
  while ((e = readdir(d)) != NULL)
  {
    if (strncmp(e->d_name, "xpn_stats.", 10) != 0) continue;

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", xs_dir(), e->d_name);

    int known = 0;
    for (int i = 0; i < nxsp; i++) {
      if (strcmp(xsp[i].path, path) == 0) known = 1;
    }
    if (known) continue;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) continue;
    struct stat sb;
    if (fstat(fd, &sb) != 0 || sb.st_size < (off_t) sizeof(struct xpn_stats)) {
      close(fd);
      continue;
    }
    void *m = mmap(NULL, sizeof(struct xpn_stats), PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (m == MAP_FAILED) continue;

    const volatile struct xpn_stats *x = m;
    if (x->magic != XS_MAGIC || x->version != XS_VERSION || x->size != sizeof(struct xpn_stats)) {
      munmap(m, sizeof(struct xpn_stats));    // not ready yet, or another version
      continue;
    }

    if (nxsp == capxsp) {
      capxsp = capxsp ? capxsp * 2 : 16;
      xsp = realloc(xsp, capxsp * sizeof(xsproc_t));
      if (xsp == NULL) {
        perror("xpn_monitor: realloc");
        exit(1);
      }
    }
    xsproc_t *p = &xsp[nxsp++];
    memset(p, 0, sizeof(*p));
    snprintf(p->path, sizeof(p->path), "%s", path);
    p->map = x;
  }
  closedir(d);
}

static const char *xs_kind_name ( int k )
{
  switch (k) {
    case XS_KIND_READ:  return "read";
    case XS_KIND_WRITE: return "write";
    case XS_KIND_META:  return "meta";
    default:            return "other";
  }
}

static void xs_role_json ( jbuf_t *j, const char *key, int role, xsagg_t *a, double dt )
{
  uint64_t c[4] = {0}, t[4] = {0}, b[4] = {0}, errs = 0, tall = 0;
  for (int o = 0; o < XS_NOPS; o++) {
    c[a->kinds[o]] += a->cnt[o];
    t[a->kinds[o]] += a->tns[o];
    b[a->kinds[o]] += a->bytes[o];
    errs += a->err[o];
    tall += a->tns[o];
  }
  uint64_t ops = c[0] + c[1] + c[2] + c[3];

  xstot[role].ops    += ops;
  xstot[role].rops   += c[XS_KIND_READ];
  xstot[role].wops   += c[XS_KIND_WRITE];
  xstot[role].mops   += c[XS_KIND_META];
  xstot[role].rbytes += b[XS_KIND_READ];
  xstot[role].wbytes += b[XS_KIND_WRITE];

  #define LAT(tn, n)  ((n) > 0 ? (double) (tn) / (n) / 1000.0 : NAN)
  #define PCT(x, tot) ((tot) > 0 ? 100.0 * (double) (x) / (double) (tot) : NAN)

  jb_obj(j, key);
  jb_i64(j, "nprocs",         a->nprocs);
  jb_num(j, "busy_pct",       a->alive > 0 ? 100.0 * a->busy / a->alive : NAN, 1);
  jb_num(j, "inflight",       a->inflight, 0);
  jb_num(j, "inflight_max",   a->inflight_max, 0);
  jb_num(j, "ops_per_s",      ops / dt, 1);
  jb_num(j, "read_ops_per_s", c[XS_KIND_READ] / dt, 1);
  jb_num(j, "write_ops_per_s",c[XS_KIND_WRITE] / dt, 1);
  jb_num(j, "meta_ops_per_s", c[XS_KIND_META] / dt, 1);
  jb_num(j, "read_Bps",       b[XS_KIND_READ] / dt, 0);
  jb_num(j, "write_Bps",      b[XS_KIND_WRITE] / dt, 0);
  jb_num(j, "read_lat_us",    LAT(t[XS_KIND_READ],  c[XS_KIND_READ]),  1);
  jb_num(j, "write_lat_us",   LAT(t[XS_KIND_WRITE], c[XS_KIND_WRITE]), 1);
  jb_num(j, "meta_lat_us",    LAT(t[XS_KIND_META],  c[XS_KIND_META]),  1);
  jb_num(j, "time_read_pct",  PCT(t[XS_KIND_READ],  tall), 1);    // share of the operation time
  jb_num(j, "time_write_pct", PCT(t[XS_KIND_WRITE], tall), 1);
  jb_num(j, "time_meta_pct",  PCT(t[XS_KIND_META],  tall), 1);
  jb_num(j, "errors_per_s",   errs / dt, 2);

  // raw times of the interval (seconds), to aggregate a whole run
  jb_obj(j, "time_s");
  jb_num(j, "procs",   a->alive, 4);                       // process-seconds alive in the interval
  jb_num(j, "busy",    a->busy, 4);                        // with >= 1 operation in progress
  jb_num(j, "read",    t[XS_KIND_READ]  / 1e9, 4);
  jb_num(j, "write",   t[XS_KIND_WRITE] / 1e9, 4);
  jb_num(j, "meta",    t[XS_KIND_META]  / 1e9, 4);
  jb_num(j, "other",   t[XS_KIND_OTHER] / 1e9, 4);
  jb_num(j, "storage", (a->lt[XS_FS_READ] + a->lt[XS_FS_WRITE] + a->lt[XS_FS_META] + a->lt[XS_FS_SYNC]) / 1e9, 4);
  jb_num(j, "net",     (a->lt[XS_NET_RECV] + a->lt[XS_NET_SEND]) / 1e9, 4);
  jb_oend(j);

  jb_arr(j, "ops");
  for (int o = 0; o < XS_NOPS; o++) {
    if (a->cnt[o] == 0) continue;
    jb_obj(j, NULL);
    jb_str(j, "name", a->names[o][0] ? a->names[o] : "?");
    jb_str(j, "kind", xs_kind_name(a->kinds[o]));
    jb_num(j, "per_s",      a->cnt[o] / dt, 2);
    jb_num(j, "lat_us",     LAT(a->tns[o], a->cnt[o]), 1);
    jb_num(j, "max_lat_us", a->maxns[o] / 1000.0, 1);      // since the process started
    if (a->bytes[o]) jb_num(j, "Bps", a->bytes[o] / dt, 0);
    if (a->err[o])   jb_num(j, "errors_per_s", a->err[o] / dt, 2);
    jb_oend(j);
  }
  jb_aend(j);

  jb_obj(j, "storage");
  jb_num(j, "read_Bps",     a->lb[XS_FS_READ]  / dt, 0);
  jb_num(j, "write_Bps",    a->lb[XS_FS_WRITE] / dt, 0);
  jb_num(j, "read_per_s",   a->lc[XS_FS_READ]  / dt, 1);
  jb_num(j, "write_per_s",  a->lc[XS_FS_WRITE] / dt, 1);
  jb_num(j, "meta_per_s",   a->lc[XS_FS_META]  / dt, 1);
  jb_num(j, "sync_per_s",   a->lc[XS_FS_SYNC]  / dt, 1);
  jb_num(j, "read_lat_us",  LAT(a->lt[XS_FS_READ],  a->lc[XS_FS_READ]),  1);
  jb_num(j, "write_lat_us", LAT(a->lt[XS_FS_WRITE], a->lc[XS_FS_WRITE]), 1);
  jb_num(j, "meta_lat_us",  LAT(a->lt[XS_FS_META],  a->lc[XS_FS_META]),  1);
  jb_num(j, "sync_lat_us",  LAT(a->lt[XS_FS_SYNC],  a->lc[XS_FS_SYNC]),  1);
  jb_num(j, "time_pct",     PCT(a->lt[XS_FS_READ] + a->lt[XS_FS_WRITE] + a->lt[XS_FS_META] + a->lt[XS_FS_SYNC], tall), 1);
  jb_num(j, "errors_per_s", (a->le[XS_FS_READ] + a->le[XS_FS_WRITE] + a->le[XS_FS_META] + a->le[XS_FS_SYNC]) / dt, 2);
  jb_oend(j);

  jb_obj(j, "net");
  jb_num(j, "rx_Bps",   a->lb[XS_NET_RECV] / dt, 0);
  jb_num(j, "tx_Bps",   a->lb[XS_NET_SEND] / dt, 0);
  jb_num(j, "time_pct", PCT(a->lt[XS_NET_RECV] + a->lt[XS_NET_SEND], tall), 1);
  jb_num(j, "errors_per_s", (a->le[XS_NET_RECV] + a->le[XS_NET_SEND]) / dt, 2);
  jb_oend(j);

  jb_arr(j, "read_sizes");
  for (int s = 0; s < XS_NSIZES; s++) jb_u64(j, NULL, a->rs[s]);
  jb_aend(j);
  jb_arr(j, "write_sizes");
  for (int s = 0; s < XS_NSIZES; s++) jb_u64(j, NULL, a->ws[s]);
  jb_aend(j);

  jb_obj(j, "totals");
  jb_u64(j, "ops",         xstot[role].ops);
  jb_u64(j, "read_ops",    xstot[role].rops);
  jb_u64(j, "write_ops",   xstot[role].wops);
  jb_u64(j, "meta_ops",    xstot[role].mops);
  jb_u64(j, "read_bytes",  xstot[role].rbytes);
  jb_u64(j, "write_bytes", xstot[role].wbytes);
  jb_oend(j);

  // client: how the data is accessed and distributed among the servers
  if (a->acc[0].requests || a->acc[1].requests || a->opens || a->closes || a->open_now || a->nparts)
  {
    jb_obj(j, "access");
    xs_access_json(j, "read",  &a->acc[0], dt);
    xs_access_json(j, "write", &a->acc[1], dt);
    jb_oend(j);

    jb_obj(j, "files");
    jb_num(j, "opens_per_s",   a->opens   / dt, 2);
    jb_num(j, "creates_per_s", a->creates / dt, 2);
    jb_num(j, "closes_per_s",  a->closes  / dt, 2);
    jb_u64(j, "open_now",      a->open_now);
    jb_oend(j);

    jb_arr(j, "partitions");
    for (int p = 0; p < a->nparts; p++)
    {
      int ns = (int) a->part[p].nservers;
      if (ns > XPN_STATS_NSERV) ns = XPN_STATS_NSERV;
      jb_obj(j, NULL);
      jb_str(j, "name",              a->part[p].name);
      jb_u64(j, "block_size",        a->part[p].block_size);
      jb_u64(j, "replication_level", a->part[p].replication_level);
      jb_u64(j, "nservers",          a->part[p].nservers);
      jb_arr(j, "server_read_Bps");
      for (int s = 0; s < ns; s++) jb_num(j, NULL, a->part[p].rb[s] / dt, 0);
      jb_aend(j);
      jb_arr(j, "server_write_Bps");
      for (int s = 0; s < ns; s++) jb_num(j, NULL, a->part[p].wb[s] / dt, 0);
      jb_aend(j);
      jb_oend(j);
    }
    jb_aend(j);
  }
  jb_oend(j);

  #undef LAT
  #undef PCT
}

static void collect_xpn ( jbuf_t *j, double dt )
{
  if (opt.no_xpn) {
    return;
  }
  xs_scan();
  if (nxsp == 0) {
    return;
  }

  static xsagg_t agg[3];
  memset(agg, 0, sizeof(agg));
  double now = now_mono();
  int ok = (dt > 0);

  jb_obj(j, "xpn");
  jb_arr(j, "procs");

  for (int i = 0; i < nxsp; )
  {
    xsproc_t *p = &xsp[i];
    static struct xpn_stats cur;
    memcpy(&cur, (const void *) p->map, sizeof(cur));

    int gone = cur.exited || (kill((pid_t) cur.pid, 0) != 0 && errno == ESRCH);
    double busy = cur.busy_ns / 1e9;
    if (!cur.exited && cur.inflight > 0 && now * 1e9 > cur.busy_since_ns) {
      busy += now - cur.busy_since_ns / 1e9;      // current busy period
    }

    // first time: processes born after the monitor are counted from zero
    if (!p->has_prev) {
      if (cur.start_mono_ns / 1e9 >= mon_start_mono && ok) {
        memset(&p->prev, 0, sizeof(p->prev));
        p->prev_busy = 0;
        p->has_prev = 1;
      } else {
        p->prev = cur;
        p->prev_busy = busy;
        p->has_prev = 1;
        i++;
        continue;     // baseline only
      }
    }

    int role = (cur.role == 1) ? 1 : 2;
    xsagg_t *a = &agg[role];
    uint64_t pops = 0, prb = 0, pwb = 0;

    #define D(f) ((cur.f >= p->prev.f) ? cur.f - p->prev.f : 0)
    for (int o = 0; o < XS_NOPS; o++) {
      uint64_t dc = D(op[o].count);
      if (cur.op_name[o][0]) {
        memcpy(a->names[o], cur.op_name[o], XS_NAMELEN);
        a->names[o][XS_NAMELEN - 1] = '\0';
        a->kinds[o] = (cur.op_kind[o] <= XS_KIND_META) ? cur.op_kind[o] : XS_KIND_OTHER;
      }
      a->cnt[o]   += dc;
      a->err[o]   += D(op[o].errors);
      a->tns[o]   += D(op[o].time_ns);
      a->bytes[o] += D(op[o].bytes);
      if (cur.op[o].max_ns > a->maxns[o]) a->maxns[o] = cur.op[o].max_ns;
      pops += dc;
      if (a->kinds[o] == XS_KIND_READ)  prb += D(op[o].bytes);
      if (a->kinds[o] == XS_KIND_WRITE) pwb += D(op[o].bytes);
    }
    for (int l = 0; l < XS_NLAYERS; l++) {
      a->lc[l] += D(layer[l].count);
      a->lb[l] += D(layer[l].bytes);
      a->lt[l] += D(layer[l].time_ns);
      a->le[l] += D(layer[l].errors);
    }
    for (int s = 0; s < XS_NSIZES; s++) {
      a->rs[s] += D(read_sizes[s]);
      a->ws[s] += D(write_sizes[s]);
    }

    // client: files, access pattern, partitions
    a->opens   += D(files.opens);
    a->creates += D(files.creates);
    a->closes  += D(files.closes);
    a->open_now += gone ? 0 : cur.files.open_now;
    for (int q = 0; q < XPN_STATS_NPARTS; q++)
    {
      const struct xpn_stats_part *cp = &cur.part[q], *pp = &p->prev.part[q];
      if (cp->id == 0) continue;
      xs_acc_add(&a->acc[0], &cp->access[0], &pp->access[0]);
      xs_acc_add(&a->acc[1], &cp->access[1], &pp->access[1]);

      char pname[64];
      memcpy(pname, cp->name, sizeof(pname));
      pname[sizeof(pname) - 1] = '\0';
      int k = 0;
      while (k < a->nparts && strcmp(a->part[k].name, pname) != 0) k++;
      if (k == a->nparts) {
        if (a->nparts == XS_NPARTS) continue;
        a->nparts++;
        memcpy(a->part[k].name, pname, sizeof(pname));
        a->part[k].block_size        = cp->block_size;
        a->part[k].replication_level = cp->replication_level;
        a->part[k].nservers          = cp->nservers;
      }
      int ns = (cp->nservers < XPN_STATS_NSERV) ? (int) cp->nservers : XPN_STATS_NSERV;
      for (int s = 0; s < ns; s++) {
        const struct xpn_stats_server *cs = &cp->server[s], *ps = &pp->server[s];
        a->part[k].rb[s] += (cs->read_bytes  >= ps->read_bytes)  ? cs->read_bytes  - ps->read_bytes  : 0;
        a->part[k].wb[s] += (cs->write_bytes >= ps->write_bytes) ? cs->write_bytes - ps->write_bytes : 0;
      }
    }
    #undef D

    // time alive in this interval (short-lived processes: from start to end)
    double from  = now - dt, to = now;
    double start = cur.start_mono_ns / 1e9;
    if (start > from) from = start;
    if (cur.exited && cur.end_mono_ns > 0 && cur.end_mono_ns / 1e9 < to) to = cur.end_mono_ns / 1e9;
    double alive = (to > from) ? to - from : 0;
    if (!ok) alive = 0;

    double dbusy = (busy > p->prev_busy) ? busy - p->prev_busy : 0;
    if (dbusy > alive) dbusy = alive;
    a->nprocs++;
    a->alive += alive;
    a->busy += dbusy;
    a->inflight += gone ? 0 : (double) cur.inflight;
    if (cur.inflight_max > a->inflight_max) a->inflight_max = cur.inflight_max;

    if (ok) {
      char nm[sizeof(cur.name)];
      memcpy(nm, cur.name, sizeof(nm));
      nm[sizeof(nm) - 1] = '\0';
      jb_obj(j, NULL);
      jb_i64(j, "pid",  cur.pid);
      jb_str(j, "role", role == 1 ? "server" : "client");
      jb_str(j, "name", nm);
      jb_num(j, "busy_pct",  alive > 0 ? 100.0 * dbusy / alive : NAN, 1);
      jb_num(j, "alive_s",   alive, 4);
      jb_u64(j, "inflight",  gone ? 0 : cur.inflight);
      jb_num(j, "ops_per_s", pops / dt, 1);
      jb_num(j, "read_Bps",  prb / dt, 0);
      jb_num(j, "write_Bps", pwb / dt, 0);
      if (gone) jb_str(j, "state", "exited");
      jb_oend(j);
    }

    p->prev = cur;
    p->prev_busy = busy;

    if (gone) {                       // final values read: remove the segment and forget it
      munmap((void *) p->map, sizeof(struct xpn_stats));
      unlink(p->path);
      xsp[i] = xsp[--nxsp];
      continue;
    }
    i++;
  }
  jb_aend(j);

  if (ok) {
    if (agg[1].nprocs) xs_role_json(j, "server", 1, &agg[1], dt);
    if (agg[2].nprocs) xs_role_json(j, "client", 2, &agg[2], dt);
  }
  jb_oend(j);
}


/* ... Records ............................................................. */

static void record_head ( jbuf_t *j, const char *type, double t0 )
{
  jb_reset(j);
  jb_obj(j, NULL);
  jb_str(j, "type", type);
  jb_str(j, "host", hostname);
  jb_num(j, "ts", now_real(), 3);
  jb_num(j, "t",  now_mono() - t0, 3);
}

static void record_meta ( jbuf_t *j, double t0, int argc, char **argv )
{
  struct utsname u;
  uname(&u);

  unsigned long long memtotal = 0;
  char buf[256];
  if (!opt.xpn_only && read_file("/proc/meminfo", buf, sizeof(buf)) > 0) {
    sscanf(buf, "MemTotal: %llu", &memtotal);
  }

  record_head(j, "meta", t0);
  jb_i64(j, "schema",   XPNMON_SCHEMA);
  jb_str(j, "version",  XPNMON_VERSION);
  jb_num(j, "interval", opt.interval, 3);
  jb_str(j, "kernel",   u.release);
  jb_str(j, "machine",  u.machine);
  jb_i64(j, "ncpus",    ncpus);
  jb_u64(j, "mem_total", memtotal * 1024ULL);
  jb_i64(j, "pid",      self_pid);
  jb_str(j, "mode",     opt.xpn_only ? "xpn" : "full");

  jb_arr(j, "argv");
  for (int i = 0; i < argc; i++) jb_str(j, NULL, argv[i]);
  jb_aend(j);

  if (child_pid > 0) {
    jb_i64(j, "cmd_pid", child_pid);
    jb_arr(j, "cmd");
    for (int i = 0; opt.cmd[i] != NULL; i++) jb_str(j, NULL, opt.cmd[i]);
    jb_aend(j);
  }

  jb_obj(j, "tags");
  static const char *envs[] = { "SLURM_JOB_ID", "SLURM_JOB_NAME", "SLURM_NODEID", "PBS_JOBID", "LSB_JOBID", "OMPI_COMM_WORLD_RANK", "PMI_RANK", NULL };
  for (int i = 0; envs[i] != NULL; i++) {
    const char *v = getenv(envs[i]);
    if (v != NULL) jb_str(j, envs[i], v);
  }
  for (int i = 0; i < opt.ntags; i++) {
    char  kv[512];
    snprintf(kv, sizeof(kv), "%s", opt.tags[i]);
    char *eq = strchr(kv, '=');
    if (eq != NULL) {
      *eq = '\0';
      jb_str(j, kv, eq + 1);
    } else {
      jb_str(j, kv, "");
    }
  }
  jb_oend(j);

  jb_oend(j);
}

static void record_sample ( jbuf_t *j, double t0, double dt )
{
  record_head(j, "sample", t0);
  jb_num(j, "dt", dt, 6);
  if (!opt.xpn_only)             // -x: only the XPN counters, nothing from /proc or /sys
  {
    collect_cpu_sys(j, dt);
    collect_mem(j, dt);
    collect_disks(j, dt);
    collect_fs(j);
    collect_net(j, dt);
    collect_thermal(j);
    collect_procs(j, dt);
  }
  collect_xpn(j, dt);
  jb_oend(j);
}


/* ... Output .............................................................. */

static FILE *out = NULL;
static int   udp_fd = -1;
static struct sockaddr_storage udp_addr;
static socklen_t udp_addrlen;

static void emit ( jbuf_t *j, int to_file )
{
  if (to_file && out != NULL) {
    fwrite(j->s, 1, j->len, out);
    fputc('\n', out);
    fflush(out);
  }

  if (udp_fd >= 0)
  {
    if (j->len > UDP_MAX) {
      static int warned = 0;
      if (!warned && !opt.quiet) {
        fprintf(stderr, "xpn_monitor: record of %zu bytes too big for UDP, not sent (use -c or fewer -n/-p)\n", j->len);
      }
      warned = 1;
      return;
    }
    sendto(udp_fd, j->s, j->len, MSG_DONTWAIT, (struct sockaddr *) &udp_addr, udp_addrlen);   // best effort
  }
}

static int udp_open ( const char *spec )
{
  char host[256];
  snprintf(host, sizeof(host), "%s", spec);
  char *colon = strrchr(host, ':');
  if (colon == NULL) {
    fprintf(stderr, "xpn_monitor: -u expects <host>:<port>\n");
    return -1;
  }
  *colon = '\0';

  struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM }, *res;
  int rc = getaddrinfo(host, colon + 1, &hints, &res);
  if (rc != 0) {
    fprintf(stderr, "xpn_monitor: %s: %s\n", spec, gai_strerror(rc));
    return -1;
  }
  udp_fd = socket(res->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  memcpy(&udp_addr, res->ai_addr, res->ai_addrlen);
  udp_addrlen = res->ai_addrlen;
  freeaddrinfo(res);
  return (udp_fd < 0) ? -1 : 0;
}

static char *output_path ( void )
{
  static char path[PATH_MAX];
  const char *o = (opt.output != NULL) ? opt.output : ".";
  struct stat st;

  if (strcmp(o, "-") == 0) {
    return NULL;
  }

  // expand %h -> hostname
  char tmp[PATH_MAX];
  size_t w = 0;
  for (const char *p = o; *p && w < sizeof(tmp) - 1; p++) {
    if (p[0] == '%' && p[1] == 'h') {
      w += snprintf(tmp + w, sizeof(tmp) - w, "%s", hostname);
      if (w >= sizeof(tmp)) w = sizeof(tmp) - 1;
      p++;
    } else {
      tmp[w++] = *p;
    }
  }
  tmp[w] = '\0';

  if ((stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) || (w > 0 && tmp[w-1] == '/')) {
    snprintf(path, sizeof(path), "%s/xpn_monitor-%s.jsonl", tmp, hostname);
  } else {
    snprintf(path, sizeof(path), "%s", tmp);
  }
  return path;
}


/* ... Main ................................................................ */

static void on_stop  ( int sig ) { stop_signal = sig; }
static void on_child ( int sig ) { (void) sig; child_event = 1; }

static void usage ( const char *prog )
{
  fprintf(stderr,
    "Usage: %s [options] [-- command [args...]]\n"
    "\n"
    "Samples the node resources (CPU, memory, disks, filesystems, network, processes)\n"
    "and writes one JSON record per line (JSON Lines).\n"
    "\n"
    "  -i <sec>        sampling interval (default 1, fractions allowed)\n"
    "  -t <sec>        stop after <sec> seconds (default: until signal / command exit)\n"
    "  -o <path>       output file, or directory (-> <dir>/xpn_monitor-<host>.jsonl),\n"
    "                  '%%h' is replaced by the hostname, '-' = stdout (default: .)\n"
    "  -a              append to the output file instead of truncating it\n"
    "  -u <host:port>  also send every record by UDP (xpn_monitor_viewer.py --udp)\n"
    "  -p <pid>        track this process and its descendants (repeatable)\n"
    "  -n <name>       track processes with this name, e.g. xpn_server (repeatable)\n"
    "  -d <path>       report the filesystem of <path>, e.g. the XPN data dir (repeatable)\n"
    "  -F              report only the -d filesystems (not every mounted one)\n"
    "  -D              report every block device (partitions too)\n"
    "  -L              do not report the loopback interface\n"
    "  -c              do not report per-core CPU usage\n"
    "  -X              do not read the internal counters of Expand (xpn_server and\n"
    "                  XPN clients publish them in $XPN_STATS_DIR, /dev/shm by default)\n"
    "  -x              only the internal counters of Expand: nothing is read from /proc\n"
    "                  or /sys (for machines where they are not accessible)\n"
    "  -T <key=value>  add a tag to the meta record (repeatable)\n"
    "  -q              quiet\n"
    "  -h              this help\n"
    "\n"
    "With a command, it is launched and monitored (it and its children) and the\n"
    "monitor ends when it finishes, returning its exit code.\n"
    "\n"
    "Examples:\n"
    "  %s -i 0.5 -n xpn_server -d /tmp/xpn -o /shared/run1/ -u viewer:9999\n"
    "  %s -o run.jsonl -- mpiexec -np 4 ./app\n",
    prog, prog, prog);
}

int main ( int argc, char *argv[] )
{
  int c;

  while ((c = getopt(argc, argv, "+i:t:o:au:p:n:d:FDLcXxT:qh")) != -1)
  {
    switch (c)
    {
      case 'i': opt.interval = atof(optarg); break;
      case 't': opt.duration = atof(optarg); break;
      case 'o': opt.output   = optarg;       break;
      case 'a': opt.append   = 1;            break;
      case 'u': opt.udp      = optarg;       break;
      case 'F': opt.only_paths = 1;          break;
      case 'D': opt.all_disks  = 1;          break;
      case 'L': opt.no_lo      = 1;          break;
      case 'c': opt.per_core   = 0;          break;
      case 'X': opt.no_xpn     = 1;          break;
      case 'x': opt.xpn_only   = 1;          break;
      case 'q': opt.quiet      = 1;          break;
      case 'p': if (opt.npids  < MAX_LIST) opt.pids[opt.npids++]   = (pid_t) atoi(optarg); break;
      case 'n': if (opt.nnames < MAX_LIST) opt.names[opt.nnames++] = optarg; break;
      case 'd': if (opt.npaths < MAX_LIST) opt.paths[opt.npaths++] = optarg; break;
      case 'T': if (opt.ntags  < MAX_LIST) opt.tags[opt.ntags++]   = optarg; break;
      case 'h': usage(argv[0]); return 0;
      default:  usage(argv[0]); return 2;
    }
  }
  if (optind < argc) {
    opt.cmd = &argv[optind];
  }
  if (opt.interval < 0.05) {
    fprintf(stderr, "xpn_monitor: interval must be >= 0.05 s\n");
    return 2;
  }

  // node info
  gethostname(hostname, sizeof(hostname) - 1);
  char *dot = strchr(hostname, '.');
  if (dot != NULL) *dot = '\0';
  clk_tck   = sysconf(_SC_CLK_TCK);
  page_size = sysconf(_SC_PAGESIZE);
  ncpus     = (int) sysconf(_SC_NPROCESSORS_ONLN);
  cpu_slots = (int) sysconf(_SC_NPROCESSORS_CONF) + 2;
  if (cpu_slots < ncpus + 2) cpu_slots = ncpus + 2;
  cpu_prev  = calloc(cpu_slots, sizeof(cpuctr_t));
  self_pid  = getpid();

  pinfo_t self;
  if (!opt.xpn_only && parse_stat(self_pid, &self) == 0) {     // start time, for the process tracking
    mon_start_ticks = self.starttime;
  }

  // output
  char *path = output_path();
  if (path == NULL) {
    out = stdout;
  } else {
    out = fopen(path, opt.append ? "ae" : "we");
    if (out == NULL) {
      fprintf(stderr, "xpn_monitor: %s: %s\n", path, strerror(errno));
      return 1;
    }
  }
  if (opt.udp != NULL && udp_open(opt.udp) < 0) {
    return 1;
  }

  // signals
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_stop;
  sigaction(SIGINT,  &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP,  &sa, NULL);
  sa.sa_handler = on_child;
  sa.sa_flags   = SA_NOCLDSTOP;
  sigaction(SIGCHLD, &sa, NULL);

  jbuf_t j;
  memset(&j, 0, sizeof(j));
  double t0 = now_mono();
  mon_start_mono = t0;
  if (!opt.no_xpn) xs_mark_create();

  // baseline for the counters
  record_sample(&j, t0, 0);
  double last = now_mono();

  // launch the command
  if (opt.cmd != NULL)
  {
    const char *base = strrchr(opt.cmd[0], '/');
    snprintf(child_group, sizeof(child_group), "%s", base ? base + 1 : opt.cmd[0]);
    group_id(child_group);

    child_pid = fork();
    if (child_pid < 0) {
      perror("xpn_monitor: fork");
      return 1;
    }
    setpgid(child_pid, child_pid);    // (both sides, to avoid the race)
    if (child_pid == 0) {
      setpgid(0, 0);                  // own process group: it is stopped as a whole
      signal(SIGINT,  SIG_DFL);
      signal(SIGTERM, SIG_DFL);
      signal(SIGHUP,  SIG_DFL);
      if (out != stdout) fclose(out);
      execvp(opt.cmd[0], opt.cmd);
      fprintf(stderr, "xpn_monitor: %s: %s\n", opt.cmd[0], strerror(errno));
      _exit(127);
    }
  }

  record_meta(&j, t0, argc, argv);
  emit(&j, 1);
  jbuf_t meta;
  memset(&meta, 0, sizeof(meta));
  jb_raw(&meta, j.s, j.len);

  if (!opt.quiet && path != NULL) {
    fprintf(stderr, "xpn_monitor: %s every %g s -> %s%s%s\n", hostname, opt.interval, path, opt.udp ? " + udp://" : "", opt.udp ? opt.udp : "");
  }

  const char *reason = "signal";
  int    exit_code = 0, child_status = 0, child_done = 0;
  struct rusage child_ru;
  memset(&child_ru, 0, sizeof(child_ru));
  double next = last;
  long   nsamples = 0;

  while (1)
  {
    next += opt.interval;

    // sleep until the next tick (signals wake us up)
    while (!stop_signal && !child_event)
    {
      double remain = next - now_mono();
      if (remain <= 0) break;
      struct timespec ts = { (time_t) remain, (long) ((remain - (time_t) remain) * 1e9) };
      nanosleep(&ts, NULL);
    }

    // has the command finished? (not reaped yet: the last sample still sees its final counters)
    int child_exited = 0;
    if (child_pid > 0 && !child_done) {
      child_event = 0;
      siginfo_t si;
      memset(&si, 0, sizeof(si));
      if (waitid(P_PID, (id_t) child_pid, &si, WEXITED | WNOHANG | WNOWAIT) == 0 && si.si_pid == child_pid) {
        child_exited = 1;
      }
    }

    double now = now_mono();
    record_sample(&j, t0, now - last);
    last = now;
    emit(&j, 1);
    nsamples++;

    if (child_exited && wait4(child_pid, &child_status, 0, &child_ru) == child_pid) {
      child_done = 1;
    }

    if (udp_fd >= 0 && nsamples % META_RESEND == 0) {
      emit(&meta, 0);
    }

    if (child_done) {
      reason = "command_exit";
      break;
    }
    if (stop_signal) {
      reason = "signal";
      break;
    }
    if (opt.duration > 0 && now - t0 >= opt.duration) {
      reason = "duration";
      break;
    }
    if (now > next + opt.interval) {   // we are late: do not try to catch up
      next = now;
    }
  }

  // stop the command if we were stopped by a signal
  if (child_pid > 0 && !child_done)
  {
    kill(-child_pid, (stop_signal != 0) ? stop_signal : SIGTERM);   // the whole process group
    for (int i = 0; i < 50 && !child_done; i++) {
      if (wait4(child_pid, &child_status, WNOHANG, &child_ru) == child_pid) child_done = 1;
      else usleep(100000);
    }
  }

  // end record
  struct rusage self_ru;
  getrusage(RUSAGE_SELF, &self_ru);

  xs_mark_remove();
  record_head(&j, "end", t0);
  jb_str(&j, "reason", reason);
  jb_i64(&j, "samples", nsamples);
  jb_num(&j, "monitor_cpu_s", self_ru.ru_utime.tv_sec + self_ru.ru_utime.tv_usec / 1e6 + self_ru.ru_stime.tv_sec + self_ru.ru_stime.tv_usec / 1e6, 3);
  jb_i64(&j, "monitor_maxrss", self_ru.ru_maxrss * 1024L);
  if (stop_signal) {
    jb_i64(&j, "signal", stop_signal);
  }
  if (child_pid > 0 && child_done)
  {
    if (WIFEXITED(child_status)) {
      exit_code = WEXITSTATUS(child_status);
      jb_i64(&j, "exit_code", exit_code);
    } else if (WIFSIGNALED(child_status)) {
      exit_code = 128 + WTERMSIG(child_status);
      jb_i64(&j, "exit_signal", WTERMSIG(child_status));
    }
    // totals of the command and its waited-for descendants
    jb_obj(&j, "cmd_rusage");
    jb_num(&j, "user_s",   child_ru.ru_utime.tv_sec + child_ru.ru_utime.tv_usec / 1e6, 3);
    jb_num(&j, "system_s", child_ru.ru_stime.tv_sec + child_ru.ru_stime.tv_usec / 1e6, 3);
    jb_i64(&j, "maxrss",   child_ru.ru_maxrss * 1024L);
    jb_i64(&j, "read_bytes",  child_ru.ru_inblock * 512L);
    jb_i64(&j, "write_bytes", child_ru.ru_oublock * 512L);
    jb_i64(&j, "majflt",   child_ru.ru_majflt);
    jb_i64(&j, "vctx",     child_ru.ru_nvcsw);
    jb_i64(&j, "nvctx",    child_ru.ru_nivcsw);
    jb_oend(&j);
  }
  jb_oend(&j);
  emit(&j, 1);

  if (out != NULL && out != stdout) {
    fclose(out);
  }
  free(j.s);
  free(meta.s);
  return exit_code;
}
