/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/device_profile.c — device profile identity reader (Sprint 88)
 *
 * Minimal, dependency-free extraction of schema_version and device.id from
 * the installed device-profile.json, plus a SHA-256 digest of the exact file
 * bytes. Static PID 1 stays free of libplayos and external JSON libraries.
 */
#include <stdio.h>
#include <string.h>

#include "playos-init/device_profile.h"
#include "playos-init/sha256.h"

extern void playos_log_write(struct playos_init_state *s, const char *tag,
                             const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void set_fallback(struct playos_device_profile_status *out)
{
    memset(out, 0, sizeof(*out));
    out->valid = 0;
    out->schema_version = 0;
    snprintf(out->id, sizeof(out->id), "generic");
    out->hash[0] = '\0';
}

static int valid_profile_id(const char *id)
{
    size_t len;

    if (!id)
        return 0;
    len = strlen(id);
    if (len < 2 || len > 32)
        return 0;
    if (!((id[0] >= 'a' && id[0] <= 'z') ||
          (id[0] >= '0' && id[0] <= '9')))
        return 0;
    for (size_t i = 1; i < len; i++) {
        char c = id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return 0;
    }
    return 1;
}

/* Find "key" followed by optional whitespace and ':' in buf; return the
 * first character after ':'. NULL when absent. */
static const char *find_key_value(const char *buf, const char *key)
{
    char needle[48];
    int n = snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p;
    const char *end = buf + strlen(buf);

    if (n < 0 || (size_t)n >= sizeof(needle))
        return NULL;
    p = strstr(buf, needle);
    if (!p)
        return NULL;
    p += strlen(needle);
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
        p++;
    if (p >= end || *p != ':')
        return NULL;
    p++;
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
        p++;
    return p;
}

static int parse_bounded_int(const char *p, int *out)
{
    long v = 0;
    int digits = 0;

    if (!p)
        return -1;
    while (*p >= '0' && *p <= '9') {
        if (v > 100000L)
            return -1;
        v = v * 10 + (*p - '0');
        p++;
        digits++;
    }
    if (!digits)
        return -1;
    *out = (int)v;
    return 0;
}

static int parse_quoted_string(const char *p, char *out, size_t outsz)
{
    size_t n = 0;

    if (!p || *p != '"')
        return -1;
    p++;
    while (*p) {
        char c = *p++;
        if (c == '"') {
            if (n >= outsz)
                return -1;
            out[n] = '\0';
            return 0;
        }
        if (c == '\\' || (unsigned char)c < 0x20)
            return -1;
        if (n + 1 >= outsz)
            return -1;
        out[n++] = c;
    }
    return -1;
}

/* Extract device.id from within the top-level "device" object. */
static int extract_device_id(const char *buf, char *out, size_t outsz)
{
    const char *p = find_key_value(buf, "device");
    const char *end;

    if (!p || *p != '{')
        return -1;
    end = p + 1;
    /* The canonical device object is small and has no nested objects. */
    while (*end && *end != '}')
        end++;
    if (*end != '}')
        return -1;

    const char *idp = NULL;
    for (const char *q = p + 1; q < end; q++) {
        if (*q != '"' || (q > p + 1 && *(q - 1) == '\\'))
            continue;
        if (q + 5 < end && strncmp(q, "\"id\"", 4) == 0) {
            const char *r = q + 4;
            while (r < end && (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r'))
                r++;
            if (r < end && *r == ':') {
                r++;
                while (r < end && (*r == ' ' || *r == '\t' || *r == '\n' || *r == '\r'))
                    r++;
                idp = r;
                break;
            }
        }
    }
    if (!idp || idp >= end)
        return -1;
    return parse_quoted_string(idp, out, outsz);
}

int playos__device_profile_read_file(const char *path,
                                     struct playos_device_profile_status *out)
{
    char buf[PLAYOS_DEVICE_PROFILE_MAX_BYTES + 1];
    FILE *f;
    size_t n;

    if (!out)
        return -1;
    set_fallback(out);

    if (!path)
        return -1;
    f = fopen(path, "rb");
    if (!f)
        return -1;
    n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n == 0 || n > PLAYOS_DEVICE_PROFILE_MAX_BYTES)
        return -1;
    buf[n] = '\0';

    /* Reject binary content / embedded NULs. */
    if (strlen(buf) != n)
        return -1;

    int schema = 0;
    if (parse_bounded_int(find_key_value(buf, "schema_version"), &schema) != 0 ||
        schema != 1)
        return -1;

    char id[32];
    if (extract_device_id(buf, id, sizeof(id)) != 0 || !valid_profile_id(id))
        return -1;

    unsigned char digest[32];
    sha256_ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, (const unsigned char *)buf, n);
    sha256_final(&ctx, digest);
    sha256_hex(digest, sizeof(digest), out->hash);

    out->valid = 1;
    out->schema_version = schema;
    snprintf(out->id, sizeof(out->id), "%s", id);
    return 0;
}

void playos_device_profile_init(struct playos_init_state *s)
{
    struct playos_device_profile_status st;

    if (!s)
        return;

    int rc = playos__device_profile_read_file(PLAYOS_DEVICE_PROFILE_PATH, &st);
    s->device_profile_valid = st.valid;
    s->device_profile_schema = st.schema_version;
    snprintf(s->device_profile_id, sizeof(s->device_profile_id), "%s", st.id);
    snprintf(s->device_profile_hash, sizeof(s->device_profile_hash), "%s", st.hash);

    if (rc == 0) {
        playos_log_write(s, "device",
                         "device profile id=%s schema_version=%d sha256=%s",
                         st.id, st.schema_version, st.hash);
    } else {
        playos_log_write(s, "device",
                         "WARN: device profile missing or invalid (%s); using generic fallback",
                         PLAYOS_DEVICE_PROFILE_PATH);
    }
}
