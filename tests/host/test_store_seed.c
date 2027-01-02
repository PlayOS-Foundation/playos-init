/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
/* test_store_seed.c — default stores.json seeding helper (Sprint 24) */
#include "playos-init/store_seed.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "FAIL: %s (%d)\n", msg, __LINE__); failures++; } \
} while (0)

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fputs(text, f);
    fclose(f);
    return 0;
}

static int read_text(const char *path, char *buf, size_t sz)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    if (!f) return -1;
    n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    return 0;
}

int main(void)
{
    char dir[] = "/tmp/playos-seed-test-XXXXXX";
    char seed[512], dest[512], buf[512];
    const char *payload = "[{\"store_id\":\"official\"}]";

    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(seed, sizeof(seed), "%s/stores-default.json", dir);
    snprintf(dest, sizeof(dest), "%s/stores.json", dir);

    /* missing seed: non-fatal code 1, no destination */
    CHECK(playos_store_seed_file(seed, dest) == 1, "missing seed returns 1");
    CHECK(access(dest, F_OK) != 0, "missing seed creates nothing");

    CHECK(write_text(seed, payload) == 0, "write seed");
    CHECK(playos_store_seed_file(seed, dest) == 2, "seed creates dest");
    CHECK(read_text(dest, buf, sizeof(buf)) == 0 && strcmp(buf, payload) == 0,
          "seed content copied");

    /* existing destination is never overwritten */
    CHECK(write_text(dest, "user-edited") == 0, "edit dest");
    CHECK(playos_store_seed_file(seed, dest) == 0, "existing dest no-op");
    CHECK(read_text(dest, buf, sizeof(buf)) == 0 &&
              strcmp(buf, "user-edited") == 0,
          "user edit preserved");

    /* missing parent directory fails cleanly */
    snprintf(dest, sizeof(dest), "%s/nope/stores.json", dir);
    CHECK(playos_store_seed_file(seed, dest) < 0, "bad dest fails");

    unlink(seed);
    unlink(dest);
    rmdir(dir);
    if (failures) {
        fprintf(stderr, "test_store_seed: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_store_seed: OK\n");
    return 0;
}
