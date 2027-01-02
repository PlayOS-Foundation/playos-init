/* SPDX-License-Identifier: MIT */
/*
 * playos-init/store_seed.h — seed /data/config/stores.json (Sprint 24)
 *
 * Copies the baked default store record array from the read-only rootfs
 * (/usr/share/playos/stores-default.json) into /data/config/stores.json only
 * when the destination does not exist. Never overwrites user edits or an
 * intentional removal.
 */
#ifndef PLAYOS_STORE_SEED_H
#define PLAYOS_STORE_SEED_H

/* Returns:
 *   2  seeded (destination created)
 *   0  destination already exists (no-op)
 *   1  seed source missing (non-fatal)
 *  -1  I/O error (non-fatal for boot)
 */
int playos_store_seed_file(const char *seed_path, const char *dest_path);

#endif /* PLAYOS_STORE_SEED_H */
