/**
 * playos-init/src/profile.c — local user profiles (Sprint 21)
 *
 * C99, no dynamic allocation in boot-critical paths except registry loads
 * (bounded by the 64 KiB control frame). See playos-spec Sprint-21.md.
 */
#define _GNU_SOURCE
#include "playos-init/profile.h"
#include "playos-init/init.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define PROFILE_IDX_MARKER ".migrated-v1"
#define PROFILE_MAX_JSON   65536

static const char *const k_colors[] = {
    "blue", "teal", "amber", "violet", "red", "green", "pink", "slate"
};

/* ── Validation ──────────────────────────────────────────────────── */

int
playos_profile_id_valid(const char *id)
{
    size_t len;

    if (!id || !id[0])
        return 0;
    len = strlen(id);
    if (len > 32)
        return 0;
    if (!((id[0] >= 'a' && id[0] <= 'z') ||
          (id[0] >= '0' && id[0] <= '9')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '.' || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

int
playos_profile_trim_name(const char *in, char *out, size_t outsz)
{
    const char *start;
    const char *end;
    size_t len;

    if (!in || !out || outsz == 0)
        return -1;
    start = in;
    while (*start == ' ' || *start == '\t' || *start == '\r' || *start == '\n')
        start++;
    end = start + strlen(start);
    while (end > start &&
           (end[-1] == ' ' || end[-1] == '\t' ||
            end[-1] == '\r' || end[-1] == '\n'))
        end--;
    len = (size_t)(end - start);
    if (len == 0 || len > 32 || len >= outsz)
        return -1;
    memcpy(out, start, len);
    out[len] = '\0';
    return 0;
}

int
playos_profile_name_valid(const char *name)
{
    size_t len;

    if (!name || !name[0])
        return 0;
    len = strlen(name);
    if (len > 32)
        return 0;
    if (name[0] == ' ' || name[0] == '\t' || name[0] == '\r' || name[0] == '\n')
        return 0;
    if (name[len - 1] == ' ' || name[len - 1] == '\t' ||
        name[len - 1] == '\r' || name[len - 1] == '\n')
        return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c < 0x20 || c == 0x7f)
            return 0;
    }
    return 1;
}

int
playos_profile_color_valid(const char *color)
{
    if (!color || !color[0])
        return 0;
    for (size_t i = 0; i < sizeof(k_colors) / sizeof(k_colors[0]); i++) {
        if (strcmp(color, k_colors[i]) == 0)
            return 1;
    }
    return 0;
}

/* ── Registry lifecycle ──────────────────────────────────────────── */

void
playos_profiles_registry_init(struct playos_profile_registry *r)
{
    if (!r)
        return;
    memset(r, 0, sizeof(*r));
    r->next_id = 2;
}

void
playos_profiles_registry_free(struct playos_profile_registry *r)
{
    if (!r)
        return;
    free(r->profiles);
    memset(r, 0, sizeof(*r));
}

int
playos_profiles_registry_default(struct playos_profile_registry *r,
                                 long long now)
{
    struct playos_profile *p;

    if (!r)
        return -1;
    playos_profiles_registry_init(r);
    snprintf(r->active, sizeof(r->active), "default");
    r->next_id = 2;
    p = playos_profiles_add(r);
    if (!p) {
        playos_profiles_registry_free(r);
        return -1;
    }
    snprintf(p->id, sizeof(p->id), "default");
    snprintf(p->name, sizeof(p->name), "Player 1");
    snprintf(p->color, sizeof(p->color), "blue");
    p->created_at = now;
    p->last_active_at = now;
    return 0;
}

struct playos_profile *
playos_profiles_find(struct playos_profile_registry *r, const char *id)
{
    if (!r || !id)
        return NULL;
    for (size_t i = 0; i < r->count; i++) {
        if (strcmp(r->profiles[i].id, id) == 0)
            return &r->profiles[i];
    }
    return NULL;
}

struct playos_profile *
playos_profiles_add(struct playos_profile_registry *r)
{
    if (!r)
        return NULL;
    if (r->count == r->cap) {
        size_t ncap = r->cap ? r->cap * 2 : 8;
        struct playos_profile *np = realloc(r->profiles, ncap * sizeof(*np));
        if (!np)
            return NULL;
        r->profiles = np;
        r->cap = ncap;
    }
    memset(&r->profiles[r->count], 0, sizeof(r->profiles[r->count]));
    return &r->profiles[r->count++];
}

int
playos_profiles_remove(struct playos_profile_registry *r, const char *id)
{
    if (!r || !id)
        return -1;
    for (size_t i = 0; i < r->count; i++) {
        if (strcmp(r->profiles[i].id, id) == 0) {
            memmove(&r->profiles[i], &r->profiles[i + 1],
                    (r->count - i - 1) * sizeof(r->profiles[i]));
            r->count--;
            return 0;
        }
    }
    return -1;
}

int
playos_profiles_resolve_active(struct playos_profile_registry *r)
{
    struct playos_profile *p;

    if (!r)
        return -1;
    if (strcmp(r->active, "guest") == 0)
        return 0;
    p = playos_profiles_find(r, r->active);
    if (p)
        return 0;
    p = playos_profiles_find(r, "default");
    if (p) {
        snprintf(r->active, sizeof(r->active), "default");
        return 0;
    }
    if (r->count > 0) {
        snprintf(r->active, sizeof(r->active), "%s", r->profiles[0].id);
        return 0;
    }
    snprintf(r->active, sizeof(r->active), "guest");
    return 0;
}

/* ── JSON helpers ────────────────────────────────────────────────── */

static const char *
skip_ws(const char *p)
{
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
        p++;
    return p;
}

int
playos_profiles_json_escape(const char *in, char *out, size_t outsz)
{
    size_t o = 0;

    if (!in || !out || outsz == 0)
        return -1;
    for (const unsigned char *s = (const unsigned char *)in; *s; s++) {
        const char *esc = NULL;
        char tmp[8];
        if (*s == '"')
            esc = "\\\"";
        else if (*s == '\\')
            esc = "\\\\";
        else if (*s == '\n')
            esc = "\\n";
        else if (*s == '\r')
            esc = "\\r";
        else if (*s == '\t')
            esc = "\\t";
        else if (*s < 0x20) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", *s);
            esc = tmp;
        }
        if (esc) {
            size_t n = strlen(esc);
            if (o + n >= outsz)
                return -1;
            memcpy(out + o, esc, n);
            o += n;
        } else {
            if (o + 1 >= outsz)
                return -1;
            out[o++] = (char)*s;
        }
    }
    out[o] = '\0';
    return (int)o;
}

static int
hexval(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int
parse_json_string(const char **pp, char *out, size_t outsz)
{
    const char *p = *pp;
    size_t o = 0;

    p = skip_ws(p);
    if (!p || *p != '"')
        return -1;
    p++;
    while (*p && *p != '"') {
        unsigned char c;
        if (*p == '\\') {
            p++;
            if (!*p)
                return -1;
            switch (*p) {
            case '"':  c = '"';  p++; break;
            case '\\': c = '\\'; p++; break;
            case '/':  c = '/';  p++; break;
            case 'b':  c = '\b'; p++; break;
            case 'f':  c = '\f'; p++; break;
            case 'n':  c = '\n'; p++; break;
            case 'r':  c = '\r'; p++; break;
            case 't':  c = '\t'; p++; break;
            case 'u': {
                int h0, h1, h2, h3;
                unsigned int cp;
                if (!p[1] || !p[2] || !p[3] || !p[4])
                    return -1;
                h0 = hexval(p[1]); h1 = hexval(p[2]);
                h2 = hexval(p[3]); h3 = hexval(p[4]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0)
                    return -1;
                cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                p += 5;
                if (cp < 0x80) {
                    c = (unsigned char)cp;
                } else if (cp < 0x800) {
                    if (out) {
                        if (o + 2 >= outsz) return -1;
                        out[o++] = (char)(0xC0 | (cp >> 6));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        o += 2;
                    }
                    continue;
                } else {
                    if (out) {
                        if (o + 3 >= outsz) return -1;
                        out[o++] = (char)(0xE0 | (cp >> 12));
                        out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[o++] = (char)(0x80 | (cp & 0x3F));
                    } else {
                        o += 3;
                    }
                    continue;
                }
                break;
            }
            default:
                return -1;
            }
        } else {
            c = (unsigned char)*p++;
        }
        if (out) {
            if (o + 1 >= outsz)
                return -1;
            out[o++] = (char)c;
        } else {
            o++;
        }
    }
    if (*p != '"')
        return -1;
    p++;
    if (out && outsz > 0)
        out[o < outsz ? o : outsz - 1] = '\0';
    *pp = p;
    return (int)o;
}

static int
skip_json_value(const char **pp, int depth)
{
    const char *p = *pp;

    if (depth > 8)
        return -1;
    p = skip_ws(p);
    if (!p)
        return -1;
    if (*p == '"') {
        if (parse_json_string(pp, NULL, 0) < 0)
            return -1;
        return 0;
    }
    if (*p == '{' || *p == '[') {
        char close = (*p == '{') ? '}' : ']';
        p++;
        p = skip_ws(p);
        if (*p == close) {
            *pp = p + 1;
            return 0;
        }
        for (;;) {
            p = skip_ws(p);
            if (!p)
                return -1;
            if (close == '}') {
                if (parse_json_string(&p, NULL, 0) < 0)
                    return -1;
                p = skip_ws(p);
                if (*p != ':')
                    return -1;
                p++;
            }
            if (skip_json_value(&p, depth + 1) < 0)
                return -1;
            p = skip_ws(p);
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == close) {
                *pp = p + 1;
                return 0;
            }
            return -1;
        }
    }
    if (strncmp(p, "true", 4) == 0) {
        *pp = p + 4;
        return 0;
    }
    if (strncmp(p, "false", 5) == 0) {
        *pp = p + 5;
        return 0;
    }
    if (strncmp(p, "null", 4) == 0) {
        *pp = p + 4;
        return 0;
    }
    {
        char *end = NULL;
        (void)strtoll(p, &end, 10);
        if (!end || end == p)
            return -1;
        *pp = end;
        return 0;
    }
}

static int
parse_json_int(const char **pp, long long *out)
{
    const char *p = skip_ws(*pp);
    char *end = NULL;
    long long v;

    if (!p)
        return -1;
    errno = 0;
    v = strtoll(p, &end, 10);
    if (errno != 0 || end == p)
        return -1;
    if (out)
        *out = v;
    *pp = end;
    return 0;
}

int
playos_profiles_json_get_string(const char *json, const char *key,
                                char *out, size_t outsz)
{
    char needle[80];
    const char *p;

    if (!json || !key || !out || outsz == 0)
        return -1;
    if (snprintf(needle, sizeof(needle), "\"%s\"", key) >= (int)sizeof(needle))
        return -1;
    p = strstr(json, needle);
    if (!p)
        return -1;
    p = skip_ws(p + strlen(needle));
    if (*p != ':')
        return -1;
    p = skip_ws(p + 1);
    if (*p != '"')
        return -1;
    if (parse_json_string(&p, out, outsz) < 0)
        return -1;
    return 0;
}

/* ── Persistence ─────────────────────────────────────────────────── */

static int
fsync_dir_of(const char *path)
{
    char dir[PATH_MAX];
    const char *slash = strrchr(path, '/');
    int fd;

    if (!slash)
        snprintf(dir, sizeof(dir), ".");
    else if (slash == path)
        snprintf(dir, sizeof(dir), "/");
    else {
        size_t n = (size_t)(slash - path);
        if (n >= sizeof(dir))
            return -1;
        memcpy(dir, path, n);
        dir[n] = '\0';
    }
    fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fd < 0)
        return -1;
    (void)fsync(fd);
    close(fd);
    return 0;
}

static int
ensure_dir_mode(const char *path, mode_t mode)
{
    char buf[PATH_MAX];
    size_t len;

    if (!path || !path[0])
        return -1;
    len = strlen(path);
    if (len >= sizeof(buf))
        return -1;
    memcpy(buf, path, len + 1);
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        if (mkdir(buf, 0755) != 0) {
            struct stat st;
            if (errno != EEXIST || stat(buf, &st) != 0 || !S_ISDIR(st.st_mode))
                return -1;
        }
        *p = '/';
    }
    if (mkdir(buf, mode) != 0) {
        struct stat st;
        if (errno != EEXIST || stat(buf, &st) != 0 || !S_ISDIR(st.st_mode))
            return -1;
    }
    return 0;
}

static int
copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    FILE *out;
    char buf[4096];
    size_t n;
    int ok = 0;

    if (!in)
        return -1;
    out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            unlink(dst);
            return -1;
        }
    }
    if (ferror(in))
        ok = -1;
    if (fclose(out) != 0)
        ok = -1;
    fclose(in);
    if (ok != 0)
        unlink(dst);
    return ok;
}

static int
format_registry_json(const struct playos_profile_registry *r, char *out,
                     size_t outsz)
{
    size_t o = 0;
    int n;

    n = snprintf(out, outsz, "{\"v\":1,\"active\":\"");
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    o = (size_t)n;
    {
        char esc[128];
        if (playos_profiles_json_escape(r->active, esc, sizeof(esc)) < 0)
            return -1;
        n = snprintf(out + o, outsz - o, "%s", esc);
        if (n < 0 || (size_t)n >= outsz - o)
            return -1;
        o += (size_t)n;
    }
    n = snprintf(out + o, outsz - o, "\",\"next_id\":%d,\"profiles\":[",
                 r->next_id);
    if (n < 0 || (size_t)n >= outsz - o)
        return -1;
    o += (size_t)n;

    for (size_t i = 0; i < r->count; i++) {
        char pbuf[512];
        int pn = playos_profiles_format_profile(&r->profiles[i], pbuf,
                                                sizeof(pbuf));
        if (pn < 0)
            return -1;
        n = snprintf(out + o, outsz - o, "%s%s", i ? "," : "", pbuf);
        if (n < 0 || (size_t)n >= outsz - o)
            return -1;
        o += (size_t)n;
    }
    n = snprintf(out + o, outsz - o, "]}\n");
    if (n < 0 || (size_t)n >= outsz - o)
        return -1;
    o += (size_t)n;
    return (int)o;
}

int
playos_profiles_format_profile(const struct playos_profile *p, char *out,
                               size_t outsz)
{
    char id[128], name[256], color[64], linked[256];
    int n;

    if (!p || !out || outsz == 0)
        return -1;
    if (playos_profiles_json_escape(p->id, id, sizeof(id)) < 0 ||
        playos_profiles_json_escape(p->name, name, sizeof(name)) < 0 ||
        playos_profiles_json_escape(p->color, color, sizeof(color)) < 0 ||
        playos_profiles_json_escape(p->linked_account_id, linked,
                                    sizeof(linked)) < 0)
        return -1;
    if (p->linked_account_id[0]) {
        n = snprintf(out, outsz,
                     "{\"id\":\"%s\",\"name\":\"%s\",\"color\":\"%s\","
                     "\"created_at\":%lld,\"last_active_at\":%lld,"
                     "\"linked_account_id\":\"%s\"}",
                     id, name, color, p->created_at, p->last_active_at, linked);
    } else {
        n = snprintf(out, outsz,
                     "{\"id\":\"%s\",\"name\":\"%s\",\"color\":\"%s\","
                     "\"created_at\":%lld,\"last_active_at\":%lld,"
                     "\"linked_account_id\":null}",
                     id, name, color, p->created_at, p->last_active_at);
    }
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return n;
}

int
playos_profiles_format_list(const struct playos_profile_registry *r,
                            char *out, size_t outsz)
{
    char active[128];
    size_t o = 0;
    int n;

    if (!r || !out || outsz == 0)
        return -1;
    if (playos_profiles_json_escape(r->active, active, sizeof(active)) < 0)
        return -1;
    n = snprintf(out, outsz,
                 "{\"v\":1,\"type\":\"ProfilesReport\",\"active\":\"%s\","
                 "\"profiles\":[", active);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    o = (size_t)n;
    for (size_t i = 0; i < r->count; i++) {
        char pbuf[512];
        int pn = playos_profiles_format_profile(&r->profiles[i], pbuf,
                                                sizeof(pbuf));
        if (pn < 0)
            return -1;
        n = snprintf(out + o, outsz - o, "%s%s", i ? "," : "", pbuf);
        if (n < 0 || (size_t)n >= outsz - o)
            return -1;
        o += (size_t)n;
    }
    n = snprintf(out + o, outsz - o, "]}");
    if (n < 0 || (size_t)n >= outsz - o)
        return -1;
    o += (size_t)n;
    return (int)o;
}

static int
parse_profile_object(const char **pp, struct playos_profile *p)
{
    const char *q = *pp;

    memset(p, 0, sizeof(*p));
    p->last_active_at = -1; /* absent in older registries -> fallback below */
    q = skip_ws(q);
    if (!q || *q != '{')
        return -1;
    q++;
    q = skip_ws(q);
    if (*q == '}') {
        *pp = q + 1;
        if (p->last_active_at < 0)
            p->last_active_at = p->created_at;
        return 0;
    }
    for (;;) {
        char key[64];
        q = skip_ws(q);
        if (parse_json_string(&q, key, sizeof(key)) < 0)
            return -1;
        q = skip_ws(q);
        if (*q != ':')
            return -1;
        q++;
        q = skip_ws(q);
        if (strcmp(key, "id") == 0) {
            if (parse_json_string(&q, p->id, sizeof(p->id)) < 0)
                return -1;
        } else if (strcmp(key, "name") == 0) {
            if (parse_json_string(&q, p->name, sizeof(p->name)) < 0)
                return -1;
        } else if (strcmp(key, "color") == 0) {
            if (parse_json_string(&q, p->color, sizeof(p->color)) < 0)
                return -1;
        } else if (strcmp(key, "created_at") == 0) {
            if (parse_json_int(&q, &p->created_at) < 0)
                return -1;
        } else if (strcmp(key, "last_active_at") == 0) {
            if (parse_json_int(&q, &p->last_active_at) < 0)
                return -1;
        } else if (strcmp(key, "linked_account_id") == 0) {
            if (*q == 'n') {
                if (strncmp(q, "null", 4) != 0)
                    return -1;
                q += 4;
                p->linked_account_id[0] = '\0';
            } else {
                if (parse_json_string(&q, p->linked_account_id,
                                      sizeof(p->linked_account_id)) < 0)
                    return -1;
            }
        } else {
            if (skip_json_value(&q, 1) < 0)
                return -1;
        }
        q = skip_ws(q);
        if (*q == ',') {
            q++;
            continue;
        }
        if (*q == '}') {
            *pp = q + 1;
            if (p->last_active_at < 0)
                p->last_active_at = p->created_at;
            return 0;
        }
        return -1;
    }
}

static int
parse_registry_json(const char *json, struct playos_profile_registry *r)
{
    const char *p = skip_ws(json);

    playos_profiles_registry_init(r);
    if (!p || *p != '{')
        return -1;
    p++;
    p = skip_ws(p);
    if (*p == '}')
        return -1;
    for (;;) {
        char key[64];
        p = skip_ws(p);
        if (parse_json_string(&p, key, sizeof(key)) < 0)
            goto fail;
        p = skip_ws(p);
        if (*p != ':')
            goto fail;
        p++;
        p = skip_ws(p);
        if (strcmp(key, "active") == 0) {
            if (parse_json_string(&p, r->active, sizeof(r->active)) < 0)
                goto fail;
        } else if (strcmp(key, "next_id") == 0) {
            long long v = 0;
            if (parse_json_int(&p, &v) < 0 || v < 1 || v > 1000000)
                goto fail;
            r->next_id = (int)v;
        } else if (strcmp(key, "profiles") == 0) {
            if (*p != '[')
                goto fail;
            p++;
            p = skip_ws(p);
            if (*p == ']') {
                p++;
            } else {
                for (;;) {
                    struct playos_profile *np;
                    p = skip_ws(p);
                    if (*p != '{')
                        goto fail;
                    np = playos_profiles_add(r);
                    if (!np)
                        goto fail;
                    if (parse_profile_object(&p, np) < 0)
                        goto fail;
                    if (!playos_profile_id_valid(np->id) ||
                        !playos_profile_name_valid(np->name) ||
                        !playos_profile_color_valid(np->color))
                        goto fail;
                    p = skip_ws(p);
                    if (*p == ',') {
                        p++;
                        continue;
                    }
                    if (*p == ']') {
                        p++;
                        break;
                    }
                    goto fail;
                }
            }
        } else {
            if (skip_json_value(&p, 1) < 0)
                goto fail;
        }
        p = skip_ws(p);
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p == '}') {
            p++;
            break;
        }
        goto fail;
    }
    if (!r->active[0]) {
        if (playos_profiles_resolve_active(r) != 0)
            goto fail;
    }
    if (r->next_id < 1)
        r->next_id = 2;
    return 0;

fail:
    playos_profiles_registry_free(r);
    return -1;
}

static int
load_file(const char *path, struct playos_profile_registry *r)
{
    FILE *f;
    char *buf;
    size_t n;
    int rc;

    f = fopen(path, "rb");
    if (!f)
        return -1;
    buf = malloc(PROFILE_MAX_JSON + 1);
    if (!buf) {
        fclose(f);
        return -1;
    }
    n = fread(buf, 1, PROFILE_MAX_JSON, f);
    fclose(f);
    if (n == 0) {
        free(buf);
        return -1;
    }
    buf[n] = '\0';
    rc = parse_registry_json(buf, r);
    free(buf);
    return rc;
}

int
playos_profiles_load(struct playos_profile_registry *r, const char *path)
{
    char bak[PATH_MAX], bad[PATH_MAX];

    if (!r || !path)
        return -1;
    if (load_file(path, r) == 0)
        return 0;
    snprintf(bad, sizeof(bad), "%s.bad", path);
    snprintf(bak, sizeof(bak), "%s.bak", path);
    if (access(path, F_OK) == 0)
        (void)rename(path, bad);
    if (load_file(bak, r) == 0)
        return 0;
    return -1;
}

int
playos_profiles_save(const struct playos_profile_registry *r, const char *path)
{
    char tmp[PATH_MAX], bak[PATH_MAX];
    char *buf;
    int len;
    FILE *f;
    int fd;
    int ok;

    if (!r || !path)
        return -1;
    buf = malloc(PROFILE_MAX_JSON + 1);
    if (!buf)
        return -1;
    len = format_registry_json(r, buf, PROFILE_MAX_JSON + 1);
    if (len < 0) {
        free(buf);
        return -1;
    }
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp) ||
        snprintf(bak, sizeof(bak), "%s.bak", path) >= (int)sizeof(bak)) {
        free(buf);
        return -1;
    }
    {
        char dir[PATH_MAX];
        const char *slash = strrchr(path, '/');
        if (slash) {
            size_t n = (size_t)(slash - path);
            if (n >= sizeof(dir)) {
                free(buf);
                return -1;
            }
            memcpy(dir, path, n);
            dir[n] = '\0';
            if (ensure_dir_mode(dir, 0755) != 0) {
                free(buf);
                return -1;
            }
        }
    }
    if (access(path, F_OK) == 0)
        (void)copy_file(path, bak);

    f = fopen(tmp, "wb");
    if (!f) {
        free(buf);
        return -1;
    }
    ok = (fwrite(buf, 1, (size_t)len, f) == (size_t)len);
    if (ok)
        (void)fflush(f);
    fd = fileno(f);
    if (ok && fd >= 0)
        ok = (fsync(fd) == 0);
    if (fclose(f) != 0)
        ok = 0;
    free(buf);
    if (!ok) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    (void)fsync_dir_of(path);
    return 0;
}

/* ── Filesystem helpers ──────────────────────────────────────────── */

int
playos_profiles_dir(char *out, size_t outsz, const char *root,
                    const char *profile_id, const char *sub)
{
    int n;

    if (!out || !outsz || !root || !playos_profile_id_valid(profile_id))
        return -1;
    if (sub && sub[0])
        n = snprintf(out, outsz, "%s/profiles/%s/%s", root, profile_id, sub);
    else
        n = snprintf(out, outsz, "%s/profiles/%s", root, profile_id);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return 0;
}

int
playos_profiles_ensure_dirs(const char *root, const char *profile_id)
{
    static const char *const subs[] = {
        NULL, "saves", "cache", "screenshots", "settings"
    };
    char path[PATH_MAX];

    if (!root || !playos_profile_id_valid(profile_id))
        return -1;
    for (size_t i = 0; i < sizeof(subs) / sizeof(subs[0]); i++) {
        if (playos_profiles_dir(path, sizeof(path), root, profile_id,
                                subs[i]) != 0)
            return -1;
        if (ensure_dir_mode(path, 0755) != 0)
            return -1;
    }
    return 0;
}

static int
remove_tree(const char *path)
{
    DIR *dir;
    struct dirent *ent;
    int rc = 0;

    dir = opendir(path);
    if (!dir)
        return errno == ENOENT ? 0 : -1;
    while ((ent = readdir(dir)) != NULL) {
        char child[PATH_MAX];
        struct stat st;
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name) >=
            (int)sizeof(child)) {
            rc = -1;
            continue;
        }
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            if (remove_tree(child) != 0)
                rc = -1;
        } else if (unlink(child) != 0 && errno != ENOENT) {
            rc = -1;
        }
    }
    closedir(dir);
    if (rmdir(path) != 0 && errno != ENOENT)
        rc = -1;
    return rc;
}

int
playos_profiles_delete_dir(const char *root, const char *profile_id)
{
    char path[PATH_MAX];

    if (!root || !playos_profile_id_valid(profile_id))
        return -1;
    if (playos_profiles_dir(path, sizeof(path), root, profile_id, NULL) != 0)
        return -1;
    return remove_tree(path);
}

int
playos_profiles_wipe_guest(const char *root)
{
    if (playos_profiles_delete_dir(root, "guest") != 0)
        return -1;
    return 0;
}

static int
move_dir_merge(const char *src, const char *dst)
{
    DIR *dir;
    struct dirent *ent;

    dir = opendir(src);
    if (!dir)
        return errno == ENOENT ? 0 : -1;
    while ((ent = readdir(dir)) != NULL) {
        char s[PATH_MAX], d[PATH_MAX];
        struct stat st;
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        if (snprintf(s, sizeof(s), "%s/%s", src, ent->d_name) >=
                (int)sizeof(s) ||
            snprintf(d, sizeof(d), "%s/%s", dst, ent->d_name) >=
                (int)sizeof(d)) {
            closedir(dir);
            return -1;
        }
        if (lstat(d, &st) != 0) {
            if (rename(s, d) != 0) {
                closedir(dir);
                return -1;
            }
            continue;
        }
        /* Target exists: preserve both. Move the incoming entry aside. */
        {
            int moved = 0;
            for (int n = 1; n < 1000 && !moved; n++) {
                char alt[PATH_MAX];
                int an;
                if (n == 1)
                    an = snprintf(alt, sizeof(alt), "%s.migrated", d);
                else
                    an = snprintf(alt, sizeof(alt), "%s.migrated.%d", d, n);
                if (an < 0 || (size_t)an >= sizeof(alt)) {
                    closedir(dir);
                    return -1;
                }
                if (access(alt, F_OK) != 0) {
                    if (rename(s, alt) == 0)
                        moved = 1;
                    else {
                        closedir(dir);
                        return -1;
                    }
                }
            }
            if (!moved) {
                closedir(dir);
                return -1;
            }
        }
    }
    closedir(dir);
    if (rmdir(src) != 0 && errno != ENOENT)
        return -1;
    return 0;
}

static int
move_kind(const char *root, const char *kind)
{
    char src[PATH_MAX], dst[PATH_MAX];
    struct stat st_src, st_dst;
    int n;

    n = snprintf(src, sizeof(src), "%s/%s", root, kind);
    if (n < 0 || (size_t)n >= sizeof(src))
        return -1;
    n = snprintf(dst, sizeof(dst), "%s/profiles/default/%s", root, kind);
    if (n < 0 || (size_t)n >= sizeof(dst))
        return -1;
    if (lstat(src, &st_src) != 0) {
        if (errno == ENOENT)
            return ensure_dir_mode(dst, 0755);
        return -1;
    }
    if (lstat(dst, &st_dst) != 0) {
        if (rename(src, dst) == 0)
            return 0;
        /* Target may have appeared concurrently; fall through to merge. */
        if (errno != EEXIST && errno != ENOTEMPTY && errno != EISDIR)
            return -1;
        if (ensure_dir_mode(dst, 0755) != 0)
            return -1;
    } else if (!S_ISDIR(st_dst.st_mode)) {
        return -1;
    }
    if (!S_ISDIR(st_src.st_mode))
        return -1;
    return move_dir_merge(src, dst);
}

int
playos_profiles_migrate(const char *root)
{
    char marker[PATH_MAX];
    char regpath[PATH_MAX];
    struct playos_profile_registry r;
    int n;
    FILE *mf;

    if (!root)
        return -1;
    if (snprintf(marker, sizeof(marker), "%s/profiles/%s", root,
                 PROFILE_IDX_MARKER) >= (int)sizeof(marker))
        return -1;
    if (access(marker, F_OK) == 0)
        return 0;

    {
        char pdir[PATH_MAX];
        if (snprintf(pdir, sizeof(pdir), "%s/profiles", root) >=
                (int)sizeof(pdir) ||
            ensure_dir_mode(pdir, 0755) != 0)
            return -1;
    }
    if (playos_profiles_ensure_dirs(root, "default") != 0)
        return -1;
    if (move_kind(root, "saves") != 0 ||
        move_kind(root, "cache") != 0 ||
        move_kind(root, "screenshots") != 0)
        return -1;

    n = snprintf(regpath, sizeof(regpath), "%s/config/profiles.json", root);
    if (n < 0 || (size_t)n >= sizeof(regpath))
        return -1;
    if (playos_profiles_load(&r, regpath) != 0) {
        if (playos_profiles_registry_default(&r, (long long)time(NULL)) != 0)
            return -1;
        if (playos_profiles_save(&r, regpath) != 0) {
            playos_profiles_registry_free(&r);
            return -1;
        }
    }
    playos_profiles_registry_free(&r);

    /* Marker last: a failure above leaves it absent so the next boot retries. */
    {
        char tmp[PATH_MAX];
        if (snprintf(tmp, sizeof(tmp), "%s.tmp", marker) >= (int)sizeof(tmp))
            return -1;
        mf = fopen(tmp, "w");
        if (!mf)
            return -1;
        if (fputs("1\n", mf) < 0 || fflush(mf) != 0) {
            fclose(mf);
            unlink(tmp);
            return -1;
        }
        (void)fsync(fileno(mf));
        if (fclose(mf) != 0 || rename(tmp, marker) != 0) {
            unlink(tmp);
            return -1;
        }
        (void)fsync_dir_of(marker);
    }
    return 0;
}

int
playos_profiles_boot(struct playos_init_state *s)
{
    const char *root = "/data";
    char regpath[PATH_MAX];
    struct playos_profile_registry r;
    int rc = 0;

    if (!s)
        return -1;
    snprintf(s->profile_id, sizeof(s->profile_id), "default");

    if (playos_profiles_migrate(root) != 0)
        rc = -1;

    if (snprintf(regpath, sizeof(regpath), "%s/config/profiles.json", root) >=
        (int)sizeof(regpath))
        return -1;
    if (playos_profiles_load(&r, regpath) != 0) {
        if (playos_profiles_registry_default(&r, (long long)time(NULL)) != 0)
            return -1;
        if (playos_profiles_save(&r, regpath) != 0)
            rc = -1;
    }
    (void)playos_profiles_resolve_active(&r);

    /* Guest is always ephemeral: wipe at boot before the picker appears. */
    if (playos_profiles_wipe_guest(root) != 0)
        rc = -1;

    if (playos_profiles_ensure_dirs(root, r.active) != 0)
        rc = -1;
    snprintf(s->profile_id, sizeof(s->profile_id), "%s", r.active);
    playos_profiles_registry_free(&r);
    return rc;
}
