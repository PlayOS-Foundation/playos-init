/* SPDX-License-Identifier: MIT */
/*
 * playos-init/include/playos-init/version.h — release version ordering
 * (Sprint 23.3)
 *
 * Only the ordering used by the update policy lives here, kept separate so it
 * can be host-tested without dragging in the supervisor or the IPC server.
 */
#ifndef PLAYOS_INIT_VERSION_H
#define PLAYOS_INIT_VERSION_H

#include <stddef.h>

/* Compare MAJOR.MINOR.PATCH strings after stripping a leading 'v'.
 * Empty, "dev" and unparsable input count as 0.0.0.
 * Returns <0, 0 or >0 like strcmp. */
int playos_version_compare(const char *a, const char *b);

/* Read PLAYOS_VERSION from a build-info file into `out`.
 * Returns 0 when a non-empty value was found, -1 otherwise (out is emptied).
 * This is the version of the rootfs that is actually running; boot.json is
 * metadata and can still hold the clean-install default (S23.4). */
int playos_build_info_version(const char *path, char *out, size_t out_sz);

#endif /* PLAYOS_INIT_VERSION_H */
