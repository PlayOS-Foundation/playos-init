/* SPDX-License-Identifier: MIT */
/*
 * playos-init/session/handlers.c — control + compositor message handling for
 * playos-session (Sprint 135).
 */
#include "session.h"

#include "ipc.h"
#include "playos-init/profile.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ── Outgoing frames ───────────────────────────────────────────── */

void
session_send_fields(struct playos_session *s, int fd, const char *type,
                    const char *fields)
{
    struct playos_ipc_message msg;

    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, type,
                                     fields, &msg) != 0)
        return;
    if (playos_ipc_frame_write(fd, &msg) != 0)
        session_log(s, "WARN: failed to send %s (fd=%d)", type, fd);
    playos_ipc_message_free(&msg);
}

void
session_emit_to_shell(struct playos_session *s, const char *type,
                      const char *fields)
{
    if (s->shell_listener_fd < 0) {
        session_log(s, "no shell listener; dropping %s", type);
        return;
    }
    session_send_fields(s, s->shell_listener_fd, type, fields);
}

int
session_compositor_send(struct playos_session *s, const char *type,
                        const char *fields)
{
    struct playos_ipc_message msg;

    if (s->compositor_fd < 0) {
        session_log(s, "no compositor connection; dropping %s", type);
        return -1;
    }
    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, type,
                                     fields, &msg) != 0)
        return -1;
    int rc = playos_ipc_frame_write(s->compositor_fd, &msg);
    if (rc != 0)
        session_log(s, "WARN: failed to send %s to compositor", type);
    playos_ipc_message_free(&msg);
    return rc;
}

static void
send_raw_frame(struct playos_session *s, int fd, const char *json, size_t len)
{
    struct playos_ipc_frame *frame;

    if (!json || len == 0 || len > PLAYOS_IPC_MAX_BODY)
        return;
    frame = malloc(sizeof(*frame) + len);
    if (!frame)
        return;
    frame->magic = PLAYOS_IPC_MAGIC;
    frame->length = (uint32_t)len;
    memcpy(frame->body, json, len);
    (void)!write(fd, frame, sizeof(*frame) + len);
    free(frame);
    (void)s;
}

static void
send_error(struct playos_session *s, int fd, const char *code,
           const char *reason)
{
    char fields[256];
    snprintf(fields, sizeof(fields), "\"error\":\"%s\",\"reason\":\"%s\"",
             code ? code : "unsupported", reason ? reason : "session");
    session_send_fields(s, fd, PLAYOS_IPC_TYPE_ERROR, fields);
}

void
session_send_status(struct playos_session *s, int fd)
{
    char fields[1024];

    snprintf(fields, sizeof(fields),
             "\"uptime\":%ld,\"compositor_pid\":0,\"game_pid\":%d,"
             "\"game_id\":\"%s\",\"profile_id\":\"%s\","
             "\"device_profile\":\"generic\",\"device_profile_schema\":1,"
             "\"device_profile_hash\":\"\",\"boot_stage\":4,\"recovery\":0,"
             "\"session\":true,\"device_model\":\"PlayOS Session\","
             "\"os\":\"session\",\"overlay\":%s",
             (long)(time(NULL) - s->boot_time), s->game_pid, s->game_id,
             s->profile_id[0] ? s->profile_id : "default",
             s->no_overlay ? "false" : "true");
    session_send_fields(s, fd, PLAYOS_IPC_TYPE_STATUS_REPORT, fields);
}

/* ── Small JSON helpers ────────────────────────────────────────── */

static int
json_bool_true(const char *json, const char *key)
{
    char needle[80];
    const char *p;

    if (!json || !key)
        return 0;
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle))
        return 0;
    p = strstr(json, needle);
    if (!p)
        return 0;
    p += strlen(needle);
    while (*p == ' ' || *p == '\t')
        p++;
    if (*p != ':')
        return 0;
    p++;
    while (*p == ' ' || *p == '\t')
        p++;
    return strncmp(p, "true", 4) == 0;
}

static int
session_data_path(struct playos_session *s, char *out, size_t n,
                  const char *leaf)
{
    int r = snprintf(out, n, "%s/%s", s->data_dir, leaf);
    return (r < 0 || (size_t)r >= n) ? -1 : 0;
}

/* ── Time ──────────────────────────────────────────────────────── */

static void
send_time_status(struct playos_session *s, int fd)
{
    char fields[256];
    long long now = (long long)time(NULL);

    /* The host clock is authoritative in a session: report it as synced. */
    snprintf(fields, sizeof(fields),
             "\"synced\":true,\"pending\":false,\"source\":\"firmware\","
             "\"at\":%lld,\"offset_ms\":0,\"last_sync\":%lld,\"reason\":null",
             now, now);
    session_send_fields(s, fd, PLAYOS_IPC_TYPE_TIME_STATUS_RESULT, fields);
}

/* ── Profiles ──────────────────────────────────────────────────── */

static void
send_profile_error(struct playos_session *s, int fd, const char *reason)
{
    char fields[128];
    snprintf(fields, sizeof(fields), "\"reason\":\"%s\"",
             reason ? reason : "io");
    session_send_fields(s, fd, PLAYOS_IPC_TYPE_PROFILE_ERROR, fields);
}

static int
session_profile_load(struct playos_session *s,
                     struct playos_profile_registry *r)
{
    char path[PLAYOS_SESSION_PATH_MAX + 32];

    if (session_data_path(s, path, sizeof(path), "config/profiles.json") != 0)
        return -1;
    if (playos_profiles_load(r, path) == 0) {
        (void)playos_profiles_resolve_active(r);
        return 0;
    }
    if (playos_profiles_registry_default(r, (long long)time(NULL)) != 0)
        return -1;
    if (playos_profiles_save(r, path) != 0)
        return -1;
    return 0;
}

static int
session_profile_save(struct playos_session *s,
                     const struct playos_profile_registry *r)
{
    char path[PLAYOS_SESSION_PATH_MAX + 32];

    if (session_data_path(s, path, sizeof(path), "config/profiles.json") != 0)
        return -1;
    return playos_profiles_save(r, path);
}

static int
profile_get_name(const char *json, char *name, size_t name_sz)
{
    char raw[256];

    if (playos_profiles_json_get_string(json, "name", raw, sizeof(raw)) != 0)
        return -1;
    if (playos_profile_trim_name(raw, name, name_sz) != 0)
        return -1;
    if (!playos_profile_name_valid(name))
        return -1;
    return 0;
}

static void
handle_profile_message(struct playos_session *s, int fd,
                       const struct playos_ipc_message *msg)
{
    const char *raw = msg->json_raw ? msg->json_raw : "";
    struct playos_profile_registry r;

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_LIST_PROFILES) == 0) {
        char *buf = malloc(PLAYOS_IPC_MAX_BODY + 1);
        int len;

        if (!buf) {
            send_profile_error(s, fd, "io");
            return;
        }
        if (session_profile_load(s, &r) != 0) {
            free(buf);
            send_profile_error(s, fd, "io");
            return;
        }
        len = playos_profiles_format_list(&r, buf, PLAYOS_IPC_MAX_BODY);
        if (len > 0 && (size_t)len <= PLAYOS_IPC_MAX_BODY)
            send_raw_frame(s, fd, buf, (size_t)len);
        else
            send_profile_error(s, fd, "io");
        playos_profiles_registry_free(&r);
        free(buf);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_CREATE_PROFILE) == 0) {
        char name[PLAYOS_PROFILE_NAME_LEN];
        char color[PLAYOS_PROFILE_COLOR_LEN];
        char id[PLAYOS_PROFILE_ID_LEN];
        char pbuf[512], fields[700];
        struct playos_profile *p;
        int idnum;

        if (profile_get_name(raw, name, sizeof(name)) != 0) {
            send_profile_error(s, fd, "invalid_name");
            return;
        }
        if (playos_profiles_json_get_string(raw, "color", color,
                                            sizeof(color)) != 0 ||
            !playos_profile_color_valid(color)) {
            send_profile_error(s, fd, "invalid_color");
            return;
        }
        if (session_profile_load(s, &r) != 0) {
            send_profile_error(s, fd, "io");
            return;
        }
        idnum = r.next_id < 2 ? 2 : r.next_id;
        do {
            snprintf(id, sizeof(id), "u%d", idnum++);
        } while (playos_profiles_find(&r, id));
        r.next_id = idnum;
        p = playos_profiles_add(&r);
        if (!p) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "io");
            return;
        }
        snprintf(p->id, sizeof(p->id), "%s", id);
        snprintf(p->name, sizeof(p->name), "%s", name);
        snprintf(p->color, sizeof(p->color), "%s", color);
        p->created_at = (long long)time(NULL);
        p->last_active_at = 0;
        p->linked_account_id[0] = '\0';
        if (session_profile_save(s, &r) != 0 ||
            playos_profiles_format_profile(p, pbuf, sizeof(pbuf)) < 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "io");
            return;
        }
        (void)playos_profiles_ensure_dirs(s->data_dir, p->id);
        snprintf(fields, sizeof(fields), "\"profile\":%s", pbuf);
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_PROFILE_CREATED, fields);
        playos_profiles_registry_free(&r);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_UPDATE_PROFILE) == 0) {
        char id[PLAYOS_PROFILE_ID_LEN];
        char name[PLAYOS_PROFILE_NAME_LEN];
        char color[PLAYOS_PROFILE_COLOR_LEN];
        char pbuf[512], fields[700];
        struct playos_profile *p;

        if (playos_profiles_json_get_string(raw, "id", id, sizeof(id)) != 0 ||
            !playos_profile_id_valid(id)) {
            send_profile_error(s, fd, "invalid_id");
            return;
        }
        if (strcmp(id, "guest") == 0) {
            send_profile_error(s, fd, "reserved_id");
            return;
        }
        if (profile_get_name(raw, name, sizeof(name)) != 0) {
            send_profile_error(s, fd, "invalid_name");
            return;
        }
        if (playos_profiles_json_get_string(raw, "color", color,
                                            sizeof(color)) != 0 ||
            !playos_profile_color_valid(color)) {
            send_profile_error(s, fd, "invalid_color");
            return;
        }
        if (session_profile_load(s, &r) != 0) {
            send_profile_error(s, fd, "io");
            return;
        }
        p = playos_profiles_find(&r, id);
        if (!p) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "not_found");
            return;
        }
        snprintf(p->name, sizeof(p->name), "%s", name);
        snprintf(p->color, sizeof(p->color), "%s", color);
        if (session_profile_save(s, &r) != 0 ||
            playos_profiles_format_profile(p, pbuf, sizeof(pbuf)) < 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "io");
            return;
        }
        snprintf(fields, sizeof(fields), "\"profile\":%s", pbuf);
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_PROFILE_UPDATED, fields);
        playos_profiles_registry_free(&r);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_DELETE_PROFILE) == 0) {
        char id[PLAYOS_PROFILE_ID_LEN];
        int delete_data = json_bool_true(raw, "delete_data");
        char fields[256];

        if (playos_profiles_json_get_string(raw, "id", id, sizeof(id)) != 0 ||
            !playos_profile_id_valid(id)) {
            send_profile_error(s, fd, "invalid_id");
            return;
        }
        if (strcmp(id, "guest") == 0) {
            send_profile_error(s, fd, "reserved_id");
            return;
        }
        if (s->game_pid > 0) {
            send_profile_error(s, fd, "game_running");
            return;
        }
        if (session_profile_load(s, &r) != 0) {
            send_profile_error(s, fd, "io");
            return;
        }
        if (!playos_profiles_find(&r, id)) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "not_found");
            return;
        }
        if (delete_data &&
            playos_profiles_delete_dir(s->data_dir, id) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "io");
            return;
        }
        (void)playos_profiles_remove(&r, id);
        if (strcmp(r.active, id) == 0) {
            struct playos_profile *d = playos_profiles_find(&r, "default");
            if (d)
                snprintf(r.active, sizeof(r.active), "default");
            else if (r.count > 0)
                snprintf(r.active, sizeof(r.active), "%s", r.profiles[0].id);
            else
                snprintf(r.active, sizeof(r.active), "guest");
        }
        if (session_profile_save(s, &r) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "io");
            return;
        }
        snprintf(s->profile_id, sizeof(s->profile_id), "%s", r.active);
        snprintf(fields, sizeof(fields), "\"id\":\"%s\",\"active\":\"%s\"",
                 id, r.active);
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_PROFILE_DELETED, fields);
        session_log(s, "deleted profile %s (data=%s)", id,
                    delete_data ? "erased" : "kept");
        playos_profiles_registry_free(&r);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_SET_ACTIVE_PROFILE) == 0) {
        char id[PLAYOS_PROFILE_ID_LEN];
        char fields[256];
        int was_guest;

        if (playos_profiles_json_get_string(raw, "id", id, sizeof(id)) != 0 ||
            !playos_profile_id_valid(id)) {
            send_profile_error(s, fd, "invalid_id");
            return;
        }
        if (s->game_pid > 0) {
            send_profile_error(s, fd, "game_running");
            return;
        }
        if (session_profile_load(s, &r) != 0) {
            send_profile_error(s, fd, "io");
            return;
        }
        was_guest = (strcmp(r.active, "guest") == 0);
        if (strcmp(id, "guest") != 0 && !playos_profiles_find(&r, id)) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "not_found");
            return;
        }
        if (strcmp(id, "guest") == 0) {
            if (playos_profiles_wipe_guest(s->data_dir) != 0 ||
                playos_profiles_ensure_dirs(s->data_dir, "guest") != 0) {
                playos_profiles_registry_free(&r);
                send_profile_error(s, fd, "io");
                return;
            }
        } else {
            if (was_guest)
                (void)playos_profiles_wipe_guest(s->data_dir);
            if (playos_profiles_ensure_dirs(s->data_dir, id) != 0) {
                playos_profiles_registry_free(&r);
                send_profile_error(s, fd, "io");
                return;
            }
        }
        {
            long long now = (long long)time(NULL);
            if (strcmp(r.active, "guest") != 0) {
                struct playos_profile *old_p = playos_profiles_find(&r, r.active);
                if (old_p)
                    old_p->last_active_at = now;
            }
            if (strcmp(id, "guest") != 0) {
                struct playos_profile *new_p = playos_profiles_find(&r, id);
                if (new_p)
                    new_p->last_active_at = now;
            }
        }
        snprintf(r.active, sizeof(r.active), "%s", id);
        if (session_profile_save(s, &r) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(s, fd, "io");
            return;
        }
        snprintf(s->profile_id, sizeof(s->profile_id), "%s", id);
        snprintf(fields, sizeof(fields), "\"active\":\"%s\"", id);
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_ACTIVE_PROFILE_CHANGED,
                            fields);
        session_log(s, "active profile: %s", id);
        playos_profiles_registry_free(&r);
        return;
    }
}

/* ── Control messages ──────────────────────────────────────────── */

void
session_control_handle(struct playos_session *s, int fd, const char *body,
                       size_t len)
{
    struct playos_ipc_message msg;

    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_parse(body, len, &msg) != 0 ||
        msg.type == NULL) {
        send_error(s, fd, "parse_error", "malformed");
        playos_ipc_message_free(&msg);
        return;
    }

    const char *raw = msg.json_raw ? msg.json_raw : "";

    /* QueryStatus */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_QUERY_STATUS) == 0) {
        session_send_status(s, fd);
        playos_ipc_message_free(&msg);
        return;
    }

    /* ShellReady: promote this connection to the persistent listener. */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SHELL_READY) == 0) {
        if (s->shell_listener_fd >= 0 && s->shell_listener_fd != fd)
            close(s->shell_listener_fd);
        s->shell_listener_fd = fd;
        session_log(s, "shell listener registered (fd=%d)", fd);
        playos_ipc_message_free(&msg);
        return;
    }

    /* LaunchGame */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_LAUNCH_GAME) == 0) {
        char game_id[PLAYOS_SESSION_ID_MAX] = {0};
        char manifest[PLAYOS_SESSION_PATH_MAX] = {0};
        char fields[512];
        int rc;

        (void)playos_profiles_json_get_string(raw, "game_id", game_id,
                                              sizeof(game_id));
        (void)playos_profiles_json_get_string(raw, "manifest_path", manifest,
                                              sizeof(manifest));
        if (game_id[0] == '\0') {
            playos_ipc_message_free(&msg);
            return;
        }
        rc = session_launch_game(s, game_id, manifest);
        if (rc == -2) {
            snprintf(fields, sizeof(fields),
                     "\"reason\":\"game already running\",\"game_id\":\"%s\"",
                     game_id);
            session_send_fields(s, fd, PLAYOS_IPC_TYPE_LAUNCH_GAME_ERROR,
                                fields);
        } else if (rc <= 0) {
            snprintf(fields, sizeof(fields),
                     "\"reason\":\"spawn failed\",\"game_id\":\"%s\"",
                     game_id);
            session_send_fields(s, fd, PLAYOS_IPC_TYPE_LAUNCH_GAME_ERROR,
                                fields);
        } else {
            snprintf(fields, sizeof(fields),
                     "\"game_id\":\"%s\",\"pid\":%d,\"launch_token\":\"%s\"",
                     game_id, rc, s->launch_token);
            session_send_fields(s, fd, PLAYOS_IPC_TYPE_LAUNCH_GAME_ACK, fields);
        }
        playos_ipc_message_free(&msg);
        return;
    }

    /* TerminateGame */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_TERMINATE_GAME) == 0) {
        if (s->game_pid <= 0) {
            session_log(s, "TerminateGame: no game running");
            playos_ipc_message_free(&msg);
            return;
        }
        session_terminate_game(s);
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_TERMINATE_GAME_ACK, NULL);
        playos_ipc_message_free(&msg);
        return;
    }

    /* ShowOverlay / HideOverlay → forward to compositor (fire-and-forget). */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SHOW_OVERLAY) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_HIDE_OVERLAY) == 0) {
        (void)session_compositor_send(s, msg.type, NULL);
        playos_ipc_message_free(&msg);
        return;
    }

    /* Profiles */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_LIST_PROFILES) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_CREATE_PROFILE) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_UPDATE_PROFILE) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_DELETE_PROFILE) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_SET_ACTIVE_PROFILE) == 0) {
        handle_profile_message(s, fd, &msg);
        playos_ipc_message_free(&msg);
        return;
    }

    /* Time */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_TIME_STATUS) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_SYNC_CLOCK) == 0) {
        send_time_status(s, fd);
        playos_ipc_message_free(&msg);
        return;
    }
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SET_CLOCK) == 0) {
        send_error(s, fd, "unsupported", "set_clock");
        playos_ipc_message_free(&msg);
        return;
    }

    /* Shutdown / Reboot: stop the session; the host launches nothing else. */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SHUTDOWN) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_REBOOT) == 0) {
        session_log(s, "%s requested; stopping session", msg.type);
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_SHUTDOWN, NULL);
        s->running = 0;
        playos_ipc_message_free(&msg);
        return;
    }

    /* Suspend is fire-and-forget: no reply. */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SUSPEND) == 0) {
        session_log(s, "Suspend requested; unsupported in session");
        playos_ipc_message_free(&msg);
        return;
    }

    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SET_PERF_PROFILE) == 0) {
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_SET_PERF_PROFILE,
                            "\"accepted\":false,\"reason\":\"unsupported\"");
        playos_ipc_message_free(&msg);
        return;
    }
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SET_HARDWARE_POLICY) == 0) {
        session_send_fields(s, fd, PLAYOS_IPC_TYPE_SET_HARDWARE_POLICY,
                            "\"accepted\":false,\"reason\":\"unsupported\"");
        playos_ipc_message_free(&msg);
        return;
    }

    /* Everything else (network, Bluetooth, update, installer, dev, account,
     * rollback, factory reset, ...) is unsupported in a session. */
    session_log(s, "unsupported message: %s", msg.type);
    send_error(s, fd, "unsupported", msg.type);
    playos_ipc_message_free(&msg);
}

/* ── Compositor messages ───────────────────────────────────────── */

void
session_compositor_handle(struct playos_session *s, const char *body,
                          size_t len)
{
    struct playos_ipc_message msg;

    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_parse(body, len, &msg) != 0 ||
        msg.type == NULL) {
        playos_ipc_message_free(&msg);
        return;
    }
    const char *raw = msg.json_raw ? msg.json_raw : "";

    if (strcmp(msg.type, PLAYOS_IPC_TYPE_GAME_SURFACE_READY) == 0) {
        session_log(s, "GameSurfaceReady from compositor");
        if (s->game_pid > 0 && !s->game_surface) {
            char fields[512];
            s->game_surface = 1;
            snprintf(fields, sizeof(fields),
                     "\"game_id\":\"%s\",\"pid\":%d,\"launch_token\":\"%s\"",
                     s->game_id, s->game_pid, s->launch_token);
            session_emit_to_shell(s, PLAYOS_IPC_TYPE_GAME_STARTED, fields);
        }
    } else if (strcmp(msg.type,
                      PLAYOS_IPC_TYPE_COMPOSITOR_STATE_CHANGED) == 0) {
        char state[80] = {0};
        (void)playos_profiles_json_get_string(raw, "state", state,
                                              sizeof(state));
        session_log(s, "CompositorStateChanged state=%s", state);
    } else {
        session_log(s, "compositor message: %s", msg.type);
    }
    playos_ipc_message_free(&msg);
}
