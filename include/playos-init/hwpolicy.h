/* SPDX-License-Identifier: MIT */
/*
 * playos-init/hwpolicy.h — human-facing hardware controls (Sprint 98)
 *
 * Battery charge limit, PPT/TDP preset and panel overdrive. The sysfs writes
 * and validation live in init; the shell reaches them through the trusted
 * SetHardwarePolicy IPC message. `sys_root` is injectable ("/sys" in
 * production, a fake tree in host tests).
 */
#ifndef PLAYOS_INIT_HWPOLICY_H
#define PLAYOS_INIT_HWPOLICY_H

#include <stddef.h>

struct playos_init_state;

/* Replace reason with a short machine-readable token. */
/* Validation (pure): battery limit is one of 60/80/100, overdrive 0/1,
 * preset auto|low|balanced|performance. */
int playos_hwpolicy_parse_battery(long value, int *out);
int playos_hwpolicy_parse_overdrive(long value, int *out);
int playos_hwpolicy_preset_valid(const char *preset);

/* Apply a single control under sys_root. Returns 0 on success (including a
 * no-op when the value already matches), -1 on failure with `reason` set to
 * "unsupported", "invalid" or "write_failed". */
int playos_hwpolicy_apply_battery(const char *sys_root, long limit,
                                  char *reason, size_t reason_sz);
int playos_hwpolicy_apply_tdp(const char *sys_root, const char *preset,
                              char *reason, size_t reason_sz);
int playos_hwpolicy_apply_overdrive(const char *sys_root, long enabled,
                                    char *reason, size_t reason_sz);

/* 1 = AC/Mains online, 0 = DC/offline, -1 = unknown (no Mains supply). */
int playos_hwpolicy_power_source(const char *sys_root);

/* Boot apply from the persisted /data/config files and the 1 Hz AC/DC tick. */
void playos_hwpolicy_boot_apply(struct playos_init_state *s);
void playos_hwpolicy_tick(struct playos_init_state *s);

#endif /* PLAYOS_INIT_HWPOLICY_H */
