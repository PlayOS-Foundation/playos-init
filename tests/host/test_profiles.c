/* SPDX-License-Identifier: MIT */
/*
 * playos-init/tests/host/test_profiles.c — Sprint 21 profile host tests
 *
 * Covers validation, registry persistence/backup, JSON escaping, guest wipe,
 * profile dirs and the one-time .migrated-v1 migration on a temp tree.
 */
#define _GNU_SOURCE
#include "playos-init/profile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond, name)                                                  \
    do {                                                                   \
        if (cond)                                                          \
            printf("PASS: %s\n", name);                                    \
        else {                                                             \
            printf("FAIL: %s\n", name);                                    \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static int
path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static void
write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("FAIL: write_file %s\n", path);
        failures++;
        return;
    }
    fputs(content, f);
    fclose(f);
}

static char *
read_file(const char *path)
{
    static char buf[8192];
    FILE *f = fopen(path, "rb");
    size_t n;

    if (!f)
        return NULL;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    return buf;
}

static void
test_validation(void)
{
    char out[64];

    CHECK(playos_profile_id_valid("default"), "id: default valid");
    CHECK(playos_profile_id_valid("u12"), "id: u12 valid");
    CHECK(!playos_profile_id_valid(""), "id: empty invalid");
    CHECK(!playos_profile_id_valid("../x"), "id: traversal invalid");
    CHECK(!playos_profile_id_valid("Upper"), "id: uppercase invalid");
    CHECK(!playos_profile_id_valid("a/b"), "id: slash invalid");
    CHECK(!playos_profile_id_valid("012345678901234567890123456789012"),
          "id: >32 invalid");

    CHECK(playos_profile_trim_name("  Alex  ", out, sizeof(out)) == 0 &&
          strcmp(out, "Alex") == 0, "name: trim whitespace");
    CHECK(playos_profile_trim_name("   ", out, sizeof(out)) != 0,
          "name: blank rejected");
    CHECK(playos_profile_name_valid("Alex"), "name: plain valid");
    CHECK(playos_profile_name_valid("Jo\xc3\xa3o"), "name: UTF-8 valid");
    CHECK(!playos_profile_name_valid(""), "name: empty invalid");
    CHECK(!playos_profile_name_valid(" Alex"), "name: leading space invalid");
    CHECK(!playos_profile_name_valid("a\nb"), "name: control invalid");
    CHECK(!playos_profile_name_valid("012345678901234567890123456789012"),
          "name: >32 bytes invalid");

    CHECK(playos_profile_color_valid("blue"), "color: blue valid");
    CHECK(playos_profile_color_valid("slate"), "color: slate valid");
    CHECK(!playos_profile_color_valid("magenta"), "color: unknown invalid");
    CHECK(!playos_profile_color_valid(""), "color: empty invalid");
}

static void
test_registry_roundtrip(void)
{
    const char *root = "/tmp/pl-prof-rt";
    char path[256];
    struct playos_profile_registry r, loaded;
    struct playos_profile *p;

    (void)system("rm -rf /tmp/pl-prof-rt");
    (void)mkdir(root, 0755);
    snprintf(path, sizeof(path), "%s/profiles.json", root);

    CHECK(playos_profiles_registry_default(&r, 1700000000) == 0,
          "registry: default creates one profile");
    CHECK(strcmp(r.active, "default") == 0 && r.count == 1 &&
          strcmp(r.profiles[0].name, "Player 1") == 0,
          "registry: default contents");
    p = playos_profiles_add(&r);
    strcpy(p->id, "u2");
    strcpy(p->name, "Al\"ex\\");
    strcpy(p->color, "teal");
    p->created_at = 1700000100;
    p->last_active_at = 1700000200;
    strcpy(p->linked_account_id, "acct-42");
    r.next_id = 3;
    CHECK(playos_profiles_save(&r, path) == 0, "registry: save");
    CHECK(!path_exists("/tmp/pl-prof-rt/profiles.json.tmp"),
          "registry: temp file removed after save");

    playos_profiles_registry_init(&loaded);
    CHECK(playos_profiles_load(&loaded, path) == 0, "registry: load");
    CHECK(loaded.count == 2 && loaded.next_id == 3 &&
          strcmp(loaded.profiles[1].name, "Al\"ex\\") == 0 &&
          strcmp(loaded.profiles[1].linked_account_id, "acct-42") == 0 &&
          loaded.profiles[1].last_active_at == 1700000200,
          "registry: roundtrip preserves escaped name, link and last_active_at");

    /* Second save creates .bak of the previous file; corrupt live recovers. */
    strcpy(loaded.profiles[0].name, "Player One");
    CHECK(playos_profiles_save(&loaded, path) == 0, "registry: second save");
    CHECK(path_exists("/tmp/pl-prof-rt/profiles.json.bak"),
          "registry: .bak created");
    write_file(path, "{corrupt");
    playos_profiles_registry_init(&loaded);
    CHECK(playos_profiles_load(&loaded, path) == 0 &&
          loaded.count == 2 &&
          strcmp(loaded.profiles[0].name, "Player 1") == 0,
          "registry: corrupt live falls back to .bak");
    CHECK(path_exists("/tmp/pl-prof-rt/profiles.json.bad"),
          "registry: corrupt file quarantined to .bad");

    /* resolve_active fallbacks */
    snprintf(loaded.active, sizeof(loaded.active), "missing");
    CHECK(playos_profiles_resolve_active(&loaded) == 0 &&
          strcmp(loaded.active, "default") == 0,
          "registry: missing active falls back to default");
    snprintf(loaded.active, sizeof(loaded.active), "guest");
    CHECK(playos_profiles_resolve_active(&loaded) == 0 &&
          strcmp(loaded.active, "guest") == 0,
          "registry: guest active preserved");
    playos_profiles_registry_free(&loaded);
    playos_profiles_registry_free(&r);
    (void)system("rm -rf /tmp/pl-prof-rt");
}

static void
test_json_helpers(void)
{
    char out[64];
    struct playos_profile_registry r;
    char buf[2048];

    CHECK(playos_profiles_json_escape("a\"b\\c", out, sizeof(out)) > 0 &&
          strcmp(out, "a\\\"b\\\\c") == 0, "json: escape quotes/backslash");
    CHECK(playos_profiles_json_get_string("{\"name\":\"Al\\\"ex\"}", "name",
                                          out, sizeof(out)) == 0 &&
          strcmp(out, "Al\"ex") == 0, "json: parse escaped string");

    CHECK(playos_profiles_registry_default(&r, 10) == 0, "json: default");
    CHECK(playos_profiles_format_list(&r, buf, sizeof(buf)) > 0 &&
          strstr(buf, "\"type\":\"ProfilesReport\"") != NULL &&
          strstr(buf, "\"id\":\"default\"") != NULL &&
          strstr(buf, "\"last_active_at\":") != NULL,
          "json: list report contains profile with last_active_at");
    playos_profiles_registry_free(&r);
}

static void
test_migration(void)
{
    const char *root = "/tmp/pl-prof-mig";
    char path[256];

    (void)system("rm -rf /tmp/pl-prof-mig");
    (void)mkdir(root, 0755);
    (void)mkdir("/tmp/pl-prof-mig/saves", 0755);
    (void)mkdir("/tmp/pl-prof-mig/saves/game1", 0755);
    write_file("/tmp/pl-prof-mig/saves/game1/slot.sav", "save-data");
    (void)mkdir("/tmp/pl-prof-mig/cache", 0755);
    (void)mkdir("/tmp/pl-prof-mig/cache/game1", 0755);
    write_file("/tmp/pl-prof-mig/cache/game1/shader.bin", "cache-data");
    (void)mkdir("/tmp/pl-prof-mig/screenshots", 0755);
    write_file("/tmp/pl-prof-mig/screenshots/shot.png", "png");
    (void)mkdir("/tmp/pl-prof-mig/games", 0755);
    (void)mkdir("/tmp/pl-prof-mig/games/game1", 0755);
    write_file("/tmp/pl-prof-mig/games/game1/manifest.json", "{}");

    CHECK(playos_profiles_migrate(root) == 0, "migration: first run succeeds");
    CHECK(path_exists("/tmp/pl-prof-mig/profiles/.migrated-v1"),
          "migration: marker written last");
    CHECK(path_exists("/tmp/pl-prof-mig/profiles/default/saves/game1/slot.sav") &&
          !path_exists("/tmp/pl-prof-mig/saves"),
          "migration: saves moved to default");
    CHECK(path_exists("/tmp/pl-prof-mig/profiles/default/cache/game1/shader.bin") &&
          !path_exists("/tmp/pl-prof-mig/cache"),
          "migration: cache moved to default");
    CHECK(path_exists("/tmp/pl-prof-mig/profiles/default/screenshots/shot.png") &&
          !path_exists("/tmp/pl-prof-mig/screenshots"),
          "migration: screenshots moved to default");
    CHECK(path_exists("/tmp/pl-prof-mig/games/game1/manifest.json"),
          "migration: /data/games untouched");
    CHECK(path_exists("/tmp/pl-prof-mig/config/profiles.json"),
          "migration: registry written");

    snprintf(path, sizeof(path), "%s/config/profiles.json", root);
    {
        struct playos_profile_registry loaded;
        playos_profiles_registry_init(&loaded);
        CHECK(playos_profiles_load(&loaded, path) == 0 &&
              loaded.count == 1 &&
              strcmp(loaded.profiles[0].id, "default") == 0 &&
              strcmp(loaded.active, "default") == 0,
              "migration: default profile in registry");
        playos_profiles_registry_free(&loaded);
    }

    /* Second run is a no-op: a new legacy dir is left alone because of the
     * marker. */
    (void)mkdir("/tmp/pl-prof-mig/saves", 0755);
    write_file("/tmp/pl-prof-mig/saves/late.txt", "later");
    CHECK(playos_profiles_migrate(root) == 0 &&
          path_exists("/tmp/pl-prof-mig/saves/late.txt") &&
          !path_exists("/tmp/pl-prof-mig/profiles/default/saves/late.txt"),
          "migration: second run is a no-op");

    (void)system("rm -rf /tmp/pl-prof-mig");
}

static void
test_migration_conflict_and_failure(void)
{
    const char *root = "/tmp/pl-prof-conf";
    char fpath[256];

    (void)system("rm -rf /tmp/pl-prof-conf");
    (void)mkdir(root, 0755);
    CHECK(playos_profiles_ensure_dirs(root, "default") == 0,
          "conflict: pre-create profile dirs");
    (void)mkdir("/tmp/pl-prof-conf/saves", 0755);
    write_file("/tmp/pl-prof-conf/saves/dup.txt", "incoming");
    write_file("/tmp/pl-prof-conf/saves/new.txt", "new");
    write_file("/tmp/pl-prof-conf/profiles/default/saves/dup.txt", "existing");
    CHECK(playos_profiles_migrate(root) == 0,
          "conflict: migration succeeds");
    CHECK(path_exists("/tmp/pl-prof-conf/profiles/default/saves/dup.txt") &&
          path_exists("/tmp/pl-prof-conf/profiles/default/saves/dup.txt.migrated") &&
          path_exists("/tmp/pl-prof-conf/profiles/default/saves/new.txt"),
          "conflict: both copies preserved and new file moved");
    CHECK(strcmp(read_file("/tmp/pl-prof-conf/profiles/default/saves/dup.txt"),
                 "existing") == 0 &&
          strcmp(read_file("/tmp/pl-prof-conf/profiles/default/saves/dup.txt.migrated"),
                 "incoming") == 0,
          "conflict: target wins, incoming kept aside");
    (void)system("rm -rf /tmp/pl-prof-conf");

    /* Partial failure: a file where a profile dir should be makes ensure_dirs
     * fail; marker must stay absent, then a rerun completes. */
    (void)system("rm -rf /tmp/pl-prof-fail");
    (void)mkdir("/tmp/pl-prof-fail", 0755);
    (void)mkdir("/tmp/pl-prof-fail/profiles", 0755);
    write_file("/tmp/pl-prof-fail/profiles/default", "not-a-dir");
    CHECK(playos_profiles_migrate("/tmp/pl-prof-fail") != 0,
          "failure: migration reports error");
    CHECK(!path_exists("/tmp/pl-prof-fail/profiles/.migrated-v1"),
          "failure: marker not written");
    unlink("/tmp/pl-prof-fail/profiles/default");
    CHECK(playos_profiles_migrate("/tmp/pl-prof-fail") == 0 &&
          path_exists("/tmp/pl-prof-fail/profiles/.migrated-v1"),
          "failure: rerun completes");
    (void)system("rm -rf /tmp/pl-prof-fail");
    (void)fpath;
}

static void
test_guest_wipe_and_dirs(void)
{
    const char *root = "/tmp/pl-prof-guest";

    (void)system("rm -rf /tmp/pl-prof-guest");
    (void)mkdir(root, 0755);
    CHECK(playos_profiles_ensure_dirs(root, "guest") == 0 &&
          path_exists("/tmp/pl-prof-guest/profiles/guest/saves") &&
          path_exists("/tmp/pl-prof-guest/profiles/guest/settings"),
          "dirs: guest profile dirs created");
    write_file("/tmp/pl-prof-guest/profiles/guest/saves/x.sav", "x");
    CHECK(playos_profiles_wipe_guest(root) == 0 &&
          !path_exists("/tmp/pl-prof-guest/profiles/guest"),
          "guest: wipe removes guest tree");
    CHECK(playos_profiles_wipe_guest(root) == 0,
          "guest: wipe is idempotent");
    CHECK(playos_profiles_dir(NULL, 0, root, "guest", "saves") != 0,
          "dirs: invalid output rejected");
    {
        char p[128];
        CHECK(playos_profiles_dir(p, sizeof(p), root, "default", "saves") == 0 &&
              strcmp(p, "/tmp/pl-prof-guest/profiles/default/saves") == 0,
              "dirs: path construction");
        CHECK(playos_profiles_dir(p, sizeof(p), root, "../x", "saves") != 0,
              "dirs: traversal id rejected");
    }
    CHECK(playos_profiles_delete_dir(root, "default") == 0,
          "dirs: delete profile dir");
    (void)system("rm -rf /tmp/pl-prof-guest");
}

int
main(void)
{
    printf("== playos-init Sprint 21 profile tests ==\n");
    test_validation();
    test_registry_roundtrip();
    test_json_helpers();
    test_migration();
    test_migration_conflict_and_failure();
    test_guest_wipe_and_dirs();

    if (failures) {
        printf("RESULT: %d failure(s)\n", failures);
        return 1;
    }
    printf("RESULT: all profile tests passed\n");
    return 0;
}
