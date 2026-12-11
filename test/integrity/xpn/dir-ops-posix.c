
/*
 *  Copyright 2020-2026 Felix Garcia Carballeira, Diego Camarmas Alonso, Alejandro Calderon Mateos, Elias del Pozo Puñal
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
 * Directory API test with POSIX calls, to be run with a bypass library:
 *   mkdir, opendir, readdir, readdir64, rewinddir, closedir, rmdir
 *
 * Usage: env LD_PRELOAD=xpn_bypass[_proxy].so ./dir-ops-posix <dir inside the XPN prefix> <disk dir>
 *        i.e.: ./dir-ops-posix /tmp/expand/P1/posix /tmp/xpn-data/posix
 * The directory <disk dir>/... must hold what the test creates in <dir>.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define N_ENTRIES 4

static int failed = 0;

#define CHECK(cond, ...)                \
    do {                                \
        if (cond) {                     \
            printf("[ OK ] ");          \
        }                               \
        else {                          \
            printf("[FAIL] ");          \
            failed++;                   \
        }                               \
        printf(__VA_ARGS__);            \
        printf("\n");                   \
    } while (0)

// entries (without '.' and '..') read until the end; -1 if readdir ends with an error
static int count_entries(DIR* dirp, int use64)
{
    int n = 0;

    errno = 0;
    for (;;) {
        const char* name;
        if (use64) {
            struct dirent64* e = readdir64(dirp);
            if (e == NULL) break;
            name = e->d_name;
        }
        else {
            struct dirent* e = readdir(dirp);
            if (e == NULL) break;
            name = e->d_name;
        }
        if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
            n++;
        }
    }

    return (errno == 0) ? n : -1;
}

int main(int argc, char* argv[])
{
    char path[PATH_MAX], disk[PATH_MAX];
    DIR* dirp;
    int n, ret;

    if (argc < 3) {
        printf("Usage: %s <dir inside the XPN prefix> <disk dir>\n", argv[0]);
        return 1;
    }
    const char* base = argv[1];

    ret = mkdir(base, 0755);
    CHECK(ret == 0, "mkdir('%s') = %d", base, ret);

    struct stat st;
    CHECK(stat(argv[2], &st) == 0 && S_ISDIR(st.st_mode), "disk: %s is a directory", argv[2]);

    // entries: created with mkdir through the bypass
    for (int i = 0; i < N_ENTRIES; i++) {
        snprintf(path, sizeof(path), "%s/d%d", base, i);
        ret = mkdir(path, 0755);
        CHECK(ret == 0, "mkdir('%s') = %d", path, ret);
    }

    dirp = opendir(base);
    CHECK(dirp != NULL, "opendir('%s')", base);
    if (dirp != NULL) {
        n = count_entries(dirp, 0);
        CHECK(n == N_ENTRIES, "readdir: %d of %d entries", n, N_ENTRIES);

        errno = 0;
        CHECK(readdir(dirp) == NULL && errno == 0, "readdir after the end returns NULL with errno=0 (%d)", errno);

        rewinddir(dirp);
        n = count_entries(dirp, 0);
        CHECK(n == N_ENTRIES, "after rewinddir: %d of %d entries", n, N_ENTRIES);

        rewinddir(dirp);
        n = count_entries(dirp, 1);
        CHECK(n == N_ENTRIES, "readdir64 after rewinddir: %d of %d entries", n, N_ENTRIES);

        ret = closedir(dirp);
        CHECK(ret == 0, "closedir() = %d", ret);
    }

    // two streams at once on the same directory
    DIR* d1 = opendir(base);
    DIR* d2 = opendir(base);
    CHECK(d1 != NULL && d2 != NULL, "two opendir() on the same directory");
    if (d1 != NULL && d2 != NULL) {
        struct dirent* e1 = readdir(d1);
        char name1[256];
        snprintf(name1, sizeof(name1), "%s", (e1 != NULL) ? e1->d_name : "");
        n = count_entries(d2, 0);
        CHECK(n == N_ENTRIES, "second stream not moved by the first one: %d of %d entries", n, N_ENTRIES);
        CHECK(e1 != NULL && strcmp(e1->d_name, name1) == 0,
              "entry of the first stream still valid after reading the second one ('%s')", name1);
    }
    if (d1 != NULL) closedir(d1);
    if (d2 != NULL) closedir(d2);

    errno = 0;
    snprintf(path, sizeof(path), "%s/missing", base);
    dirp = opendir(path);
    CHECK(dirp == NULL && errno == ENOENT, "opendir(missing) fails with ENOENT (errno=%d)", errno);

    errno = 0;
    ret = rmdir(base);
    CHECK(ret < 0 && (errno == ENOTEMPTY || errno == EEXIST), "rmdir(non-empty) fails (ret=%d errno=%d)", ret, errno);

    for (int i = 0; i < N_ENTRIES; i++) {
        snprintf(path, sizeof(path), "%s/d%d", base, i);
        ret = rmdir(path);
        CHECK(ret == 0, "rmdir('%s') = %d", path, ret);
    }
    ret = rmdir(base);
    CHECK(ret == 0, "rmdir('%s') = %d", base, ret);

    snprintf(disk, sizeof(disk), "%s", argv[2]);
    CHECK(stat(disk, &st) < 0, "disk: %s no longer exists", disk);

    if (failed == 0) {
        printf("PASSED\n");
    }
    else {
        printf("FAILED: %d check(s) failed\n", failed);
    }
    return (failed == 0) ? 0 : 1;
}
