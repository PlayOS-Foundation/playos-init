/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/hwpolicy.c — human-facing hardware controls (Sprint 98)
 *
 * Battery charge limit, PPT/TDP preset and panel overdrive. All validation and
 * sysfs writes happen here (run by init as root); QEMU/Intel and firmware
 * without an attribute get `unsupported` and the shell hides the row.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>

#include "playos-init/init.h"
#include "playos-init/hwpolicy.h"
#include "playos-init/thermal.h"

#define HWPOLICY_SYS_ROOT "/sys"
#define HWPOLICY_CFG_DIR  "/data/config"

#define BATTERY_LIMIT_FILE  HWPOLICY_CFG_DIR "/battery-limit"
#define TDP_PRESET_FILE     HWPOLICY_CFG_DIR "/tdp-preset"
#define PANEL_OVERDRIVE_FILE HWPOLICY_CFG_DIR "/panel-overdrive"

#define ARMOURY_ATTRS \
    "class/firmware-attributes/asus-armoury/attributes"

struct playos_hwpolicy_state {
    int source;   /* 1 AC, 0 DC, -1 unknown */
    int booted;
};

static struct playos_hwpolicy_state g_hwpolicy;

/* Forward declarations for init logging (defined in supervisor.c). */
void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void
set_reason(char *reason, size_t reason_sz, const char *value)
{
    if (reason && reason_sz)
        snprintf(reason, reason_sz, "%s", value);
}

static int
read_text(const char *path, char *out, size_t out_sz)
{
    FILE *f;
    char *end;

    if (!path || !out || out_sz == 0)
        return -1;
    f = fopen(path, "r");
    if (!f)
        return -1;
    if (!fgets(out, (int)out_sz, f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    end = out + strlen(out);
    while (end > out && (end[-1] == '\n' || end[-1] == '\r' ||
                         end[-1] == ' ' || end[-1] == '\t'))
        *--end = '\0';
    return out[0] ? 0 : -1;
}

static int
read_int_file(const char *path, int *out)
{
    char buf[64];
    char *end = NULL;
    long v;

    if (!out || read_text(path, buf, sizeof(buf)) != 0)
        return -1;
    errno = 0;
    v = strtol(buf, &end, 10);
    if (errno != 0 || end == buf)
        return -1;
    while (*end == ' ' || *end == '\t')
        end++;
    if (*end != '\0' || v < -100000 || v > 100000)
        return -1;
    *out = (int)v;
    return 0;
}

static int
write_int_file(const char *path, int value)
{
    char buf[32];
    int fd;
    ssize_t len, n;

    len = snprintf(buf, sizeof(buf), "%d\n", value);
    if (len <= 0 || (size_t)len >= sizeof(buf))
        return -1;
    fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0)
        return -1;
    n = write(fd, buf, (size_t)len);
    close(fd);
    return n == len ? 0 : -1;
}

int
playos_hwpolicy_parse_battery(long value, int *out)
{
    if (value != 60 && value != 80 && value != 100)
        return -1;
    if (out)
        *out = (int)value;
    return 0;
}

int
playos_hwpolicy_parse_overdrive(long value, int *out)
{
    if (value != 0 && value != 1)
        return -1;
    if (out)
        *out = (int)value;
    return 0;
}

int
playos_hwpolicy_preset_valid(const char *preset)
{
    if (!preset)
        return 0;
    return strcmp(preset, "auto") == 0 ||
           strcmp(preset, "low") == 0 ||
           strcmp(preset, "balanced") == 0 ||
           strcmp(preset, "performance") == 0;
}

static int
find_battery_threshold(const char *sys_root, char *out, size_t out_sz)
{
    char dir[512];
    DIR *d;
    struct dirent *e;

    if (snprintf(dir, sizeof(dir), "%s/class/power_supply", sys_root) >=
        (int)sizeof(dir))
        return -1;
    d = opendir(dir);
    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        char path[512];

        if (e->d_name[0] == '.')
            continue;
        if (snprintf(path, sizeof(path), "%s/%s/charge_control_end_threshold",
                     dir, e->d_name) >= (int)sizeof(path))
            continue;
        if (access(path, F_OK) == 0) {
            if ((size_t)snprintf(out, out_sz, "%s", path) < out_sz) {
                closedir(d);
                return 0;
            }
        }
    }
    closedir(d);
    return -1;
}

int
playos_hwpolicy_apply_battery(const char *sys_root, long limit,
                              char *reason, size_t reason_sz)
{
    char path[512];
    int value, current;

    if (!sys_root || !sys_root[0] ||
        playos_hwpolicy_parse_battery(limit, &value) != 0) {
        set_reason(reason, reason_sz, "invalid");
        return -1;
    }
    if (find_battery_threshold(sys_root, path, sizeof(path)) != 0) {
        set_reason(reason, reason_sz, "unsupported");
        return -1;
    }
    if (read_int_file(path, &current) != 0) {
        set_reason(reason, reason_sz, "unsupported");
        return -1;
    }
    if (current == value)
        return 0;
    if (write_int_file(path, value) != 0) {
        set_reason(reason, reason_sz, "write_failed");
        return -1;
    }
    if (read_int_file(path, &current) != 0 || current != value) {
        set_reason(reason, reason_sz, "write_failed");
        return -1;
    }
    return 0;
}

static int
ppt_path(const char *sys_root, const char *attr, const char *file,
         char *out, size_t out_sz)
{
    int n = snprintf(out, out_sz, "%s/" ARMOURY_ATTRS "/%s/%s",
                     sys_root, attr, file);
    return (n > 0 && (size_t)n < out_sz) ? 0 : -1;
}

/* Restore a previously-read PPT triple (best effort). */
static void
restore_tdp(const char *sys_root, const int old[3])
{
    static const char *const names[3] = {
        "ppt_pl1_spl", "ppt_pl2_sppt", "ppt_pl3_fppt"
    };
    for (int i = 0; i < 3; i++) {
        char path[512];

        if (ppt_path(sys_root, names[i], "current_value",
                     path, sizeof(path)) == 0)
            (void)write_int_file(path, old[i]);
    }
}

int
playos_hwpolicy_apply_tdp(const char *sys_root, const char *preset,
                          char *reason, size_t reason_sz)
{
    static const char *const names[3] = {
        "ppt_pl1_spl", "ppt_pl2_sppt", "ppt_pl3_fppt"
    };
    int cur[3], min[3], def[3], max[3], target[3];
    int index;   /* 0 = min, 1 = default, 2 = max */

    if (!sys_root || !sys_root[0] ||
        !playos_hwpolicy_preset_valid(preset)) {
        set_reason(reason, reason_sz, "invalid");
        return -1;
    }
    if (strcmp(preset, "low") == 0)
        index = 0;
    else if (strcmp(preset, "performance") == 0)
        index = 2;
    else
        index = 1;   /* auto and balanced both target firmware default */

    for (int i = 0; i < 3; i++) {
        static const char *const files[4] = {
            "current_value", "min_value", "default_value", "max_value"
        };
        int *dst[4] = { &cur[i], &min[i], &def[i], &max[i] };
        char path[512];

        for (int j = 0; j < 4; j++) {
            if (ppt_path(sys_root, names[i], files[j],
                         path, sizeof(path)) != 0 ||
                read_int_file(path, dst[j]) != 0) {
                set_reason(reason, reason_sz, "unsupported");
                return -1;
            }
        }
        if (min[i] > max[i]) {
            set_reason(reason, reason_sz, "unsupported");
            return -1;
        }
        target[i] = index == 0 ? min[i] : (index == 2 ? max[i] : def[i]);
        if (target[i] < min[i])
            target[i] = min[i];
        if (target[i] > max[i])
            target[i] = max[i];
    }

    {
        int changed = 0;

        for (int i = 0; i < 3; i++)
            if (cur[i] != target[i])
                changed = 1;
        if (!changed)
            return 0;
    }

    for (int i = 0; i < 3; i++) {
        char path[512];

        if (cur[i] == target[i])
            continue;
        if (ppt_path(sys_root, names[i], "current_value",
                     path, sizeof(path)) != 0 ||
            write_int_file(path, target[i]) != 0) {
            restore_tdp(sys_root, cur);
            set_reason(reason, reason_sz, "write_failed");
            return -1;
        }
    }
    for (int i = 0; i < 3; i++) {
        char path[512];
        int verify = 0;

        if (ppt_path(sys_root, names[i], "current_value",
                     path, sizeof(path)) != 0 ||
            read_int_file(path, &verify) != 0 ||
            verify != target[i]) {
            restore_tdp(sys_root, cur);
            set_reason(reason, reason_sz, "write_failed");
            return -1;
        }
    }
    return 0;
}

int
playos_hwpolicy_apply_overdrive(const char *sys_root, long enabled,
                                char *reason, size_t reason_sz)
{
    char path[512];
    int value, current;

    if (!sys_root || !sys_root[0] ||
        playos_hwpolicy_parse_overdrive(enabled, &value) != 0) {
        set_reason(reason, reason_sz, "invalid");
        return -1;
    }
    if (ppt_path(sys_root, "panel_overdrive", "current_value",
                 path, sizeof(path)) != 0 ||
        read_int_file(path, &current) != 0) {
        set_reason(reason, reason_sz, "unsupported");
        return -1;
    }
    if (current == value)
        return 0;
    if (write_int_file(path, value) != 0) {
        set_reason(reason, reason_sz, "write_failed");
        return -1;
    }
    if (read_int_file(path, &current) != 0 || current != value) {
        set_reason(reason, reason_sz, "write_failed");
        return -1;
    }
    return 0;
}

int
playos_hwpolicy_power_source(const char *sys_root)
{
    char dir[512];
    DIR *d;
    struct dirent *e;

    if (!sys_root || !sys_root[0])
        return -1;
    if (snprintf(dir, sizeof(dir), "%s/class/power_supply", sys_root) >=
        (int)sizeof(dir))
        return -1;
    d = opendir(dir);
    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        char path[512], type[32], online[16];

        if (e->d_name[0] == '.')
            continue;
        if (snprintf(path, sizeof(path), "%s/%s/type", dir, e->d_name) >=
            (int)sizeof(path))
            continue;
        if (read_text(path, type, sizeof(type)) != 0 ||
            strcmp(type, "Mains") != 0)
            continue;
        if (snprintf(path, sizeof(path), "%s/%s/online", dir, e->d_name) >=
            (int)sizeof(path))
            continue;
        if (read_text(path, online, sizeof(online)) == 0) {
            closedir(d);
            return online[0] == '1' ? 1 : 0;
        }
    }
    closedir(d);
    return -1;
}

static void
log_apply_result(struct playos_init_state *s, const char *what,
                 const char *value, int rc, const char *reason)
{
    if (rc == 0)
        playos_log_write(s, "hwpolicy", "%s=%s applied", what, value);
    else
        playos_log_write(s, "hwpolicy", "%s=%s failed (%s)", what, value,
                         reason && reason[0] ? reason : "error");
}

void
playos_hwpolicy_boot_apply(struct playos_init_state *s)
{
    char buf[64], reason[32];
    const char *sys_root = HWPOLICY_SYS_ROOT;

    if (!s)
        return;

    /* Battery charge limit: absent/invalid file → default 100. */
    {
        int limit = 100;
        int rc;
        char limit_text[32];

        if (read_text(BATTERY_LIMIT_FILE, buf, sizeof(buf)) == 0) {
            char *end = NULL;
            long v;

            errno = 0;
            v = strtol(buf, &end, 10);
            if (!(errno == 0 && end != buf && *end == '\0' &&
                  playos_hwpolicy_parse_battery(v, &limit) == 0)) {
                limit = 100;
                playos_log_write(s, "hwpolicy",
                                 "invalid battery-limit '%s' - using 100", buf);
            }
        }
        reason[0] = '\0';
        rc = playos_hwpolicy_apply_battery(sys_root, limit, reason,
                                           sizeof(reason));
        snprintf(limit_text, sizeof(limit_text), "%d", limit);
        if (rc != 0 && strcmp(reason, "unsupported") == 0)
            playos_log_write(s, "hwpolicy",
                             "battery limit unsupported (no battery threshold)");
        else
            log_apply_result(s, "battery-limit", limit_text, rc, reason);
    }

    /* TDP preset: absent or auto at boot performs no unnecessary write. */
    if (read_text(TDP_PRESET_FILE, buf, sizeof(buf)) == 0) {
        int rc;

        if (!playos_hwpolicy_preset_valid(buf)) {
            playos_log_write(s, "hwpolicy",
                             "invalid tdp-preset '%s' - leaving firmware default",
                             buf);
        } else if (strcmp(buf, "auto") == 0) {
            playos_log_write(s, "hwpolicy",
                             "tdp-preset=auto (firmware default)");
        } else {
            reason[0] = '\0';
            rc = playos_hwpolicy_apply_tdp(sys_root, buf, reason,
                                           sizeof(reason));
            log_apply_result(s, "tdp-preset", buf, rc, reason);
        }
    }

    /* Panel overdrive: absent file or attribute → nothing to do. */
    if (read_text(PANEL_OVERDRIVE_FILE, buf, sizeof(buf)) == 0) {
        char *end = NULL;
        long v;
        int rc;

        errno = 0;
        v = strtol(buf, &end, 10);
        if (errno != 0 || end == buf || *end != '\0' ||
            playos_hwpolicy_parse_overdrive(v, NULL) != 0) {
            playos_log_write(s, "hwpolicy",
                             "invalid panel-overdrive '%s' - ignored", buf);
        } else {
            reason[0] = '\0';
            rc = playos_hwpolicy_apply_overdrive(sys_root, v, reason,
                                                 sizeof(reason));
            log_apply_result(s, "panel-overdrive", buf, rc, reason);
        }
    }

    g_hwpolicy.source = playos_hwpolicy_power_source(sys_root);
    g_hwpolicy.booted = 1;
    playos_log_write(s, "hwpolicy", "boot apply done (power source=%s)",
                     g_hwpolicy.source == 1 ? "AC" :
                     g_hwpolicy.source == 0 ? "DC" : "unknown");
}

void
playos_hwpolicy_tick(struct playos_init_state *s)
{
    int source;
    char preset[32];

    if (!s || !g_hwpolicy.booted)
        return;

    source = playos_hwpolicy_power_source(HWPOLICY_SYS_ROOT);
    if (source < 0 || source == g_hwpolicy.source)
        return;

    playos_log_write(s, "hwpolicy", "power source %s -> %s",
                     g_hwpolicy.source == 1 ? "AC" :
                     g_hwpolicy.source == 0 ? "DC" : "unknown",
                     source == 1 ? "AC" : "DC");
    g_hwpolicy.source = source;

    if (read_text(TDP_PRESET_FILE, preset, sizeof(preset)) != 0)
        return;
    if (!playos_hwpolicy_preset_valid(preset) ||
        strcmp(preset, "auto") == 0)
        return;
    if (strcmp(preset, "performance") == 0 &&
        s->thermal_state >= PLAYOS_THERMAL_STATE_HOT) {
        playos_log_write(s, "hwpolicy",
                         "power source change: performance preset deferred while HOT");
        return;
    }

    {
        char reason[32] = {0};
        int rc = playos_hwpolicy_apply_tdp(HWPOLICY_SYS_ROOT, preset,
                                           reason, sizeof(reason));
        log_apply_result(s, "tdp-preset", preset, rc, reason);
    }
}
