/*
 * playos-init/include/playos-init/version.h — release version ordering
 * (Sprint 23.3)
 *
 * Only the ordering used by the update policy lives here, kept separate so it
 * can be host-tested without dragging in the supervisor or the IPC server.
 */
#ifndef PLAYOS_INIT_VERSION_H
#define PLAYOS_INIT_VERSION_H

/* Compare MAJOR.MINOR.PATCH strings after stripping a leading 'v'.
 * Empty, "dev" and unparsable input count as 0.0.0.
 * Returns <0, 0 or >0 like strcmp. */
int playos_version_compare(const char *a, const char *b);

#endif /* PLAYOS_INIT_VERSION_H */
