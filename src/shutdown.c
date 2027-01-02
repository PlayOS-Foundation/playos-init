/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/shutdown.c — Orderly system shutdown
 *
 * Shutdown sequence:
 *   1. Notify active game via lifecycle fd (if any)
 *   2. Wait for game to exit (with timeout)
 *   3. SIGKILL game if still running
 *   4. SIGTERM compositor
 *   5. Sync filesystems
 *   6. Call reboot()
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <sys/reboot.h>

#include "playos-init/init.h"
#include "playos-init/shutdown.h"
#include "playos-init/time_sync.h"
#include "playos-init/suspend_util.h"
#include "playos-init/supervisor.h"
#include "playos-init/removable.h"

/* IPC framing/type constants (bundled from playos-runtime) */
#include "ipc.h"

/* ── External logging ────────────────────────────────────────────── */

void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* ── Shutdown implementation ─────────────────────────────────────── */

void playos_shutdown(struct playos_init_state *s, int restart)
{
    playos_log_write(s, "shutdown", "initiating %s",
                     restart ? "reboot" : "shutdown");

    /* Step 1: Terminate active game */
    if (s->game_pid > 0 && s->game_state != GAME_NONE) {
        playos_log_write(s, "shutdown", "terminating game %s PID %d",
                         s->game_id, s->game_pid);

        /* Send SIGTERM */
        kill(s->game_pid, SIGTERM);

        /* Wait up to 2 seconds for graceful exit */
        int waited = 0;
        while (waited < 20) { /* 20 × 100ms = 2s */
            usleep(100000);
            waited++;

            /* Check if game is still alive */
            if (kill(s->game_pid, 0) != 0) {
                /* Game exited */
                break;
            }
        }

        /* Force kill if still running */
        if (kill(s->game_pid, 0) == 0) {
            playos_log_write(s, "shutdown", "force-killing game %s",
                             s->game_id);
            kill(s->game_pid, SIGKILL);
            usleep(500000); /* 500ms for cleanup */
        }

        s->game_pid = 0;
        s->game_state = GAME_NONE;
    }

    /* Step 2: Terminate compositor */
    if (s->compositor_pid > 0) {
        playos_log_write(s, "shutdown", "stopping compositor PID %d",
                         s->compositor_pid);

        kill(s->compositor_pid, SIGTERM);

        /* Wait up to 2 seconds */
        int waited = 0;
        while (waited < 20) {
            usleep(100000);
            waited++;
            if (kill(s->compositor_pid, 0) != 0)
                break;
        }

        if (kill(s->compositor_pid, 0) == 0) {
            kill(s->compositor_pid, SIGKILL);
        }

        s->compositor_pid = 0;
    }

    /* Step 3: Sync all filesystems */
    playos_log_write(s, "shutdown", "syncing filesystems");
    sync();
    sleep(1);

    /* Step 4: Final reboot/halt */
    playos_log_write(s, "shutdown", "calling reboot(%s)",
                     restart ? "RB_AUTOBOOT" : "RB_POWER_OFF");
    sync();

    int rc;
    if (restart) {
        rc = reboot(RB_AUTOBOOT);
    } else {
        rc = reboot(RB_POWER_OFF);
    }

    /* If reboot/power-off returns (i.e. did not complete), halt as fallback.
     * Log the return value so a failed power-off is distinguishable from a
     * clean one in /data/log/init.log. */
    playos_log_write(s, "shutdown",
                     "reboot(%s) returned %d (errno=%d %s) — falling back to RB_HALT_SYSTEM",
                     restart ? "RB_AUTOBOOT" : "RB_POWER_OFF",
                     rc,
                     rc < 0 ? errno : 0,
                     rc < 0 ? strerror(errno) : "none");
    reboot(RB_HALT_SYSTEM);

    /* Should never reach here */
    for (;;) pause();
}

/* ── Suspend/resume (Sprint 9) ──────────────────────────────────── */

void playos_suspend(struct playos_init_state *s)
{
    int has_game = (s->lifecycle_write_fd >= 0 && s->game_pid > 0);
    char mem_sleep[128] = "unknown";

    playos_log_write(s, "shutdown", "suspend requested (s2idle)");

    /* Tell the active game it is losing CPU time. */
    if (has_game) {
        if (playos_lifecycle_send_event(s->lifecycle_write_fd,
                                        PLAYOS_LIFECYCLE_SUSPEND) != 0) {
            playos_log_write(s, "shutdown",
                             "failed to deliver SUSPEND to game");
        }
    }

    if (playos_suspend_read_mem_sleep("/sys/power/mem_sleep", mem_sleep,
                                      sizeof(mem_sleep)) != 0)
        snprintf(mem_sleep, sizeof(mem_sleep), "unknown");

    {
        char detail[128] = {0};
        if (access("/sys/power/state", W_OK) != 0) {
            playos_log_write(s, "shutdown",
                             "suspend unavailable (/sys/power/state: %s; mem_sleep=%s)",
                             strerror(errno), mem_sleep);
        } else if (playos_suspend_write_state("/sys/power/state", "mem\n",
                                              detail, sizeof(detail)) != 0) {
            playos_log_write(s, "shutdown",
                             "suspend write failed (%s; mem_sleep=%s)",
                             detail[0] ? detail : "unknown error", mem_sleep);
        } else {
            playos_log_write(s, "shutdown",
                             "s2idle suspend entered/completed (mem_sleep=%s)",
                             mem_sleep);
            playos_log_write(s, "shutdown", "system resumed");

            /* Sprint 97: s2idle can leave the Wi-Fi station half-working
             * (TX works, RX/ARP does not) and dhcpcd without an IPv4
             * lease/route. Restart the supervised network stack so the link
             * reassociates and DHCP rebinds from a clean state. */
            playos_supervisor_network_resume(s);

            /* Sprint 140: a card may have been swapped while suspended. */
            playos_removable_after_resume(s);

            /* Sprint 47: the kernel corrects the clock from the persistent
             * clock on resume; verify it is still plausible and re-sync when
             * it is not (or when the last sync has gone stale). Never blocks. */
            playos_time_after_resume(s);
        }
    }

    /* Resume (or immediate un-suspend) — never leave the game stuck. */
    if (has_game) {
        if (playos_lifecycle_send_event(s->lifecycle_write_fd,
                                        PLAYOS_LIFECYCLE_RESUME) != 0) {
            playos_log_write(s, "shutdown",
                             "failed to deliver RESUME to game");
        }
    }
}
