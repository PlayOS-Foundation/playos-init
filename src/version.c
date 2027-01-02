/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/version.c — release version ordering (Sprint 23.3)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "playos-init/version.h"

/* MAJOR.MINOR.PATCH, leading 'v' stripped; anything unparsable is 0.0.0. */
static void
parse_version(const char *s, int out[3])
{
    char buf[64];
    const char *p;
    char *end;

    out[0] = out[1] = out[2] = 0;
    if (!s)
        return;
    while (*s == 'v' || *s == 'V' || *s == ' ')
        s++;
    snprintf(buf, sizeof(buf), "%s", s);

    p = buf;
    for (int i = 0; i < 3; i++) {
        long v;

        if (*p == '\0')
            break;
        v = strtol(p, &end, 10);
        if (end == p)
            break;
        out[i] = (int)v;
        p = end;
        if (*p == '.')
            p++;
    }
}

int
playos_version_compare(const char *a, const char *b)
{
    int va[3], vb[3];

    parse_version(a, va);
    parse_version(b, vb);
    for (int i = 0; i < 3; i++) {
        if (va[i] != vb[i])
            return va[i] < vb[i] ? -1 : 1;
    }
    return 0;
}

int
playos_build_info_version(const char *path, char *out, size_t out_sz)
{
    FILE *f;
    char line[128];

    if (out == NULL || out_sz == 0)
        return -1;
    out[0] = '\0';
    if (path == NULL)
        return -1;

    f = fopen(path, "r");
    if (f == NULL)
        return -1;
    while (fgets(line, sizeof(line), f) != NULL) {
        char *v;

        if (strncmp(line, "PLAYOS_VERSION=", 15) != 0)
            continue;
        v = line + 15;
        v[strcspn(v, "\r\n")] = '\0';
        snprintf(out, out_sz, "%s", v);
        break;
    }
    fclose(f);
    return out[0] != '\0' ? 0 : -1;
}
