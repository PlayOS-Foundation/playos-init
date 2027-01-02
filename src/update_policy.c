/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/update_policy.c — update helper error policy (Sprint 23.3)
 */
#include <string.h>

#include "playos-init/update_policy.h"

const char *
playos_update_check_result_reason(const char *fetch_reason)
{
    if (fetch_reason == NULL)
        return "manifest_fetch_failed";
    if (strcmp(fetch_reason, "no_network") == 0)
        return "no_network";
    if (strcmp(fetch_reason, "tls_failed") == 0)
        return "tls_failed";
    return "manifest_fetch_failed";
}

int
playos_update_check_should_retry(const char *fetch_reason, int attempts)
{
    if (fetch_reason == NULL || attempts >= PLAYOS_UPDATE_CHECK_MAX_ATTEMPTS)
        return 0;
    return strcmp(fetch_reason, "no_network") == 0 ||
           strcmp(fetch_reason, "timeout") == 0 ||
           strcmp(fetch_reason, "download_failed") == 0;
}
