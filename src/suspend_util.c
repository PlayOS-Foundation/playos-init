/* SPDX-License-Identifier: MIT */
/*
 * suspend_util.c — small helpers for /sys/power suspend I/O (Sprint 97)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "playos-init/suspend_util.h"

int playos_suspend_read_mem_sleep(const char *path, char *out, size_t out_sz)
{
    if (!path || !out || out_sz == 0)
        return -1;
    out[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    char buf[128];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    int saved = errno;
    close(fd);
    errno = saved;
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                     buf[n - 1] == ' '))
        buf[--n] = '\0';
    snprintf(out, out_sz, "%s", buf);
    return 0;
}

int playos_suspend_write_state(const char *path, const char *state,
                               char *detail, size_t detail_sz)
{
    if (detail && detail_sz > 0)
        detail[0] = '\0';
    if (!path || !state)
        return -1;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        if (detail && detail_sz > 0)
            snprintf(detail, detail_sz, "open: %s", strerror(errno));
        return -1;
    }
    size_t len = strlen(state);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, state + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (detail && detail_sz > 0)
                snprintf(detail, detail_sz, "write: %s", strerror(errno));
            close(fd);
            return -1;
        }
        if (n == 0) {
            if (detail && detail_sz > 0)
                snprintf(detail, detail_sz, "write: no progress");
            close(fd);
            return -1;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0) {
        if (detail && detail_sz > 0)
            snprintf(detail, detail_sz, "close: %s", strerror(errno));
        return -1;
    }
    return 0;
}
