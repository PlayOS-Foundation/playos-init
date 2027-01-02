/* SPDX-License-Identifier: MIT */
/*
 * playos-init/device_profile.h — device profile identity for PID 1 (Sprint 88)
 *
 * Reads the installed /usr/share/playos/device-profile.json identity and
 * hash with a minimal dependency-free parser. Missing/invalid files fall
 * back to "generic" and never fail boot.
 */
#ifndef PLAYOS_DEVICE_PROFILE_H
#define PLAYOS_DEVICE_PROFILE_H

#include <stddef.h>

#include "init.h"

#define PLAYOS_DEVICE_PROFILE_PATH "/usr/share/playos/device-profile.json"
#define PLAYOS_DEVICE_PROFILE_MAX_BYTES 16384

struct playos_device_profile_status {
    int  valid;          /* 1 = installed v1 profile parsed, 0 = fallback */
    int  schema_version; /* 1 for a valid profile, 0 for fallback */
    char id[32];         /* profile id, or "generic" */
    char hash[65];       /* sha256 hex of file bytes, or "" */
};

/*
 * Read and validate a profile file. Returns 0 on a valid v1 profile, -1 on
 * a missing/malformed/unsupported file (out is filled with the fallback).
 * Pure host-testable helper; does not log or touch the init state.
 */
int playos__device_profile_read_file(const char *path,
                                     struct playos_device_profile_status *out);

/*
 * Load the installed profile identity into init state and log one line
 * (or a warning when using the generic fallback). Call once at boot after
 * the rootfs is available.
 */
void playos_device_profile_init(struct playos_init_state *s);

#endif /* PLAYOS_DEVICE_PROFILE_H */
