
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

/*
 * Integrity test for the directory API:
 *   xpn_mkdir, xpn_opendir, xpn_readdir, xpn_rewinddir, xpn_closedir, xpn_rmdir
 *
 * Usage: env XPN_CONF=./xpn.conf [XPN_SESSION_DIR=0|1] [XPN_SERVER_PID=<pid>] ./dir-ops [<partition> [<data dir>]]
 *
 * <data dir>     : directory of the server_url in XPN_CONF (e.g. /tmp/xpn). If given, every
 *                  operation is also checked on the real file system of the server.
 * XPN_SERVER_PID : pid of xpn_server. If given (and /proc exists), the test counts the open
 *                  descriptors of client + server: with XPN_SESSION_DIR=1 opendir must keep one
 *                  DIR open until closedir, with XPN_SESSION_DIR=0 nothing must stay open.
 *
 * Returns 0 if every check passes, 1 otherwise.
 */

#include "all_system.h"
#include "xpn.h"

#define N_FILES 5
#define N_ENTRIES (N_FILES + 1)  // files + one subdirectory

static int n_fail = 0;

#define CHECK(cond, ...)                \
    do {                                \
        if (cond) {                     \
            printf("[ OK ] ");          \
        }                               \
        else {                          \
            printf("[FAIL] ");          \
            n_fail++;                   \
        }                               \
        printf(__VA_ARGS__);            \
        printf("\n");                   \
    } while (0)

static char base[PATH_MAX];
static char base_rel[PATH_MAX];  // base without the partition, relative to the data dir
static char names[N_ENTRIES][64];
static const char* disk_root = NULL;
static int fd_pids[2] = {0, 0};  // this client and xpn_server

/* ... checks on the real file system ................................ */

// 'd' directory, 'f' regular file, 0 missing, '?' other
static char disk_type(const char* rel)
{
    char p[2 * PATH_MAX];
    struct stat st;

    snprintf(p, sizeof(p), "%s/%s", disk_root, rel);
    if (lstat(p, &st) < 0) {
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        return 'd';
    }
    if (S_ISREG(st.st_mode)) {
        return 'f';
    }
    return '?';
}

// number of entries (apart from . and ..) that the real readdir sees in rel, -1 on error
static int disk_entries(const char* rel)
{
    char p[2 * PATH_MAX];
    struct dirent* ent;
    int n = 0;

    snprintf(p, sizeof(p), "%s/%s", disk_root, rel);
    DIR* d = opendir(p);
    if (d == NULL) {
        return -1;
    }
    while ((ent = readdir(d)) != NULL) {
        if ((strcmp(ent->d_name, ".") != 0) && (strcmp(ent->d_name, "..") != 0)) {
            n++;
        }
    }
    closedir(d);
    return n;
}

// open file descriptors of this client plus xpn_server, -1 if unknown.
// The DIR of a session lives in xpn_server, or in this process when nfi_local is used.
static int open_fds(void)
{
    char p[64];
    struct dirent* ent;
    int n = 0;

    if (fd_pids[1] <= 0) {
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        snprintf(p, sizeof(p), "/proc/%d/fd", fd_pids[i]);
        DIR* d = opendir(p);
        if (d == NULL) {
            return -1;
        }
        while ((ent = readdir(d)) != NULL) {
            n += (ent->d_name[0] != '.');
        }
        closedir(d);
        n--;  // the DIR used to read /proc/<pid>/fd
    }
    return n;
}

// Read every entry of dirp. Returns how many expected names were seen exactly once
// (-1 if an unexpected name shows up or a name repeats).
static int read_entries(DIR* dirp)
{
    int seen[N_ENTRIES] = {0};
    int found = 0;
    struct dirent* ent;

    errno = 0;
    while ((ent = xpn_readdir(dirp)) != NULL) {
        int known = 0;

        if ((strcmp(ent->d_name, ".") == 0) || (strcmp(ent->d_name, "..") == 0)) {
            free(ent);
            continue;
        }

        for (int i = 0; i < N_ENTRIES; i++) {
            if (strcmp(ent->d_name, names[i]) == 0) {
                known = 1;
                seen[i]++;
                if (seen[i] > 1) {
                    printf("       repeated entry '%s'\n", ent->d_name);
                    found = -1;
                }
                else if (found >= 0) {
                    found++;
                }
            }
        }
        if (!known) {
            printf("       unexpected entry '%s'\n", ent->d_name);
            found = -1;
        }
        free(ent);  // xpn_readdir returns a malloc'ed entry
    }

    return found;
}

int main(int argc, char* argv[])
{
    int ret, fd, i;
    char path[PATH_MAX];
    DIR* dirp;
    const char* part = (argc > 1) ? argv[1] : "/P1";
    disk_root = (argc > 2) ? argv[2] : NULL;

    // same defaults as the client: XPN_SESSION_DIR=1, XPN_LOCALITY=1
    int session = (getenv("XPN_SESSION_DIR") == NULL) ? 1 : atoi(getenv("XPN_SESSION_DIR"));
    if (getenv("XPN_SERVER_PID") != NULL) {
        fd_pids[0] = (int)getpid();
        fd_pids[1] = atoi(getenv("XPN_SERVER_PID"));
    }

    printf("env XPN_CONF=%s XPN_SESSION_DIR=%s XPN_LOCALITY=%s %s %s %s\n", getenv("XPN_CONF"),
           getenv("XPN_SESSION_DIR"), getenv("XPN_LOCALITY"), argv[0], part, (disk_root != NULL) ? disk_root : "");

    ret = xpn_init();
    if (ret < 0) {
        printf("[FAIL] xpn_init() = %d\n", ret);
        return 1;
    }

    snprintf(base_rel, sizeof(base_rel), "dir-ops-%d", (int)getpid());
    snprintf(base, sizeof(base), "%s/%s", part, base_rel);
    for (i = 0; i < N_FILES; i++) {
        snprintf(names[i], sizeof(names[i]), "file_%d", i);
    }
    snprintf(names[N_FILES], sizeof(names[N_FILES]), "subdir");

    // mkdir
    ret = xpn_mkdir(base, 0755);
    CHECK(ret == 0, "xpn_mkdir('%s') = %d", base, ret);
    if (disk_root != NULL) {
        CHECK(disk_type(base_rel) == 'd', "disk: %s/%s is a directory", disk_root, base_rel);
    }

    // empty directory: opendir + readdir + closedir
    dirp = xpn_opendir(base);
    CHECK(dirp != NULL, "xpn_opendir('%s') on empty dir", base);
    if (dirp != NULL) {
        ret = read_entries(dirp);
        CHECK(ret == 0, "empty dir has no entries apart from '.' and '..' (%d)", ret);
        ret = xpn_closedir(dirp);
        CHECK(ret == 0, "xpn_closedir() = %d", ret);
    }

    // populate: N_FILES files + 1 subdirectory
    for (i = 0; i < N_FILES; i++) {
        snprintf(path, sizeof(path), "%s/%s", base, names[i]);
        fd = xpn_creat(path, 0644);
        CHECK(fd >= 0, "xpn_creat('%s') = %d", path, fd);
        if (fd >= 0) {
            xpn_close(fd);
        }
    }
    snprintf(path, sizeof(path), "%s/%s", base, names[N_FILES]);
    ret = xpn_mkdir(path, 0755);
    CHECK(ret == 0, "xpn_mkdir('%s') = %d", path, ret);

    if (disk_root != NULL) {
        char rel[2 * PATH_MAX];
        for (i = 0; i < N_ENTRIES; i++) {
            char expected = (i < N_FILES) ? 'f' : 'd';
            snprintf(rel, sizeof(rel), "%s/%s", base_rel, names[i]);
            CHECK(disk_type(rel) == expected, "disk: %s/%s is a %s", disk_root, rel,
                  (expected == 'd') ? "directory" : "file");
        }
        ret = disk_entries(base_rel);
        CHECK(ret == N_ENTRIES, "disk: real readdir sees %d of %d entries", ret, N_ENTRIES);
    }

    // readdir lists every entry once
    int fds_before = open_fds();
    dirp = xpn_opendir(base);
    CHECK(dirp != NULL, "xpn_opendir('%s')", base);
    if (dirp != NULL) {
        ret = read_entries(dirp);
        CHECK(ret == N_ENTRIES, "first pass: %d of %d entries", ret, N_ENTRIES);

        if (fds_before >= 0) {
            int fds_open = open_fds();
            // with session the DIR stays open until closedir, without session nothing stays open
            CHECK(fds_open == fds_before + session, "client+server: %d DIR open after opendir + readdir (fds %d -> %d)",
                  session, fds_before, fds_open);
        }

        // after the end readdir keeps returning NULL
        struct dirent* ent = xpn_readdir(dirp);
        CHECK(ent == NULL, "xpn_readdir() after the end returns NULL");
        free(ent);

        // rewinddir restarts the listing
        xpn_rewinddir(dirp);
        ret = read_entries(dirp);
        CHECK(ret == N_ENTRIES, "after xpn_rewinddir: %d of %d entries", ret, N_ENTRIES);

        // rewinddir in the middle of a listing
        xpn_rewinddir(dirp);
        ent = xpn_readdir(dirp);
        CHECK(ent != NULL, "xpn_readdir() after second xpn_rewinddir returns an entry");
        free(ent);
        xpn_rewinddir(dirp);
        ret = read_entries(dirp);
        CHECK(ret == N_ENTRIES, "rewind in the middle: %d of %d entries", ret, N_ENTRIES);

        ret = xpn_closedir(dirp);
        CHECK(ret == 0, "xpn_closedir() = %d", ret);

        if (fds_before >= 0) {
            int fds_closed = open_fds();
            CHECK(fds_closed == fds_before, "client+server: closedir closes the directory (fds %d -> %d)", fds_before,
                  fds_closed);
        }
    }

    // two handles on the same directory are independent
    DIR* d1 = xpn_opendir(base);
    DIR* d2 = xpn_opendir(base);
    CHECK((d1 != NULL) && (d2 != NULL), "two xpn_opendir() on the same directory");
    if ((d1 != NULL) && (d2 != NULL)) {
        struct dirent* ent = xpn_readdir(d1);
        free(ent);
        ret = read_entries(d2);
        CHECK(ret == N_ENTRIES, "second handle not moved by the first one: %d of %d entries", ret, N_ENTRIES);
    }
    if (d1 != NULL) {
        xpn_closedir(d1);
    }
    if (d2 != NULL) {
        xpn_closedir(d2);
    }

    // path longer than XPN_PATH_MAX: sent to the server in two messages
    char long_dir[PATH_MAX];
    char long_name[201];
    memset(long_name, 'L', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    snprintf(long_dir, sizeof(long_dir), "%s/%s", base, long_name);

    ret = xpn_mkdir(long_dir, 0755);
    CHECK(ret == 0, "xpn_mkdir(<%d chars>) = %d", (int)strlen(long_dir), ret);
    snprintf(path, sizeof(path), "%s/%s", long_dir, names[0]);
    fd = xpn_creat(path, 0644);
    CHECK(fd >= 0, "xpn_creat(<%d chars>) = %d", (int)strlen(path), fd);
    if (fd >= 0) {
        xpn_close(fd);
    }
    dirp = xpn_opendir(long_dir);
    CHECK(dirp != NULL, "xpn_opendir(<%d chars>)", (int)strlen(long_dir));
    if (dirp != NULL) {
        int count = 0;
        struct dirent* ent;
        while ((ent = xpn_readdir(dirp)) != NULL) {
            count += (strcmp(ent->d_name, names[0]) == 0);
            free(ent);
        }
        xpn_rewinddir(dirp);
        while ((ent = xpn_readdir(dirp)) != NULL) {
            count += (strcmp(ent->d_name, names[0]) == 0);
            free(ent);
        }
        CHECK(count == 2, "long path: entry seen before and after xpn_rewinddir (%d of 2)", count);
        ret = xpn_closedir(dirp);
        CHECK(ret == 0, "xpn_closedir() = %d", ret);
    }
    ret = xpn_unlink(path);
    CHECK(ret == 0, "xpn_unlink(<%d chars>) = %d", (int)strlen(path), ret);
    ret = xpn_rmdir(long_dir);
    CHECK(ret == 0, "xpn_rmdir(<%d chars>) = %d", (int)strlen(long_dir), ret);

    // error cases
    snprintf(path, sizeof(path), "%s/does-not-exist", base);
    errno = 0;
    dirp = xpn_opendir(path);
    CHECK((dirp == NULL) && (errno == ENOENT), "xpn_opendir(missing) fails with ENOENT (errno=%d)", errno);
    if (dirp != NULL) {
        xpn_closedir(dirp);
    }

    errno = 0;
    ret = xpn_rmdir(base);
    CHECK((ret < 0) && (errno == ENOTEMPTY || errno == EEXIST), "xpn_rmdir(non-empty) fails (ret=%d errno=%d)", ret,
          errno);
    if (disk_root != NULL) {
        ret = disk_entries(base_rel);
        CHECK(ret == N_ENTRIES, "disk: %s/%s still has its %d entries", disk_root, base_rel, ret);
    }

    errno = 0;
    ret = xpn_rmdir(path);
    CHECK((ret < 0) && (errno == ENOENT), "xpn_rmdir(missing) fails with ENOENT (ret=%d errno=%d)", ret, errno);

    // cleanup
    for (i = 0; i < N_FILES; i++) {
        snprintf(path, sizeof(path), "%s/%s", base, names[i]);
        ret = xpn_unlink(path);
        CHECK(ret == 0, "xpn_unlink('%s') = %d", path, ret);
    }
    snprintf(path, sizeof(path), "%s/%s", base, names[N_FILES]);
    ret = xpn_rmdir(path);
    CHECK(ret == 0, "xpn_rmdir('%s') = %d", path, ret);
    if (disk_root != NULL) {
        ret = disk_entries(base_rel);
        CHECK(ret == 0, "disk: %s/%s is empty after unlink + rmdir (%d entries)", disk_root, base_rel, ret);
    }

    ret = xpn_rmdir(base);
    CHECK(ret == 0, "xpn_rmdir('%s') = %d", base, ret);
    if (disk_root != NULL) {
        CHECK(disk_type(base_rel) == 0, "disk: %s/%s no longer exists", disk_root, base_rel);
    }

    dirp = xpn_opendir(base);
    CHECK(dirp == NULL, "xpn_opendir() after xpn_rmdir fails");
    if (dirp != NULL) {
        xpn_closedir(dirp);
    }

    ret = xpn_destroy();
    if (ret < 0) {
        printf("[FAIL] xpn_destroy() = %d\n", ret);
        n_fail++;
    }

    printf("%s: %d check(s) failed\n", (n_fail == 0) ? "PASSED" : "FAILED", n_fail);
    return (n_fail == 0) ? 0 : 1;
}
