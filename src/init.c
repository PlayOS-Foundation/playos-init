/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/init.c — State initialization
 *
 * Separate from main.c so tests can link against it without
 * pulling in the PID 1 main() entry point.
 */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>

#include "playos-init/init.h"

void playos_init_state_init(struct playos_init_state *s)
{
    memset(s, 0, sizeof(*s));
    s->boot_stage = BOOT_STAGE_START;
    s->boot_time = time(NULL);
    s->compositor_pid = 0;
    s->compositor_state = COMPOSITOR_NOT_STARTED;
    s->game_pid = 0;
    s->game_state = GAME_NONE;
    s->lifecycle_write_fd = -1;
    s->control_sock_fd = -1;
    s->compositor_sock_fd = -1;
    s->log_fd = -1;
    s->log_fd_persistent = -1;
    s->compositor_restarts.window_start = time(NULL);
    s->shell_pid = 0;
    s->overlay_pid = 0;
    s->ssh_pid = 0;
    s->ssh_restarts.window_start = time(NULL);
    s->shell_listener_fd = -1;
    s->compositor_conn_fd = -1;
    s->overlay_restarts.window_start = time(NULL);
    s->recovery_mode = 0;
    s->recovery_ui_pid = -1;
    snprintf(s->profile_id, sizeof(s->profile_id), "default");
    snprintf(s->device_profile_id, sizeof(s->device_profile_id), "generic");
    s->active_profile = 0;
    s->thermal_state = 0;
    s->thermal_critical_since_ms = 0;
    s->thermal_initialized = 0;
    s->suspend_pending = 0;
    s->efi_mounted = 0;
    s->boot_slot_marked_good = 0;
    /* Sprint 47: fd 0 is a valid descriptor — the SNTP socket must start at -1
     * or the first poll would read the console (same class of bug as G-038). */
    s->time.fd = -1;
}
