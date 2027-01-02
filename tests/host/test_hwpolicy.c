/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_hwpolicy.c — Sprint 98 hardware-policy tests.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "playos-init/init.h"
#include "playos-init/hwpolicy.h"

/* hwpolicy.c references init logging for its boot/tick glue; these tests drive
 * the injectable sysfs helpers directly. */
void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
{
    (void)s;
    (void)tag;
    (void)fmt;
}

static void
write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    fputs(content, f);
    assert(fclose(f) == 0);
}

static void
read_line(const char *path, char *out, size_t out_sz)
{
    FILE *f = fopen(path, "r");
    out[0] = '\0';
    assert(f != NULL);
    if (fgets(out, (int)out_sz, f)) {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
            out[--n] = '\0';
    }
    fclose(f);
}

static void
make_dir(const char *path)
{
    if (mkdir(path, 0755) != 0)
        assert(errno == EEXIST);
}

/* Create <root>/class/firmware-attributes/asus-armoury/attributes and return
 * the attributes path in out. */
static void
make_attr_root(const char *root, char *out, size_t out_sz)
{
    char path[1024];

    snprintf(path, sizeof(path), "%s/class", root);
    make_dir(path);
    snprintf(path, sizeof(path), "%s/class/firmware-attributes", root);
    make_dir(path);
    snprintf(path, sizeof(path), "%s/class/firmware-attributes/asus-armoury",
             root);
    make_dir(path);
    snprintf(path, sizeof(path), "%s/class/firmware-attributes/asus-armoury/attributes",
             root);
    make_dir(path);
    snprintf(out, out_sz, "%s", path);
}

static void
make_ppt(const char *attrs, const char *name, int cur, int min, int def, int max)
{
    char dir[1024], path[1024];

    snprintf(dir, sizeof(dir), "%s/%s", attrs, name);
    make_dir(dir);
    snprintf(path, sizeof(path), "%s/%s/current_value", attrs, name);
    {
        char b[32];
        snprintf(b, sizeof(b), "%d\n", cur);
        write_file(path, b);
    }
    snprintf(path, sizeof(path), "%s/%s/min_value", attrs, name);
    {
        char b[32];
        snprintf(b, sizeof(b), "%d\n", min);
        write_file(path, b);
    }
    snprintf(path, sizeof(path), "%s/%s/default_value", attrs, name);
    {
        char b[32];
        snprintf(b, sizeof(b), "%d\n", def);
        write_file(path, b);
    }
    snprintf(path, sizeof(path), "%s/%s/max_value", attrs, name);
    {
        char b[32];
        snprintf(b, sizeof(b), "%d\n", max);
        write_file(path, b);
    }
}

static void
read_ppt(const char *attrs, const char *name, int *out)
{
    char path[1024], buf[32];

    snprintf(path, sizeof(path), "%s/%s/current_value", attrs, name);
    read_line(path, buf, sizeof(buf));
    *out = atoi(buf);
}

int
main(void)
{
    char root[] = "/tmp/playos-hwpolicy-XXXXXX";
    char attrs[512], psu[512], path[1024];
    char reason[32];

    assert(mkdtemp(root) != NULL);

    /* ── Pure validation ── */
    assert(playos_hwpolicy_parse_battery(60, NULL) == 0);
    assert(playos_hwpolicy_parse_battery(80, NULL) == 0);
    assert(playos_hwpolicy_parse_battery(100, NULL) == 0);
    assert(playos_hwpolicy_parse_battery(55, NULL) != 0);
    assert(playos_hwpolicy_parse_battery(101, NULL) != 0);
    assert(playos_hwpolicy_parse_overdrive(0, NULL) == 0);
    assert(playos_hwpolicy_parse_overdrive(1, NULL) == 0);
    assert(playos_hwpolicy_parse_overdrive(2, NULL) != 0);
    assert(playos_hwpolicy_preset_valid("auto"));
    assert(playos_hwpolicy_preset_valid("low"));
    assert(playos_hwpolicy_preset_valid("balanced"));
    assert(playos_hwpolicy_preset_valid("performance"));
    assert(!playos_hwpolicy_preset_valid("turbo"));
    assert(!playos_hwpolicy_preset_valid(NULL));

    /* ── Missing hardware → unsupported ── */
    reason[0] = '\0';
    assert(playos_hwpolicy_apply_battery(root, 80, reason, sizeof(reason)) != 0);
    assert(strcmp(reason, "unsupported") == 0);
    assert(playos_hwpolicy_apply_battery(root, 55, reason, sizeof(reason)) != 0);
    assert(strcmp(reason, "invalid") == 0);
    assert(playos_hwpolicy_apply_tdp(root, "low", reason, sizeof(reason)) != 0);
    assert(strcmp(reason, "unsupported") == 0);
    assert(playos_hwpolicy_apply_overdrive(root, 1, reason, sizeof(reason)) != 0);
    assert(strcmp(reason, "unsupported") == 0);

    /* ── Fake sysfs tree ── */
    make_attr_root(root, attrs, sizeof(attrs));
    snprintf(psu, sizeof(psu), "%s/class/power_supply", root);
    make_dir(psu);
    snprintf(path, sizeof(path), "%s/BAT0", psu);
    make_dir(path);
    snprintf(path, sizeof(path), "%s/BAT0/charge_control_end_threshold", psu);
    write_file(path, "100\n");
    make_ppt(attrs, "ppt_pl1_spl", 30, 7, 30, 30);
    make_ppt(attrs, "ppt_pl2_sppt", 43, 15, 43, 43);
    make_ppt(attrs, "ppt_pl3_fppt", 53, 15, 53, 53);

    /* Battery: valid change, idempotent, invalid leaves value untouched. */
    reason[0] = '\0';
    assert(playos_hwpolicy_apply_battery(root, 80, reason, sizeof(reason)) == 0);
    read_line(path, reason, sizeof(reason));
    assert(strcmp(reason, "80") == 0);
    assert(playos_hwpolicy_apply_battery(root, 80, reason, sizeof(reason)) == 0);
    assert(playos_hwpolicy_apply_battery(root, 60, reason, sizeof(reason)) == 0);
    read_line(path, reason, sizeof(reason));
    assert(strcmp(reason, "60") == 0);
    assert(playos_hwpolicy_apply_battery(root, 75, reason, sizeof(reason)) != 0);
    assert(strcmp(reason, "invalid") == 0);
    read_line(path, reason, sizeof(reason));
    assert(strcmp(reason, "60") == 0);

    /* TDP presets on the AC-like fixture (default == max). */
    assert(playos_hwpolicy_apply_tdp(root, "low", reason, sizeof(reason)) == 0);
    {
        int a, b, c;
        read_ppt(attrs, "ppt_pl1_spl", &a);
        read_ppt(attrs, "ppt_pl2_sppt", &b);
        read_ppt(attrs, "ppt_pl3_fppt", &c);
        assert(a == 7 && b == 15 && c == 15);
    }
    assert(playos_hwpolicy_apply_tdp(root, "balanced", reason, sizeof(reason)) == 0);
    {
        int a, b, c;
        read_ppt(attrs, "ppt_pl1_spl", &a);
        read_ppt(attrs, "ppt_pl2_sppt", &b);
        read_ppt(attrs, "ppt_pl3_fppt", &c);
        assert(a == 30 && b == 43 && c == 53);
    }
    assert(playos_hwpolicy_apply_tdp(root, "auto", reason, sizeof(reason)) == 0);
    {
        int a, b, c;
        read_ppt(attrs, "ppt_pl1_spl", &a);
        read_ppt(attrs, "ppt_pl2_sppt", &b);
        read_ppt(attrs, "ppt_pl3_fppt", &c);
        assert(a == 30 && b == 43 && c == 53);
    }
    assert(playos_hwpolicy_apply_tdp(root, "low", reason, sizeof(reason)) == 0);
    assert(playos_hwpolicy_apply_tdp(root, "bogus", reason, sizeof(reason)) != 0);
    assert(strcmp(reason, "invalid") == 0);
    assert(playos_hwpolicy_apply_tdp(root, "performance", reason,
                                     sizeof(reason)) == 0);

    /* DC-like table: defaults differ from max; auto restores defaults. */
    make_ppt(attrs, "ppt_pl1_spl", 25, 7, 15, 25);
    make_ppt(attrs, "ppt_pl2_sppt", 30, 15, 20, 30);
    make_ppt(attrs, "ppt_pl3_fppt", 35, 15, 25, 35);
    assert(playos_hwpolicy_apply_tdp(root, "auto", reason, sizeof(reason)) == 0);
    {
        int a, b, c;
        read_ppt(attrs, "ppt_pl1_spl", &a);
        read_ppt(attrs, "ppt_pl2_sppt", &b);
        read_ppt(attrs, "ppt_pl3_fppt", &c);
        assert(a == 15 && b == 20 && c == 25);
    }
    assert(playos_hwpolicy_apply_tdp(root, "performance", reason,
                                     sizeof(reason)) == 0);
    {
        int a, b, c;
        read_ppt(attrs, "ppt_pl1_spl", &a);
        read_ppt(attrs, "ppt_pl2_sppt", &b);
        read_ppt(attrs, "ppt_pl3_fppt", &c);
        assert(a == 25 && b == 30 && c == 35);
    }

    /* Write failure restores the previously read triple. */
    {
        char cur[1024];

        assert(playos_hwpolicy_apply_tdp(root, "low", reason,
                                         sizeof(reason)) == 0);
        snprintf(cur, sizeof(cur), "%s/ppt_pl2_sppt/current_value", attrs);
        assert(chmod(cur, 0444) == 0);
        assert(playos_hwpolicy_apply_tdp(root, "performance", reason,
                                         sizeof(reason)) != 0);
        assert(strcmp(reason, "write_failed") == 0);
        {
            int a, b, c;
            read_ppt(attrs, "ppt_pl1_spl", &a);
            read_ppt(attrs, "ppt_pl2_sppt", &b);
            read_ppt(attrs, "ppt_pl3_fppt", &c);
            assert(a == 7 && b == 15 && c == 15);
        }
        assert(chmod(cur, 0644) == 0);
    }

    /* Missing PPT companion file → unsupported. */
    snprintf(path, sizeof(path), "%s/ppt_pl3_fppt/max_value", attrs);
    assert(unlink(path) == 0);
    assert(playos_hwpolicy_apply_tdp(root, "balanced", reason,
                                     sizeof(reason)) != 0);
    assert(strcmp(reason, "unsupported") == 0);
    write_file(path, "35\n");

    /* Panel overdrive: present → toggles; missing → unsupported. */
    snprintf(path, sizeof(path), "%s/panel_overdrive", attrs);
    make_dir(path);
    snprintf(path, sizeof(path), "%s/panel_overdrive/current_value", attrs);
    write_file(path, "0\n");
    assert(playos_hwpolicy_apply_overdrive(root, 1, reason, sizeof(reason)) == 0);
    read_line(path, reason, sizeof(reason));
    assert(strcmp(reason, "1") == 0);
    assert(playos_hwpolicy_apply_overdrive(root, 0, reason, sizeof(reason)) == 0);
    assert(playos_hwpolicy_apply_overdrive(root, 2, reason, sizeof(reason)) != 0);
    assert(strcmp(reason, "invalid") == 0);

    /* Power source: Mains online/offline; absent → unknown. */
    {
        char ac[1024];

        assert(playos_hwpolicy_power_source(root) == -1);
        snprintf(ac, sizeof(ac), "%s/AC0", psu);
        make_dir(ac);
        snprintf(path, sizeof(path), "%s/type", ac);
        write_file(path, "Mains\n");
        snprintf(path, sizeof(path), "%s/online", ac);
        write_file(path, "1\n");
        assert(playos_hwpolicy_power_source(root) == 1);
        write_file(path, "0\n");
        assert(playos_hwpolicy_power_source(root) == 0);
        unlink(path);
        assert(playos_hwpolicy_power_source(root) == -1);
    }

    printf("PASS: hwpolicy validation/mapping/apply\n");
    return 0;
}
