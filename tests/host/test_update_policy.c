/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_update_policy.c — update helper error policy (Sprint 23.3)
 *
 * The fetch helper's `no_network` must reach the shell as `no_network` so it
 * renders "Not connected to the internet" rather than the generic fetch
 * failure, and transient network errors get bounded retries.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "playos-init/update_policy.h"

static void
test_check_result_reason(void)
{
    assert(strcmp(playos_update_check_result_reason("no_network"),
                  "no_network") == 0);
    assert(strcmp(playos_update_check_result_reason("tls_failed"),
                  "tls_failed") == 0);
    assert(strcmp(playos_update_check_result_reason("timeout"),
                  "manifest_fetch_failed") == 0);
    assert(strcmp(playos_update_check_result_reason("http_error"),
                  "manifest_fetch_failed") == 0);
    assert(strcmp(playos_update_check_result_reason("download_failed"),
                  "manifest_fetch_failed") == 0);
    assert(strcmp(playos_update_check_result_reason(NULL),
                  "manifest_fetch_failed") == 0);
}

static void
test_retry_policy(void)
{
    assert(playos_update_check_should_retry("no_network", 1) == 1);
    assert(playos_update_check_should_retry("no_network", 2) == 1);
    assert(playos_update_check_should_retry("no_network", 3) == 0);
    assert(playos_update_check_should_retry("timeout", 1) == 1);
    assert(playos_update_check_should_retry("download_failed", 1) == 1);

    assert(playos_update_check_should_retry("tls_failed", 1) == 0);
    assert(playos_update_check_should_retry("http_error", 1) == 0);
    assert(playos_update_check_should_retry("bad_url", 1) == 0);
    assert(playos_update_check_should_retry(NULL, 1) == 0);
}

int
main(void)
{
    test_check_result_reason();
    test_retry_policy();
    printf("test_update_policy: all checks passed\n");
    return 0;
}
