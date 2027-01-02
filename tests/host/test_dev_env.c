/* SPDX-License-Identifier: MIT */
/* Host test for Sprint 62 dev-companion env gating. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "playos-init/dev_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } \
} while (0)

int
main(void)
{
    char tmpl[] = "/tmp/playos_dev_env_XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(fd >= 0);
    if (fd < 0)
        return 1;
    close(fd);

    unsetenv("PLAYOS_METRICS");
    CHECK(playos_dev_env_apply_metrics(tmpl) == 1);
    CHECK(getenv("PLAYOS_METRICS") != NULL);
    CHECK(strcmp(getenv("PLAYOS_METRICS"), "1") == 0);

    unlink(tmpl);
    CHECK(playos_dev_env_apply_metrics(tmpl) == 0);
    CHECK(getenv("PLAYOS_METRICS") == NULL);

    CHECK(playos_dev_env_apply_metrics(NULL) == 0);
    CHECK(getenv("PLAYOS_METRICS") == NULL);

    /* Pre-existing env is cleared when the marker is absent. */
    setenv("PLAYOS_METRICS", "1", 1);
    CHECK(playos_dev_env_apply_metrics(tmpl) == 0);
    CHECK(getenv("PLAYOS_METRICS") == NULL);

    unsetenv("PLAYOS_METRICS");
    if (failures)
        return 1;
    printf("PASS: dev metrics env gating\n");
    return 0;
}
