/* SPDX-License-Identifier: MIT */
/*
 * playos-init/include/playos-init/time_sync.h — System time (Sprint 47)
 *
 * The clock is seeded by the kernel from the firmware (x86 persistent clock),
 * which on these devices is routinely wrong. This module owns the plausibility
 * check, the /data/system/clock floor file, and a non-blocking SNTP client that
 * runs inside PID 1's existing poll loop — no helper process, no blocking DNS.
 *
 * See playos-spec/src/sprints/Sprint-47.md and ADR-0017.
 */
#ifndef PLAYOS_INIT_TIME_SYNC_H
#define PLAYOS_INIT_TIME_SYNC_H

#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "playos-init/init.h"

#define PLAYOS_TIME_FLOOR_PATH   "/data/system/clock"
#define PLAYOS_TIME_STATUS_PATH  "/run/playos/time/status"
#define PLAYOS_TIME_NTP_CONF     "/data/config/ntp.conf"

#define PLAYOS_TIME_MIN_YEAR        2024
#define PLAYOS_TIME_MAX_YEAR_OFFSET 5      /* reject replies beyond build+5y */
#define PLAYOS_TIME_REPLY_MS        1500   /* per-server reply deadline */
#define PLAYOS_TIME_ROUND_BACKOFF_MS 30000 /* between rounds */
#define PLAYOS_TIME_MAX_ROUNDS      3
#define PLAYOS_TIME_STEP_US         500000 /* step only above 500 ms */
#define PLAYOS_TIME_MAX_DELAY_US    1500000

/* Milliseconds since CLOCK_MONOTONIC, 0 on failure. */
long long playos_time_monotonic_ms(void);

/* Boot seeding: plausibility, floor restore, first status write, arm. */
int  playos_time_boot_init(struct playos_init_state *s);

/* Start watching for a default route; a no-op when already in flight. */
void playos_time_arm(struct playos_init_state *s);

/* Advance the state machine. Call once per main-loop iteration; never blocks. */
void playos_time_tick(struct playos_init_state *s);

/* Service the SNTP socket after the poll loop reports it readable. */
void playos_time_poll_fd(struct playos_init_state *s);

/* Timeout for the main poll, capped at the caller's idle interval. */
int  playos_time_poll_timeout_ms(struct playos_init_state *s);

/* Ask for a sync. `force` re-syncs even when the last one is recent. */
void playos_time_request_sync(struct playos_init_state *s, int force);

/* Called after playos_suspend() returns: verify, re-seed, verify by sync. */
void playos_time_after_resume(struct playos_init_state *s);

/* Apply a user-supplied epoch (Settings → Date & Time). */
int  playos_time_set_epoch(struct playos_init_state *s, long long epoch);

/* JSON field list (no braces), for the status file and the IPC reply. */
int  playos_time_status_fields(struct playos_init_state *s, char *buf, size_t sz);

/* True when a wall clock is plausible enough for TLS (year >= 2024). */
int  playos_time_plausible(time_t t);

/* True when a non-loopback interface has a default route. Exposed for the
 * update preconditions (Sprint 23.3) so /proc/net/route is parsed once. */
int  playos_time_has_default_route(void);

/* True when a persisted floor value may be used. Bounded against the build
 * year rather than the current clock, so a correct floor is still accepted
 * while the firmware clock is behind it. */
int  playos_time_floor_valid(time_t t);

const char *playos_time_source_name(int source);
const char *playos_time_reason_name(int reason);

/* ── Pure SNTP helpers (host-testable, no I/O) ───────────────────────── */

void     playos_sntp_build_request(uint8_t out[48], uint64_t tx_ntp);
int      playos_sntp_parse(const uint8_t *pkt, size_t len, uint64_t *originate,
                           uint64_t *receive, uint64_t *transmit, uint8_t *li,
                           uint8_t *mode, uint8_t *stratum);
int      playos_sntp_compute(int64_t t1_us, int64_t t2_us, int64_t t3_us,
                             int64_t t4_us, int64_t *offset_us,
                             int64_t *delay_us);
uint64_t playos_sntp_from_unix_us(int64_t unix_us);
int64_t  playos_sntp_to_unix_us(uint64_t ntp);

#endif /* PLAYOS_INIT_TIME_SYNC_H */
