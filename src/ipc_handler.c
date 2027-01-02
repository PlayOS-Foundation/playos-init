/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/ipc_handler.c — IPC server for playos-init
 *
 * Creates /run/playos/control.sock and handles incoming IPC messages:
 *   - QueryStatus  → StatusReport
 *   - Shutdown     → orderly shutdown
 *   - Reboot       → orderly reboot
 *
 * Sprint 1 minimal implementation — game lifecycle added in S1-T6.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <poll.h>
#include <dirent.h>
#include <limits.h>

#include "playos-init/init.h"
#include "playos-init/shutdown.h"
#include "playos-init/supervisor.h"
#include "playos-init/thermal.h"
#include "playos-init/hwpolicy.h"
#include "playos-init/boot_slot.h"
#include "playos-init/update.h"
#include "playos-init/update_client.h"
#include "playos-init/time_sync.h"
#include "playos-init/ipc_handler.h"
#include "playos-init/profile.h"
#include "playos-init/removable.h"

/* ── External dependencies ───────────────────────────────────────── */

/* IPC framing from playos-runtime (bundled source) */
#include "ipc.h"
/* Defined below; used by the PrepareInstall handler. */
static void send_prepare_error(int client_fd, const char *reason);


extern void playos_log_write(struct playos_init_state *s, const char *tag,
                             const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* ── Internal helpers ────────────────────────────────────────────── */

/*
 * Build a simple JSON string on the stack.
 * Sprint 1: hand-rolled for the 3 message types we need.
 * Will be replaced by a proper JSON builder in Sprint 2.
 */
static int build_status_json(char *buf, size_t size,
                             const struct playos_init_state *s)
{
    char removable[512];

    if (playos_removable_status_json(removable, sizeof(removable)) < 0) {
        snprintf(removable, sizeof(removable),
                 "{\"state\":\"empty\",\"device\":null,\"fs\":null,"
                 "\"label\":null,\"mount_path\":null,"
                 "\"total_bytes\":0,\"free_bytes\":0}");
    }

    return snprintf(buf, size,
        "{\"v\":%d,\"type\":\"%s\","
        "\"uptime\":%ld,"
        "\"compositor_pid\":%d,"
        "\"game_pid\":%d,"
        "\"game_id\":\"%s\","
        "\"profile_id\":\"%s\","
        "\"device_profile\":\"%s\","
        "\"device_profile_schema\":%d,"
        "\"device_profile_hash\":\"%s\","
        "\"boot_stage\":%d,"
        "\"recovery\":%d,"
        "\"removable\":%s}",
        PLAYOS_IPC_PROTOCOL_VERSION,
        PLAYOS_IPC_TYPE_STATUS_REPORT,
        (long)(time(NULL) - s->boot_time),
        s->compositor_pid,
        s->game_pid,
        s->game_id ? s->game_id : "",
        s->profile_id[0] ? s->profile_id : "default",
        s->device_profile_id[0] ? s->device_profile_id : "generic",
        s->device_profile_schema,
        s->device_profile_hash,
        (int)s->boot_stage,
        s->recovery_mode,
        removable);
}

/*
 * Parse a top-level JSON boolean field of the form "field":true.
 * Returns 0 and stores the value in *out on success, or -1 if the
 * field is absent/malformed. The caller treats -1 as false (defensive).
 */
static int json_get_bool(const char *json, const char *field, int *out)
{
    if (!json || !field || !out)
        return -1;

    char key[64];
    int n = snprintf(key, sizeof(key), "\"%s\"", field);
    if (n < 0 || (size_t)n >= sizeof(key))
        return -1;

    const char *p = strstr(json, key);
    if (!p)
        return -1;

    p = strchr(p, ':');
    if (!p)
        return -1;
    p++;

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;

    if (strncmp(p, "true", 4) == 0) {
        *out = 1;
        return 0;
    }
    if (strncmp(p, "false", 5) == 0) {
        *out = 0;
        return 0;
    }

    return -1;
}

/*
 * Minimal JSON string extractor for a flat object: return the value of
 * "key" (e.g. "state":"GAME_FOREGROUND"). Returns length, or -1 if the
 * key is absent/unparseable. Sufficient for the compositor's flat
 * CompositorStateChanged payload.
 */
static int json_string_field(const char *json, const char *key, char *out,
                             size_t outsz)
{
    if (!json || !key || !out || outsz == 0)
        return -1;

    char needle[64];
    int n = snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (n < 0 || (size_t)n >= sizeof(needle))
        return -1;

    const char *p = strstr(json, needle);
    if (!p)
        return -1;
    p += strlen(needle);

    p = strchr(p, ':');
    if (!p)
        return -1;
    p = strchr(p, '"');
    if (!p)
        return -1;
    p++;

    const char *end = strchr(p, '"');
    if (!end)
        return -1;

    size_t len = (size_t)(end - p);
    if (len >= outsz)
        len = outsz - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return (int)len;
}

/*
 * Recursively delete a directory tree and recreate the top-level
 * directory. Skips "." and "..". Returns 0 on success, -1 on error.
 */
static int rmtree(const char *path)
{
    DIR *dir = opendir(path);
    if (!dir)
        return -1;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;

        char child[PATH_MAX];
        int n = snprintf(child, sizeof(child), "%s/%s", path, ent->d_name);
        if (n < 0 || (size_t)n >= sizeof(child)) {
            closedir(dir);
            return -1;
        }

        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (rmtree(child) != 0) {
                closedir(dir);
                return -1;
            }
        } else {
            if (unlink(child) != 0 && errno != ENOENT) {
                closedir(dir);
                return -1;
            }
        }
    }
    closedir(dir);

    if (rmdir(path) != 0 && errno != ENOENT)
        return -1;

    if (mkdir(path, 0755) != 0 && errno != EEXIST)
        return -1;

    return 0;
}

/* Send a minimal framed ack with the given message type (S13.7 helper). */
static void
send_simple_ack(int client_fd, const char *type)
{
    char ack_json[160];
    int ack_len = snprintf(ack_json, sizeof(ack_json),
        "{\"v\":%d,\"type\":\"%s\"}",
        PLAYOS_IPC_PROTOCOL_VERSION, type);
    struct playos_ipc_frame *ack_frame = malloc(sizeof(*ack_frame) + (size_t)ack_len);
    if (!ack_frame)
        return;
    ack_frame->magic = PLAYOS_IPC_MAGIC;
    ack_frame->length = (uint32_t)ack_len;
    memcpy(ack_frame->body, ack_json, (size_t)ack_len);
    (void)!write(client_fd, ack_frame, sizeof(*ack_frame) + (size_t)ack_len);
    free(ack_frame);
}

/*
 * Networking (Sprint 16, T5): network requests ride the one control plane.
 * The shell asks init; init relays the message verbatim to the trusted
 * playos-net bridge and passes the bridge's reply straight back. The shell
 * never opens the bridge socket, and a game can reach neither one.
 */
#define PLAYOS_NET_BRIDGE_SOCK  "/run/playos/net/bridge.sock"
#define PLAYOS_BT_BRIDGE_SOCK   "/run/playos/bt/bridge.sock"

static void relay_bridge_request(struct playos_init_state *s, int client_fd,
                                 const struct playos_ipc_message *msg,
                                 const char *sock_path, const char *tag)
{
    static char buf[sizeof(struct playos_ipc_frame) + PLAYOS_IPC_MAX_BODY];

    int fd = playos_ipc_client_connect(sock_path);
    if (fd < 0) {
        /* The bridge may still be starting — tell the caller rather than
         * silently dropping the request. */
        playos_log_write(s, tag, "bridge unreachable (%s): %s",
                         sock_path, strerror(errno));

        struct playos_ipc_message err;
        if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, "Error",
                                         "\"error\":\"no_bridge\"", &err) == 0) {
            playos_ipc_frame_write(client_fd, &err);
            playos_ipc_message_free(&err);
        }
        return;
    }

    if (playos_ipc_frame_write(fd, msg) != 0) {
        playos_log_write(s, tag, "relay write to bridge failed");
        close(fd);
        return;
    }

    int n = playos_ipc_frame_read(fd, (struct playos_ipc_frame *)buf,
                                  sizeof(buf));
    close(fd);

    if (n <= 0) {
        playos_log_write(s, tag, "no reply from the bridge");
        return;
    }

    /* Pass the reply through untouched — init does not interpret it. */
    if (write(client_fd, buf, (size_t)n) != n)
        playos_log_write(s, tag, "relay reply write failed");
}

static void relay_network_request(struct playos_init_state *s, int client_fd,
                                  const struct playos_ipc_message *msg)
{
    relay_bridge_request(s, client_fd, msg, PLAYOS_NET_BRIDGE_SOCK, "net");
}

/* S99: Bluetooth requests follow the same relay pattern as Wi-Fi (ADR-0025). */
static void relay_bluetooth_request(struct playos_init_state *s, int client_fd,
                                    const struct playos_ipc_message *msg)
{
    relay_bridge_request(s, client_fd, msg, PLAYOS_BT_BRIDGE_SOCK, "bt");
}


static int json_ll_field(const char *json, const char *key, long long *out);
static void send_raw_json(int client_fd, const char *json, size_t len);

/* ── Developer companion IPC (Sprint 114, dev images only) ─────────── */

static const char *dev_bool(int v)
{
    return v ? "true" : "false";
}

static void send_dev_reply(int client_fd, const char *type, int accepted,
                           const char *reason)
{
    char json[256];
    int len;

    if (accepted)
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"accepted\":true}",
                       PLAYOS_IPC_PROTOCOL_VERSION, type);
    else
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"accepted\":false,"
                       "\"reason\":\"%s\"}",
                       PLAYOS_IPC_PROTOCOL_VERSION, type,
                       reason ? reason : "failed");
    if (len > 0 && (size_t)len < sizeof(json))
        send_raw_json(client_fd, json, (size_t)len);
}

static void handle_dev_status(struct playos_init_state *s, int client_fd)
{
    int ssh_sup = playos_supervisor_dev_supported(PLAYOS_DEV_SERVICE_SSH);
    int devd_sup = playos_supervisor_dev_supported(PLAYOS_DEV_SERVICE_DEVD);
    int supported = ssh_sup || devd_sup;
    char json[512];
    int len = snprintf(json, sizeof(json),
        "{\"v\":%d,\"type\":\"%s\",\"supported\":%s,\"dev_image\":%s,"
        "\"ssh_supported\":%s,\"ssh_enabled\":%s,\"ssh_running\":%s,"
        "\"devd_supported\":%s,\"devd_enabled\":%s,\"devd_running\":%s}",
        PLAYOS_IPC_PROTOCOL_VERSION, PLAYOS_IPC_TYPE_DEV_STATUS_REPORT,
        dev_bool(supported), dev_bool(supported),
        dev_bool(ssh_sup),
        dev_bool(playos_supervisor_dev_enabled(PLAYOS_DEV_SERVICE_SSH)),
        dev_bool(playos_supervisor_dev_running(s, PLAYOS_DEV_SERVICE_SSH)),
        dev_bool(devd_sup),
        dev_bool(playos_supervisor_dev_enabled(PLAYOS_DEV_SERVICE_DEVD)),
        dev_bool(playos_supervisor_dev_running(s, PLAYOS_DEV_SERVICE_DEVD)));
    if (len > 0 && (size_t)len < sizeof(json))
        send_raw_json(client_fd, json, (size_t)len);
}

static void handle_dev_command(struct playos_init_state *s, int client_fd,
                               const char *type, const char *json_raw)
{
    const char *reason = "failed";
    int accepted = 0;

    if (strcmp(type, PLAYOS_IPC_TYPE_DEV_SET_SSH) == 0 ||
        strcmp(type, PLAYOS_IPC_TYPE_DEV_SET_DEVD) == 0) {
        int service = strcmp(type, PLAYOS_IPC_TYPE_DEV_SET_SSH) == 0
                      ? PLAYOS_DEV_SERVICE_SSH : PLAYOS_DEV_SERVICE_DEVD;
        int enabled = 0;

        if (json_get_bool(json_raw, "enabled", &enabled) != 0) {
            reason = "invalid";
        } else if (playos_supervisor_dev_set_enabled(s, service, enabled) == 0) {
            accepted = 1;
        } else {
            reason = "unsupported";
        }
        playos_log_write(s, "dev", "%s enabled=%d -> %s", type, enabled,
                         accepted ? "accepted" : reason);
    } else if (strcmp(type, PLAYOS_IPC_TYPE_DEV_RESTART_SSH) == 0 ||
               strcmp(type, PLAYOS_IPC_TYPE_DEV_RESTART_DEVD) == 0) {
        int service = strcmp(type, PLAYOS_IPC_TYPE_DEV_RESTART_SSH) == 0
                      ? PLAYOS_DEV_SERVICE_SSH : PLAYOS_DEV_SERVICE_DEVD;
        int rc = playos_supervisor_dev_restart(s, service);

        if (rc == 0) {
            accepted = 1;
        } else if (rc == -2) {
            reason = service == PLAYOS_DEV_SERVICE_SSH
                     ? "ssh_disabled" : "devd_disabled";
        } else {
            reason = "unsupported";
        }
        playos_log_write(s, "dev", "%s -> %s", type,
                         accepted ? "accepted" : reason);
    } else {
        reason = "invalid";
    }

    send_dev_reply(client_fd, type, accepted, reason);
}


/* ── SetHardwarePolicy (Sprint 98) ──────────────────────────────────────
 * Exactly one field per request: battery_limit (number 60/80/100),
 * tdp_preset (string auto|low|balanced|performance) or panel_overdrive
 * (number 0/1). Validation and sysfs writes happen in hwpolicy.c. */
static int
json_has_key(const char *json, const char *key)
{
    char pattern[64];

    if (!json || !key)
        return 0;
    if (snprintf(pattern, sizeof(pattern), "\"%s\"", key) >=
        (int)sizeof(pattern))
        return 0;
    return strstr(json, pattern) != NULL;
}

static void
send_hwpolicy_reply(int client_fd, int accepted, const char *reason)
{
    char json[192];
    int len;

    if (accepted)
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"accepted\":true}",
                       PLAYOS_IPC_PROTOCOL_VERSION,
                       PLAYOS_IPC_TYPE_SET_HARDWARE_POLICY);
    else
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"accepted\":false,"
                       "\"reason\":\"%s\"}",
                       PLAYOS_IPC_PROTOCOL_VERSION,
                       PLAYOS_IPC_TYPE_SET_HARDWARE_POLICY,
                       reason ? reason : "error");
    if (len > 0 && (size_t)len < sizeof(json))
        send_raw_json(client_fd, json, (size_t)len);
}

static void
send_eject_removable_reply(int client_fd, int accepted, const char *reason)
{
    char json[192];
    int len;

    if (accepted)
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"accepted\":true}",
                       PLAYOS_IPC_PROTOCOL_VERSION,
                       PLAYOS_IPC_TYPE_EJECT_REMOVABLE);
    else
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"accepted\":false,"
                       "\"reason\":\"%s\"}",
                       PLAYOS_IPC_PROTOCOL_VERSION,
                       PLAYOS_IPC_TYPE_EJECT_REMOVABLE,
                       reason ? reason : "failed");
    if (len > 0 && (size_t)len < sizeof(json))
        send_raw_json(client_fd, json, (size_t)len);
}

/* Sprint 140: unmount the removable card and latch until it is removed. */
static void
handle_eject_removable(struct playos_init_state *s, int client_fd)
{
    char reason[32] = {0};

    if (playos_removable_eject(s, reason, sizeof(reason)) == 0) {
        send_eject_removable_reply(client_fd, 1, NULL);
    } else {
        if (!reason[0])
            snprintf(reason, sizeof(reason), "failed");
        playos_log_write(s, "storage", "EjectRemovable rejected (%s)",
                         reason);
        send_eject_removable_reply(client_fd, 0, reason);
    }
}

static void
handle_set_hardware_policy(struct playos_init_state *s, int client_fd,
                           const char *json)
{
    int has_bat = json_has_key(json, "battery_limit");
    int has_tdp = json_has_key(json, "tdp_preset");
    int has_ovr = json_has_key(json, "panel_overdrive");
    char reason[32] = {0};
    char val[64] = "?";
    const char *field = "?";
    int rc = -1;

    if (has_bat + has_tdp + has_ovr != 1) {
        snprintf(reason, sizeof(reason), "invalid");
    } else if (has_bat) {
        long long v = 0;

        field = "battery_limit";
        if (json_ll_field(json, "battery_limit", &v) != 0 ||
            playos_hwpolicy_parse_battery((long)v, NULL) != 0) {
            snprintf(reason, sizeof(reason), "invalid");
        } else {
            snprintf(val, sizeof(val), "%lld", v);
            rc = playos_hwpolicy_apply_battery("/sys", (long)v,
                                               reason, sizeof(reason));
        }
    } else if (has_tdp) {
        field = "tdp_preset";
        if (json_string_field(json, "tdp_preset", val, sizeof(val)) < 0 ||
            !playos_hwpolicy_preset_valid(val)) {
            snprintf(reason, sizeof(reason), "invalid");
        } else if (strcmp(val, "performance") == 0 &&
                   s->thermal_state >= PLAYOS_THERMAL_STATE_HOT) {
            snprintf(reason, sizeof(reason), "thermal_denied");
        } else {
            rc = playos_hwpolicy_apply_tdp("/sys", val,
                                           reason, sizeof(reason));
        }
    } else if (has_ovr) {
        long long v = 0;

        field = "panel_overdrive";
        if (json_ll_field(json, "panel_overdrive", &v) != 0 ||
            playos_hwpolicy_parse_overdrive((long)v, NULL) != 0) {
            snprintf(reason, sizeof(reason), "invalid");
        } else {
            snprintf(val, sizeof(val), "%lld", v);
            rc = playos_hwpolicy_apply_overdrive("/sys", (long)v,
                                                 reason, sizeof(reason));
        }
    }

    if (rc == 0) {
        playos_log_write(s, "hwpolicy", "SetHardwarePolicy %s=%s accepted",
                         field, val);
        send_hwpolicy_reply(client_fd, 1, NULL);
    } else {
        if (!reason[0])
            snprintf(reason, sizeof(reason), "error");
        playos_log_write(s, "hwpolicy", "SetHardwarePolicy %s=%s rejected (%s)",
                         field, val, reason);
        send_hwpolicy_reply(client_fd, 0, reason);
    }
}

/*
 * Handle an incoming IPC message from a client.
 * Returns 0 to keep the connection open, -1 to close it.
 */
/* Sprint 47: pull an integer field out of the raw JSON body. The IPC parser
 * only extracts "v" and "type", and these bodies are three fields long — the
 * same approach the installer target uses. */
static int
json_ll_field(const char *json, const char *key, long long *out)
{
    char pattern[64];
    const char *p;
    char *end = NULL;
    long long v;

    if (json == NULL || key == NULL || out == NULL)
        return -1;
    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = strstr(json, pattern);
    if (p == NULL)
        return -1;
    p = strchr(p + strlen(pattern), ':');
    if (p == NULL)
        return -1;
    p++;
    while (*p == ' ' || *p == '\t')
        p++;
    errno = 0;
    v = strtoll(p, &end, 10);
    if (errno != 0 || end == p)
        return -1;
    *out = v;
    return 0;
}

static void
send_time_status(struct playos_init_state *s, int client_fd)
{
    char fields[384];
    struct playos_ipc_message reply;

    if (playos_time_status_fields(s, fields, sizeof(fields)) < 0)
        return;

    memset(&reply, 0, sizeof(reply));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION,
                                     PLAYOS_IPC_TYPE_TIME_STATUS_RESULT,
                                     fields, &reply) != 0)
        return;
    (void)playos_ipc_frame_write(client_fd, &reply);
    playos_ipc_message_free(&reply);
}

#define PLAYOS_PROFILE_ROOT        "/data"
#define PLAYOS_PROFILE_REGISTRY    "/data/config/profiles.json"

static void
send_raw_json(int client_fd, const char *json, size_t len)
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
    (void)!write(client_fd, frame, sizeof(*frame) + len);
    free(frame);
}

static void
send_profile_error(int client_fd, const char *reason)
{
    char json[192];
    int len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"reason\":\"%s\"}",
                       PLAYOS_IPC_PROTOCOL_VERSION,
                       PLAYOS_IPC_TYPE_PROFILE_ERROR,
                       reason ? reason : "io");
    if (len > 0 && (size_t)len < sizeof(json))
        send_raw_json(client_fd, json, (size_t)len);
}

static int
profile_registry_load(struct playos_init_state *s,
                      struct playos_profile_registry *r)
{
    if (playos_profiles_load(r, PLAYOS_PROFILE_REGISTRY) == 0) {
        (void)playos_profiles_resolve_active(r);
        return 0;
    }
    if (playos_profiles_registry_default(r, (long long)time(NULL)) != 0)
        return -1;
    playos_log_write(s, "profile",
                     "registry missing/corrupt — synthesized default");
    if (playos_profiles_save(r, PLAYOS_PROFILE_REGISTRY) != 0)
        return -1;
    return 0;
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
handle_profile_message(struct playos_init_state *s, int client_fd,
                       const struct playos_ipc_message *msg)
{
    struct playos_profile_registry r;

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_LIST_PROFILES) == 0) {
        char *buf = malloc(PLAYOS_IPC_MAX_BODY + 1);
        int len;

        if (!buf) {
            send_profile_error(client_fd, "io");
            return;
        }
        if (profile_registry_load(s, &r) != 0) {
            free(buf);
            send_profile_error(client_fd, "io");
            return;
        }
        len = playos_profiles_format_list(&r, buf, PLAYOS_IPC_MAX_BODY);
        if (len < 0)
            send_profile_error(client_fd, "io");
        else
            send_raw_json(client_fd, buf, (size_t)len);
        playos_profiles_registry_free(&r);
        free(buf);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_CREATE_PROFILE) == 0) {
        char name[PLAYOS_PROFILE_NAME_LEN];
        char color[PLAYOS_PROFILE_COLOR_LEN];
        char id[PLAYOS_PROFILE_ID_LEN];
        char pbuf[512], reply[700];
        struct playos_profile *p;
        int idnum, rlen;

        if (profile_get_name(msg->json_raw, name, sizeof(name)) != 0 ||
            playos_profiles_json_get_string(msg->json_raw, "color", color,
                                            sizeof(color)) != 0 ||
            !playos_profile_color_valid(color)) {
            send_profile_error(client_fd,
                               profile_get_name(msg->json_raw, name,
                                                sizeof(name)) != 0
                                   ? "invalid_name" : "invalid_color");
            return;
        }
        if (profile_registry_load(s, &r) != 0) {
            send_profile_error(client_fd, "io");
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
            send_profile_error(client_fd, "io");
            return;
        }
        snprintf(p->id, sizeof(p->id), "%s", id);
        snprintf(p->name, sizeof(p->name), "%s", name);
        snprintf(p->color, sizeof(p->color), "%s", color);
        p->created_at = (long long)time(NULL);
        p->last_active_at = 0;
        p->linked_account_id[0] = '\0';
        if (playos_profiles_save(&r, PLAYOS_PROFILE_REGISTRY) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "io");
            return;
        }
        if (playos_profiles_format_profile(p, pbuf, sizeof(pbuf)) < 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "io");
            return;
        }
        rlen = snprintf(reply, sizeof(reply),
                        "{\"v\":%d,\"type\":\"%s\",\"profile\":%s}",
                        PLAYOS_IPC_PROTOCOL_VERSION,
                        PLAYOS_IPC_TYPE_PROFILE_CREATED, pbuf);
        if (rlen > 0 && (size_t)rlen < sizeof(reply))
            send_raw_json(client_fd, reply, (size_t)rlen);
        else
            send_profile_error(client_fd, "io");
        playos_profiles_registry_free(&r);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_UPDATE_PROFILE) == 0) {
        char id[PLAYOS_PROFILE_ID_LEN];
        char name[PLAYOS_PROFILE_NAME_LEN];
        char color[PLAYOS_PROFILE_COLOR_LEN];
        char pbuf[512], reply[700];
        struct playos_profile *p;
        int rlen;

        if (playos_profiles_json_get_string(msg->json_raw, "id", id,
                                            sizeof(id)) != 0 ||
            !playos_profile_id_valid(id)) {
            send_profile_error(client_fd, "invalid_id");
            return;
        }
        if (strcmp(id, "guest") == 0) {
            send_profile_error(client_fd, "reserved_id");
            return;
        }
        if (profile_get_name(msg->json_raw, name, sizeof(name)) != 0) {
            send_profile_error(client_fd, "invalid_name");
            return;
        }
        if (playos_profiles_json_get_string(msg->json_raw, "color", color,
                                            sizeof(color)) != 0 ||
            !playos_profile_color_valid(color)) {
            send_profile_error(client_fd, "invalid_color");
            return;
        }
        if (profile_registry_load(s, &r) != 0) {
            send_profile_error(client_fd, "io");
            return;
        }
        p = playos_profiles_find(&r, id);
        if (!p) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "not_found");
            return;
        }
        snprintf(p->name, sizeof(p->name), "%s", name);
        snprintf(p->color, sizeof(p->color), "%s", color);
        if (playos_profiles_save(&r, PLAYOS_PROFILE_REGISTRY) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "io");
            return;
        }
        if (playos_profiles_format_profile(p, pbuf, sizeof(pbuf)) < 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "io");
            return;
        }
        rlen = snprintf(reply, sizeof(reply),
                        "{\"v\":%d,\"type\":\"%s\",\"profile\":%s}",
                        PLAYOS_IPC_PROTOCOL_VERSION,
                        PLAYOS_IPC_TYPE_PROFILE_UPDATED, pbuf);
        if (rlen > 0 && (size_t)rlen < sizeof(reply))
            send_raw_json(client_fd, reply, (size_t)rlen);
        else
            send_profile_error(client_fd, "io");
        playos_profiles_registry_free(&r);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_DELETE_PROFILE) == 0) {
        char id[PLAYOS_PROFILE_ID_LEN];
        int delete_data = 0;
        char reply[700];
        int rlen;

        if (playos_profiles_json_get_string(msg->json_raw, "id", id,
                                            sizeof(id)) != 0 ||
            !playos_profile_id_valid(id)) {
            send_profile_error(client_fd, "invalid_id");
            return;
        }
        if (strcmp(id, "guest") == 0) {
            send_profile_error(client_fd, "reserved_id");
            return;
        }
        if (s->game_pid != 0) {
            send_profile_error(client_fd, "game_running");
            return;
        }
        (void)json_get_bool(msg->json_raw, "delete_data", &delete_data);

        if (profile_registry_load(s, &r) != 0) {
            send_profile_error(client_fd, "io");
            return;
        }
        if (!playos_profiles_find(&r, id)) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "not_found");
            return;
        }
        {
            /* Sprint 25: deleting a profile always removes its sealed
             * account credentials, even when saves/cache are kept. */
            char auth_path[256];
            snprintf(auth_path, sizeof(auth_path), "/data/profiles/%s/auth", id);
            (void)rmtree(auth_path);
        }
        if (delete_data &&
            playos_profiles_delete_dir(PLAYOS_PROFILE_ROOT, id) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "io");
            return;
        }
        if (!delete_data)
            playos_log_write(s, "profile",
                             "user %s removed; data kept for recovery", id);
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
        if (playos_profiles_save(&r, PLAYOS_PROFILE_REGISTRY) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "io");
            return;
        }
        snprintf(s->profile_id, sizeof(s->profile_id), "%s", r.active);
        rlen = snprintf(reply, sizeof(reply),
                        "{\"v\":%d,\"type\":\"%s\",\"id\":\"%s\","
                        "\"active\":\"%s\"}",
                        PLAYOS_IPC_PROTOCOL_VERSION,
                        PLAYOS_IPC_TYPE_PROFILE_DELETED, id, r.active);
        if (rlen > 0 && (size_t)rlen < sizeof(reply))
            send_raw_json(client_fd, reply, (size_t)rlen);
        else
            send_profile_error(client_fd, "io");
        playos_log_write(s, "profile", "deleted user %s (data=%s)", id,
                         delete_data ? "erased" : "kept");
        playos_profiles_registry_free(&r);
        return;
    }

    if (strcmp(msg->type, PLAYOS_IPC_TYPE_SET_ACTIVE_PROFILE) == 0) {
        char id[PLAYOS_PROFILE_ID_LEN];
        char reply[256];
        int was_guest;
        int rlen;

        if (playos_profiles_json_get_string(msg->json_raw, "id", id,
                                            sizeof(id)) != 0 ||
            !playos_profile_id_valid(id)) {
            send_profile_error(client_fd, "invalid_id");
            return;
        }
        if (s->game_pid != 0) {
            send_profile_error(client_fd, "game_running");
            return;
        }
        if (profile_registry_load(s, &r) != 0) {
            send_profile_error(client_fd, "io");
            return;
        }
        was_guest = (strcmp(r.active, "guest") == 0);
        if (strcmp(id, "guest") != 0 && !playos_profiles_find(&r, id)) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "not_found");
            return;
        }
        if (strcmp(id, "guest") == 0) {
            if (playos_profiles_wipe_guest(PLAYOS_PROFILE_ROOT) != 0 ||
                playos_profiles_ensure_dirs(PLAYOS_PROFILE_ROOT, "guest") != 0) {
                playos_profiles_registry_free(&r);
                send_profile_error(client_fd, "io");
                return;
            }
        } else {
            if (was_guest) {
                if (playos_profiles_wipe_guest(PLAYOS_PROFILE_ROOT) != 0)
                    playos_log_write(s, "profile",
                                     "WARN: guest wipe failed on leave");
            }
            if (playos_profiles_ensure_dirs(PLAYOS_PROFILE_ROOT, id) != 0) {
                playos_profiles_registry_free(&r);
                send_profile_error(client_fd, "io");
                return;
            }
        }
        {
            long long now = (long long)time(NULL);
            struct playos_profile *old_p;
            if (strcmp(r.active, "guest") != 0) {
                old_p = playos_profiles_find(&r, r.active);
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
        if (playos_profiles_save(&r, PLAYOS_PROFILE_REGISTRY) != 0) {
            playos_profiles_registry_free(&r);
            send_profile_error(client_fd, "io");
            return;
        }
        snprintf(s->profile_id, sizeof(s->profile_id), "%s", id);
        rlen = snprintf(reply, sizeof(reply),
                        "{\"v\":%d,\"type\":\"%s\",\"active\":\"%s\"}",
                        PLAYOS_IPC_PROTOCOL_VERSION,
                        PLAYOS_IPC_TYPE_ACTIVE_PROFILE_CHANGED, id);
        if (rlen > 0 && (size_t)rlen < sizeof(reply))
            send_raw_json(client_fd, reply, (size_t)rlen);
        else
            send_profile_error(client_fd, "io");
        playos_log_write(s, "profile", "active profile: %s", id);
        playos_profiles_registry_free(&r);
        return;
    }
}

static int
account_id_valid(const char *id)
{
    size_t n = id ? strlen(id) : 0;
    if (n == 0 || n > 64) return 0;
    for (size_t i = 0; i < n; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static void
send_account_link_reply(struct playos_init_state *s, int client_fd,
                        int ok, const char *error)
{
    char json[256];
    int len;
    if (ok) {
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"ok\":true}",
                       PLAYOS_IPC_PROTOCOL_VERSION,
                       PLAYOS_IPC_TYPE_ACCOUNT_LINK_CHANGED);
    } else {
        len = snprintf(json, sizeof(json),
                       "{\"v\":%d,\"type\":\"%s\",\"ok\":false,\"error\":\"%s\"}",
                       PLAYOS_IPC_PROTOCOL_VERSION,
                       PLAYOS_IPC_TYPE_ACCOUNT_LINK_CHANGED,
                       error ? error : "io");
    }
    if (len > 0 && (size_t)len < sizeof(json))
        send_raw_json(client_fd, json, (size_t)len);
    (void)s;
}

static void
handle_account_link_changed(struct playos_init_state *s, int client_fd,
                            const struct playos_ipc_message *msg)
{
    char profile_id[128] = {0}, account_id[128] = {0};
    struct playos_profile_registry r;

    if (playos_profiles_json_get_string(msg->json_raw, "profile_id",
                                        profile_id, sizeof(profile_id)) != 0 ||
        !playos_profile_id_valid(profile_id)) {
        send_account_link_reply(s, client_fd, 0, "bad_profile");
        return;
    }
    if (playos_profiles_json_get_string(msg->json_raw, "account_id",
                                        account_id, sizeof(account_id)) != 0) {
        account_id[0] = '\0';
    }
    if (account_id[0] && !account_id_valid(account_id)) {
        send_account_link_reply(s, client_fd, 0, "bad_account");
        return;
    }
    if (profile_registry_load(s, &r) != 0) {
        send_account_link_reply(s, client_fd, 0, "io");
        return;
    }
    struct playos_profile *p = playos_profiles_find(&r, profile_id);
    if (!p) {
        playos_profiles_registry_free(&r);
        send_account_link_reply(s, client_fd, 0, "bad_profile");
        return;
    }
    snprintf(p->linked_account_id, sizeof(p->linked_account_id), "%s",
             account_id);
    if (playos_profiles_save(&r, PLAYOS_PROFILE_REGISTRY) != 0) {
        playos_profiles_registry_free(&r);
        send_account_link_reply(s, client_fd, 0, "io");
        return;
    }
    playos_profiles_registry_free(&r);
    playos_log_write(s, "account", "profile %s linked_account_id=%s",
                     profile_id, account_id[0] ? "set" : "cleared");
    send_account_link_reply(s, client_fd, 1, NULL);
}

static int handle_message(struct playos_init_state *s, int client_fd,
                          const char *raw_body, size_t body_len)
{
    struct playos_ipc_message msg;
    memset(&msg, 0, sizeof(msg));

    if (playos_ipc_message_parse(raw_body, body_len, &msg) != 0) {
        playos_log_write(s, "ipc", "parse error from client fd=%d", client_fd);
        struct playos_ipc_message err;
        memset(&err, 0, sizeof(err));
        /* Use a static error message */
        char err_json[256];
        int err_len = snprintf(err_json, sizeof(err_json),
            "{\"v\":%d,\"type\":\"%s\",\"reason\":\"parse error\"}",
            PLAYOS_IPC_PROTOCOL_VERSION, PLAYOS_IPC_TYPE_PROTOCOL_ERROR);
        /* Write raw framed message as single SOCK_SEQPACKET datagram */
        struct playos_ipc_frame *err_frame = malloc(sizeof(*err_frame) + (size_t)err_len);
        if (err_frame) {
            err_frame->magic = PLAYOS_IPC_MAGIC;
            err_frame->length = (uint32_t)err_len;
            memcpy(err_frame->body, err_json, (size_t)err_len);
            (void)!write(client_fd, err_frame, sizeof(*err_frame) + (size_t)err_len);
            free(err_frame);
        }
        return -1;
    }

    playos_log_write(s, "ipc", "received type=%s from fd=%d",
                     msg.type ? msg.type : "(null)", client_fd);

    if (msg.type == NULL) {
        playos_ipc_message_free(&msg);
        return -1;
    }

    /* ── Networking (Sprint 16, T5) ──────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SCAN_NETWORKS) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_CONNECT_NETWORK) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_DISCONNECT_NETWORK) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_NETWORK_STATUS) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_FORGET_NETWORK) == 0) {
        relay_network_request(s, client_fd, &msg);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Bluetooth (Sprint 99, ADR-0025) ─────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_BT_STATUS) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_BT_SET_POWERED) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_BT_START_DISCOVERY) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_BT_STOP_DISCOVERY) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_BT_PAIR) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_BT_CONNECT) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_BT_DISCONNECT) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_BT_FORGET) == 0) {
        relay_bluetooth_request(s, client_fd, &msg);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Local user profiles (Sprint 21) ─────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_LIST_PROFILES) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_CREATE_PROFILE) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_UPDATE_PROFILE) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_DELETE_PROFILE) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_SET_ACTIVE_PROFILE) == 0) {
        handle_profile_message(s, client_fd, &msg);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── PlayOSUniverse account link (Sprint 25) ─────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_ACCOUNT_LINK_CHANGED) == 0) {
        handle_account_link_changed(s, client_fd, &msg);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── QueryStatus ─────────────────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_QUERY_STATUS) == 0) {
        char status_json[2048];
        int status_len = build_status_json(status_json, sizeof(status_json), s);

        if (status_len < 0 || (size_t)status_len >= sizeof(status_json)) {
            playos_ipc_message_free(&msg);
            return -1;
        }

        struct playos_ipc_frame *frame;
        size_t frame_size = sizeof(*frame) + (size_t)status_len;
        frame = malloc(frame_size);
        if (!frame) {
            playos_ipc_message_free(&msg);
            return -1;
        }

        frame->magic = PLAYOS_IPC_MAGIC;
        frame->length = (uint32_t)status_len;
        memcpy(frame->body, status_json, (size_t)status_len);

        ssize_t wrote = write(client_fd, frame, frame_size);
        free(frame);

        playos_ipc_message_free(&msg);
        return (wrote == (ssize_t)frame_size) ? 0 : -1;
    }

    /* ── Shutdown ────────────────────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SHUTDOWN) == 0) {
        playos_log_write(s, "ipc", "shutdown requested via IPC");
        playos_ipc_message_free(&msg);
        /* Orderly power-off (never returns). */
        playos_shutdown(s, 0);
        return 0;
    }

    /* ── Reboot ──────────────────────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_REBOOT) == 0) {
        playos_log_write(s, "ipc", "reboot requested via IPC");

        /* Send acknowledgment */
        char ack_json[128];
        int ack_len = snprintf(ack_json, sizeof(ack_json),
            "{\"v\":%d,\"type\":\"%s\"}",
            PLAYOS_IPC_PROTOCOL_VERSION, PLAYOS_IPC_TYPE_SHUTDOWN);
        struct playos_ipc_frame *ack_frame = malloc(sizeof(*ack_frame) + (size_t)ack_len);
        if (ack_frame) {
            ack_frame->magic = PLAYOS_IPC_MAGIC;
            ack_frame->length = (uint32_t)ack_len;
            memcpy(ack_frame->body, ack_json, (size_t)ack_len);
            (void)!write(client_fd, ack_frame, sizeof(*ack_frame) + (size_t)ack_len);
            free(ack_frame);
        }

        playos_ipc_message_free(&msg);

        /* Orderly reboot (never returns). */
        playos_shutdown(s, 1);
        return -1;
    }

    /* ── PrepareInstall (Sprint 14.5-T2) ─────────────────────────────────
     * Validate the target and release its mounts *before* the shell commits to
     * a progress screen, so a doomed install fails while the user is still on
     * the picker. The engine releases mounts again in step 0 - this is the early
     * answer the shell needs, not a replacement. */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_PREPARE_INSTALL) == 0) {
        char target[64] = {0};
        {
            const char *p = strstr(msg.json_raw, "\"target_disk\"");
            if (p)
                p = strchr(p, ':');
            if (p)
                p = strchr(p, '"');
            if (p) {
                const char *end = strchr(p + 1, '"');
                if (end && (size_t)(end - (p + 1)) < sizeof(target))
                    memcpy(target, p + 1, (size_t)(end - (p + 1)));
            }
        }

        char dev[96];
        if (target[0] == '/')
            snprintf(dev, sizeof(dev), "%s", target);
        else
            snprintf(dev, sizeof(dev), "/dev/%s", target);

        playos_log_write(s, "ipc", "PrepareInstall requested for %s", dev);

        if (!target[0] || access(dev, F_OK) != 0) {
            playos_log_write(s, "ipc",
                             "PrepareInstall rejected: %s is not present", dev);
            send_prepare_error(client_fd, "target is not present");
        } else if (playos_mount_is_on_target("/", target) ||
                   playos_mount_is_on_target("/data", target)) {
            /* The disk holding the running root or /data would be erased by the
             * install: refuse rather than let the user commit to it. */
            playos_log_write(s, "ipc",
                             "PrepareInstall rejected: %s holds the running "
                             "system or /data", target);
            send_prepare_error(client_fd, "target holds the running system or /data");
        } else {
            /* Release the target's own mounts: on a live session its ESP is
             * usually mounted as /EFI, which makes mkfs refuse the target. */
            if (playos_mount_is_on_target("/EFI", target)) {
                playos_log_write(s, "ipc",
                                 "PrepareInstall: releasing /EFI (on target %s)",
                                 target);
                (void)umount("/EFI");
                s->efi_mounted = 0;
            }
            playos_log_write(s, "ipc", "PrepareInstall ok for %s", dev);
            send_simple_ack(client_fd, PLAYOS_IPC_TYPE_PREPARE_INSTALL_ACK);
        }

        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Install progress relay (Sprint 14.5-T2) ─────────────────────────
     * The screen-less worker reports progress like any other client; init
     * forwards it to the registered shell listener, exactly as UpdateProgress
     * is forwarded. The shell never talks to the worker. */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_INSTALL_PROGRESS) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_INSTALL_COMPLETE) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_INSTALL_ERROR) == 0) {
        /* json_raw is the worker's whole body, so forward only what follows its
         * "type" field: emit_to_shell re-adds v/type, and passing the body
         * verbatim would duplicate them. Workers therefore put their payload
         * after the type, which the IPC builder does for them. */
        const char *fields = NULL;
        const char *colon = strstr(msg.json_raw, "\"type\"");
        colon = colon ? strchr(colon, ':') : NULL;
        const char *q1 = colon ? strchr(colon, '"') : NULL;
        const char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
        if (q2) {
            fields = q2 + 1;
            while (*fields == ',' || *fields == ' ')
                fields++;
            if (*fields == '\0' || *fields == '}')
                fields = NULL;
        }
        playos_ipc_emit_to_shell(s, msg.type, fields);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── StartInstaller (Sprint 13.7) ───────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_START_INSTALLER) == 0) {
        playos_log_write(s, "ipc", "StartInstaller requested via IPC");

        /* S14-T10: the shell's installer front-end already asked the user
         * which disk to use; carry it through to the installer child so the
         * destructive phase can start without asking again. Absent (or
         * empty) means "let the installer show its own picker". */
        memset(s->installer_target_disk, 0, sizeof(s->installer_target_disk));
        {
            const char *p = strstr(msg.json_raw, "\"target_disk\"");
            if (p)
                p = strchr(p, ':');
            if (p)
                p = strchr(p, '"');
            if (p) {
                const char *end = strchr(p + 1, '"');
                if (end && (size_t)(end - (p + 1)) <
                           sizeof(s->installer_target_disk)) {
                    memcpy(s->installer_target_disk, p + 1,
                           (size_t)(end - (p + 1)));
                }
            }
        }
        if (s->installer_target_disk[0])
            playos_log_write(s, "ipc", "StartInstaller target disk: %s",
                             s->installer_target_disk);

        /* S14.5-T5: the shell passes the payload partition it verified by
         * contents. Looking the payload up by name here is ambiguous - the
         * internal disk has a playos-a of its own (a squashfs slot), and every
         * name-based lookup may land on it. */
        char payload_dev[64] = {0};
        {
            const char *p = strstr(msg.json_raw, "\"payload_device\"");
            if (p)
                p = strchr(p, ':');
            if (p)
                p = strchr(p, '"');
            if (p) {
                const char *end = strchr(p + 1, '"');
                if (end && (size_t)(end - (p + 1)) < sizeof(payload_dev))
                    memcpy(payload_dev, p + 1, (size_t)(end - (p + 1)));
            }
        }
        if (payload_dev[0])
            playos_log_write(s, "ipc", "StartInstaller payload device: %s",
                             payload_dev);

        if (s->install_mode) {
            /* Boot-time installer already running: ack, no-op. */
            send_simple_ack(client_fd, PLAYOS_IPC_TYPE_START_INSTALLER_ACK);
            playos_ipc_message_free(&msg);
            return 0;
        }

        /* Answer BEFORE the handoff. The shell's playos_trusted_start_installer_target()
         * is a synchronous send_and_recv(): it sits in recv() waiting for this
         * acknowledgement. The handoff's first act is to wait for the shell to
         * exit, so acking afterwards deadlocked the pair for the whole 2 s
         * timeout - and by the time the shell finally left, the installer had
         * already registered, been rejected with "shell role already taken" and
         * aborted. The ack means "accepted, handing over now". */
        send_simple_ack(client_fd, PLAYOS_IPC_TYPE_START_INSTALLER_ACK);
        playos_ipc_message_free(&msg);

        /* S14.5-T3: when a shell is listening it can draw the progress itself, so
         * run the screen-less worker and leave the session exactly as it is - no
         * printk suppression, no VT blanking, no stopping shell/overlay/SSH. The
         * standalone installer and its handoff remain for the case where nobody
         * can draw progress: boot-time installs, playos.install.auto, recovery. */
        if (s->shell_listener_fd >= 0) {
            if (playos_supervisor_start_install_worker(s, s->installer_target_disk,
                                                              payload_dev) != 0) {
                playos_log_write(s, "ipc",
                                 "StartInstaller: cannot start the install worker");
                send_simple_ack(client_fd, PLAYOS_IPC_TYPE_START_INSTALLER_ERROR);
                playos_ipc_message_free(&msg);
                return -1;
            }
            send_simple_ack(client_fd, PLAYOS_IPC_TYPE_START_INSTALLER_ACK);
            playos_log_write(s, "ipc",
                             "StartInstaller: worker started, shell keeps the screen");
            playos_ipc_message_free(&msg);
            return 0;
        }

        /* Shared runtime handoff: stop shell+overlay, release the target,
         * spawn the installer (or respawn shell+overlay on failure). */
        if (playos_supervisor_start_runtime_installer(s) != 0)
            playos_log_write(s, "ipc",
                             "StartInstaller: handoff failed, session restored");
        return 0;
    }

    /* ── LaunchGame ─────────────────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_LAUNCH_GAME) == 0) {
        /* Extract game_id and manifest_path from JSON body.
         * Sprint 1 minimal parser: find "game_id":"..." and "manifest_path":"..."
         * using simple string scanning. */
        char game_id[128] = {0};
        char manifest_path[256] = {0};

        const char *p = strstr(msg.json_raw, "\"game_id\"");
        if (p) {
            p = strchr(p, ':');
            if (p) {
                p = strchr(p, '"');
                if (p) {
                    p++;
                    char *end = strchr(p, '"');
                    if (end) {
                        size_t len = (size_t)(end - p);
                        if (len < sizeof(game_id)) {
                            memcpy(game_id, p, len);
                        }
                    }
                }
            }
        }

        p = strstr(msg.json_raw, "\"manifest_path\"");
        if (p) {
            p = strchr(p, ':');
            if (p) {
                p = strchr(p, '"');
                if (p) {
                    p++;
                    char *end = strchr(p, '"');
                    if (end) {
                        size_t len = (size_t)(end - p);
                        if (len < sizeof(manifest_path)) {
                            memcpy(manifest_path, p, len);
                        }
                    }
                }
            }
        }

        if (game_id[0] == '\0') {
            playos_log_write(s, "ipc", "LaunchGame: missing game_id");
            playos_ipc_message_free(&msg);
            return -1;
        }

        if (s->game_pid != 0) {
            /* A game is already running */
            char err_json[256];
            int err_len = snprintf(err_json, sizeof(err_json),
                "{\"v\":%d,\"type\":\"%s\","
                "\"reason\":\"game already running\","
                "\"game_id\":\"%s\"}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_LAUNCH_GAME_ERROR,
                game_id);
            struct playos_ipc_frame *err_frame = malloc(sizeof(*err_frame) + (size_t)err_len);
            if (err_frame) {
                err_frame->magic = PLAYOS_IPC_MAGIC;
                err_frame->length = (uint32_t)err_len;
                memcpy(err_frame->body, err_json, (size_t)err_len);
                (void)!write(client_fd, err_frame, sizeof(*err_frame) + (size_t)err_len);
                free(err_frame);
            }
            playos_log_write(s, "ipc", "LaunchGame rejected: game already running");
            playos_ipc_message_free(&msg);
            return 0;
        }

        playos_log_write(s, "ipc", "LaunchGame: id=%s path=%s",
                         game_id,
                         manifest_path[0] ? manifest_path : "(none)");

        /* Launch through the shared path (S15-T7): generate a per-launch
         * token, tell the compositor which game to expect, spawn the game,
         * and emit GameStarted to the shell. */
        if (playos_supervisor_launch_game(s, game_id, manifest_path) > 0) {
            /* Game started — send acknowledgment as single SOCK_SEQPACKET frame */
            char ack_json[384];
            int ack_len = snprintf(ack_json, sizeof(ack_json),
                "{\"v\":%d,\"type\":\"%s\","
                "\"game_id\":\"%s\","
                "\"pid\":%d,"
                "\"launch_token\":\"%s\"}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_LAUNCH_GAME_ACK,
                game_id,
                s->game_pid,
                s->launch_token);
            struct playos_ipc_frame *ack_frame = malloc(sizeof(*ack_frame) + (size_t)ack_len);
            if (ack_frame) {
                ack_frame->magic = PLAYOS_IPC_MAGIC;
                ack_frame->length = (uint32_t)ack_len;
                memcpy(ack_frame->body, ack_json, (size_t)ack_len);
                (void)!write(client_fd, ack_frame, sizeof(*ack_frame) + (size_t)ack_len);
                free(ack_frame);
            }
        } else {
            char err_json[256];
            int err_len = snprintf(err_json, sizeof(err_json),
                "{\"v\":%d,\"type\":\"%s\","
                "\"reason\":\"spawn failed\","
                "\"game_id\":\"%s\"}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_LAUNCH_GAME_ERROR,
                game_id);
            struct playos_ipc_frame *err_frame = malloc(sizeof(*err_frame) + (size_t)err_len);
            if (err_frame) {
                err_frame->magic = PLAYOS_IPC_MAGIC;
                err_frame->length = (uint32_t)err_len;
                memcpy(err_frame->body, err_json, (size_t)err_len);
                (void)!write(client_fd, err_frame, sizeof(*err_frame) + (size_t)err_len);
                free(err_frame);
            }
        }

        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── ShowOverlay / HideOverlay (Sprint 14) ──────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SHOW_OVERLAY) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_HIDE_OVERLAY) == 0) {
        playos_log_write(s, "ipc", "%s requested via IPC", msg.type);
        int rc = playos_compositor_send(s, msg.type, NULL);
        playos_ipc_message_free(&msg);
        return rc;
    }

    /* ── RollbackSlot (Sprint 14 recovery menu) ─────────────── */
    /* Switch the active A/B slot to the other one and reboot. init owns the
     * boot.json schema and the rollback semantics (mark the current slot bad,
     * the target slot pending, reset its boot count), so the shell asks for
     * this over IPC instead of rewriting /EFI/playos/boot.json itself. */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_ROLLBACK_SLOT) == 0) {
        playos_log_write(s, "ipc", "rollback requested via IPC");

        struct boot_slot_state bs;
        if (boot_slot_read(PLAYOS_BOOT_JSON_PATH, &bs) != 0) {
            playos_log_write(s, "ipc",
                             "RollbackSlot rejected: boot.json unreadable");
            playos_ipc_message_free(&msg);
            return -1;
        }

        char from = bs.active_slot;
        if (boot_slot_rollback(PLAYOS_BOOT_JSON_PATH, &bs) != 0) {
            playos_log_write(s, "ipc",
                             "RollbackSlot failed: cannot persist boot.json");
            playos_ipc_message_free(&msg);
            return -1;
        }

        playos_log_write(s, "ipc",
                         "RollbackSlot: active slot %c -> %c, rebooting",
                         from, bs.active_slot);
        playos_ipc_message_free(&msg);

        /* Orderly reboot so the ESP write is flushed (never returns). */
        playos_shutdown(s, 1);
        return -1;
    }

    /* ── TerminateGame ──────────────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_TERMINATE_GAME) == 0) {
        if (s->game_pid == 0) {
            playos_log_write(s, "ipc", "TerminateGame: no game running");
            playos_ipc_message_free(&msg);
            return -1;
        }

        playos_log_write(s, "ipc", "TerminateGame: pid=%d", s->game_pid);

        /* SIGTERM the game, then 2s grace, then SIGKILL */
        playos_supervisor_terminate_game(s, 0);

        /* Send acknowledgment as single SOCK_SEQPACKET frame */
        char ack_json[256];
        int ack_len = snprintf(ack_json, sizeof(ack_json),
            "{\"v\":%d,\"type\":\"%s\"}",
            PLAYOS_IPC_PROTOCOL_VERSION,
            PLAYOS_IPC_TYPE_TERMINATE_GAME_ACK);
        struct playos_ipc_frame *ack_frame = malloc(sizeof(*ack_frame) + (size_t)ack_len);
        if (ack_frame) {
            ack_frame->magic = PLAYOS_IPC_MAGIC;
            ack_frame->length = (uint32_t)ack_len;
            memcpy(ack_frame->body, ack_json, (size_t)ack_len);
            (void)!write(client_fd, ack_frame, sizeof(*ack_frame) + (size_t)ack_len);
            free(ack_frame);
        }

        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── ShellReady (Sprint 5) ────────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SHELL_READY) == 0) {
        /* The shell becomes our persistent async-event listener. Replace
         * any previous listener without closing the incoming fd itself. */
        if (s->shell_listener_fd >= 0 && s->shell_listener_fd != client_fd)
            close(s->shell_listener_fd);
        s->shell_listener_fd = client_fd;
        playos_log_write(s, "ipc", "shell listener registered (fd=%d)",
                         client_fd);

        /* Sprint 11: a healthy shell registration marks this boot slot as
         * "good" (one-shot gate — the ~60s main-loop fallback keeps this
         * from depending solely on shell timing). */
        playos_boot_mark_good_once(s);

        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── FactoryReset (Sprint 6) ──────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_FACTORY_RESET) == 0) {
        int erase_games = 0;
        int erase_saves = 0;
        int erase_cache = 0;
        int erase_config = 0;
        int erase_logs = 0;

        /* Absent or malformed booleans default to false (defensive). */
        (void)json_get_bool(msg.json_raw, "erase_games", &erase_games);
        (void)json_get_bool(msg.json_raw, "erase_saves", &erase_saves);
        (void)json_get_bool(msg.json_raw, "erase_cache", &erase_cache);
        (void)json_get_bool(msg.json_raw, "erase_config", &erase_config);
        (void)json_get_bool(msg.json_raw, "erase_logs", &erase_logs);

        if (s->game_pid != 0) {
            playos_log_write(s, "ipc", "FactoryReset rejected: game running");

            char err_json[256];
            int err_len = snprintf(err_json, sizeof(err_json),
                "{\"v\":%d,\"type\":\"%s\",\"reason\":\"game_running\"}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_FACTORY_RESET_ERROR);
            struct playos_ipc_frame *err_frame =
                malloc(sizeof(*err_frame) + (size_t)err_len);
            if (err_frame) {
                err_frame->magic = PLAYOS_IPC_MAGIC;
                err_frame->length = (uint32_t)err_len;
                memcpy(err_frame->body, err_json, (size_t)err_len);
                (void)!write(client_fd, err_frame,
                             sizeof(*err_frame) + (size_t)err_len);
                free(err_frame);
            }

            playos_ipc_message_free(&msg);
            return 0;
        }

        /* Sprint 6 scope: erase_cache and erase_config only. */
        if (erase_cache) {
            playos_log_write(s, "ipc", "FactoryReset: erasing /data/cache");
            if (rmtree("/data/cache") != 0) {
                playos_log_write(s, "ipc",
                                 "FactoryReset: failed to reset /data/cache");
            }
        }
        if (erase_config) {
            /* S99: stop the Bluetooth stack before wiping its storage so
             * BlueZ cannot recreate files mid-erase; resume after. */
            playos_supervisor_bt_stop(s);
            playos_log_write(s, "ipc", "FactoryReset: erasing /data/config");
            if (rmtree("/data/config") != 0) {
                playos_log_write(s, "ipc",
                                 "FactoryReset: failed to reset /data/config");
            }
            playos_log_write(s, "ipc", "FactoryReset: erasing /data/bluetooth");
            if (rmtree("/data/bluetooth") != 0) {
                playos_log_write(s, "ipc",
                                 "FactoryReset: failed to reset /data/bluetooth");
            }
            /* S114: dev service enable files live in /data/config → defaults. */
            playos_supervisor_dev_reset_defaults(s);
            playos_supervisor_bt_resume(s);
        }

        /* Sprint 10: act on games/saves/logs. Each rmtree() recreates the
         * top-level directory empty, so a valid /data tree is preserved. */
        if (erase_games) {
            playos_log_write(s, "ipc", "FactoryReset: erasing /data/games");
            if (rmtree("/data/games") != 0) {
                playos_log_write(s, "ipc",
                                 "FactoryReset: failed to reset /data/games");
            }
        }
        if (erase_saves || erase_config) {
            playos_log_write(s, "ipc", "FactoryReset: erasing /data/profiles");
            if (rmtree("/data/profiles") != 0) {
                playos_log_write(s, "ipc",
                                 "FactoryReset: failed to reset /data/profiles");
            }
            (void)unlink("/data/config/profiles.json");
            (void)unlink("/data/config/profiles.json.bak");
            (void)unlink("/data/config/profiles.json.bad");
            snprintf(s->profile_id, sizeof(s->profile_id), "default");
        }
        if (erase_logs) {
            playos_log_write(s, "ipc", "FactoryReset: erasing /data/log");
            if (rmtree("/data/log") != 0) {
                playos_log_write(s, "ipc",
                                 "FactoryReset: failed to reset /data/log");
            }
        }

        char done_json[128];
        int done_len = snprintf(done_json, sizeof(done_json),
            "{\"v\":%d,\"type\":\"%s\"}",
            PLAYOS_IPC_PROTOCOL_VERSION,
            PLAYOS_IPC_TYPE_FACTORY_RESET_COMPLETE);
        if (done_len < 0 || (size_t)done_len >= sizeof(done_json)) {
            playos_ipc_message_free(&msg);
            return -1;
        }

        struct playos_ipc_frame *done_frame =
            malloc(sizeof(*done_frame) + (size_t)done_len);
        if (done_frame) {
            done_frame->magic = PLAYOS_IPC_MAGIC;
            done_frame->length = (uint32_t)done_len;
            memcpy(done_frame->body, done_json, (size_t)done_len);
            (void)!write(client_fd, done_frame,
                         sizeof(*done_frame) + (size_t)done_len);
            free(done_frame);
        }

        playos_log_write(s, "ipc", "FactoryReset complete");
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Network stack restart (Sprint 114; Network screen) ─── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_NETWORK_RESTART) == 0) {
        int ok = playos_supervisor_network_restart(s) == 0;
        playos_log_write(s, "net", "%s -> %s",
                         PLAYOS_IPC_TYPE_NETWORK_RESTART,
                         ok ? "accepted" : "unsupported");
        send_dev_reply(client_fd, PLAYOS_IPC_TYPE_NETWORK_RESTART, ok,
                       ok ? NULL : "unsupported");
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Developer companion (Sprint 114, dev images only) ──── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_DEV_STATUS) == 0) {
        handle_dev_status(s, client_fd);
        playos_ipc_message_free(&msg);
        return 0;
    }
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_DEV_SET_SSH) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_DEV_RESTART_SSH) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_DEV_SET_DEVD) == 0 ||
        strcmp(msg.type, PLAYOS_IPC_TYPE_DEV_RESTART_DEVD) == 0) {
        handle_dev_command(s, client_fd, msg.type, msg.json_raw);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── SetHardwarePolicy (Sprint 98) ──────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SET_HARDWARE_POLICY) == 0) {
        handle_set_hardware_policy(s, client_fd, msg.json_raw);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── EjectRemovable (Sprint 140) ────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_EJECT_REMOVABLE) == 0) {
        handle_eject_removable(s, client_fd);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── SetPerfProfile (Sprint 9) ──────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SET_PERF_PROFILE) == 0) {
        char profile_str[64] = {0};
        int prof = PLAYOS_PERF_PROFILE_BALANCED;

        if (json_string_field(msg.json_raw, "profile", profile_str,
                              sizeof(profile_str)) >= 0) {
            if (strcmp(profile_str, "power_save") == 0)
                prof = PLAYOS_PERF_PROFILE_POWER_SAVE;
            else if (strcmp(profile_str, "performance") == 0)
                prof = PLAYOS_PERF_PROFILE_PERFORMANCE;
            else if (strcmp(profile_str, "balanced") == 0)
                prof = PLAYOS_PERF_PROFILE_BALANCED;
        }

        int rc = playos_thermal_request_profile(s, prof);
        int ok = (rc == PLAYOS_THERMAL_REQ_OK);
        const char *reason = "invalid_profile";
        if (rc == PLAYOS_THERMAL_REQ_DENIED)
            reason = "thermal_denied";
        else if (rc == PLAYOS_THERMAL_REQ_EPP_FAIL)
            reason = "epp_write_failed";

        char reply_json[256];
        int reply_len;
        if (ok) {
            reply_len = snprintf(reply_json, sizeof(reply_json),
                "{\"v\":%d,\"type\":\"%s\",\"accepted\":true}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_SET_PERF_PROFILE);
        } else {
            reply_len = snprintf(reply_json, sizeof(reply_json),
                "{\"v\":%d,\"type\":\"%s\",\"accepted\":false,"
                "\"reason\":\"%s\"}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_SET_PERF_PROFILE, reason);
        }

        if (reply_len > 0 && (size_t)reply_len < sizeof(reply_json)) {
            struct playos_ipc_frame *frame =
                malloc(sizeof(*frame) + (size_t)reply_len);
            if (frame) {
                frame->magic = PLAYOS_IPC_MAGIC;
                frame->length = (uint32_t)reply_len;
                memcpy(frame->body, reply_json, (size_t)reply_len);
                (void)!write(client_fd, frame,
                             sizeof(*frame) + (size_t)reply_len);
                free(frame);
            }
        }

        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Suspend (Sprint 9) ─────────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SUSPEND) == 0) {
        playos_log_write(s, "ipc", "suspend requested via IPC");
        playos_ipc_message_free(&msg);
        /* Best-effort s2idle suspend; never returns with the game stuck. */
        playos_suspend(s);
        return 0;
    }

    /* ── System time (Sprint 47, ADR-0017) ───────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_TIME_STATUS) == 0) {
        send_time_status(s, client_fd);
        playos_ipc_message_free(&msg);
        return 0;
    }

    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SYNC_CLOCK) == 0) {
        long long force = 0;

        (void)json_ll_field(msg.json_raw, "force", &force);
        playos_time_request_sync(s, force != 0);
        send_time_status(s, client_fd);
        playos_ipc_message_free(&msg);
        return 0;
    }

    if (strcmp(msg.type, PLAYOS_IPC_TYPE_SET_CLOCK) == 0) {
        long long epoch = 0;

        if (json_ll_field(msg.json_raw, "epoch", &epoch) != 0 ||
            playos_time_set_epoch(s, epoch) != 0)
            playos_log_write(s, "ipc", "SetClock rejected (epoch=%lld)",
                             epoch);
        send_time_status(s, client_fd);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Update fetch (Sprint 23.3) ───────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_CHECK_FOR_UPDATE) == 0) {
        char url[512] = {0};

        (void)json_string_field(msg.json_raw, "url", url, sizeof(url));
        (void)playos_update_check_start(s, url);
        playos_ipc_message_free(&msg);
        return 0;
    }

    if (strcmp(msg.type, PLAYOS_IPC_TYPE_START_DOWNLOAD) == 0) {
        char url[512] = {0};
        char sha[128] = {0};
        char version[64] = {0};
        long long size = 0;

        (void)json_string_field(msg.json_raw, "url", url, sizeof(url));
        (void)json_string_field(msg.json_raw, "sha256", sha, sizeof(sha));
        (void)json_string_field(msg.json_raw, "version", version,
                                sizeof(version));
        (void)json_ll_field(msg.json_raw, "size", &size);
        (void)playos_update_download_start(s, url, sha, size, version);
        playos_ipc_message_free(&msg);
        return 0;
    }

    if (strcmp(msg.type, PLAYOS_IPC_TYPE_PAUSE_DOWNLOAD) == 0) {
        (void)playos_update_download_pause(s);
        playos_ipc_message_free(&msg);
        return 0;
    }

    if (strcmp(msg.type, PLAYOS_IPC_TYPE_STOP_DOWNLOAD) == 0) {
        (void)playos_update_download_stop(s);
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* Helper → init reports (trusted side only; the helper is root). */
    if (playos_update_handle_message(s, &msg)) {
        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── ApplyUpdate (Sprint 11) ─────────────────────────────── */
    if (strcmp(msg.type, PLAYOS_IPC_TYPE_APPLY_UPDATE) == 0) {
        char path[512] = {0};
        (void)json_string_field(msg.json_raw, "path", path, sizeof(path));

        static const char prefix[] = "/data/updates/";
        static const char suffix[] = ".playosb";
        size_t prefix_len = strlen(prefix);
        size_t suffix_len = strlen(suffix);
        size_t path_len = strlen(path);
        int valid = (path_len > prefix_len + suffix_len)
                 && (strncmp(path, prefix, prefix_len) == 0)
                 && (strcmp(path + path_len - suffix_len, suffix) == 0);

        if (!valid) {
            playos_log_write(s, "ipc", "ApplyUpdate rejected: bad bundle path");
            char err_json[256];
            int err_len = snprintf(err_json, sizeof(err_json),
                "{\"v\":%d,\"type\":\"%s\",\"reason\":\"invalid_bundle\"}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_APPLY_UPDATE_ERROR);
            if (err_len > 0 && (size_t)err_len < sizeof(err_json)) {
                struct playos_ipc_frame *frame =
                    malloc(sizeof(*frame) + (size_t)err_len);
                if (frame) {
                    frame->magic = PLAYOS_IPC_MAGIC;
                    frame->length = (uint32_t)err_len;
                    memcpy(frame->body, err_json, (size_t)err_len);
                    (void)!write(client_fd, frame,
                                 sizeof(*frame) + (size_t)err_len);
                    free(frame);
                }
            }
            playos_ipc_message_free(&msg);
            return 0;
        }

        if (s->game_pid != 0) {
            playos_log_write(s, "ipc", "ApplyUpdate rejected: game running");
            char err_json[256];
            int err_len = snprintf(err_json, sizeof(err_json),
                "{\"v\":%d,\"type\":\"%s\",\"reason\":\"game_running\"}",
                PLAYOS_IPC_PROTOCOL_VERSION,
                PLAYOS_IPC_TYPE_APPLY_UPDATE_ERROR);
            if (err_len > 0 && (size_t)err_len < sizeof(err_json)) {
                struct playos_ipc_frame *frame =
                    malloc(sizeof(*frame) + (size_t)err_len);
                if (frame) {
                    frame->magic = PLAYOS_IPC_MAGIC;
                    frame->length = (uint32_t)err_len;
                    memcpy(frame->body, err_json, (size_t)err_len);
                    (void)!write(client_fd, frame,
                                 sizeof(*frame) + (size_t)err_len);
                    free(frame);
                }
            }
            playos_ipc_message_free(&msg);
            return 0;
        }

        /* Acknowledge immediately; the update runs synchronously on this
         * connection and reports progress/completion as async events. */
        char ack_json[128];
        int ack_len = snprintf(ack_json, sizeof(ack_json),
            "{\"v\":%d,\"type\":\"%s\",\"accepted\":true}",
            PLAYOS_IPC_PROTOCOL_VERSION,
            PLAYOS_IPC_TYPE_APPLY_UPDATE_ACK);
        if (ack_len > 0 && (size_t)ack_len < sizeof(ack_json)) {
            struct playos_ipc_frame *frame =
                malloc(sizeof(*frame) + (size_t)ack_len);
            if (frame) {
                frame->magic = PLAYOS_IPC_MAGIC;
                frame->length = (uint32_t)ack_len;
                memcpy(frame->body, ack_json, (size_t)ack_len);
                (void)!write(client_fd, frame,
                             sizeof(*frame) + (size_t)ack_len);
                free(frame);
            }
        }

        playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_UPDATE_PROGRESS,
                                 "\"step\":\"verify\"");

        int rc = update_apply(path);
        if (rc == UPDATE_OK) {
            playos_log_write(s, "ipc", "ApplyUpdate complete: %s", path);
            playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_UPDATE_COMPLETE,
                                     "\"status\":\"ok\"");
        } else {
            char reason_json[256];
            snprintf(reason_json, sizeof(reason_json),
                     "\"reason\":\"%s\"", update_reason_str(rc));
            playos_log_write(s, "ipc", "ApplyUpdate failed: %s (%s)", path,
                             update_reason_str(rc));
            playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_UPDATE_ERROR,
                                     reason_json);
        }

        playos_ipc_message_free(&msg);
        return 0;
    }

    /* ── Unknown type ────────────────────────────────────────── */
    playos_log_write(s, "ipc", "unknown message type: %s", msg.type);
    playos_ipc_message_free(&msg);
    return -1;
}

/* ── Persistent/dispatch helpers (Sprint 7) ───────────────────────── */

typedef int (*message_handler_fn)(struct playos_init_state *s, int fd,
                                  const char *body, size_t body_len);

/*
 * Read and dispatch a single framed message from `fd`.
 *
 * Returns:
 *   0  — handler ran successfully
 *  -1  — EOF/error (caller should close the fd)
 *   1  — no data available within timeout_ms
 */
static int read_and_dispatch(struct playos_init_state *s, int fd,
                             int timeout_ms, message_handler_fn handler)
{
    /* Accepted sockets are blocking by default. A peer that connects
     * without sending (an unused probe) would otherwise stall PID 1's
     * supervision loop inside recv(). Make it non-blocking first. */
    int cflags = fcntl(fd, F_GETFL, 0);
    if (cflags >= 0)
        fcntl(fd, F_SETFL, cflags | O_NONBLOCK);

    size_t buf_size = sizeof(struct playos_ipc_frame) + PLAYOS_IPC_MAX_BODY;
    struct playos_ipc_frame *frame = malloc(buf_size);
    if (!frame) {
        playos_log_write(s, "ipc", "malloc failed for frame buffer");
        return -1;
    }

    struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) {
        free(frame);
        return 1;
    }

    ssize_t n = recv(fd, frame, buf_size, 0);
    if (n < (ssize_t)sizeof(struct playos_ipc_frame)) {
        free(frame);
        return -1;
    }

    if (frame->magic != PLAYOS_IPC_MAGIC
        || frame->length > PLAYOS_IPC_MAX_BODY
        || (size_t)n < sizeof(struct playos_ipc_frame) + frame->length) {
        playos_log_write(s, "ipc", "malformed frame on fd=%d", fd);
        free(frame);
        return -1;
    }

    int r = handler(s, fd, frame->body, (size_t)frame->length);
    free(frame);
    return r;
}

/*
 * Handle a message received from the compositor over compositor.sock.
 */
static int handle_compositor_message(struct playos_init_state *s, int fd,
                                     const char *raw_body, size_t body_len)
{
    (void)fd;
    struct playos_ipc_message msg;
    memset(&msg, 0, sizeof(msg));

    if (playos_ipc_message_parse(raw_body, body_len, &msg) != 0) {
        playos_log_write(s, "ipc", "compositor message parse error");
        return -1;
    }

    playos_log_write(s, "ipc", "compositor sent type=%s",
                     msg.type ? msg.type : "(null)");

    if (msg.type) {
        if (strcmp(msg.type, PLAYOS_IPC_TYPE_GAME_SURFACE_READY) == 0) {
            playos_log_write(s, "ipc", "GameSurfaceReady from compositor");
        } else if (strcmp(msg.type,
                          PLAYOS_IPC_TYPE_COMPOSITOR_STATE_CHANGED) == 0) {
            /* Map the compositor's foreground state onto the game's
             * lifecycle: background + SIGSTOP fallback when the overlay
             * covers the game, foreground + SIGCONT when it resumes.
             * (S7-T3 / S7-T5) */
            char state[64] = {0};
            (void)json_string_field(msg.json_raw, "state", state,
                                    sizeof(state));
            playos_log_write(s, "ipc",
                             "CompositorStateChanged state=%s", state);

            if (strcmp(state, "PLAYOS_UI_FOREGROUND_WITH_GAME_BACKGROUND") == 0) {
                playos_supervisor_game_background(s);
            } else if (strcmp(state, "GAME_FOREGROUND") == 0) {
                playos_supervisor_game_foreground(s);
            } else if (strcmp(state, "SHELL_FOREGROUND") == 0 ||
                       strcmp(state, "TERMINATING_GAME") == 0) {
                /* Game is leaving the foreground; ensure it is never left
                 * SIGSTOPped so termination/exit can complete. */
                playos_supervisor_game_foreground(s);
            }
        } else {
            playos_log_write(s, "ipc", "unknown compositor message: %s",
                             msg.type);
        }
    }

    playos_ipc_message_free(&msg);
    return 0;
}

/*
 * Emit an asynchronous event to the persistent shell listener.
 */
/* S14.5-T2/T4: a rejected PrepareInstall explains itself, so the shell's error
 * card can say why instead of "failed". */
static void
send_prepare_error(int client_fd, const char *reason)
{
    char fields[192];
    snprintf(fields, sizeof(fields), "\"reason\":\"%s\"", reason ? reason : "");

    struct playos_ipc_message msg;
    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION,
                                     PLAYOS_IPC_TYPE_PREPARE_INSTALL_ERROR,
                                     fields, &msg) != 0)
        return;
    (void)playos_ipc_frame_write(client_fd, &msg);
}

/* Defined below; used by the PrepareInstall handler. */
static void send_prepare_error(int client_fd, const char *reason);

void playos_ipc_emit_to_shell(struct playos_init_state *s, const char *type,
                              const char *extra_json)
{
    if (s->shell_listener_fd < 0) {
        playos_log_write(s, "ipc",
                         "no shell listener registered; dropping %s event",
                         type);
        return;
    }

    struct playos_ipc_message msg;
    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, type,
                                     extra_json, &msg) != 0) {
        playos_log_write(s, "ipc", "failed to build %s event", type);
        return;
    }

    if (playos_ipc_frame_write(s->shell_listener_fd, &msg) != 0)
        playos_log_write(s, "ipc", "failed to emit %s to shell", type);

    playos_ipc_message_free(&msg);
}

/*
 * Send a control message to the compositor over compositor.sock.
 */
int playos_compositor_send(struct playos_init_state *s, const char *type,
                           const char *extra_json)
{
    if (s->compositor_conn_fd < 0) {
        playos_log_write(s, "ipc",
                         "no compositor connection; cannot send %s", type);
        return -1;
    }

    struct playos_ipc_message msg;
    memset(&msg, 0, sizeof(msg));
    if (playos_ipc_message_from_type(PLAYOS_IPC_PROTOCOL_VERSION, type,
                                     extra_json, &msg) != 0) {
        playos_log_write(s, "ipc", "failed to build %s message", type);
        return -1;
    }

    int rc = playos_ipc_frame_write(s->compositor_conn_fd, &msg);
    playos_ipc_message_free(&msg);
    if (rc != 0)
        playos_log_write(s, "ipc", "failed to send %s to compositor", type);
    return rc;
}

int playos_compositor_server_start(struct playos_init_state *s)
{
    const char *sock_path = PLAYOS_SOCK_COMPOSITOR;

    mkdir("/run/playos", 0755);
    unlink(sock_path);

    int server_fd = playos_ipc_server_create(sock_path, "playos-trusted");
    if (server_fd < 0) {
        playos_log_write(s, "ipc",
                         "WARN: could not create compositor socket at %s: %s",
                         sock_path, strerror(errno));
        return -1;
    }

    int flags = fcntl(server_fd, F_GETFL, 0);
    if (flags >= 0)
        fcntl(server_fd, F_SETFL, flags | O_NONBLOCK);

    s->compositor_sock_fd = server_fd;
    playos_log_write(s, "ipc", "compositor control socket listening on %s",
                     sock_path);
    return 0;
}

void playos_compositor_server_poll(struct playos_init_state *s)
{
    if (s->compositor_sock_fd < 0)
        return;

    if (s->compositor_conn_fd < 0) {
        struct pollfd pfd = { .fd = s->compositor_sock_fd, .events = POLLIN,
                              .revents = 0 };
        if (poll(&pfd, 1, 0) <= 0)
            return;

        int client_fd = accept(s->compositor_sock_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                playos_log_write(s, "ipc", "compositor accept error: %s",
                                 strerror(errno));
            return;
        }

        if (playos_ipc_server_check_peer(client_fd, "playos-trusted") != 0) {
            playos_log_write(s, "ipc",
                             "rejected unauthorized compositor client fd=%d",
                             client_fd);
            close(client_fd);
            return;
        }

        s->compositor_conn_fd = client_fd;
        playos_log_write(s, "ipc", "compositor connected (fd=%d)", client_fd);
    }

    int r = read_and_dispatch(s, s->compositor_conn_fd, 0,
                              handle_compositor_message);
    if (r == -1) {
        playos_log_write(s, "ipc", "compositor disconnected");
        close(s->compositor_conn_fd);
        s->compositor_conn_fd = -1;
    }
}

/* ── IPC server lifecycle ────────────────────────────────────────── */

int playos_ipc_server_start(struct playos_init_state *s)
{
    const char *sock_path = "/run/playos/control.sock";

    /* Ensure directory exists */
    mkdir("/run/playos", 0755);

    /* Remove stale socket */
    unlink(sock_path);

    int server_fd = playos_ipc_server_create(sock_path, "playos-trusted");
    if (server_fd < 0) {
        playos_log_write(s, "ipc",
                         "WARN: could not create control socket at %s: %s",
                         sock_path, strerror(errno));
        return -1;
    }

    /* Set non-blocking for poll-based accept */
    int flags = fcntl(server_fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(server_fd, F_SETFL, flags | O_NONBLOCK);
    }

    s->control_sock_fd = server_fd;
    playos_log_write(s, "ipc", "IPC server listening on %s", sock_path);
    return 0;
}

/*
 * Process incoming IPC connections and messages.
 * Called from the main supervision loop (non-blocking via poll).
 */
void playos_ipc_server_poll(struct playos_init_state *s)
{
    if (s->control_sock_fd < 0)
        return;

    for (;;) {
        struct pollfd pfd = { .fd = s->control_sock_fd, .events = POLLIN,
                              .revents = 0 };
        if (poll(&pfd, 1, 0) <= 0)
            break;

        int client_fd = accept(s->control_sock_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                playos_log_write(s, "ipc", "accept error: %s",
                                 strerror(errno));
            break;
        }

        if (playos_ipc_server_check_peer(client_fd, "playos-trusted") != 0) {
            playos_log_write(s, "ipc", "rejected unauthorized client fd=%d",
                             client_fd);
            close(client_fd);
            continue;
        }

        (void)read_and_dispatch(s, client_fd, 1000, handle_message);

        /* Close every accepted fd except the one promoted to the
         * persistent shell listener. */
        if (s->shell_listener_fd != client_fd)
            close(client_fd);
    }

    if (s->shell_listener_fd >= 0) {
        int r = read_and_dispatch(s, s->shell_listener_fd, 0, handle_message);
        if (r == -1) {
            playos_log_write(s, "ipc", "shell listener disconnected");
            close(s->shell_listener_fd);
            s->shell_listener_fd = -1;
        }
    }
}
