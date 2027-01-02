/* SPDX-License-Identifier: MIT */
/*
 * playos-init/init.h — Central state container for PID 1
 *
 * playos-init owns a single global mutable state struct. All subsystems
 * receive a pointer to this struct. No other global mutable variables.
 */
#ifndef PLAYOS_INIT_H
#define PLAYOS_INIT_H

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

/* ── Constants ───────────────────────────────────────────────────── */

#define PLAYOS_COMPOSITOR_MAX_RESTARTS  3
#define PLAYOS_COMPOSITOR_WINDOW_S      60
#define PLAYOS_COMPOSITOR_RESTART_DELAY_MS 500
#define PLAYOS_SHELL_MAX_RESTARTS       5
#define PLAYOS_SHELL_WINDOW_S           30
#define PLAYOS_SHELL_RESTART_DELAY_MS   250
#define PLAYOS_OVERLAY_MAX_RESTARTS     5
#define PLAYOS_OVERLAY_WINDOW_S         30
#define PLAYOS_OVERLAY_RESTART_DELAY_MS 250
#define PLAYOS_INSTALLER_MAX_RESTARTS     5
#define PLAYOS_INSTALLER_WINDOW_S         30
#define PLAYOS_INSTALLER_RESTART_DELAY_MS 250
#define PLAYOS_SSH_MAX_RESTARTS           5
#define PLAYOS_SSH_WINDOW_S               30
#define PLAYOS_SSH_RESTART_DELAY_MS       250
#define PLAYOS_DEVD_MAX_RESTARTS          5
#define PLAYOS_DEVD_WINDOW_S              300
#define PLAYOS_DEVD_RESTART_DELAY_MS      1000
#define PLAYOS_ACCOUNT_MAX_RESTARTS       5
#define PLAYOS_ACCOUNT_WINDOW_S           300
#define PLAYOS_ACCOUNT_RESTART_DELAY_MS   500
#define PLAYOS_GAME_EXIT_TIMEOUT_MS     2000
#define PLAYOS_GAME_PAUSE_TIMEOUT_MS    500
#define PLAYOS_LOG_RING_SIZE            (64 * 1024)

/* Current platform API version accepted for game manifests
 * (kept in sync with playos-spec/src/playos-init-spec.md). */
#define PLAYOS_API_VERSION              1

#define PLAYOS_SOCK_CONTROL    "/run/playos/control.sock"
#define PLAYOS_SOCK_COMPOSITOR "/run/playos/compositor.sock"

/* ── Boot stages ─────────────────────────────────────────────────── */

enum playos_boot_stage {
    BOOT_STAGE_START          = 0,
    BOOT_STAGE_MOUNTS         = 1,
    BOOT_STAGE_DATA_DISCOVERY = 2,
    BOOT_STAGE_DATA_MOUNTED   = 3,
    BOOT_STAGE_IPC_READY      = 4,
    BOOT_STAGE_COMPOSITOR     = 5,
    BOOT_STAGE_READY          = 6,
    BOOT_STAGE_RECOVERY       = 99
};

/* ── Compositor state ────────────────────────────────────────────── */

enum playos_compositor_state {
    COMPOSITOR_NOT_STARTED = 0,
    COMPOSITOR_STARTING    = 1,
    COMPOSITOR_RUNNING     = 2,
    COMPOSITOR_EXITED      = 3,
};

/* ── Game state ──────────────────────────────────────────────────── */

enum playos_game_state {
    GAME_NONE      = 0,
    GAME_STARTING  = 1,
    GAME_RUNNING   = 2,
    GAME_STOPPING  = 3,
};

/* ── Restart tracking ────────────────────────────────────────────── */

struct playos_restart_info {
    int    count;          /* restarts within current window */
    time_t window_start;   /* when the current window began */
    int    last_exit_code; /* exit code from last exit */
    int    last_signal;    /* signal that killed it, or 0 */
};

/* ── Central state ───────────────────────────────────────────────── */

/* S14-P1: early boot markers (see logging.c). Readable via `dmesg` and
 * persisted to /data/log/boot-marks.log once /data exists.
 *
 * The forward declaration matters: a struct tag first mentioned in a function
 * prototype has *prototype* scope (C11 6.2.1), so without this the definition
 * below would be a different type and every use would be a conflicting-types
 * error. */
struct playos_init_state;
void playos_boot_mark(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void playos_boot_marks_persist(struct playos_init_state *s);

/* ── System time (Sprint 47, ADR-0017) ─────────────────────────────
 *
 * The state machine lives in src/time_sync.c; this is its state. It is a
 * plain struct member of playos_init_state so PID 1 keeps exactly one global
 * mutable object. */
enum playos_time_source {
    PLAYOS_TIME_SRC_NONE = 0,
    PLAYOS_TIME_SRC_FIRMWARE,
    PLAYOS_TIME_SRC_FLOOR,
    PLAYOS_TIME_SRC_MANUAL,
    PLAYOS_TIME_SRC_NTP
};

enum playos_time_reason {
    PLAYOS_TIME_REASON_NONE = 0,
    PLAYOS_TIME_REASON_NO_NETWORK,
    PLAYOS_TIME_REASON_NTP_TIMEOUT,
    PLAYOS_TIME_REASON_NTP_BAD_REPLY,
    PLAYOS_TIME_REASON_CLOCK_IMPLAUSIBLE
};

enum playos_time_phase {
    PLAYOS_TIME_PHASE_OFF = 0,
    PLAYOS_TIME_PHASE_WAIT_NET,
    PLAYOS_TIME_PHASE_WAIT_REPLY,
    PLAYOS_TIME_PHASE_BACKOFF
};

#define PLAYOS_TIME_MAX_SERVERS 3
#define PLAYOS_TIME_HOST_LEN    64

struct playos_time_state {
    int      fd;              /* SNTP socket, -1 when none */
    int      armed;           /* sync wanted; waiting for network or reply */
    int      phase;           /* enum playos_time_phase */
    int      server_idx;
    int      rounds;
    int      source;          /* enum playos_time_source */
    int      synced;          /* last exchange accepted */
    int      last_reason;     /* enum playos_time_reason */
    long long offset_ms;      /* last applied offset (can exceed 2^31) */
    time_t   last_sync;       /* 0 = never */
    long long deadline_ms;    /* monotonic deadline for the current phase */
    uint8_t  tx[48];          /* last request, for the origin check */
    char     servers[PLAYOS_TIME_MAX_SERVERS][PLAYOS_TIME_HOST_LEN];
    int      server_count;
};

/* ── Internet update client (Sprint 23.3) ─────────────────────────────
 *
 * One fetch at a time: a second Check or Download while one is in flight is
 * refused with `busy`. The helper pid is reaped by the supervisor's waitpid
 * loop through playos_update_child_exited(). */
enum playos_update_phase {
    PLAYOS_UPDATE_IDLE = 0,
    PLAYOS_UPDATE_CHECKING,
    PLAYOS_UPDATE_DOWNLOADING
};

struct playos_update_state {
    int       phase;            /* enum playos_update_phase */
    pid_t     pid;              /* helper, 0 when none */
    int       exited;           /* helper reaped; awaiting a late message */
    int       check_attempts;   /* helper runs started for this check */
    long long request_id;
    long long deadline_ms;      /* monotonic; the helper is killed past this */
    long long retry_ms;         /* monotonic; next check attempt, 0 = none */
    char      url[512];
    char      manifest[256];    /* .part paths while fetching */
    char      sig[288];         /* manifest path + ".sig" */
    char      part[288];        /* dest path + ".part" */
    char      dest[256];
    long long size;
    char      sha256[65];
    char      version[64];
};

struct playos_init_state {
    /* Boot */
    enum playos_boot_stage boot_stage;
    time_t                 boot_time;   /* monotonic start time */

    /* Compositor supervision */
    pid_t                     compositor_pid;
    enum playos_compositor_state compositor_state;
    struct playos_restart_info compositor_restarts;

	/* Shell supervision */
	pid_t                     shell_pid;
	struct playos_restart_info shell_restarts;

    /* Overlay supervision */
    pid_t                     overlay_pid;

    /* S14 F3: GL-free recovery UI, started when the shell cannot run in
     * recovery (a GL client cannot initialise EGL over a software-rendered
     * compositor). -1/0 when not running. */
    pid_t                     recovery_ui_pid;
    struct playos_restart_info overlay_restarts;

    /* Installer supervision (Sprint 10) */
    pid_t                     installer_pid;
    int                       install_shell_driven;  /* S14.5-T3: the worker, not the
                                                       * standalone installer, is
                                                       * running this install */
    struct playos_restart_info installer_restarts;
    int                       install_mode;        /* booted with playos.mode=install */
    int                       installer_runtime_mode; /* S13.7: started via StartInstaller IPC */

    /* S14-T10: install target picked in the shell's installer front-end. When
     * set it is handed to the installer via PLAYOS_INSTALL_TARGET, so the
     * destructive phase starts immediately instead of re-asking for a disk. */
    char                      installer_target_disk[64];

    /* Set when the installer handoff released /EFI because it sits on the
     * install target, so a failed install can restore it (S14). */
    int                       installer_efi_released;
    /* When the runtime installer was spawned, for failure diagnostics. */
    long                      installer_started_at;

    /* Developer SSH supervision (Sprint 11.6) */
    pid_t                     ssh_pid;
    struct playos_restart_info ssh_restarts;

    /* Dev companion (Sprint 30, dev images only) */
    pid_t                     devd_pid;
    struct playos_restart_info devd_restarts;

    /* PlayOSUniverse account daemon (Sprint 25) */
    pid_t                     account_pid;
    struct playos_restart_info account_restarts;

    /* Game supervision */
    pid_t               game_pid;
    enum playos_game_state game_state;
    char                game_id[256];
    char                launch_token[64];
    int                 lifecycle_write_fd;   /* write end of game lifecycle pipe */
    int                 game_backgrounded;    /* overlay covering the game (Sprint 7) */
    int                 game_stopped;         /* SIGSTOP sent to game (Sprint 7) */
    long long           bg_since_ms;          /* monotonic ms when BACKGROUND was delivered */

    /* Local user profiles (Sprint 21) */
    char                profile_id[33];       /* active profile id ("default", "uN", "guest") */

    /* Device profile identity (Sprint 88) */
    int                 device_profile_valid;   /* 1 = installed v1 profile parsed */
    int                 device_profile_schema;  /* 1 or 0 (fallback) */
    char                device_profile_id[32];  /* profile id or "generic" */
    char                device_profile_hash[65];/* sha256 hex or "" */

    /* Power / thermal (Sprint 9) */
    int                 active_profile;       /* PLAYOS_PERF_PROFILE_* */
    int                 thermal_state;        /* PLAYOS_THERMAL_STATE_* */
    long long           thermal_critical_since_ms; /* monotonic ms when CRITICAL began */
    int                 thermal_initialized;  /* thermal.json loaded + EPP synced */
    int                 suspend_pending;      /* overlay requested system suspend */

    /* IPC */
    int control_sock_fd;
    int compositor_sock_fd;
    int shell_listener_fd;    /* persistent ShellReady connection (async events) */
    int compositor_conn_fd;   /* accepted compositor control connection */

    /* Logging */
    int  log_fd;              /* /run/playos/log/init.log (tmpfs, always)   */
    int  log_fd_persistent;   /* /data/log/init.log (opened after /data)    */
    char log_ring[PLAYOS_LOG_RING_SIZE];
    int  log_write_pos;
    int  log_wrapped;

    /* Recovery */
    int recovery_mode;

    /* A/B boot slots + updates (Sprint 11) */
    int efi_mounted;           /* ESP mounted at /EFI (rw, for boot.json) */
    int boot_slot_marked_good; /* one-shot healthy-boot gate */

    /* System time (Sprint 47) */
    struct playos_time_state time;

    /* Internet updates (Sprint 23.3) */
    struct playos_update_state update;
};

/* ── Global state accessor ───────────────────────────────────────── */

extern struct playos_init_state g_state;

/* ── Initialization ──────────────────────────────────────────────── */

void playos_init_state_init(struct playos_init_state *s);

/* ── Logging ─────────────────────────────────────────────────────── */

void playos_log_open_persistent(struct playos_init_state *s);
void playos_log_close_persistent(struct playos_init_state *s);

#endif /* PLAYOS_INIT_H */
