/*
 * dev_env.h — dev-companion environment gating (Sprint 62).
 * SPDX-License-Identifier: MIT
 */
#ifndef PLAYOS_INIT_DEV_ENV_H
#define PLAYOS_INIT_DEV_ENV_H

/* Sets PLAYOS_METRICS=1 when marker_path exists (dev images only); unsets it
 * otherwise. Returns 1 when enabled, 0 otherwise. */
int playos_dev_env_apply_metrics(const char *marker_path);

#endif /* PLAYOS_INIT_DEV_ENV_H */
