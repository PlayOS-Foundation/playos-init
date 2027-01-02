/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/logging.c — Bounded ring-buffer logging
 *
 * Logs are written to a ring buffer in memory and flushed to
 * /run/playos/log/init.log. If the log file cannot be opened,
 * fall back to stderr/console. Must never crash PID 1.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/reboot.h>
#include <sys/types.h>

#include "playos-init/init.h"

/* ── Timestamp helper ────────────────────────────────────────────── */

static void get_timestamp(char *buf, size_t size)
{
    struct timespec ts;
    /* Use CLOCK_MONOTONIC for uptime-based timestamps (no RTC dependency) */
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        snprintf(buf, size, "[%10lu]", (unsigned long)time(NULL));
        return;
    }
    snprintf(buf, size, "[%10lu.%03lu]",
             (unsigned long)ts.tv_sec,
             (unsigned long)(ts.tv_nsec / 1000000));
}

/* ── Ring buffer append ──────────────────────────────────────────── */

static void ring_append(struct playos_init_state *s, const char *line)
{
    int len = (int)strlen(line);
    int pos = s->log_write_pos;

    for (int i = 0; i < len; i++) {
        s->log_ring[pos] = line[i];
        pos++;
        if (pos >= PLAYOS_LOG_RING_SIZE) {
            pos = 0;
            s->log_wrapped = 1;
        }
    }

    /* Ensure newline */
    if (len > 0 && line[len - 1] != '\n') {
        s->log_ring[pos] = '\n';
        pos++;
        if (pos >= PLAYOS_LOG_RING_SIZE) {
            pos = 0;
            s->log_wrapped = 1;
        }
    }

    s->log_write_pos = pos;
}

/* ── Initialize logging ──────────────────────────────────────────── */

/* Defined below; declared here because the boot-marker helper persists its
 * summary through it. */
void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...);

/* ── S14-P1: early boot markers ─────────────────────────────────────
 * The first (initramfs) init has no persistent log: /data is not mounted yet,
 * so everything it does before the pivot was invisible, and 2.7 s of a 6.5 s
 * boot could not be attributed. /dev/kmsg goes to the kernel log, whose
 * timestamps are absolute boot times, so the whole boot - kernel, first init,
 * pivot, second init - reads as one timeline with `dmesg`. The same markers are
 * mirrored into a tmpfs file that survives the pivot (/run is moved across), so
 * the second init can persist them under /data. Best effort throughout: PID 1
 * must never die here. */

#define PLAYOS_BOOT_MARKS_PATH "/run/playos/boot-marks.log"
#define PLAYOS_BOOT_MARKS_PERSIST "/data/log/boot-marks.log"

void playos_boot_mark(const char *fmt, ...)
{
    char msg[256];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    struct timespec ts;
    double t = 0.0;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        t = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;

    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        dprintf(fd, "playos-init: %s\n", msg);
        close(fd);
    }

    int f = open(PLAYOS_BOOT_MARKS_PATH,
                 O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (f >= 0) {
        dprintf(f, "[%10.3f] %s\n", t, msg);
        close(f);
    }
}

void playos_boot_marks_persist(struct playos_init_state *s)
{
    int in = open(PLAYOS_BOOT_MARKS_PATH, O_RDONLY | O_CLOEXEC);
    if (in < 0)
        return;

    int out = open(PLAYOS_BOOT_MARKS_PERSIST,
                   O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (out < 0) {
        close(in);
        return;
    }

    char buf[4096];
    ssize_t n;
    ssize_t total = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0)
                break;
            off += w;
        }
        total += n;
    }
    close(in);
    close(out);

    if (s)
        playos_log_write(s, "init",
                         "boot marks (%ld bytes) persisted to %s",
                         (long)total, PLAYOS_BOOT_MARKS_PERSIST);
}

void playos_log_init(struct playos_init_state *s)
{
    /* Create log directory */
    mkdir("/run/playos", 0755);
    mkdir("/run/playos/log", 0755);

    /* Try to open the log file */
    s->log_fd = open("/run/playos/log/init.log",
                     O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (s->log_fd < 0) {
        /* Fall back to stderr */
        dprintf(STDERR_FILENO,
                "playos-init: cannot open init.log: %s (using stderr)\n",
                strerror(errno));
    }

    memset(s->log_ring, 0, sizeof(s->log_ring));
    s->log_write_pos = 0;
    s->log_wrapped = 0;
}

/* ── Log write ───────────────────────────────────────────────────── */

/*
 * Flush the in-memory ring buffer to fd, oldest bytes first, so that
 * early-boot lines (written before /data was mounted) survive into the
 * persistent on-device log.
 */
static void ring_flush_to_fd(struct playos_init_state *s, int fd)
{
    if (s->log_wrapped) {
        /* Wrapped: tail..end, then start..write_pos */
        ssize_t w = write(fd, s->log_ring + s->log_write_pos,
                          (size_t)(PLAYOS_LOG_RING_SIZE - s->log_write_pos));
        (void)w;
    }
    if (s->log_write_pos > 0) {
        ssize_t w = write(fd, s->log_ring, (size_t)s->log_write_pos);
        (void)w;
    }
}

/*
 * Open the persistent on-device log on the data partition. Called once
 * /data has been mounted and /data/log created. The RAM log in
 * /run/playos/log/init.log remains the primary target; this is an
 * additional sink so the boot trace survives power-off. Any early-boot
 * lines already buffered are flushed first so they aren't lost.
 */
void playos_log_open_persistent(struct playos_init_state *s)
{
    if (s->log_fd_persistent >= 0)
        return; /* already open */
    int fd = open("/data/log/init.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        dprintf(STDERR_FILENO,
                "playos-init: cannot open /data/log/init.log: %s "
                "(logging to /run only)\n",
                strerror(errno));
        return;
    }

    s->log_fd_persistent = fd;

    /* Preserve the early-boot trace already held in the ring buffer. */
    ring_flush_to_fd(s, fd);
}

/* S13.7: close the persistent /data/log/init.log fd before unmounting /data
 * so the runtime installer handoff does not hit EBUSY. */
void playos_log_close_persistent(struct playos_init_state *s)
{
    if (s->log_fd_persistent >= 0) {
        close(s->log_fd_persistent);
        s->log_fd_persistent = -1;
    }
}

void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
{
    char ts[32];
    char line[512];
    int line_len;

    get_timestamp(ts, sizeof(ts));

    /* Build the log prefix: [timestamp] [TAG] */
    line_len = snprintf(line, sizeof(line), "%s [%-5s] ", ts, tag);

    /* Append the formatted message */
    va_list ap;
    va_start(ap, fmt);
    line_len += vsnprintf(line + line_len, sizeof(line) - line_len, fmt, ap);
    va_end(ap);

    /* Append newline if there's room */
    if (line_len < (int)sizeof(line) - 1) {
        line[line_len] = '\n';
        line[line_len + 1] = '\0';
    }

    /* Write to ring buffer */
    ring_append(s, line);

    /* Write to log file (best-effort) */
    if (s->log_fd >= 0) {
        /* Ignore errors — logging must not crash PID 1 */
        ssize_t written = write(s->log_fd, line, strlen(line));
        (void)written;
    }

    /* Also persist to /data/log/init.log when available (best-effort) */
    if (s->log_fd_persistent >= 0) {
        ssize_t written = write(s->log_fd_persistent, line, strlen(line));
        (void)written;
    }

    /*
     * Also write to stderr/console during early boot
     * so it's visible on the serial console.
     */
    dprintf(STDERR_FILENO, "%s", line);
}

/* ── Fatal log — writes then halts ───────────────────────────────── */

void playos_log_fatal(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
{
    char ts[32];
    char line[512];

    get_timestamp(ts, sizeof(ts));
    int line_len = snprintf(line, sizeof(line), "%s [FATAL] [%s] ", ts, tag);

    va_list ap;
    va_start(ap, fmt);
    line_len += vsnprintf(line + line_len, sizeof(line) - line_len, fmt, ap);
    va_end(ap);

    if (line_len < (int)sizeof(line) - 1) {
        line[line_len] = '\n';
        line[line_len + 1] = '\0';
    }

    /* Write to all available outputs */
    ring_append(s, line);
    if (s->log_fd >= 0) {
        write(s->log_fd, line, strlen(line));
    }
    if (s->log_fd_persistent >= 0) {
        write(s->log_fd_persistent, line, strlen(line));
    }
    dprintf(STDERR_FILENO, "%s", line);

    /* Sync and halt */
    sync();
    reboot(RB_HALT_SYSTEM);
}
