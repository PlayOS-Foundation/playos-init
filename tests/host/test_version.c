/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_version.c — release version ordering (Sprint 23.3)
 *
 * The update policy compares the published manifest version with the active
 * slot. A fresh USB install has no version (or "dev"), which must sort below
 * any release so the first update is offered.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "playos-init/version.h"

#define BUILD_INFO_PATH "/tmp/playos-test-build-info"

static void
test_patch_ordering(void)
{
    assert(playos_version_compare("1.2.3", "1.2.10") < 0);
    assert(playos_version_compare("1.2.10", "1.2.3") > 0);
    assert(playos_version_compare("1.2.3", "1.2.3") == 0);
}

static void
test_minor_and_major(void)
{
    assert(playos_version_compare("1.9.9", "2.0.0") < 0);
    assert(playos_version_compare("0.4.0", "0.5.0") < 0);
    assert(playos_version_compare("10.0.0", "9.9.9") > 0);
}

static void
test_leading_v(void)
{
    assert(playos_version_compare("v0.4.0", "0.4.0") == 0);
    assert(playos_version_compare("v1.0.0", "v0.9.9") > 0);
}

static void
test_empty_and_dev_are_oldest(void)
{
    assert(playos_version_compare("", "0.0.1") < 0);
    assert(playos_version_compare("dev", "0.0.1") < 0);
    assert(playos_version_compare("", "dev") == 0);
    assert(playos_version_compare("dev", "") == 0);
    assert(playos_version_compare("garbage", "0.0.1") < 0);
}

static void
test_short_forms(void)
{
    assert(playos_version_compare("1", "1.0.0") == 0);
    assert(playos_version_compare("1.2", "1.2.0") == 0);
    assert(playos_version_compare("1.2", "1.2.1") < 0);
}

static void
test_build_info_version(void)
{
    char out[64];
    FILE *f;

    /* The running rootfs version wins over boot.json (S23.4). */
    f = fopen(BUILD_INFO_PATH, "w");
    assert(f != NULL);
    fputs("PLAYOS_CHANNEL=dev\nPLAYOS_VERSION=v0.3.2\n", f);
    fclose(f);

    assert(playos_build_info_version(BUILD_INFO_PATH, out, sizeof(out)) == 0);
    assert(strcmp(out, "v0.3.2") == 0);

    f = fopen(BUILD_INFO_PATH, "w");
    assert(f != NULL);
    fputs("PLAYOS_CHANNEL=dev\n", f);
    fclose(f);
    out[0] = 'x';
    assert(playos_build_info_version(BUILD_INFO_PATH, out, sizeof(out)) != 0);
    assert(out[0] == '\0');

    remove(BUILD_INFO_PATH);
    assert(playos_build_info_version(BUILD_INFO_PATH, out, sizeof(out)) != 0);
    assert(out[0] == '\0');
}

int
main(void)
{
    test_patch_ordering();
    test_minor_and_major();
    test_leading_v();
    test_empty_and_dev_are_oldest();
    test_short_forms();
    test_build_info_version();
    printf("test_version: all checks passed\n");
    return 0;
}
