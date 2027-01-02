/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
/*
 * playos-init/store_seed.c — seed /data/config/stores.json (Sprint 24)
 */
#include "playos-init/store_seed.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SEED_MAX (64 * 1024)

int playos_store_seed_file(const char *seed_path, const char *dest_path)
{
    int sfd = -1, dfd = -1;
    struct stat st;
    char buf[SEED_MAX];
    char tmp[1024];
    size_t len = 0, done = 0;
    int n, rc = -1;

    if (!seed_path || !dest_path)
        return -1;
    if (access(dest_path, F_OK) == 0)
        return 0;
    sfd = open(seed_path, O_RDONLY | O_CLOEXEC);
    if (sfd < 0) {
        if (errno == ENOENT)
            return 1;
        return -1;
    }
    if (fstat(sfd, &st) != 0 || st.st_size < 0 ||
        (size_t)st.st_size > sizeof(buf)) {
        close(sfd);
        return -1;
    }
    while (done < (size_t)st.st_size) {
        ssize_t r = read(sfd, buf + done, (size_t)st.st_size - done);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            goto out;
        }
        if (r == 0)
            break;
        done += (size_t)r;
    }
    len = done;

    n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", dest_path, (int)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp))
        goto out;
    dfd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (dfd < 0)
        goto out;
    done = 0;
    while (done < len) {
        ssize_t w = write(dfd, buf + done, len - done);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            unlink(tmp);
            goto out;
        }
        done += (size_t)w;
    }
    if (fsync(dfd) != 0) {
        unlink(tmp);
        goto out;
    }
    close(dfd);
    dfd = -1;
    /* link() refuses to overwrite an existing destination. */
    if (link(tmp, dest_path) == 0) {
        unlink(tmp);
        rc = 2;
    } else if (errno == EEXIST) {
        unlink(tmp);
        rc = 0;
    } else {
        unlink(tmp);
        rc = -1;
    }
out:
    if (dfd >= 0)
        close(dfd);
    if (sfd >= 0)
        close(sfd);
    return rc;
}
