/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/perf_profile.c — performance profile wire mapping (Sprint 96)
 */
#include <string.h>

#include "playos-init/perf_profile.h"

const char *playos__perf_profile_epp_name(int profile)
{
    switch (profile) {
    case PLAYOS_PERF_PROFILE_POWER_SAVE:
        return "power";
    case PLAYOS_PERF_PROFILE_PERFORMANCE:
        return "performance";
    case PLAYOS_PERF_PROFILE_BALANCED:
    default:
        return "balance_performance";
    }
}

const char *playos__perf_profile_platform_name(int profile)
{
    switch (profile) {
    case PLAYOS_PERF_PROFILE_POWER_SAVE:
        return "quiet";
    case PLAYOS_PERF_PROFILE_PERFORMANCE:
        return "performance";
    case PLAYOS_PERF_PROFILE_BALANCED:
    default:
        return "balanced";
    }
}

int playos__perf_profile_from_platform(const char *value)
{
    if (!value)
        return -1;
    if (strcmp(value, "quiet") == 0)
        return PLAYOS_PERF_PROFILE_POWER_SAVE;
    if (strcmp(value, "balanced") == 0)
        return PLAYOS_PERF_PROFILE_BALANCED;
    if (strcmp(value, "performance") == 0)
        return PLAYOS_PERF_PROFILE_PERFORMANCE;
    return -1;
}
