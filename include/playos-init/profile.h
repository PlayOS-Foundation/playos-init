/* SPDX-License-Identifier: MIT */
/**
 * playos-init/profile.h — local user profiles (Sprint 21)
 *
 * Owns /data/config/profiles.json, the per-profile directory tree under
 * /data/profiles/<id>/, the one-time .migrated-v1 migration and the
 * ephemeral guest wipe. All filesystem entry points take an explicit data
 * root so host tests can exercise them against a temporary tree.
 */
#ifndef PLAYOS_PROFILE_H
#define PLAYOS_PROFILE_H

#include <stddef.h>

#define PLAYOS_PROFILE_ID_LEN      33
#define PLAYOS_PROFILE_NAME_LEN    65   /* at most 32 UTF-8 bytes after trim */
#define PLAYOS_PROFILE_COLOR_LEN   16
#define PLAYOS_PROFILE_LINKED_LEN  65

struct playos_profile {
    char      id[PLAYOS_PROFILE_ID_LEN];
    char      name[PLAYOS_PROFILE_NAME_LEN];
    char      color[PLAYOS_PROFILE_COLOR_LEN];
    long long created_at;
    long long last_active_at;  /* last sign-in/active time, 0 = never */
    char      linked_account_id[PLAYOS_PROFILE_LINKED_LEN]; /* empty = null */
};

struct playos_profile_registry {
    char                  active[PLAYOS_PROFILE_ID_LEN];
    int                   next_id;
    struct playos_profile *profiles;
    size_t                count;
    size_t                cap;
};

/* Validation. Names are validated after trimming. */
int playos_profile_id_valid(const char *id);
int playos_profile_name_valid(const char *name);
int playos_profile_color_valid(const char *color);
int playos_profile_trim_name(const char *in, char *out, size_t outsz);

/* Registry lifecycle. */
void playos_profiles_registry_init(struct playos_profile_registry *r);
void playos_profiles_registry_free(struct playos_profile_registry *r);
int  playos_profiles_registry_default(struct playos_profile_registry *r,
                                      long long now);
struct playos_profile *playos_profiles_find(struct playos_profile_registry *r,
                                            const char *id);
struct playos_profile *playos_profiles_add(struct playos_profile_registry *r);
int  playos_profiles_remove(struct playos_profile_registry *r, const char *id);
int  playos_profiles_resolve_active(struct playos_profile_registry *r);

/* Persistence (atomic save with .bak; load falls back to .bak). */
int playos_profiles_load(struct playos_profile_registry *r, const char *path);
int playos_profiles_save(const struct playos_profile_registry *r,
                         const char *path);

/* Filesystem helpers (root is the data partition, production "/data"). */
int playos_profiles_dir(char *out, size_t outsz, const char *root,
                        const char *profile_id, const char *sub);
int playos_profiles_ensure_dirs(const char *root, const char *profile_id);
int playos_profiles_delete_dir(const char *root, const char *profile_id);
int playos_profiles_wipe_guest(const char *root);
int playos_profiles_migrate(const char *root);

/* Boot entry point: migration, registry load/synthesis, active resolution,
 * guest wipe, profile dirs. Sets s->profile_id. Never fatal; returns 0 on
 * success, -1 if migration could not complete. */
struct playos_init_state;
int playos_profiles_boot(struct playos_init_state *s);

/* JSON helpers shared with the IPC handler. */
int playos_profiles_json_escape(const char *in, char *out, size_t outsz);
int playos_profiles_json_get_string(const char *json, const char *key,
                                    char *out, size_t outsz);
int playos_profiles_format_list(const struct playos_profile_registry *r,
                                char *out, size_t outsz);
int playos_profiles_format_profile(const struct playos_profile *p, char *out,
                                   size_t outsz);

#endif /* PLAYOS_PROFILE_H */
