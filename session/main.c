/* SPDX-License-Identifier: MIT */
/*
 * playos-init/session/main.c — playos-session host service (Sprint 135)
 *
 * Usage: playos-session [--session-root DIR] [--runtime-dir DIR]
 *                       [--data-dir DIR] [--overlay PATH] [--no-overlay]
 *                       [--profile ID]
 *
 * Defaults: PLAYOS_SESSION_ROOT or ${XDG_DATA_HOME:-$HOME/.local/share}/
 * playos/session; runtime = PLAYOS_RUNTIME_DIR or <root>/run; data =
 * PLAYOS_DATA_DIR or <root>/data.
 */
#include "session.h"

#include "ipc.h"
#include "playos-init/profile.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void
on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

long long
session_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int
mkdir_p(const char *path, mode_t mode)
{
    char buf[PLAYOS_SESSION_PATH_MAX];
    size_t n = strlen(path);

    if (n == 0 || n >= sizeof(buf))
        return -1;
    memcpy(buf, path, n + 1);
    for (size_t i = 1; i < n; i++) {
        if (buf[i] != '/')
            continue;
        buf[i] = '\0';
        if (mkdir(buf, mode) != 0 && errno != EEXIST)
            return -1;
        buf[i] = '/';
    }
    if (mkdir(buf, mode) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

void
session_log(struct playos_session *s, const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= sizeof(line))
        n = (int)sizeof(line) - 1;

    fprintf(stderr, "playos-session: %s\n", line);
    fflush(stderr);

    if (s && s->data_dir[0]) {
        char path[PLAYOS_SESSION_PATH_MAX + 32];
        if (snprintf(path, sizeof(path), "%s/log/session.log",
                     s->data_dir) < (int)sizeof(path)) {
            FILE *f = fopen(path, "a");
            if (f) {
                fprintf(f, "%s\n", line);
                fclose(f);
            }
        }
    }
}

static int
data_path(struct playos_session *s, char *out, size_t n, const char *leaf)
{
    int r = snprintf(out, n, "%s/%s", s->data_dir, leaf);
    return (r < 0 || (size_t)r >= n) ? -1 : 0;
}

static int
path_copy(char *dst, size_t n, const char *src)
{
    if (!src || !src[0])
        return -1;
    size_t len = strlen(src);
    if (len >= n)
        return -1;
    memcpy(dst, src, len + 1);
    return 0;
}

static int
join_path(char *out, size_t n, const char *a, const char *b)
{
    int r = snprintf(out, n, "%s/%s", a, b);
    return (r < 0 || (size_t)r >= n) ? -1 : 0;
}

/* ── Data tree bootstrap ───────────────────────────────────────── */

static int
session_profile_registry_load(struct playos_session *s,
                              struct playos_profile_registry *r)
{
    char path[PLAYOS_SESSION_PATH_MAX + 32];

    if (data_path(s, path, sizeof(path), "config/profiles.json") != 0)
        return -1;
    if (playos_profiles_load(r, path) == 0) {
        (void)playos_profiles_resolve_active(r);
        return 0;
    }
    if (playos_profiles_registry_default(r, (long long)time(NULL)) != 0)
        return -1;
    (void)playos_profiles_save(r, path);
    return 0;
}

int
session_prepare(struct playos_session *s)
{
    static const char *const data_subdirs[] = {
        "config", "profiles", "games", "log", "screenshots",
        "playtime", "cache", "updates"
    };
    char path[PLAYOS_SESSION_PATH_MAX + 32];
    struct playos_profile_registry r;

    if (mkdir_p(s->runtime_dir, 0755) != 0) {
        session_log(s, "cannot create runtime dir %s: %s", s->runtime_dir,
                    strerror(errno));
        return -1;
    }
    for (size_t i = 0; i < sizeof(data_subdirs) / sizeof(data_subdirs[0]); i++) {
        if (data_path(s, path, sizeof(path), data_subdirs[i]) != 0 ||
            mkdir_p(path, 0755) != 0) {
            session_log(s, "cannot create %s/%s: %s", s->data_dir,
                        data_subdirs[i], strerror(errno));
            return -1;
        }
    }

    if (session_profile_registry_load(s, &r) != 0) {
        session_log(s, "cannot load profile registry");
        return -1;
    }
    if (s->profile_id[0] && !playos_profiles_find(&r, s->profile_id)) {
        session_log(s, "profile %s not found; using active %s",
                    s->profile_id, r.active);
        s->profile_id[0] = '\0';
    }
    if (!s->profile_id[0])
        path_copy(s->profile_id, sizeof(s->profile_id),
                  r.active[0] ? r.active : "default");
    for (size_t i = 0; i < r.count; i++)
        (void)playos_profiles_ensure_dirs(s->data_dir, r.profiles[i].id);
    if (r.count == 0)
        (void)playos_profiles_ensure_dirs(s->data_dir, s->profile_id);
    playos_profiles_registry_free(&r);
    return 0;
}

/* ── Socket setup ──────────────────────────────────────────────── */

static int
listen_socket(struct playos_session *s, const char *leaf, char *out,
              size_t outsz)
{
    int fd;
    int flags;

    if (snprintf(out, outsz, "%s/%s", s->runtime_dir, leaf) >= (int)outsz)
        return -1;
    fd = playos_ipc_server_create_owned(out);
    if (fd < 0) {
        session_log(s, "cannot create socket %s: %s", out, strerror(errno));
        return -1;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

int
session_open_sockets(struct playos_session *s)
{
    char ctl[PLAYOS_SESSION_PATH_MAX];
    char cmp[PLAYOS_SESSION_PATH_MAX];

    s->control_fd = listen_socket(s, "control.sock", ctl, sizeof(ctl));
    if (s->control_fd < 0)
        return -1;
    s->compositor_listen_fd = listen_socket(s, "compositor.sock", cmp,
                                            sizeof(cmp));
    if (s->compositor_listen_fd < 0) {
        close(s->control_fd);
        unlink(ctl);
        s->control_fd = -1;
        return -1;
    }
    session_log(s, "listening: %s %s", ctl, cmp);
    return 0;
}

/* ── Child helpers ─────────────────────────────────────────────── */

static void
redirect_child_log(struct playos_session *s, const char *leaf)
{
    char path[PLAYOS_SESSION_PATH_MAX + 64];
    int fd;

    if (data_path(s, path, sizeof(path), leaf) != 0)
        return;
    fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0)
        return;
    dup2(fd, STDOUT_FILENO);
    dup2(fd, STDERR_FILENO);
    if (fd > STDERR_FILENO)
        close(fd);
}

static int
set_common_env(struct playos_session *s)
{
    setenv("XDG_RUNTIME_DIR", s->runtime_dir, 1);
    setenv("WAYLAND_DISPLAY", "playos-0", 1);
    setenv("PLAYOS_RUNTIME_DIR", s->runtime_dir, 1);
    setenv("PLAYOS_DATA_DIR", s->data_dir, 1);
    setenv("PLAYOS_SESSION_ROOT", s->session_root, 1);
    setenv("PLAYOS_SESSION", "1", 1);
    setenv("PLAYOS_PROFILE_ID",
           s->profile_id[0] ? s->profile_id : "default", 1);
    return 0;
}

/* ── Overlay ───────────────────────────────────────────────────── */

int
session_spawn_overlay(struct playos_session *s)
{
    pid_t pid;

    if (s->no_overlay || s->overlay_pid > 0)
        return 0;

    if (!s->overlay_path[0] ||
        access(s->overlay_path, X_OK) != 0) {
        session_log(s, "overlay binary not available (%s); continuing without OSK",
                    s->overlay_path[0] ? s->overlay_path : "(unset)");
        s->no_overlay = 1;
        return 0;
    }

    pid = fork();
    if (pid < 0) {
        session_log(s, "overlay fork failed: %s", strerror(errno));
        s->no_overlay = 1;
        return -1;
    }
    if (pid == 0) {
        setsid();
        set_common_env(s);
        redirect_child_log(s, "log/overlay-stderr.log");
        execl(s->overlay_path, s->overlay_path, (char *)NULL);
        _exit(127);
    }
    s->overlay_pid = (int)pid;
    session_log(s, "overlay launched (PID %d)", s->overlay_pid);
    return 0;
}

/* ── Game launch / lifecycle ───────────────────────────────────── */

static int
valid_game_id(const char *id)
{
    size_t len;

    if (!id || !id[0])
        return 0;
    len = strlen(id);
    if (len >= PLAYOS_SESSION_ID_MAX)
        return 0;
    if (!((id[0] >= 'a' && id[0] <= 'z') ||
          (id[0] >= 'A' && id[0] <= 'Z') ||
          (id[0] >= '0' && id[0] <= '9')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static void
generate_launch_token(char *out, size_t outsz)
{
    unsigned char rnd[16];
    int got = 0;
    int fd = open("/dev/urandom", O_RDONLY);

    if (fd >= 0) {
        ssize_t n = read(fd, rnd, sizeof(rnd));
        close(fd);
        if (n == (ssize_t)sizeof(rnd))
            got = 1;
    }
    if (!got) {
        unsigned int seed = (unsigned int)time(NULL) ^
                            (unsigned int)getpid() ^
                            (unsigned int)session_now_ms();
        for (size_t i = 0; i < sizeof(rnd); i++) {
            seed = seed * 1103515245u + 12345u;
            rnd[i] = (unsigned char)((seed >> 16) & 0xff);
        }
    }
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(rnd) && pos + 3 <= outsz; i++)
        pos += (size_t)snprintf(out + pos, outsz - pos, "%02x", rnd[i]);
}

static char *
read_text_file(const char *path, size_t max, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    n = ftell(f);
    if (n < 0 || (size_t)n > max) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(buf);
        return NULL;
    }
    buf[n] = '\0';
    fclose(f);
    if (len_out)
        *len_out = (size_t)n;
    return buf;
}

/* Returns the path of the spawned game's executable in exec_out and the game
 * directory in dir_out, or -1 on validation failure. */
static int
resolve_game_binary(struct playos_session *s, const char *game_id,
                    const char *manifest_path, char *dir_out, size_t dir_sz,
                    char *exec_out, size_t exec_sz)
{
    char default_manifest[PLAYOS_SESSION_PATH_MAX + 64];
    const char *manifest = manifest_path;
    char *text;
    char exe_rel[256] = {0};

    if (!manifest || !manifest[0]) {
        snprintf(default_manifest, sizeof(default_manifest),
                 "%s/games/%s/manifest.json", s->data_dir, game_id);
        manifest = default_manifest;
    }
    if (snprintf(dir_out, dir_sz, "%s/games/%s", s->data_dir, game_id) >=
        (int)dir_sz)
        return -1;
    text = read_text_file(manifest, 16384, NULL);
    if (!text) {
        session_log(s, "manifest unreadable: %s", manifest);
        return -1;
    }
    if (playos_profiles_json_get_string(text, "executable", exe_rel,
                                        sizeof(exe_rel)) != 0 ||
        exe_rel[0] == '\0' || strstr(exe_rel, "..") != NULL ||
        exe_rel[0] == '/') {
        session_log(s, "manifest has no safe executable: %s", manifest);
        free(text);
        return -1;
    }
    {
        char mid[PLAYOS_SESSION_ID_MAX] = {0};
        if (playos_profiles_json_get_string(text, "id", mid, sizeof(mid)) == 0 &&
            mid[0] && strcmp(mid, game_id) != 0) {
            session_log(s, "manifest id %s does not match %s", mid, game_id);
            free(text);
            return -1;
        }
    }
    free(text);
    if (snprintf(exec_out, exec_sz, "%s/%s", dir_out, exe_rel) >= (int)exec_sz)
        return -1;
    if (access(exec_out, X_OK) != 0) {
        session_log(s, "game executable missing or not executable: %s",
                    exec_out);
        return -1;
    }
    return 0;
}

/* Returns the game PID (>0), -2 when a game is already running, -1 on
 * spawn/validation failure. */
int
session_launch_game(struct playos_session *s, const char *game_id,
                    const char *manifest_path)
{
    char game_dir[PLAYOS_SESSION_PATH_MAX];
    char exec_path[PLAYOS_SESSION_PATH_MAX + 256];
    char save_dir[PLAYOS_SESSION_PATH_MAX + 256];
    char cache_dir[PLAYOS_SESSION_PATH_MAX + 256];
    char install_dir[PLAYOS_SESSION_PATH_MAX + 256];
    char expected[512];
    int lifecycle_r = -1, lifecycle_w = -1;
    pid_t pid;

    if (!valid_game_id(game_id))
        return -1;
    if (s->game_pid > 0)
        return -2;

    if (resolve_game_binary(s, game_id, manifest_path, game_dir,
                            sizeof(game_dir), exec_path,
                            sizeof(exec_path)) != 0)
        return -1;

    if (snprintf(install_dir, sizeof(install_dir), "%s/games/%s",
                 s->data_dir, game_id) >= (int)sizeof(install_dir) ||
        snprintf(save_dir, sizeof(save_dir), "%s/profiles/%s/saves/%s",
                 s->data_dir,
                 s->profile_id[0] ? s->profile_id : "default",
                 game_id) >= (int)sizeof(save_dir) ||
        snprintf(cache_dir, sizeof(cache_dir), "%s/profiles/%s/cache/%s",
                 s->data_dir,
                 s->profile_id[0] ? s->profile_id : "default",
                 game_id) >= (int)sizeof(cache_dir)) {
        session_log(s, "game paths too long for %s", game_id);
        return -1;
    }
    (void)mkdir_p(save_dir, 0755);
    (void)mkdir_p(cache_dir, 0755);

    generate_launch_token(s->launch_token, sizeof(s->launch_token));
    snprintf(expected, sizeof(expected),
             "\"launch_token\":\"%s\",\"game_id\":\"%s\"",
             s->launch_token, game_id);
    session_compositor_send(s, PLAYOS_IPC_TYPE_SET_EXPECTED_GAME, expected);

    if (playos_lifecycle_create(&lifecycle_r, &lifecycle_w) != 0) {
        lifecycle_r = -1;
        lifecycle_w = -1;
    }

    pid = fork();
    if (pid < 0) {
        session_log(s, "game fork failed: %s", strerror(errno));
        if (lifecycle_r >= 0)
            close(lifecycle_r);
        if (lifecycle_w >= 0)
            close(lifecycle_w);
        session_compositor_send(s, PLAYOS_IPC_TYPE_CLEAR_EXPECTED_GAME, NULL);
        return -1;
    }
    if (pid == 0) {
        setsid();
        set_common_env(s);
        setenv("PLAYOS_GAME_ID", game_id, 1);
        setenv("PLAYOS_INSTALL_PATH", install_dir, 1);
        setenv("PLAYOS_SAVE_PATH", save_dir, 1);
        setenv("PLAYOS_CACHE_PATH", cache_dir, 1);
        setenv("PLAYOS_LAUNCH_TOKEN", s->launch_token, 1);
        if (lifecycle_r >= 0) {
            char fdbuf[16];
            if (lifecycle_w >= 0)
                close(lifecycle_w);
            snprintf(fdbuf, sizeof(fdbuf), "%d", lifecycle_r);
            setenv("PLAYOS_LIFECYCLE_FD", fdbuf, 1);
        }
        {
            char leaf[192];
            snprintf(leaf, sizeof(leaf), "log/game-%s-stderr.log", game_id);
            redirect_child_log(s, leaf);
        }
        if (chdir(game_dir) != 0) {
            /* keep going: the executable path is absolute */
        }
        execl(exec_path, exec_path, (char *)NULL);
        dprintf(STDERR_FILENO, "playos-session: exec %s failed: %s\n",
                exec_path, strerror(errno));
        _exit(127);
    }

    if (lifecycle_r >= 0)
        close(lifecycle_r);
    s->game_pid = (int)pid;
    s->game_surface = 0;
    s->terminating = 0;
    s->lifecycle_wr = lifecycle_w;
    s->kill_deadline_ms = 0;
    path_copy(s->game_id, sizeof(s->game_id), game_id);
    session_log(s, "game %s launched (PID %d, token %s)", game_id,
                (int)pid, s->launch_token);
    return (int)pid;
}

void
session_terminate_game(struct playos_session *s)
{
    if (s->game_pid <= 0)
        return;
    s->terminating = 1;
    if (s->lifecycle_wr >= 0) {
        unsigned char ev = (unsigned char)PLAYOS_LIFECYCLE_TERMINATE;
        (void)!write(s->lifecycle_wr, &ev, 1);
        close(s->lifecycle_wr);
        s->lifecycle_wr = -1;
    }
    session_log(s, "TerminateGame: SIGTERM pid=%d", s->game_pid);
    kill(s->game_pid, SIGTERM);
    s->kill_deadline_ms = session_now_ms() + 2000;
}

static void
finish_game(struct playos_session *s, int status)
{
    int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    int signal_num = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    char fields[512];
    /* A user-requested TerminateGame (SIGTERM/SIGKILL) is an exit, not a
     * crash; only unexpected signals/non-zero exits report GameCrashed. */
    int crashed = !s->terminating && ((signal_num != 0) || (exit_code != 0));

    session_log(s, "game %s exited: code=%d signal=%d", s->game_id,
                exit_code, signal_num);
    session_compositor_send(s, PLAYOS_IPC_TYPE_CLEAR_EXPECTED_GAME, NULL);

    snprintf(fields, sizeof(fields),
             "\"game_id\":\"%s\",\"exit_code\":%d,\"signal\":%d",
             s->game_id, exit_code, signal_num);
    session_emit_to_shell(s, crashed ? PLAYOS_IPC_TYPE_GAME_CRASHED
                                     : PLAYOS_IPC_TYPE_GAME_EXITED,
                          fields);

    if (s->lifecycle_wr >= 0) {
        close(s->lifecycle_wr);
        s->lifecycle_wr = -1;
    }
    s->game_pid = 0;
    s->game_surface = 0;
    s->terminating = 0;
    s->game_id[0] = '\0';
    s->kill_deadline_ms = 0;
}

void
session_reap(struct playos_session *s)
{
    for (;;) {
        int status = 0;
        pid_t pid = waitpid(-1, &status, WNOHANG);
        if (pid <= 0)
            break;
        if ((int)pid == s->game_pid) {
            finish_game(s, status);
        } else if ((int)pid == s->overlay_pid) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            int sig = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
            session_log(s, "overlay exited: code=%d signal=%d", code, sig);
            s->overlay_pid = 0;
        }
    }
}

void
session_tick(struct playos_session *s)
{
    if (s->kill_deadline_ms > 0 && s->game_pid > 0 &&
        session_now_ms() >= s->kill_deadline_ms) {
        session_log(s, "game %s did not exit after TERM; SIGKILL", s->game_id);
        kill(s->game_pid, SIGKILL);
        s->kill_deadline_ms = 0;
    }
    session_reap(s);
}

void
session_shutdown(struct playos_session *s)
{
    if (s->game_pid > 0) {
        if (s->lifecycle_wr >= 0) {
            unsigned char ev = (unsigned char)PLAYOS_LIFECYCLE_TERMINATE;
            (void)!write(s->lifecycle_wr, &ev, 1);
        }
        kill(s->game_pid, SIGTERM);
        /* brief grace, then SIGKILL */
        for (int i = 0; i < 20 && s->game_pid > 0; i++) {
            session_reap(s);
            if (s->game_pid <= 0)
                break;
            struct timespec ts = { 0, 100 * 1000000L };
            nanosleep(&ts, NULL);
        }
        if (s->game_pid > 0) {
            kill(s->game_pid, SIGKILL);
            waitpid(s->game_pid, NULL, 0);
            s->game_pid = 0;
        }
    }
    if (s->overlay_pid > 0) {
        kill(s->overlay_pid, SIGTERM);
        waitpid(s->overlay_pid, NULL, 0);
        s->overlay_pid = 0;
    }
}

/* ── Frame I/O helpers (non-blocking, one request per connection) ── */

static int
recv_frame(int fd, int timeout_ms, char **body_out, size_t *len_out)
{
    size_t buf_size = sizeof(struct playos_ipc_frame) + PLAYOS_IPC_MAX_BODY;
    struct playos_ipc_frame *frame;
    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    ssize_t n;
    int pr;

    *body_out = NULL;
    *len_out = 0;
    frame = malloc(buf_size);
    if (!frame)
        return -1;
    pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) {
        free(frame);
        return pr == 0 ? 1 : -1;
    }
    n = recv(fd, frame, buf_size, 0);
    if (n < (ssize_t)sizeof(struct playos_ipc_frame) ||
        frame->magic != PLAYOS_IPC_MAGIC ||
        frame->length > PLAYOS_IPC_MAX_BODY ||
        (size_t)n < sizeof(struct playos_ipc_frame) + frame->length) {
        free(frame);
        return -1;
    }
    *len_out = frame->length;
    *body_out = malloc((size_t)frame->length + 1);
    if (!*body_out) {
        free(frame);
        return -1;
    }
    memcpy(*body_out, frame->body, frame->length);
    (*body_out)[frame->length] = '\0';
    free(frame);
    return 0;
}

static void
handle_one_control(struct playos_session *s, int cfd)
{
    char *body = NULL;
    size_t len = 0;
    int flags = fcntl(cfd, F_GETFL, 0);

    if (flags >= 0)
        fcntl(cfd, F_SETFL, flags | O_NONBLOCK);
    if (recv_frame(cfd, 1000, &body, &len) == 0) {
        session_control_handle(s, cfd, body, len);
        free(body);
    }
}

static void
handle_one_compositor(struct playos_session *s)
{
    char *body = NULL;
    size_t len = 0;
    int r = recv_frame(s->compositor_fd, 0, &body, &len);

    if (r == 1)
        return;
    if (r != 0) {
        session_log(s, "compositor disconnected");
        close(s->compositor_fd);
        s->compositor_fd = -1;
        return;
    }
    session_compositor_handle(s, body, len);
    free(body);
}

/* ── Main ──────────────────────────────────────────────────────── */

static void
usage(FILE *out)
{
    fprintf(out,
        "Usage: playos-session [options]\n"
        "  --session-root DIR  session state root (default PLAYOS_SESSION_ROOT or\n"
        "                      ${XDG_DATA_HOME:-$HOME/.local/share}/playos/session)\n"
        "  --runtime-dir DIR   runtime root (default PLAYOS_RUNTIME_DIR or <root>/run)\n"
        "  --data-dir DIR      data root (default PLAYOS_DATA_DIR or <root>/data)\n"
        "  --overlay PATH      playos-overlay binary (default: sibling of this binary\n"
        "                      or PLAYOS_SESSION_OVERLAY)\n"
        "  --no-overlay        do not spawn the overlay (no OSK)\n"
        "  --profile ID        start with this profile\n");
}

static void
default_root(char *out, size_t n)
{
    const char *env = getenv("PLAYOS_SESSION_ROOT");
    if (env && env[0]) {
        path_copy(out, n, env);
        return;
    }
    env = getenv("XDG_DATA_HOME");
    if (env && env[0]) {
        snprintf(out, n, "%s/playos/session", env);
        return;
    }
    env = getenv("HOME");
    if (!env || !env[0])
        env = "/tmp";
    snprintf(out, n, "%s/.local/share/playos/session", env);
}

static void
default_overlay_path(struct playos_session *s, const char *argv0)
{
    const char *env = getenv("PLAYOS_SESSION_OVERLAY");
    char dir[PLAYOS_SESSION_PATH_MAX];
    const char *slash;

    if (env && env[0]) {
        path_copy(s->overlay_path, sizeof(s->overlay_path), env);
        return;
    }
    if (!argv0)
        return;
    slash = strrchr(argv0, '/');
    if (!slash)
        return;
    size_t dlen = (size_t)(slash - argv0);
    if (dlen == 0 || dlen >= sizeof(dir))
        return;
    memcpy(dir, argv0, dlen);
    dir[dlen] = '\0';
    if (join_path(s->overlay_path, sizeof(s->overlay_path), dir,
                  "playos-overlay") != 0)
        s->overlay_path[0] = '\0';
}

int
main(int argc, char **argv)
{
    struct playos_session st;
    const char *root = NULL, *runtime = NULL, *data = NULL;
    char root_buf[PLAYOS_SESSION_PATH_MAX];
    char runtime_buf[PLAYOS_SESSION_PATH_MAX];
    char data_buf[PLAYOS_SESSION_PATH_MAX];
    int exit_code = 0;

    memset(&st, 0, sizeof(st));
    st.control_fd = -1;
    st.compositor_listen_fd = -1;
    st.compositor_fd = -1;
    st.shell_listener_fd = -1;
    st.lifecycle_wr = -1;
    st.boot_time = (long long)time(NULL);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--session-root") == 0 && i + 1 < argc) {
            root = argv[++i];
        } else if (strcmp(argv[i], "--runtime-dir") == 0 && i + 1 < argc) {
            runtime = argv[++i];
        } else if (strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            data = argv[++i];
        } else if (strcmp(argv[i], "--overlay") == 0 && i + 1 < argc) {
            path_copy(st.overlay_path, sizeof(st.overlay_path), argv[++i]);
        } else if (strcmp(argv[i], "--no-overlay") == 0) {
            st.no_overlay = 1;
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < argc) {
            path_copy(st.profile_id, sizeof(st.profile_id), argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 ||
                   strcmp(argv[i], "-h") == 0) {
            usage(stdout);
            return 0;
        } else {
            fprintf(stderr, "playos-session: unknown argument: %s\n", argv[i]);
            usage(stderr);
            return 2;
        }
    }

    if (root && root[0]) {
        path_copy(root_buf, sizeof(root_buf), root);
    } else {
        default_root(root_buf, sizeof(root_buf));
    }
    path_copy(st.session_root, sizeof(st.session_root), root_buf);

    if (runtime && runtime[0]) {
        path_copy(runtime_buf, sizeof(runtime_buf), runtime);
    } else {
        const char *env = getenv("PLAYOS_RUNTIME_DIR");
        if (env && env[0])
            path_copy(runtime_buf, sizeof(runtime_buf), env);
        else if (join_path(runtime_buf, sizeof(runtime_buf), root_buf, "run") != 0)
            return 2;
    }
    if (data && data[0]) {
        path_copy(data_buf, sizeof(data_buf), data);
    } else {
        const char *env = getenv("PLAYOS_DATA_DIR");
        if (env && env[0])
            path_copy(data_buf, sizeof(data_buf), env);
        else if (join_path(data_buf, sizeof(data_buf), root_buf, "data") != 0)
            return 2;
    }
    path_copy(st.runtime_dir, sizeof(st.runtime_dir), runtime_buf);
    path_copy(st.data_dir, sizeof(st.data_dir), data_buf);
    if (st.overlay_path[0] == '\0')
        default_overlay_path(&st, argc > 0 ? argv[0] : NULL);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (session_prepare(&st) != 0)
        return 1;
    session_log(&st, "starting: runtime=%s data=%s profile=%s overlay=%s",
                st.runtime_dir, st.data_dir, st.profile_id,
                st.no_overlay ? "disabled"
                              : (st.overlay_path[0] ? st.overlay_path : "-"));
    if (session_open_sockets(&st) != 0)
        return 1;

    st.running = 1;
    while (st.running && !g_stop) {
        struct pollfd fds[4];
        int n = 0;
        int ctl_i = -1, clisten_i = -1, cconn_i = -1, sl_i = -1;

        session_tick(&st);

        fds[n].fd = st.control_fd;
        fds[n].events = POLLIN;
        fds[n].revents = 0;
        ctl_i = n++;
        fds[n].fd = st.compositor_listen_fd;
        fds[n].events = POLLIN;
        fds[n].revents = 0;
        clisten_i = n++;
        if (st.compositor_fd >= 0) {
            fds[n].fd = st.compositor_fd;
            fds[n].events = POLLIN;
            fds[n].revents = 0;
            cconn_i = n++;
        }
        if (st.shell_listener_fd >= 0) {
            fds[n].fd = st.shell_listener_fd;
            fds[n].events = POLLIN;
            fds[n].revents = 0;
            sl_i = n++;
        }
        (void)poll(fds, (nfds_t)n, 50);

        if (ctl_i >= 0 && (fds[ctl_i].revents & POLLIN)) {
            for (;;) {
                int cfd = accept(st.control_fd, NULL, NULL);
                if (cfd < 0)
                    break;
                if (playos_ipc_server_check_peer_uid(cfd) != 0) {
                    session_log(&st, "rejected unauthorized control client");
                    close(cfd);
                    continue;
                }
                handle_one_control(&st, cfd);
                if (st.shell_listener_fd != cfd)
                    close(cfd);
            }
        }
        if (sl_i >= 0 && (fds[sl_i].revents & (POLLIN | POLLHUP | POLLERR))) {
            char *body = NULL;
            size_t len = 0;
            int flags = fcntl(st.shell_listener_fd, F_GETFL, 0);
            if (flags >= 0)
                fcntl(st.shell_listener_fd, F_SETFL, flags | O_NONBLOCK);
            if (recv_frame(st.shell_listener_fd, 0, &body, &len) == 0) {
                session_control_handle(&st, st.shell_listener_fd, body, len);
                free(body);
            } else {
                session_log(&st, "shell listener disconnected");
                close(st.shell_listener_fd);
                st.shell_listener_fd = -1;
            }
        }
        if (clisten_i >= 0 && (fds[clisten_i].revents & POLLIN)) {
            int cfd = accept(st.compositor_listen_fd, NULL, NULL);
            if (cfd >= 0) {
                if (playos_ipc_server_check_peer_uid(cfd) != 0) {
                    close(cfd);
                } else {
                    if (st.compositor_fd >= 0)
                        close(st.compositor_fd);
                    st.compositor_fd = cfd;
                    session_log(&st, "compositor connected");
                    if (!st.no_overlay && st.overlay_pid <= 0)
                        (void)session_spawn_overlay(&st);
                }
            }
        }
        if (cconn_i >= 0 &&
            (fds[cconn_i].revents & (POLLIN | POLLHUP | POLLERR)))
            handle_one_compositor(&st);

        if (st.exit_code)
            exit_code = st.exit_code;
    }

    session_shutdown(&st);
    {
        char ctl[PLAYOS_SESSION_PATH_MAX], cmp[PLAYOS_SESSION_PATH_MAX];
        if (st.control_fd >= 0) {
            if (join_path(ctl, sizeof(ctl), st.runtime_dir, "control.sock") == 0)
                playos_ipc_server_close(st.control_fd, ctl);
            else
                close(st.control_fd);
        }
        if (st.compositor_listen_fd >= 0) {
            if (join_path(cmp, sizeof(cmp), st.runtime_dir, "compositor.sock") == 0)
                playos_ipc_server_close(st.compositor_listen_fd, cmp);
            else
                close(st.compositor_listen_fd);
        }
        if (st.compositor_fd >= 0)
            close(st.compositor_fd);
        if (st.shell_listener_fd >= 0)
            close(st.shell_listener_fd);
    }
    session_log(&st, "stopped");
    return exit_code;
}
