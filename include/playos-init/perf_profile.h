/* SPDX-License-Identifier: MIT */
/*
 * playos-init/perf_profile.h — performance profile wire names (Sprint 96)
 *
 * Pure mapping helpers between PlayOS performance profiles and the sysfs
 * names written to CPU EPP and ACPI platform_profile. Kept separate from
 * thermal.c so host tests can exercise them without PID 1 dependencies.
 */
#ifndef PLAYOS_PERF_PROFILE_H
#define PLAYOS_PERF_PROFILE_H

#include "playos-init/thermal.h"

/* EPP value written to energy_performance_preference (never NULL). */
const char *playos__perf_profile_epp_name(int profile);

/* platform_profile value written to ACPI platform_profile (never NULL). */
const char *playos__perf_profile_platform_name(int profile);

/* Map a platform_profile sysfs value to PLAYOS_PERF_PROFILE_*, or -1. */
int playos__perf_profile_from_platform(const char *value);

#endif /* PLAYOS_PERF_PROFILE_H */
