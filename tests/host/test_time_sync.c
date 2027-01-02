/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_time_sync.c — host tests for the SNTP maths (Sprint 47)
 *
 * Only the pure helpers are exercised here: packet encode/decode, the offset
 * and delay formula, timestamp conversion and the plausibility bound. The
 * socket and file paths are exercised in QEMU and on device.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "playos-init/init.h"
#include "playos-init/time_sync.h"

/* time_sync.c logs through init's logger; the pure path never exercises it. */
void
playos_log_write(struct playos_init_state *s, const char *tag, const char *fmt, ...)
{
    (void)s;
    (void)tag;
    (void)fmt;
}

static void
put_be64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static void
test_request_shape(void)
{
    uint8_t pkt[48];
    uint64_t tx = 0x1122334455667788ULL;

    playos_sntp_build_request(pkt, tx);

    assert((pkt[0] >> 6) == 0);        /* leap indicator */
    assert(((pkt[0] >> 3) & 0x7) == 4); /* version 4 */
    assert((pkt[0] & 0x7) == 3);       /* client mode */
    assert(pkt[1] == 0);               /* stratum unspecified */

    /* Transmit timestamp is big-endian in bytes 40..47. */
    assert(memcmp(pkt + 40, "\x11\x22\x33\x44\x55\x66\x77\x88", 8) == 0);

    /* Everything else zero — a request carries no authentication. */
    for (int i = 4; i < 40; i++)
        assert(pkt[i] == 0);
}

static void
test_parse_round_trip(void)
{
    uint8_t pkt[48];
    uint64_t originate, receive, transmit;
    uint8_t li, mode, stratum;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = (0u << 6) | (4u << 3) | 4u; /* server */
    pkt[1] = 2;
    put_be64(pkt + 24, 0xAAAAAAAAAAAAAAAAULL);
    put_be64(pkt + 32, 0xBBBBBBBBBBBBBBBBULL);
    put_be64(pkt + 40, 0xCCCCCCCCCCCCCCCCULL);

    assert(playos_sntp_parse(pkt, sizeof(pkt), &originate, &receive, &transmit,
                             &li, &mode, &stratum) == 0);
    assert(li == 0);
    assert(mode == 4);
    assert(stratum == 2);
    assert(originate == 0xAAAAAAAAAAAAAAAAULL);
    assert(receive == 0xBBBBBBBBBBBBBBBBULL);
    assert(transmit == 0xCCCCCCCCCCCCCCCCULL);

    /* Short packets must be rejected. */
    assert(playos_sntp_parse(pkt, 47, &originate, &receive, &transmit,
                             &li, &mode, &stratum) == -1);
    assert(playos_sntp_parse(NULL, 48, &originate, &receive, &transmit,
                             &li, &mode, &stratum) == -1);
}

static void
test_timestamp_conversion(void)
{
    /* The NTP epoch starts 1900-01-01, 2208988800 s before the Unix epoch. */
    assert(playos_sntp_from_unix_us(0) == (2208988800ULL << 32));
    assert(playos_sntp_to_unix_us(2208988800ULL << 32) == 0);

    /* A whole second round-trips exactly. */
    assert(playos_sntp_to_unix_us(playos_sntp_from_unix_us(1796512345LL * 1000000LL))
           == 1796512345LL * 1000000LL);

    /* Sub-second precision survives to the microsecond, within 1 us. */
    {
        int64_t in = 1796512345LL * 1000000LL + 250000LL;
        int64_t out = playos_sntp_to_unix_us(playos_sntp_from_unix_us(in));

        assert(out - in <= 1 && in - out <= 1);
    }
}

static void
test_offset_formula(void)
{
    int64_t offset = 0, delay = 0;

    /* Symmetric 10 ms path, server 2 s ahead of us. */
    assert(playos_sntp_compute(1000000, 3005000, 3005000, 1010000,
                               &offset, &delay) == 0);
    assert(offset == 2000000); /* 2 s */
    assert(delay == 10000);    /* 10 ms round trip, no server time */

    /* Round trip of 200 ms split evenly: delay 200 ms, offset 0. */
    assert(playos_sntp_compute(1000000, 1100000, 1100000, 1200000,
                               &offset, &delay) == 0);
    assert(offset == 0);
    assert(delay == 200000);

    /* Negative offset (server behind us). */
    assert(playos_sntp_compute(2000000, 1000000, 1000000, 2000000,
                               &offset, &delay) == 0);
    assert(offset == -1000000);

    /* Zero timestamps are rejected rather than producing nonsense. */
    assert(playos_sntp_compute(0, 1, 1, 2, &offset, &delay) == -1);
}

static void
test_plausibility(void)
{
    struct tm tm;
    time_t t;

    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 2019 - 1900;
    tm.tm_mday = 1;
    t = timegm(&tm);
    assert(!playos_time_plausible(t));

    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 2024 - 1900;
    tm.tm_mday = 1;
    t = timegm(&tm);
    assert(playos_time_plausible(t));

    assert(!playos_time_plausible(0));
    assert(!playos_time_plausible(-1));
}

static void
test_floor_validity(void)
{
    struct tm tm;
    time_t t;

    /* A floor from 2026 must be accepted while the firmware clock says 2025 —
     * that is the whole point of the file. */
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 2026 - 1900;
    tm.tm_mon = 11;
    tm.tm_mday = 6;
    t = timegm(&tm);
    assert(playos_time_floor_valid(t));

    /* Implausible and non-positive values are refused. */
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 2019 - 1900;
    tm.tm_mday = 1;
    assert(!playos_time_floor_valid(timegm(&tm)));
    assert(!playos_time_floor_valid(0));
    assert(!playos_time_floor_valid(-1));

    /* Absurdly far ahead (long past the build year) is corrupt. */
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = 2099 - 1900;
    tm.tm_mday = 1;
    assert(!playos_time_floor_valid(timegm(&tm)));
}

static void
test_status_fields_shape(void)
{
    struct playos_init_state s;
    char buf[384];

    memset(&s, 0, sizeof(s));
    s.time.source = PLAYOS_TIME_SRC_FLOOR;
    s.time.synced = 0;
    s.time.last_reason = PLAYOS_TIME_REASON_NO_NETWORK;

    assert(playos_time_status_fields(&s, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "\"v\":1") != NULL);
    assert(strstr(buf, "\"synced\":false") != NULL);
    assert(strstr(buf, "\"source\":\"floor\"") != NULL);
    assert(strstr(buf, "\"reason\":\"no_network\"") != NULL);

    memset(&s, 0, sizeof(s));
    s.time.source = PLAYOS_TIME_SRC_NTP;
    s.time.synced = 1;
    s.time.last_reason = PLAYOS_TIME_REASON_NONE;
    assert(playos_time_status_fields(&s, buf, sizeof(buf)) > 0);
    assert(strstr(buf, "\"synced\":true") != NULL);
    assert(strstr(buf, "\"reason\":null") != NULL);

    /* A short buffer reports failure instead of truncating silently. */
    assert(playos_time_status_fields(&s, buf, 8) == -1);
}

int
main(void)
{
    test_request_shape();
    test_parse_round_trip();
    test_timestamp_conversion();
    test_offset_formula();
    test_plausibility();
    test_floor_validity();
    test_status_fields_shape();

    printf("test_time_sync: all assertions passed\n");
    return 0;
}
