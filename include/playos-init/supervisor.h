/* SPDX-License-Identifier: MIT */
/*
 * playos-init/supervisor.h — Process supervision subsystem
 */
#ifndef PLAYOS_SUPERVISOR_H
#define PLAYOS_SUPERVISOR_H

#include "init.h"

/* Spawn the compositor process. Returns 0 on success, -1 on error. */
int playos_supervisor_spawn_compositor(struct playos_init_state *state);

/* Handle compositor exit. Restarts if within limits, enters recovery otherwise. */
void playos_supervisor_compositor_exited(struct playos_init_state *state,
                                          int exit_code, int signal);

/* Spawn a game process. Returns PID on success, -1 on error. */
pid_t playos_supervisor_spawn_game(struct playos_init_state *state,
                                    const char *game_id,
                                    const char *manifest_path);

/* S15-T7: launch a game by id through the exact path the shell's LaunchGame
 * IPC request uses — generate a per-launch token, tell the compositor which
 * game to expect, spawn under the S12 sandbox, and emit GameStarted to the
 * shell. Shared by the IPC handler and the `playos.autostart` emulator hook.
 * Returns the game PID, or -1 when a game is already running or the spawn
 * fails. */
pid_t playos_supervisor_launch_game(struct playos_init_state *state,
                                    const char *game_id,
                                    const char *manifest_path);

/* Terminate a running game. force=0 for SIGTERM, force=1 for immediate SIGKILL. */
int playos_supervisor_terminate_game(struct playos_init_state *state, int force);

/* Handle game exit. Updates state and emits appropriate IPC events. */
void playos_supervisor_game_exited(struct playos_init_state *state,
                                    int exit_code, int signal);

/* Background the game (overlay shown): deliver PLAYOS_LIFECYCLE_BACKGROUND
 * and arm the non-cooperative SIGSTOP timer (Sprint 7). */
void playos_supervisor_game_background(struct playos_init_state *state);

/* Foreground the game (overlay dismissed): SIGCONT if stopped, then
 * deliver PLAYOS_LIFECYCLE_FOREGROUND (Sprint 7). */
void playos_supervisor_game_foreground(struct playos_init_state *state);

/* Non-cooperative SIGSTOP fallback tick — call from the main loop. Sends
 * SIGSTOP if a backgrounded game hasn't paused within the timeout. */
void playos_supervisor_lifecycle_tick(struct playos_init_state *state);

/* Reap all zombie children. Call from SIGCHLD handler or event loop. */
void playos_supervisor_reap_children(struct playos_init_state *state);

/* Register SIGCHLD handler */
int playos_supervisor_init_signal_handler(void);

/* Launch the PlayOS shell as a Wayland client (Sprint 5) */
void playos_supervisor_spawn_shell(struct playos_init_state *state);

/* Handle shell exit. Restarts if within limits. */
void playos_supervisor_shell_exited(struct playos_init_state *state,
                                     int exit_code, int signal);

/* Start and supervise the network stack (Sprint 16, T5): wpa_supplicant,
 * dhcpcd and the playos-net bridge. Call once /data is mounted (Wi-Fi profiles
 * live there); it is a no-op on a live/install/recovery boot and on a system
 * with no wireless interface. */
void playos_supervisor_start_network(struct playos_init_state *state);

/* Handle a network daemon exit. Restarts within the window/count policy. */
void playos_supervisor_network_exited(struct playos_init_state *state, pid_t pid,
                                      int exit_code, int signal);

/* Post-resume network recovery (Sprint 97): schedule a fresh DHCP lease after
 * s2idle (without consuming the crash-restart budget). wpa_supplicant and
 * playos-net keep running; the 1 Hz tick waits for the station's carrier,
 * restarts dhcpcd, then verifies IPv4 + default route and retries if needed. */
void playos_supervisor_network_resume(struct playos_init_state *state);

/* Drive post-resume recovery and the S114 post-boot L2 probe; call from the
 * 1 Hz housekeeping tick. */
void playos_supervisor_network_tick(struct playos_init_state *state);

/* S114: full network-stack restart (wpa_supplicant + dhcpcd + playos-net),
 * used by the Developer Companion Restart Wi-Fi action. 0 accepted, -1 if the
 * network stack is not running. */
int playos_supervisor_network_restart(struct playos_init_state *state);

/* S99: private trusted D-Bus + BlueZ + playos-bt supervision (ADR-0025).
 * The stack starts only after a Bluetooth controller (hci*) appears; QEMU and
 * Intel images have none and never start it. */
void playos_supervisor_bt_tick(struct playos_init_state *state);
void playos_supervisor_bt_exited(struct playos_init_state *state, pid_t pid,
                                 int exit_code, int signal);
/* FactoryReset (erase_config): stop the stack before wiping /data/bluetooth
 * and restart it afterwards. Both are safe when the stack never started. */
void playos_supervisor_bt_stop(struct playos_init_state *state);
void playos_supervisor_bt_resume(struct playos_init_state *state);

/* S114: developer-only services (SSH bring-up and dev companion). */
#define PLAYOS_DEV_SERVICE_SSH  0
#define PLAYOS_DEV_SERVICE_DEVD 1

void playos_supervisor_dev_load(struct playos_init_state *state);
int  playos_supervisor_dev_supported(int service);
int  playos_supervisor_dev_enabled(int service);
int  playos_supervisor_dev_running(struct playos_init_state *state,
                                   int service);
/* 0 accepted, -1 unsupported/error. */
int  playos_supervisor_dev_set_enabled(struct playos_init_state *state,
                                       int service, int enabled);
/* 0 accepted, -1 unsupported, -2 disabled. */
int  playos_supervisor_dev_restart(struct playos_init_state *state,
                                   int service);
void playos_supervisor_dev_reset_defaults(struct playos_init_state *state);

/* Generate a random launch token for a game launch (Sprint 7) */
int playos_supervisor_generate_launch_token(struct playos_init_state *s);

/* Launch the PlayOS overlay as a Wayland client (Sprint 7) */
void playos_supervisor_spawn_overlay(struct playos_init_state *s);

/* Handle overlay exit. Restarts if within limits. */
void playos_supervisor_overlay_exited(struct playos_init_state *s,
                                      int exit_code, int signal);

/* Launch the PlayOS installer as a Wayland client (Sprint 10) */
void playos_supervisor_spawn_installer(struct playos_init_state *s);

/* S14: is `mountpoint` backed by a partition of the install target ("" target =
 * unknown, treated as yes)? Used by the installer handoff to release only what
 * the target holds. */
int  playos_mount_is_on_target(const char *mountpoint, const char *target);

/* S14.5-T3: start the screen-less install worker. Unlike the standalone handoff
 * this keeps the shell, overlay, compositor and SSH exactly as they are - the
 * worker has no surface and the shell draws the progress. Returns 0 when the
 * worker is running. */
int  playos_supervisor_start_install_worker(struct playos_init_state *s,
                                            const char *target_disk,
                                            const char *payload_device);

/* Best-effort restore of an ESP released for the install (failed-install path). */
void playos_supervisor_remount_installer_efi(struct playos_init_state *s);
void playos_supervisor_stop_shell_and_overlay(struct playos_init_state *s);
void playos_supervisor_stop_compositor(struct playos_init_state *s);
int playos_supervisor_start_runtime_installer(struct playos_init_state *s);

/* Handle installer exit. Restarts if within limits. */
void playos_supervisor_installer_exited(struct playos_init_state *s,
                                        int exit_code, int signal);

/* Launch the developer SSH bring-up daemon (Sprint 11.6) */
void playos_supervisor_spawn_ssh(struct playos_init_state *s);

/* Handle SSH bring-up exit. Restarts if within limits. */
void playos_supervisor_ssh_exited(struct playos_init_state *s,
                                  int exit_code, int signal);

/* Start the dev companion if the dev marker and binary exist (Sprint 30). */
void playos_supervisor_spawn_devd(struct playos_init_state *s);

/* Handle dev companion exit. Restarts with backoff, warn-only. */
void playos_supervisor_devd_exited(struct playos_init_state *s,
                                   int exit_code, int signal);

/* Start the PlayOSUniverse account daemon (Sprint 25). No-op when the
 * binary is absent. */
void playos_supervisor_spawn_account(struct playos_init_state *s);

/* Handle account daemon exit. Restarts within the bounded window. */
void playos_supervisor_account_exited(struct playos_init_state *s,
                                      int exit_code, int signal);

/* Enter recovery mode (legacy: halts the system with a console banner) */
void playos_enter_recovery(struct playos_init_state *state, const char *reason);

/* Enter the recovery UI from the running session (S14-T6): keeps the
 * compositor alive and restarts the shell with PLAYOS_RECOVERY=1 so the
 * recovery menu renders. Idempotent; no-op when already in recovery. */
void playos_supervisor_enter_recovery_ui(struct playos_init_state *s,
                                         const char *reason);

/* S14 F3: start the GL-free recovery UI (wl_shm client). Used when the shell
 * cannot run in recovery - a GL client cannot initialise EGL against a
 * software-rendered compositor. */
void playos_supervisor_spawn_recovery_ui(struct playos_init_state *s);

#endif /* PLAYOS_SUPERVISOR_H */
