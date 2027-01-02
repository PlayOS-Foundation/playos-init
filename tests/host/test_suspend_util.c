/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_suspend_util.c — Sprint 97 suspend I/O helper tests.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "playos-init/suspend_util.h"

int main(void)
{
    char dir[] = "/tmp/pl-suspend-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char path[512];
    char buf[128];
    char detail[128];

    snprintf(path, sizeof(path), "%s/mem_sleep", dir);
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    fputs("s2idle [deep]\n", f);
    fclose(f);
    assert(playos_suspend_read_mem_sleep(path, buf, sizeof(buf)) == 0);
    assert(strcmp(buf, "s2idle [deep]") == 0);
    assert(playos_suspend_read_mem_sleep("/nonexistent/pl-mem-sleep", buf,
                                         sizeof(buf)) != 0);
    assert(playos_suspend_read_mem_sleep(NULL, buf, sizeof(buf)) != 0);
    assert(playos_suspend_read_mem_sleep(path, NULL, 0) != 0);

    snprintf(path, sizeof(path), "%s/state", dir);
    f = fopen(path, "w");
    assert(f != NULL);
    fclose(f);
    assert(playos_suspend_write_state(path, "mem\n", detail,
                                      sizeof(detail)) == 0);
    f = fopen(path, "r");
    assert(f != NULL);
    assert(fgets(buf, sizeof(buf), f) != NULL);
    fclose(f);
    assert(strcmp(buf, "mem\n") == 0);

    detail[0] = '\0';
    assert(playos_suspend_write_state("/nonexistent/pl-state", "mem\n",
                                      detail, sizeof(detail)) != 0);
    assert(detail[0] != '\0');
    assert(playos_suspend_write_state(NULL, "mem\n", detail,
                                      sizeof(detail)) != 0);
    assert(playos_suspend_write_state(path, NULL, detail, sizeof(detail)) != 0);
    assert(playos_suspend_write_state(path, "mem\n", NULL, 0) == 0);

    snprintf(path, sizeof(path), "%s/ro", dir);
    f = fopen(path, "w");
    assert(f != NULL);
    fclose(f);
    assert(playos_suspend_write_state(path, "mem\n", detail,
                                      sizeof(detail)) == 0);
    if (geteuid() != 0) {
        assert(chmod(path, 0444) == 0);
        assert(playos_suspend_write_state(path, "mem\n", detail,
                                          sizeof(detail)) != 0);
        assert(strstr(detail, "open:") != NULL);
    }

    snprintf(path, sizeof(path), "rm -rf %s", dir);
    if (system(path) != 0) { /* best-effort cleanup */ }
    printf("suspend_util: OK\n");
    return 0;
}
