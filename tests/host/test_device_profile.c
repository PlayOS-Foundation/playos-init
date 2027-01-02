/* SPDX-License-Identifier: MIT */
/*
 * test_device_profile.c — host tests for init device profile identity reader (Sprint 88)
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "playos-init/device_profile.h"
#include "playos-init/sha256.h"

/* device_profile.c links against playos_log_write; tests don't need output. */
void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
{
    (void)s;
    (void)tag;
    (void)fmt;
}

static void write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(content, 1, strlen(content), f) == strlen(content));
    assert(fclose(f) == 0);
}

static const char *valid_profile =
    "{\n"
    "  \"schema_version\": 1,\n"
    "  \"device\": {\n"
    "    \"id\": \"rog-ally\",\n"
    "    \"name\": \"ASUS ROG Ally\",\n"
    "    \"targetType\": \"runtime-device\"\n"
    "  },\n"
    "  \"input\": {\"home_button\": \"asus_armoury\"},\n"
    "  \"display\": {\"default_width\": 1920, \"default_height\": 1080,\n"
    "              \"refresh_rate\": 120},\n"
    "  \"capabilities\": {\"input.basic\": true, \"display.info\": true},\n"
    "  \"future\": {\"nested\": [1, 2.5, \"x\"]}\n"
    "}\n";

static void test_valid_profile(void)
{
    const char *path = "/tmp/playos-test-init-profile-valid.json";
    struct playos_device_profile_status st;
    char want[65];
    unsigned char digest[32];
    sha256_ctx ctx;

    write_file(path, valid_profile);
    assert(playos__device_profile_read_file(path, &st) == 0);
    assert(st.valid == 1);
    assert(st.schema_version == 1);
    assert(strcmp(st.id, "rog-ally") == 0);

    sha256_init(&ctx);
    sha256_update(&ctx, (const unsigned char *)valid_profile, strlen(valid_profile));
    sha256_final(&ctx, digest);
    sha256_hex(digest, sizeof(digest), want);
    assert(strcmp(st.hash, want) == 0);
    assert(strlen(st.hash) == 64);
    unlink(path);
}

static void expect_fallback(const char *path, const char *content)
{
    struct playos_device_profile_status st;

    if (content)
        write_file(path, content);
    assert(playos__device_profile_read_file(path, &st) == -1);
    assert(st.valid == 0);
    assert(st.schema_version == 0);
    assert(strcmp(st.id, "generic") == 0);
    assert(strcmp(st.hash, "") == 0);
    if (content)
        unlink(path);
}

static void test_fallbacks(void)
{
    const char *path = "/tmp/playos-test-init-profile-bad.json";

    expect_fallback("/tmp/playos-test-init-profile-missing.json", NULL);
    expect_fallback(path, "{ \"schema_version\": 1, \"device\": {");
    expect_fallback(path,
        "{\"schema_version\":2,\"device\":{\"id\":\"rog-ally\"},"
        "\"display\":{\"default_width\":1920,\"default_height\":1080,"
        "\"refresh_rate\":120}}");
    expect_fallback(path,
        "{\"schema_version\":1,\"device\":{\"id\":\"Bad_ID\"},"
        "\"display\":{\"default_width\":1920,\"default_height\":1080,"
        "\"refresh_rate\":120}}");
    expect_fallback(path,
        "{\"schema_version\":1,\"input\":{},\"display\":{}}");
    /* Embedded NUL / empty file reject. */
    expect_fallback(path, "");
}

int main(void)
{
    test_valid_profile();
    test_fallbacks();
    printf("PASS: init device profile identity + hash + fallback\n");
    return 0;
}
