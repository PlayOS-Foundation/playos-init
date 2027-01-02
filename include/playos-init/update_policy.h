/* SPDX-License-Identifier: MIT */
/*
 * playos-init/include/playos-init/update_policy.h — update helper error policy
 * (Sprint 23.3)
 *
 * Maps the fetch helper's UpdateFetchError reasons to the shell contract and
 * decides whether a failed check should be retried. Pure C so the policy is
 * host-testable without the helper or PID 1 state.
 */
#ifndef PLAYOS_INIT_UPDATE_POLICY_H
#define PLAYOS_INIT_UPDATE_POLICY_H

/* A CheckForUpdate gets one initial attempt plus two retries. */
#define PLAYOS_UPDATE_CHECK_MAX_ATTEMPTS   3
#define PLAYOS_UPDATE_CHECK_RETRY_DELAY_MS 1000LL

/* Reason reported in UpdateCheckResult for a failed helper check. `no_network`
 * and `tls_failed` are part of the shell's reason table; everything else is a
 * fetch failure the user sees as "Could not reach the update server". */
const char *playos_update_check_result_reason(const char *fetch_reason);

/* 1 when a check that made `attempts` attempts should try again. Only
 * transient network failures are retried: configuration, TLS and HTTP errors
 * cannot improve on a second attempt. */
int playos_update_check_should_retry(const char *fetch_reason, int attempts);

#endif /* PLAYOS_INIT_UPDATE_POLICY_H */
