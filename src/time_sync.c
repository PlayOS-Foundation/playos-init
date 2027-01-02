/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/time_sync.c — System time (Sprint 47, ADR-0017)
 *
 * Why this is not "add RTC support": the x86 platform clock already seeds
 * CLOCK_REALTIME from firmware at boot and corrects it on resume. What is
 * missing is (a) anyone checking whether that time is plausible, (b) anything
 * persisting a corrected time, and (c) anything correcting it at all. This file
 * provides all three without adding a kernel clock source and without a helper
 * process: SNTP is two UDP packets, run as a poll-driven state machine so PID 1
 * never blocks on the network.
 *
 * Servers must be numeric addresses. Hostname resolution (getaddrinfo) can block
 * for seconds against a dead resolver, which PID 1 must never do; public NTP
 * anycast addresses are stable, and a site can put its own server's IP in
 * /data/config/ntp.conf.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "playos-init/init.h"
#include "playos-init/time_sync.h"

/* Declared locally, as the other init subsystems do (logging.c defines it). */
extern void playos_log_write(struct playos_init_state *s, const char *tag,
                             const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define NTP_PORT 123
#define NTP_PACKET_LEN 48
#define NTP_UNIX_DELTA 2208988800LL /* seconds between 1900 and 1970 */

/* Numeric defaults: Cloudflare, Google, Cloudflare secondary. */
static const char *const k_default_servers[PLAYOS_TIME_MAX_SERVERS] = {
    "162.159.200.1",
    "216.239.35.0",
    "162.159.200.123"
};

static const char *const k_source_names[] = {
    "none", "firmware", "floor", "manual", "ntp"
};

static const char *const k_reason_names[] = {
    "none", "no_network", "ntp_timeout", "ntp_bad_reply", "clock_implausible"
};

/* ── Time helpers ───────────────────────────────────────────────────── */

long long
playos_time_monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static int64_t
realtime_us(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return 0;
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000L;
}

static int
set_realtime_us(int64_t unix_us)
{
    struct timespec ts;

    if (unix_us <= 0)
        return -1;
    ts.tv_sec = (time_t)(unix_us / 1000000LL);
    ts.tv_nsec = (long)(unix_us % 1000000LL) * 1000L;
    /* No logging here: also called from boot seeding, where the log may not be
     * open yet. Callers log the outcome. */
    return clock_settime(CLOCK_REALTIME, &ts) == 0 ? 0 : -1;
}

int
playos_time_plausible(time_t t)
{
    struct tm tm;

    if (t <= 0)
        return 0;
    if (gmtime_r(&t, &tm) == NULL)
        return 0;
    return tm.tm_year + 1900 >= PLAYOS_TIME_MIN_YEAR;
}

/* Compile-time year, so an absurd reply can be rejected without trusting the
 * (possibly wrong) current clock. */
static int
build_year(void)
{
    const char *d = __DATE__; /* "Mmm dd yyyy" */

    return atoi(d + 7);
}

static int
unix_year(time_t t)
{
    struct tm tm;

    if (t <= 0 || gmtime_r(&t, &tm) == NULL)
        return 0;
    return tm.tm_year + 1900;
}

int
playos_time_floor_valid(time_t t)
{
    int year = unix_year(t);

    /* Deliberately not compared against time(NULL): when the firmware clock is
     * the thing that is wrong, a correct floor looks like it is in the future,
     * and rejecting it is exactly the bug this rule exists to avoid. Bound it
     * against the build instead — a floor cannot be from after the OS was
     * built. */
    if (year < PLAYOS_TIME_MIN_YEAR)
        return 0;
    if (year > build_year() + 1)
        return 0;
    return 1;
}

const char *
playos_time_source_name(int source)
{
    if (source < 0 || source >= (int)(sizeof(k_source_names) / sizeof(k_source_names[0])))
        return "none";
    return k_source_names[source];
}

const char *
playos_time_reason_name(int reason)
{
    if (reason < 0 || reason >= (int)(sizeof(k_reason_names) / sizeof(k_reason_names[0])))
        return "none";
    return k_reason_names[reason];
}

/* ── SNTP wire format ───────────────────────────────────────────────── */

uint64_t
playos_sntp_from_unix_us(int64_t unix_us)
{
    int64_t sec = unix_us / 1000000LL;
    int64_t frac = unix_us % 1000000LL;
    uint64_t ntp_sec = (uint64_t)(sec + NTP_UNIX_DELTA);
    uint64_t ntp_frac = (uint64_t)(frac * 4294967296LL / 1000000LL);

    return (ntp_sec << 32) | (ntp_frac & 0xffffffffULL);
}

int64_t
playos_sntp_to_unix_us(uint64_t ntp)
{
    uint64_t sec = ntp >> 32;
    uint64_t frac = ntp & 0xffffffffULL;
    int64_t unix_sec = (int64_t)sec - NTP_UNIX_DELTA;

    return unix_sec * 1000000LL + (int64_t)(frac * 1000000ULL >> 32);
}

void
playos_sntp_build_request(uint8_t out[NTP_PACKET_LEN], uint64_t tx_ntp)
{
    memset(out, 0, NTP_PACKET_LEN);
    out[0] = (0u << 6) | (4u << 3) | 3u; /* LI 0, VN 4, client */
    out[1] = 0;                          /* stratum: unspecified */
    out[2] = 6;                          /* poll */
    out[3] = 0xec;                       /* precision ~ 2^-20 */
    for (int i = 0; i < 8; i++)
        out[40 + i] = (uint8_t)(tx_ntp >> (56 - 8 * i));
}

static uint64_t
read_be64(const uint8_t *p)
{
    uint64_t v = 0;

    for (int i = 0; i < 8; i++)
        v = (v << 8) | p[i];
    return v;
}

int
playos_sntp_parse(const uint8_t *pkt, size_t len, uint64_t *originate,
                  uint64_t *receive, uint64_t *transmit, uint8_t *li,
                  uint8_t *mode, uint8_t *stratum)
{
    if (pkt == NULL || len < NTP_PACKET_LEN)
        return -1;

    if (li)
        *li = (uint8_t)((pkt[0] >> 6) & 0x3u);
    if (mode)
        *mode = (uint8_t)(pkt[0] & 0x7u);
    if (stratum)
        *stratum = pkt[1];
    if (originate)
        *originate = read_be64(pkt + 24);
    if (receive)
        *receive = read_be64(pkt + 32);
    if (transmit)
        *transmit = read_be64(pkt + 40);
    return 0;
}

int
playos_sntp_compute(int64_t t1_us, int64_t t2_us, int64_t t3_us, int64_t t4_us,
                    int64_t *offset_us, int64_t *delay_us)
{
    int64_t off, del;

    if (t1_us <= 0 || t2_us <= 0 || t3_us <= 0 || t4_us <= 0)
        return -1;

    off = ((t2_us - t1_us) + (t3_us - t4_us)) / 2;
    del = (t4_us - t1_us) - (t3_us - t2_us);

    if (offset_us)
        *offset_us = off;
    if (delay_us)
        *delay_us = del;
    return 0;
}

/* ── Floor file and status file ─────────────────────────────────────── */

static int
floor_read(time_t *out)
{
    char buf[64];
    int fd = open(PLAYOS_TIME_FLOOR_PATH, O_RDONLY | O_CLOEXEC);
    ssize_t n;
    long long v;
    char *end = NULL;

    if (fd < 0)
        return -1;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = '\0';

    errno = 0;
    v = strtoll(buf, &end, 10);
    if (errno != 0 || end == buf || v <= 0)
        return -1;
    if (!playos_time_floor_valid((time_t)v))
        return -1;

    *out = (time_t)v;
    return 0;
}

static void
floor_write(struct playos_init_state *s, time_t t)
{
    char path[64];
    char buf[32];
    int fd, len;

    if (!playos_time_plausible(t))
        return;

    snprintf(path, sizeof(path), "%s.tmp", PLAYOS_TIME_FLOOR_PATH);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        playos_log_write(s, "time", "floor: cannot open %s: %s", path,
                         strerror(errno));
        return;
    }
    len = snprintf(buf, sizeof(buf), "%lld\n", (long long)t);
    if (write(fd, buf, (size_t)len) != len)
        playos_log_write(s, "time", "floor: short write: %s", strerror(errno));
    if (fsync(fd) != 0)
        playos_log_write(s, "time", "floor: fsync failed: %s", strerror(errno));
    close(fd);
    if (rename(path, PLAYOS_TIME_FLOOR_PATH) != 0)
        playos_log_write(s, "time", "floor: rename failed: %s", strerror(errno));
}

int
playos_time_status_fields(struct playos_init_state *s, char *buf, size_t sz)
{
    const char *reason = playos_time_reason_name(s->time.last_reason);
    int n;

    /* "pending" tells the caller a round is in flight: arming is instant, the
     * exchange is not, and PID 1 must not block waiting for it. The shell and
     * the CLI poll until this clears. */
    int pending = (s->time.armed && s->time.phase != PLAYOS_TIME_PHASE_OFF);

    if (s->time.last_reason == PLAYOS_TIME_REASON_NONE ||
        s->time.synced) {
        n = snprintf(buf, sz,
                     "\"v\":1,\"synced\":%s,\"pending\":%s,\"source\":\"%s\","
                     "\"at\":%lld,\"offset_ms\":%lld,\"last_sync\":%lld,"
                     "\"reason\":null",
                     s->time.synced ? "true" : "false",
                     pending ? "true" : "false",
                     playos_time_source_name(s->time.source),
                     (long long)time(NULL), s->time.offset_ms,
                     (long long)s->time.last_sync);
    } else {
        n = snprintf(buf, sz,
                     "\"v\":1,\"synced\":false,\"pending\":%s,\"source\":\"%s\","
                     "\"at\":%lld,\"offset_ms\":%lld,\"last_sync\":%lld,"
                     "\"reason\":\"%s\"",
                     pending ? "true" : "false",
                     playos_time_source_name(s->time.source),
                     (long long)time(NULL), s->time.offset_ms,
                     (long long)s->time.last_sync, reason);
    }
    if (n < 0 || (size_t)n >= sz)
        return -1;
    return n;
}

static void
status_write(struct playos_init_state *s)
{
    char fields[384];
    char body[400];
    char path[64];
    int fd, len;

    if (playos_time_status_fields(s, fields, sizeof(fields)) < 0)
        return;

    len = snprintf(body, sizeof(body), "{%s}", fields);
    if (len < 0 || (size_t)len >= sizeof(body))
        return;

    /* Boot seeding runs before the IPC server creates /run/playos, and the
     * status lives one level deeper — both directories are ours to make. */
    mkdir("/run/playos", 0755);
    mkdir("/run/playos/time", 0755);
    snprintf(path, sizeof(path), "%s.tmp", PLAYOS_TIME_STATUS_PATH);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return;
    if (write(fd, body, (size_t)len) != len) {
        close(fd);
        unlink(path);
        return;
    }
    close(fd);
    if (rename(path, PLAYOS_TIME_STATUS_PATH) != 0)
        unlink(path);
}

/* ── Network readiness ──────────────────────────────────────────────── */

/* A default route with the gateway flag, on anything but loopback. Reading
 * /proc/net/route is the only network check init can make synchronously;
 * playos-net answers asynchronously to whoever asked. */
int
playos_time_has_default_route(void)
{
    FILE *f = fopen("/proc/net/route", "r");
    char line[256];
    int found = 0;

    if (f == NULL)
        return 0;
    if (fgets(line, sizeof(line), f) == NULL) { /* header */
        fclose(f);
        return 0;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char iface[64];
        unsigned long dest = 0, gw = 0;
        unsigned int flags = 0;

        if (sscanf(line, "%63s %lx %lx %x", iface, &dest, &gw, &flags) != 4)
            continue;
        if (dest != 0)
            continue;
        if (!(flags & 0x2u)) /* RTF_GATEWAY */
            continue;
        if (strcmp(iface, "lo") == 0)
            continue;
        found = 1;
        break;
    }
    fclose(f);
    return found;
}

static void
load_servers(struct playos_init_state *s)
{
    FILE *f;
    char line[128];
    int n = 0;

    s->time.server_count = 0;

    f = fopen(PLAYOS_TIME_NTP_CONF, "r");
    if (f != NULL) {
        while (n < PLAYOS_TIME_MAX_SERVERS && fgets(line, sizeof(line), f) != NULL) {
            char *p = line;
            char *end;
            struct in_addr a4;

            while (*p == ' ' || *p == '\t')
                p++;
            end = p + strlen(p);
            while (end > p && (end[-1] == '\n' || end[-1] == '\r' ||
                               end[-1] == ' ' || end[-1] == '\t'))
                *--end = '\0';
            if (*p == '\0' || *p == '#')
                continue;
            if (inet_pton(AF_INET, p, &a4) != 1) {
                playos_log_write(s, "time",
                                 "ntp.conf: ignoring non-numeric server '%s'", p);
                continue;
            }
            if (strlen(p) >= PLAYOS_TIME_HOST_LEN) {
                playos_log_write(s, "time",
                                 "ntp.conf: server address too long");
                continue;
            }
            memcpy(s->time.servers[n], p, strlen(p) + 1);
            n++;
        }
        fclose(f);
    }

    if (n == 0) {
        for (int i = 0; i < PLAYOS_TIME_MAX_SERVERS; i++)
            snprintf(s->time.servers[i], PLAYOS_TIME_HOST_LEN, "%s",
                     k_default_servers[i]);
        n = PLAYOS_TIME_MAX_SERVERS;
    }
    s->time.server_count = n;
}

/* ── State machine ──────────────────────────────────────────────────── */

static void
close_socket(struct playos_init_state *s)
{
    if (s->time.fd >= 0) {
        close(s->time.fd);
        s->time.fd = -1;
    }
}

static void
finish(struct playos_init_state *s, int reason)
{
    s->time.armed = 0;
    s->time.phase = PLAYOS_TIME_PHASE_OFF;
    s->time.last_reason = reason;
    close_socket(s);
    status_write(s);
}

static void
next_server(struct playos_init_state *s)
{
    s->time.server_idx++;
    if (s->time.server_idx < s->time.server_count) {
        s->time.phase = PLAYOS_TIME_PHASE_WAIT_NET; /* reuse: decide + send */
        s->time.deadline_ms = 0;
        return;
    }

    s->time.server_idx = 0;
    s->time.rounds++;
    if (s->time.rounds >= PLAYOS_TIME_MAX_ROUNDS) {
        playos_log_write(s, "time", "sync failed after %d rounds (%s)",
                         s->time.rounds,
                         playos_time_reason_name(s->time.last_reason));
        finish(s, s->time.last_reason ? s->time.last_reason
                                     : PLAYOS_TIME_REASON_NTP_TIMEOUT);
        return;
    }
    s->time.phase = PLAYOS_TIME_PHASE_BACKOFF;
    s->time.deadline_ms = playos_time_monotonic_ms() + PLAYOS_TIME_ROUND_BACKOFF_MS;
    playos_log_write(s, "time", "round %d failed (%s); backing off",
                     s->time.rounds,
                     playos_time_reason_name(s->time.last_reason));
}

static void
send_request(struct playos_init_state *s)
{
    struct sockaddr_in sa;
    uint8_t pkt[NTP_PACKET_LEN];
    int64_t now_us = realtime_us();
    uint64_t tx;
    int fd;

    if (s->time.server_idx >= s->time.server_count) {
        next_server(s);
        return;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(NTP_PORT);
    if (inet_pton(AF_INET, s->time.servers[s->time.server_idx], &sa.sin_addr) != 1) {
        s->time.last_reason = PLAYOS_TIME_REASON_NTP_BAD_REPLY;
        next_server(s);
        return;
    }

    if (s->time.fd < 0) {
        fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) {
            playos_log_write(s, "time", "socket failed: %s", strerror(errno));
            finish(s, PLAYOS_TIME_REASON_NTP_TIMEOUT);
            return;
        }
        s->time.fd = fd;
    }

    tx = playos_sntp_from_unix_us(now_us);
    /* Mix in monotonic time so two requests in the same microsecond still
     * differ; the origin field only has to match, it is not a security value. */
    tx ^= (uint64_t)playos_time_monotonic_ms() & 0xffffULL;
    playos_sntp_build_request(pkt, tx);
    memcpy(s->time.tx, pkt, NTP_PACKET_LEN);

    if (sendto(s->time.fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&sa,
               sizeof(sa)) != (ssize_t)sizeof(pkt)) {
        playos_log_write(s, "time", "send to %s failed: %s",
                         s->time.servers[s->time.server_idx], strerror(errno));
        s->time.last_reason = (errno == ENETUNREACH || errno == EHOSTUNREACH ||
                               errno == EAGAIN)
                                  ? PLAYOS_TIME_REASON_NO_NETWORK
                                  : PLAYOS_TIME_REASON_NTP_TIMEOUT;
        next_server(s);
        return;
    }

    s->time.phase = PLAYOS_TIME_PHASE_WAIT_REPLY;
    s->time.deadline_ms = playos_time_monotonic_ms() + PLAYOS_TIME_REPLY_MS;
}

static void
apply_offset(struct playos_init_state *s, int64_t offset_us, int64_t now_us)
{
    int64_t new_us = now_us + offset_us;
    time_t sec = (time_t)(new_us / 1000000LL);
    struct tm tm;

    if (!playos_time_plausible(sec) ||
        (gmtime_r(&sec, &tm) != NULL &&
         tm.tm_year + 1900 > build_year() + PLAYOS_TIME_MAX_YEAR_OFFSET)) {
        s->time.last_reason = PLAYOS_TIME_REASON_NTP_BAD_REPLY;
        next_server(s);
        return;
    }

    if (offset_us >= PLAYOS_TIME_STEP_US || offset_us <= -PLAYOS_TIME_STEP_US) {
        if (set_realtime_us(new_us) != 0) {
            /* Refusing to claim a sync we could not apply keeps the status
             * honest: a non-root caller gets EPERM, pid 1 gets zero. */
            playos_log_write(s, "time", "clock_settime failed: %s",
                             strerror(errno));
            s->time.last_reason = PLAYOS_TIME_REASON_CLOCK_IMPLAUSIBLE;
            next_server(s);
            return;
        }
    }

    s->time.source = PLAYOS_TIME_SRC_NTP;
    s->time.synced = 1;
    s->time.last_reason = PLAYOS_TIME_REASON_NONE;
    s->time.offset_ms = offset_us / 1000;
    s->time.last_sync = (time_t)(new_us / 1000000LL);

    playos_log_write(s, "time", "synced with %s: offset %lld ms",
                     s->time.servers[s->time.server_idx],
                     (long long)(offset_us / 1000));

    floor_write(s, s->time.last_sync);
    finish(s, PLAYOS_TIME_REASON_NONE);
}

void
playos_time_poll_fd(struct playos_init_state *s)
{
    uint8_t pkt[128];
    uint64_t originate = 0, receive = 0, transmit = 0, sent = 0;
    uint8_t li = 0, mode = 0, stratum = 0;
    ssize_t n;
    int64_t t1_us, t4_us, offset_us = 0, delay_us = 0;

    if (s->time.fd < 0 || s->time.phase != PLAYOS_TIME_PHASE_WAIT_REPLY)
        return;

    n = recv(s->time.fd, pkt, sizeof(pkt), 0);
    if (n <= 0)
        return; /* deadline handles it */

    if (playos_sntp_parse(pkt, (size_t)n, &originate, &receive, &transmit,
                          &li, &mode, &stratum) != 0) {
        s->time.last_reason = PLAYOS_TIME_REASON_NTP_BAD_REPLY;
        next_server(s);
        return;
    }

    /* The request bytes are big-endian; rebuild the value we sent. */
    for (int i = 0; i < 8; i++)
        sent = (sent << 8) | s->time.tx[40 + i];
    if (originate != sent) {
        s->time.last_reason = PLAYOS_TIME_REASON_NTP_BAD_REPLY;
        next_server(s);
        return;
    }

    if (mode != 4 || li == 3 || stratum < 1 || stratum > 15 ||
        receive == 0 || transmit == 0) {
        s->time.last_reason = PLAYOS_TIME_REASON_NTP_BAD_REPLY;
        next_server(s);
        return;
    }

    t1_us = playos_sntp_to_unix_us(sent);
    t4_us = realtime_us();

    if (playos_sntp_compute(t1_us, playos_sntp_to_unix_us(receive),
                            playos_sntp_to_unix_us(transmit), t4_us,
                            &offset_us, &delay_us) != 0 ||
        delay_us > PLAYOS_TIME_MAX_DELAY_US || delay_us < -PLAYOS_TIME_MAX_DELAY_US) {
        s->time.last_reason = PLAYOS_TIME_REASON_NTP_BAD_REPLY;
        next_server(s);
        return;
    }

    apply_offset(s, offset_us, t4_us);
}

void
playos_time_tick(struct playos_init_state *s)
{
    long long now;

    if (!s->time.armed)
        return;

    now = playos_time_monotonic_ms();
    if (now < s->time.deadline_ms && s->time.phase != PLAYOS_TIME_PHASE_WAIT_REPLY)
        return;

    switch (s->time.phase) {
    case PLAYOS_TIME_PHASE_WAIT_NET:
        if (s->time.deadline_ms != 0 && now < s->time.deadline_ms)
            return;
        if (!playos_time_has_default_route()) {
            if (s->time.last_reason != PLAYOS_TIME_REASON_NO_NETWORK)
                playos_log_write(s, "time", "no default route yet; waiting");
            s->time.last_reason = PLAYOS_TIME_REASON_NO_NETWORK;
            s->time.deadline_ms = now + 2000;
            return;
        }
        s->time.last_reason = PLAYOS_TIME_REASON_NONE;
        send_request(s);
        return;

    case PLAYOS_TIME_PHASE_WAIT_REPLY:
        if (now < s->time.deadline_ms)
            return;
        s->time.last_reason = PLAYOS_TIME_REASON_NTP_TIMEOUT;
        next_server(s);
        return;

    case PLAYOS_TIME_PHASE_BACKOFF:
        if (now < s->time.deadline_ms)
            return;
        s->time.phase = PLAYOS_TIME_PHASE_WAIT_NET;
        s->time.deadline_ms = 0;
        return;

    default:
        return;
    }
}

int
playos_time_poll_timeout_ms(struct playos_init_state *s)
{
    long long now, next, delta;

    if (!s->time.armed)
        return 1000;

    now = playos_time_monotonic_ms();
    next = s->time.deadline_ms;
    if (s->time.phase == PLAYOS_TIME_PHASE_WAIT_NET && next == 0)
        return 0;

    delta = next - now;
    if (delta < 0)
        delta = 0;
    if (delta > 1000)
        delta = 1000;
    return (int)delta;
}

void
playos_time_arm(struct playos_init_state *s)
{
    if (s->time.armed)
        return;

    if (s->time.server_count == 0)
        load_servers(s);

    s->time.armed = 1;
    s->time.phase = PLAYOS_TIME_PHASE_WAIT_NET;
    s->time.rounds = 0;
    s->time.server_idx = 0;
    s->time.deadline_ms = 0;
}

void
playos_time_request_sync(struct playos_init_state *s, int force)
{
    if (s->time.armed)
        return;

    if (!force && s->time.synced && s->time.last_sync > 0 &&
        time(NULL) - s->time.last_sync < 86400)
        return;

    s->time.rounds = 0;
    s->time.server_idx = 0;
    playos_time_arm(s);
}

int
playos_time_boot_init(struct playos_init_state *s)
{
    time_t now = time(NULL);
    time_t floor_t = 0;
    int have_floor;

    s->time.fd = -1;
    s->time.server_count = 0;
    have_floor = (floor_read(&floor_t) == 0);

    /* The firmware clock passing the plausibility bar does not make it right:
     * a dead CMOS routinely reports a past year that still clears 2024. The
     * floor file is our own record of a time we once synced, so when it is
     * *ahead* of the firmware clock it is strictly better information — time
     * only moves forward, and a firmware clock behind a synced one is wrong.
     * When the floor is behind, the device was simply off for a long time and
     * the firmware clock is the better starting point. */
    if (!playos_time_plausible(now) ||
        (have_floor && floor_t > now + 5)) {
        if (have_floor) {
            set_realtime_us((int64_t)floor_t * 1000000LL);
            s->time.source = PLAYOS_TIME_SRC_FLOOR;
            playos_log_write(s, "time",
                             "using floor %lld over firmware %lld",
                             (long long)floor_t, (long long)now);
        } else {
            s->time.source = PLAYOS_TIME_SRC_NONE;
            s->time.synced = 0;
            playos_log_write(s, "time",
                             "WARN: clock implausible (%lld) and no floor file",
                             (long long)now);
        }
    } else {
        s->time.source = PLAYOS_TIME_SRC_FIRMWARE;
        playos_log_write(s, "time", "firmware clock plausible (%lld)",
                         (long long)now);
    }

    status_write(s);
    playos_time_arm(s);
    return 0;
}

void
playos_time_after_resume(struct playos_init_state *s)
{
    time_t now = time(NULL);

    if (!playos_time_plausible(now)) {
        time_t floor_t = 0;

        if (floor_read(&floor_t) == 0) {
            set_realtime_us((int64_t)floor_t * 1000000LL);
            s->time.source = PLAYOS_TIME_SRC_FLOOR;
            playos_log_write(s, "time",
                             "post-resume clock implausible; restored floor");
        } else {
            s->time.source = PLAYOS_TIME_SRC_NONE;
            s->time.synced = 0;
        }
    }

    status_write(s);

    /* Verify when the clock is wrong or the last sync is stale; a healthy
     * resume needs no traffic. */
    if (!s->time.synced || s->time.last_sync == 0 ||
        time(NULL) - s->time.last_sync > 6 * 3600)
        playos_time_request_sync(s, 1);
}

int
playos_time_set_epoch(struct playos_init_state *s, long long epoch)
{
    if (epoch < 0 || !playos_time_plausible((time_t)epoch))
        return -1;

    set_realtime_us(epoch * 1000000LL);
    s->time.source = PLAYOS_TIME_SRC_MANUAL;
    s->time.synced = 0;
    s->time.last_reason = PLAYOS_TIME_REASON_NONE;

    playos_log_write(s, "time", "clock set manually to %lld", epoch);
    floor_write(s, (time_t)epoch);
    status_write(s);
    return 0;
}
