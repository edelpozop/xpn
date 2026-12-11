
/*
 *  Workload with known access patterns for test-xpn-stats.sh
 *  (partition P1 with a block size of 64 KiB and 4 servers):
 *
 *    A) /P1/seq:   64 sequential writes of 4 KiB
 *    B) /P1/seq:   16 strided reads of 4 KiB, offsets 0, 16K, 32K, ...
 *    C) /P1/seq:   16 backward reads of 4 KiB, offsets 240K, 224K, ..., 0
 *    D) /P1/big:   4 aligned writes of 256 KiB (4 blocks, 4 servers each)
 *    E) /P1/s<i>:  10 small files of 1 KiB (create, write, close)
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xpn.h"

#define KB 1024

static char buf[256 * KB];

static int check(long ret, const char* what)
{
    if (ret < 0) {
        fprintf(stderr, "xpn-stats-patterns: %s failed\n", what);
        exit(1);
    }
    return (int)ret;
}

int main(void)
{
    char path[64];
    int fd, i;

    memset(buf, 'x', sizeof(buf));
    check(xpn_init(), "xpn_init");

    // A) sequential small writes
    fd = check(xpn_open("/P1/seq", O_CREAT | O_TRUNC | O_WRONLY, 0644), "open seq");
    for (i = 0; i < 64; i++) check(xpn_write(fd, buf, 4 * KB), "write seq");
    check(xpn_close(fd), "close seq");

    // B) strided reads
    fd = check(xpn_open("/P1/seq", O_RDONLY), "open strided");
    for (i = 0; i < 16; i++) {
        check(xpn_lseek(fd, (off_t)i * 16 * KB, SEEK_SET), "lseek strided");
        check(xpn_read(fd, buf, 4 * KB), "read strided");
    }
    check(xpn_close(fd), "close strided");

    // C) backward reads
    fd = check(xpn_open("/P1/seq", O_RDONLY), "open backward");
    for (i = 15; i >= 0; i--) {
        check(xpn_lseek(fd, (off_t)i * 16 * KB, SEEK_SET), "lseek backward");
        check(xpn_read(fd, buf, 4 * KB), "read backward");
    }
    check(xpn_close(fd), "close backward");

    // D) large aligned writes
    fd = check(xpn_open("/P1/big", O_CREAT | O_TRUNC | O_WRONLY, 0644), "open big");
    for (i = 0; i < 4; i++) check(xpn_write(fd, buf, 256 * KB), "write big");
    check(xpn_close(fd), "close big");

    // E) small files
    for (i = 0; i < 10; i++) {
        snprintf(path, sizeof(path), "/P1/s%d", i);
        fd = check(xpn_open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644), "open small");
        check(xpn_write(fd, buf, 1 * KB), "write small");
        check(xpn_close(fd), "close small");
    }

    check(xpn_destroy(), "xpn_destroy");
    return 0;
}
