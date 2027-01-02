/* SPDX-License-Identifier: MIT */
/*
 * playos-init/suspend_util.h — small helpers for /sys/power suspend I/O (Sprint 97)
 */
#ifndef PLAYOS_SUSPEND_UTIL_H
#define PLAYOS_SUSPEND_UTIL_H

#include <stddef.h>

/* Read /sys/power/mem_sleep (or a test fixture), trimmed of trailing newline.
 * Returns 0 on success, -1 on error. */
int playos_suspend_read_mem_sleep(const char *path, char *out, size_t out_sz);

/* Open the kernel power state file and write `state` (e.g. "mem\n") with a
 * single unbuffered write() so the result reflects the actual suspend entry.
 * On failure fills detail and returns -1; 0 on full write + close success. */
int playos_suspend_write_state(const char *path, const char *state,
                               char *detail, size_t detail_sz);

#endif /* PLAYOS_SUSPEND_UTIL_H */
