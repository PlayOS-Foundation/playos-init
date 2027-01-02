/* SPDX-License-Identifier: MIT */
/*
 * test_perf_profile.c — host test for performance-profile wire mapping (Sprint 96)
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "playos-init/perf_profile.h"

static void
test_epp_names(void)
{
    assert(strcmp(playos__perf_profile_epp_name(PLAYOS_PERF_PROFILE_BALANCED),
                  "balance_performance") == 0);
    assert(strcmp(playos__perf_profile_epp_name(PLAYOS_PERF_PROFILE_POWER_SAVE),
                  "power") == 0);
    assert(strcmp(playos__perf_profile_epp_name(PLAYOS_PERF_PROFILE_PERFORMANCE),
                  "performance") == 0);
    assert(strcmp(playos__perf_profile_epp_name(99), "balance_performance") == 0);
}

static void
test_platform_names(void)
{
    assert(strcmp(playos__perf_profile_platform_name(PLAYOS_PERF_PROFILE_BALANCED),
                  "balanced") == 0);
    assert(strcmp(playos__perf_profile_platform_name(PLAYOS_PERF_PROFILE_POWER_SAVE),
                  "quiet") == 0);
    assert(strcmp(playos__perf_profile_platform_name(PLAYOS_PERF_PROFILE_PERFORMANCE),
                  "performance") == 0);
    assert(strcmp(playos__perf_profile_platform_name(99), "balanced") == 0);
}

static void
test_from_platform(void)
{
    assert(playos__perf_profile_from_platform("quiet")
           == PLAYOS_PERF_PROFILE_POWER_SAVE);
    assert(playos__perf_profile_from_platform("balanced")
           == PLAYOS_PERF_PROFILE_BALANCED);
    assert(playos__perf_profile_from_platform("performance")
           == PLAYOS_PERF_PROFILE_PERFORMANCE);
    assert(playos__perf_profile_from_platform("custom") == -1);
    assert(playos__perf_profile_from_platform("") == -1);
    assert(playos__perf_profile_from_platform(NULL) == -1);
}

int
main(void)
{
    test_epp_names();
    test_platform_names();
    test_from_platform();
    printf("PASS: perf profile EPP + platform_profile mapping\n");
    return 0;
}
