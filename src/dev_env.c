/*
 * dev_env.c — dev-companion environment gating (Sprint 62).
 * SPDX-License-Identifier: MIT
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "playos-init/dev_env.h"

#include <stdlib.h>
#include <unistd.h>

int
playos_dev_env_apply_metrics(const char *marker_path)
{
    if (marker_path && marker_path[0] &&
        access(marker_path, F_OK) == 0) {
        if (setenv("PLAYOS_METRICS", "1", 1) == 0)
            return 1;
        return 0;
    }
    unsetenv("PLAYOS_METRICS");
    return 0;
}
