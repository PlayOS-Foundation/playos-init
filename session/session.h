/* SPDX-License-Identifier: MIT */
/*
 * playos-init/session/session.h — desktop-hosted PlayOS session host (Sprint 135)
 *
 * playos-session stands in for playos-init for the parts the compositor,
 * shell and overlay use: control.sock subset, compositor.sock server, game
 * and overlay spawning, lifecycle pipe, data bootstrap. No mounts, no PID 1,
 * no Landlock/seccomp/uid drop.
 */
#ifndef PLAYOS_SESSION_H
#define PLAYOS_SESSION_H

#include <stddef.h>
#include <sys/types.h>

#define PLAYOS_SESSION_PATH_MAX 512
#define PLAYOS_SESSION_ID_MAX   128
#define PLAYOS_SESSION_TOKEN_MAX 64

struct playos_session {
    char runtime_dir[PLAYOS_SESSION_PATH_MAX];
    char data_dir[PLAYOS_SESSION_PATH_MAX];
    char session_root[PLAYOS_SESSION_PATH_MAX];
    char profile_id[64];
    char overlay_path[PLAYOS_SESSION_PATH_MAX];

    int no_overlay;

    int control_fd;          /* control.sock listening socket            */
    int compositor_listen_fd;/* compositor.sock listening socket         */
    int compositor_fd;       /* connected compositor (client) or -1      */
    int shell_listener_fd;   /* persistent ShellReady listener or -1     */
    int overlay_pid;
    int game_pid;
    int game_surface;        /* GameSurfaceReady seen for the game       */
    int terminating;         /* TerminateGame requested for the game     */
    int lifecycle_wr;        /* lifecycle pipe write end (or -1)         */

    long long boot_time;
    long long kill_deadline_ms; /* >0: SIGKILL the game after this time  */

    char game_id[PLAYOS_SESSION_ID_MAX];
    char launch_token[PLAYOS_SESSION_TOKEN_MAX];

    int running;
    int exit_code;
};

long long session_now_ms(void);
void session_log(struct playos_session *s, const char *fmt, ...);

int  session_prepare(struct playos_session *s);
int  session_open_sockets(struct playos_session *s);
int  session_spawn_overlay(struct playos_session *s);
int  session_launch_game(struct playos_session *s, const char *game_id,
                         const char *manifest_path);
void session_terminate_game(struct playos_session *s);
void session_reap(struct playos_session *s);
void session_tick(struct playos_session *s);
void session_shutdown(struct playos_session *s);

/* handlers.c */
void session_send_fields(struct playos_session *s, int fd, const char *type,
                         const char *fields);
void session_send_status(struct playos_session *s, int fd);
void session_emit_to_shell(struct playos_session *s, const char *type,
                           const char *fields);
int  session_compositor_send(struct playos_session *s, const char *type,
                             const char *fields);
void session_control_handle(struct playos_session *s, int cfd,
                            const char *body, size_t len);
void session_compositor_handle(struct playos_session *s,
                               const char *body, size_t len);

#endif /* PLAYOS_SESSION_H */
