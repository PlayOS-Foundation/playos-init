/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/update.c — Immutable update bundles (Sprint 11)
 *
 * verify-only parsing is deliberately side-effect free so it can run under
 * the host test suite; update_apply() is the privileged path that writes
 * to the inactive boot partition and flips the A/B slot.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/types.h>

#include "playos-init/update.h"
#include "playos-init/update_key.h"
#include "playos-init/security.h"
#include "playos-init/sha256.h"
#include "playos-init/boot_slot.h"
#include "playos-init/mount.h"

/* ── Little-endian decoding ───────────────────────────────────────── */

static inline uint32_t le32_dec(const unsigned char *p)
{
    return ((uint32_t)p[0])
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

/* ── Hex / constant-time helpers ──────────────────────────────────── */

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex_decode(const char *hex, size_t hex_len, unsigned char *out,
                      size_t out_len)
{
    if (hex_len != out_len * 2)
        return -1;

    for (size_t i = 0; i < out_len; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

static int const_time_eq(const unsigned char *a, const unsigned char *b,
                         size_t n)
{
    unsigned char d = 0;
    for (size_t i = 0; i < n; i++)
        d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

/* ── Minimal JSON header parsing ──────────────────────────────────── */

static int json_string(const char *json, const char *key, char *out,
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
    return 0;
}

static int json_u64(const char *json, const char *key, uint64_t *out)
{
    if (!json || !key || !out)
        return -1;

    char needle[64];
    int n = snprintf(needle, sizeof(needle), "\"%s\"", key);
    if (n < 0 || (size_t)n >= sizeof(needle))
        return -1;

    const char *p = strstr(json, needle);
    if (!p)
        return -1;
    p = strchr(p, ':');
    if (!p)
        return -1;
    p++;

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
        p++;

    char *end = NULL;
    unsigned long long v = strtoull(p, &end, 10);
    if (end == p)
        return -1;

    *out = (uint64_t)v;
    return 0;
}

/* ── Verification ─────────────────────────────────────────────────── */

static int
parse_payloads_v2(const char *header, uint64_t base, struct update_info *out,
                  uint64_t *total)
{
    const char *p = strstr(header, "\"payloads\"");
    if (!p)
        return -1;
    p = strchr(p, '[');
    if (!p)
        return -1;
    p++;

    int n = 0;
    uint64_t offset = base;
    while (n < 2) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')
            p++;
        if (*p == ']' || *p == '\0')
            break;
        if (*p != '{')
            return -1;
        const char *end = strchr(p, '}');
        if (!end)
            return -1;
        size_t len = (size_t)(end - p) + 1;
        if (len >= 512)
            return -1;
        char obj[512];
        memcpy(obj, p, len);
        obj[len] = '\0';

        struct update_payload *pl = &out->payloads[n];
        if (json_string(obj, "kind", pl->kind, sizeof(pl->kind)) != 0 ||
            json_u64(obj, "size", &pl->size) != 0 ||
            json_string(obj, "sha256", pl->sha256, sizeof(pl->sha256)) != 0 ||
            strlen(pl->sha256) != 64 || pl->size == 0)
            return -1;
        pl->offset = offset;
        offset += pl->size;
        n++;
        p = end + 1;
    }
    if (n != 2)
        return -1;

    int rootfs = -1, boot = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp(out->payloads[i].kind, "rootfs") == 0)
            rootfs = i;
        else if (strcmp(out->payloads[i].kind, "boot") == 0)
            boot = i;
        else
            return -1;
    }
    if (rootfs < 0 || boot < 0)
        return -1;

    out->payload_count = 2;
    out->payload_size = out->payloads[rootfs].size;
    out->payload_offset = out->payloads[rootfs].offset;
    snprintf(out->payload_sha256, sizeof(out->payload_sha256), "%s",
             out->payloads[rootfs].sha256);
    *total = offset - base;
    return 0;
}

/* Hash one payload from the bundle and compare it with the header's hex digest.
 * `hmac`, when non-NULL, is fed the same bytes (the v1/v2 whole-file HMAC). */
static int
stream_payload_hash(int fd, const struct update_payload *pl,
                    sha256_hmac_ctx *hmac)
{
    unsigned char buf[65536];
    sha256_ctx ctx;
    uint64_t remaining = pl->size;
    off_t pos = (off_t)pl->offset;

    sha256_init(&ctx);
    while (remaining > 0) {
        size_t want = remaining < (uint64_t)sizeof(buf)
                    ? (size_t)remaining : sizeof(buf);
        ssize_t got = pread(fd, buf, want, pos);
        if (got != (ssize_t)want)
            return -1;
        sha256_update(&ctx, buf, (size_t)got);
        if (hmac)
            sha256_hmac_update(hmac, buf, (size_t)got);
        remaining -= (uint64_t)got;
        pos += got;
    }

    {
        unsigned char digest[32], expected[32];

        sha256_final(&ctx, digest);
        if (hex_decode(pl->sha256, 64, expected, 32) != 0 ||
            !const_time_eq(digest, expected, 32))
            return -1;
    }
    return 0;
}

/* v3: signature over the header bytes, then the payload hashes the header
 * commits to. The signature is checked before any payload is read, and the
 * exact file length is required so truncation and trailing junk both fail. */
static int
verify_v3(int fd, const char *header, uint32_t header_len,
          const struct stat *st, uint64_t base, struct update_info *out,
          const unsigned char pk[32])
{
    unsigned char sig_len_bytes[4];
    unsigned char sig[PLAYOS_UPDATE_SIG_RAW_LEN];
    uint64_t total = 0;

    if (parse_payloads_v2(header, base, out, &total) != 0)
        return UPDATE_ERR_INVALID_BUNDLE;
    if (total == 0)
        return UPDATE_ERR_INVALID_BUNDLE;

    /* 8 magic+len, header, payloads, 4 sig_len, 64 signature */
    if ((uint64_t)st->st_size != 8 + (uint64_t)header_len + total + 4 +
                                     PLAYOS_UPDATE_SIG_RAW_LEN)
        return UPDATE_ERR_INVALID_BUNDLE;

    uint64_t prefix_len = base + total;
    if (pread(fd, sig_len_bytes, 4, (off_t)prefix_len) != 4)
        return UPDATE_ERR_INVALID_BUNDLE;
    if (le32_dec(sig_len_bytes) != PLAYOS_UPDATE_SIG_RAW_LEN)
        return UPDATE_ERR_INVALID_BUNDLE;
    if (pread(fd, sig, PLAYOS_UPDATE_SIG_RAW_LEN,
              (off_t)(prefix_len + 4)) != (ssize_t)PLAYOS_UPDATE_SIG_RAW_LEN)
        return UPDATE_ERR_INVALID_BUNDLE;

    if (playos_ed25519_verify(sig, (const unsigned char *)header, header_len,
                              pk) != 0)
        return UPDATE_ERR_SIGNATURE_INVALID;

    for (int i = 0; i < out->payload_count; i++)
        if (stream_payload_hash(fd, &out->payloads[i], NULL) != 0)
            return UPDATE_ERR_INVALID_BUNDLE;

    return UPDATE_OK;
}

int update_verify(const char *path, struct update_info *out)
{
    return update_verify_with_pk(path, out, PLAYOS_UPDATE_PUBLIC_KEY);
}

int update_verify_with_pk(const char *path, struct update_info *out,
                          const unsigned char pk[32])
{
    if (!path || !out || !pk)
        return UPDATE_ERR_INTERNAL;

    memset(out, 0, sizeof(*out));

    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return UPDATE_ERR_NOT_FOUND;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 8) {
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    unsigned char head[8];
    if (pread(fd, head, 8, 0) != 8) {
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }
    if (memcmp(head, PLAYOS_UPDATE_MAGIC, 4) != 0) {
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    uint32_t header_len = le32_dec(head + 4);
    if (header_len == 0 || header_len > PLAYOS_UPDATE_HEADER_MAX) {
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }
    if ((off_t)8 + header_len > st.st_size) {
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    char *header = malloc((size_t)header_len + 1);
    if (!header) {
        close(fd);
        return UPDATE_ERR_INTERNAL;
    }
    if (pread(fd, header, header_len, 8) != (ssize_t)header_len) {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }
    header[header_len] = '\0';

    char format[32];
    char version[64];
    char sig_alg[32];
    if (json_string(header, "format", format, sizeof(format)) != 0 ||
        json_string(header, "version", version, sizeof(version)) != 0 ||
        version[0] == '\0' ||
        json_string(header, "sig_alg", sig_alg, sizeof(sig_alg)) != 0) {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    uint64_t base = 8 + (uint64_t)header_len;
    uint64_t total = 0;

    /* v3: Ed25519 over the header, then the payload hashes it commits to. */
    if (strcmp(format, PLAYOS_UPDATE_FORMAT_V3) == 0) {
        int rc;

        if (strcmp(sig_alg, PLAYOS_UPDATE_SIG_ALG_V3) != 0) {
            free(header);
            close(fd);
            return UPDATE_ERR_INVALID_BUNDLE;
        }

        rc = verify_v3(fd, header, header_len, &st, base, out, pk);
        free(header);
        close(fd);
        if (rc != UPDATE_OK)
            return rc;

        snprintf(out->format, sizeof(out->format), "%s", format);
        snprintf(out->version, sizeof(out->version), "%s", version);
        snprintf(out->sig_alg, sizeof(out->sig_alg), "%s", sig_alg);
        return UPDATE_OK;
    }

    if (strcmp(sig_alg, "hmac-sha256-dev") != 0) {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    if (strcmp(format, "playosb-1") == 0) {
        uint64_t size = 0;
        char sha[65];
        if (json_u64(header, "payload_size", &size) != 0 ||
            json_string(header, "payload_sha256", sha, sizeof(sha)) != 0 ||
            strlen(sha) != 64 || size == 0) {
            free(header);
            close(fd);
            return UPDATE_ERR_INVALID_BUNDLE;
        }
        out->payload_count = 1;
        snprintf(out->payloads[0].kind, sizeof(out->payloads[0].kind),
                 "rootfs");
        out->payloads[0].size = size;
        out->payloads[0].offset = base;
        snprintf(out->payloads[0].sha256, sizeof(out->payloads[0].sha256),
                 "%s", sha);
        out->payload_size = size;
        out->payload_offset = base;
        snprintf(out->payload_sha256, sizeof(out->payload_sha256), "%s", sha);
        total = size;
    } else if (strcmp(format, "playosb-2") == 0) {
        if (parse_payloads_v2(header, base, out, &total) != 0) {
            free(header);
            close(fd);
            return UPDATE_ERR_INVALID_BUNDLE;
        }
    } else {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    if (total == 0 || base + total + 4 > (uint64_t)st.st_size) {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    uint64_t prefix_len = base + total;
    unsigned char slen[4];
    if (pread(fd, slen, 4, (off_t)prefix_len) != 4) {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }
    uint32_t sig_len = le32_dec(slen);
    if (sig_len != PLAYOS_UPDATE_SIG_HEX_LEN) {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }

    char sig_hex[65];
    if (pread(fd, sig_hex, sig_len, (off_t)(prefix_len + 4)) !=
        (ssize_t)sig_len) {
        free(header);
        close(fd);
        return UPDATE_ERR_INVALID_BUNDLE;
    }
    sig_hex[sig_len] = '\0';

    sha256_hmac_ctx hmac;
    sha256_hmac_init(&hmac, (const unsigned char *)PLAYOS_UPDATE_KEY,
                     strlen(PLAYOS_UPDATE_KEY));
    sha256_hmac_update(&hmac, head, 8);
    sha256_hmac_update(&hmac, (const unsigned char *)header, header_len);

    for (int i = 0; i < out->payload_count; i++) {
        if (stream_payload_hash(fd, &out->payloads[i], &hmac) != 0) {
            free(header);
            close(fd);
            return UPDATE_ERR_INVALID_BUNDLE;
        }
    }

    unsigned char sig[32], expected_sig[32];
    sha256_hmac_final(&hmac, sig);
    if (hex_decode(sig_hex, PLAYOS_UPDATE_SIG_HEX_LEN, expected_sig, 32) != 0 ||
        !const_time_eq(sig, expected_sig, 32)) {
        free(header);
        close(fd);
        return UPDATE_ERR_SIGNATURE_INVALID;
    }

    free(header);
    close(fd);

    snprintf(out->format, sizeof(out->format), "%s", format);
    snprintf(out->version, sizeof(out->version), "%s", version);
    snprintf(out->sig_alg, sizeof(out->sig_alg), "%s", sig_alg);
    return UPDATE_OK;
}

/* ── Applying ─────────────────────────────────────────────────────── */

static int s_update_in_progress = 0;

/* Stream the verified payload from the bundle onto the target partition. */
static int update_write_payload(const char *path, const struct update_info *info,
                                const char *device)
{
    int src = open(path, O_RDONLY);
    if (src < 0) {
        dprintf(STDERR_FILENO,
                "playos-init: update: cannot reopen bundle: %s\n",
                strerror(errno));
        return -1;
    }

    int dst = open(device, O_WRONLY);
    if (dst < 0) {
        dprintf(STDERR_FILENO,
                "playos-init: update: cannot open %s for write: %s\n",
                device, strerror(errno));
        close(src);
        return -1;
    }

    if (lseek(dst, 0, SEEK_SET) != 0) {
        close(src);
        close(dst);
        return -1;
    }

    unsigned char buf[65536];
    uint64_t remaining = info->payload_size;
    off_t pos = (off_t)info->payload_offset;
    int rc = 0;

    while (remaining > 0) {
        size_t want = remaining < (uint64_t)sizeof(buf)
                    ? (size_t)remaining : sizeof(buf);
        ssize_t got = pread(src, buf, want, pos);
        if (got != (ssize_t)want) {
            rc = -1;
            break;
        }

        ssize_t off = 0;
        while (off < got) {
            ssize_t w = write(dst, buf + off, (size_t)(got - off));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc != 0)
            break;

        remaining -= (uint64_t)got;
        pos += got;
    }

    if (rc == 0 && fsync(dst) != 0)
        rc = -1;

    close(dst);
    close(src);
    return rc;
}

const char *update_reason_str(int rc)
{
    switch (rc) {
    case UPDATE_OK:                     return "ok";
    case UPDATE_ERR_NOT_FOUND:          return "not_found";
    case UPDATE_ERR_INVALID_BUNDLE:     return "invalid_bundle";
    case UPDATE_ERR_SIGNATURE_INVALID:  return "signature_invalid";
    case UPDATE_ERR_UPDATE_IN_PROGRESS: return "update_in_progress";
    case UPDATE_ERR_GAME_RUNNING:       return "game_running";
    case UPDATE_ERR_INTERNAL:           return "internal_error";
    case UPDATE_ERR_BOOT_AB_REQUIRES_V2: return "boot_ab_requires_v2";
    default:                            return "unknown";
    }
}

static int
copy_path(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0)
        return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        close(in);
        return -1;
    }
    unsigned char buf[65536];
    int rc = 0;
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc != 0)
            break;
    }
    if (n < 0)
        rc = -1;
    if (rc == 0 && fsync(out) != 0)
        rc = -1;
    close(in);
    close(out);
    return rc;
}

static int
write_text_path(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    size_t len = strlen(text);
    int rc = (write(fd, text, len) == (ssize_t)len && fsync(fd) == 0) ? 0 : -1;
    close(fd);
    return rc;
}

static int
write_bundle_payload(const char *path, const struct update_payload *pl,
                     const char *dest)
{
    int src = open(path, O_RDONLY);
    if (src < 0)
        return -1;

    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp", dest);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        close(src);
        return -1;
    }

    int dst = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (dst < 0) {
        close(src);
        return -1;
    }

    unsigned char buf[65536];
    uint64_t remaining = pl->size;
    off_t pos = (off_t)pl->offset;
    int rc = 0;
    while (remaining > 0) {
        size_t want = remaining < (uint64_t)sizeof(buf)
                    ? (size_t)remaining : sizeof(buf);
        ssize_t got = pread(src, buf, want, pos);
        if (got != (ssize_t)want) {
            rc = -1;
            break;
        }
        ssize_t off = 0;
        while (off < got) {
            ssize_t w = write(dst, buf + off, (size_t)(got - off));
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                rc = -1;
                break;
            }
            off += w;
        }
        if (rc != 0)
            break;
        remaining -= (uint64_t)got;
        pos += got;
    }
    if (rc == 0 && fsync(dst) != 0)
        rc = -1;
    close(dst);
    close(src);
    if (rc == 0 && rename(tmp, dest) != 0)
        rc = -1;
    if (rc != 0)
        unlink(tmp);
    return rc;
}

static const struct update_payload *
find_payload(const struct update_info *info, const char *kind)
{
    for (int i = 0; i < info->payload_count; i++)
        if (strcmp(info->payloads[i].kind, kind) == 0)
            return &info->payloads[i];
    return NULL;
}

/*
 * Write the boot payload to the inactive slot and, on a legacy install,
 * adopt the running BOOTX64.EFI as slot A and install the manager.
 * Returns 0 / -1.
 */
static int
write_boot_payload(const char *path, const struct update_info *info,
                   char inactive, const char *efi_root,
                   const char *manager_src)
{
    const struct update_payload *boot = find_payload(info, "boot");
    if (!boot || !efi_root || !manager_src)
        return -1;

    char dir[PATH_MAX], boot_dir[PATH_MAX], a_path[PATH_MAX];
    char old_efi[PATH_MAX], mgr_tmp[PATH_MAX], mgr_path[PATH_MAX];
    char marker[PATH_MAX], dest[PATH_MAX];
    if (snprintf(dir, sizeof(dir), "%s/EFI", efi_root) < 0 ||
        snprintf(boot_dir, sizeof(boot_dir), "%s/EFI/playos", efi_root) < 0 ||
        snprintf(a_path, sizeof(a_path), "%s/EFI/playos/boot-a.efi",
                 efi_root) < 0 ||
        snprintf(old_efi, sizeof(old_efi), "%s/EFI/BOOT/BOOTX64.EFI",
                 efi_root) < 0 ||
        snprintf(mgr_tmp, sizeof(mgr_tmp), "%s/EFI/BOOT/BOOTX64.EFI.tmp",
                 efi_root) < 0 ||
        snprintf(mgr_path, sizeof(mgr_path), "%s/EFI/BOOT/BOOTX64.EFI",
                 efi_root) < 0 ||
        snprintf(marker, sizeof(marker), "%s/playos/manager", efi_root) < 0 ||
        snprintf(dest, sizeof(dest), "%s/EFI/playos/boot-%c.efi",
                 efi_root, inactive) < 0)
        return -1;

    (void)mkdir(dir, 0755);
    (void)mkdir(boot_dir, 0755);

    if (!playos_boot_ab_present(efi_root)) {
        /* Migration: keep the currently booted kernel as the known-good A. */
        if (access(a_path, F_OK) != 0 &&
            copy_path(old_efi, a_path) != 0) {
            dprintf(STDERR_FILENO,
                    "playos-init: update: cannot preserve BOOTX64.EFI\n");
            return -1;
        }
        if (copy_path(manager_src, mgr_tmp) != 0 ||
            rename(mgr_tmp, mgr_path) != 0) {
            dprintf(STDERR_FILENO,
                    "playos-init: update: cannot install boot manager\n");
            return -1;
        }
        if (write_text_path(marker, "1\n") != 0)
            return -1;
    }

    return write_bundle_payload(path, boot, dest);
}

/* The ESP must be mounted and boot.json readable before we choose which slot
 * to write. If the mount point exists but the ESP is not mounted (for example
 * after the pivot in a rootfs that lost /EFI), try to mount it; never fall
 * through with an unknown active slot. Tests pass a temp efi_root with their
 * own boot_json_path, which is already readable. */
static int
ensure_efi_ready(const char *boot_json_path, const char *efi_root)
{
    char dev[128];

    if (access(boot_json_path, R_OK) == 0)
        return 0;
    if (!efi_root || strcmp(efi_root, "/EFI") != 0)
        return -1;
    if (playos_find_partition_by_label("ESP", dev, sizeof(dev)) != 0)
        return -1;
    (void)mkdir(efi_root, 0755);
    if (mount(dev, efi_root, "vfat", 0, NULL) != 0 && errno != EBUSY)
        return -1;
    return access(boot_json_path, R_OK) == 0 ? 0 : -1;
}

/* True when `device` is the partition currently mounted as /. A device node
 * may be named differently from the mount source (for example through a
 * /dev/disk/by-partlabel symlink), so compare block-device identity too. */
static int
is_running_root(const char *device)
{
    FILE *f = fopen("/proc/mounts", "r");
    char line[512];

    if (!f)
        return 0;
    while (fgets(line, sizeof(line), f) != NULL) {
        char src[256], mnt[256];

        if (sscanf(line, "%255s %255s", src, mnt) == 2 &&
            strcmp(mnt, "/") == 0) {
            fclose(f);
            if (strcmp(src, device) == 0)
                return 1;
            struct stat rs, ds;
            if (stat(src, &rs) == 0 && stat(device, &ds) == 0) {
                if (S_ISBLK(rs.st_mode) && S_ISBLK(ds.st_mode))
                    return rs.st_rdev == ds.st_rdev;
                return rs.st_dev == ds.st_dev && rs.st_ino == ds.st_ino;
            }
            char real_src[PATH_MAX], real_dev[PATH_MAX];
            if (realpath(src, real_src) && realpath(device, real_dev))
                return strcmp(real_src, real_dev) == 0;
            return 0;
        }
    }
    fclose(f);
    return 0;
}

/* Which slot is actually booted right now? boot.json's active_slot names
 * the target for the *next* boot; after an applied update that has not
 * rebooted yet, that is the other partition. The safe write target must
 * never be the running root. Returns 'a', 'b', or 0 when unknown (host
 * tests / initramfs). */
static char
detect_running_slot(void)
{
    static const char labels[2][10] = { "playos-a", "playos-b" };
    static const char slots[2] = { 'a', 'b' };

    for (int i = 0; i < 2; i++) {
        char dev[128];
        if (playos_find_partition_by_label(labels[i], dev, sizeof(dev)) == 0 &&
            is_running_root(dev))
            return slots[i];
    }
    return 0;
}

/* Target the slot that is not running. Falls back to the slot opposite
 * boot.json's active slot when the running slot cannot be identified. */
char
update_choose_target_slot(char active_slot, char running_slot)
{
    char from = (running_slot == 'a' || running_slot == 'b')
              ? running_slot : active_slot;
    return (from == 'a') ? 'b' : 'a';
}

/*
 * Testable apply core. `boot_json_path` lets the host test point the A/B
 * accounting at a temp file instead of the real /EFI/playos/boot.json; the
 * production entry point below always uses the real path.
 */
int update_apply_at_root(const char *path, const char *boot_json_path,
                         const char *efi_root, const char *manager_src)
{
    if (!path || !boot_json_path || !efi_root || !manager_src)
        return UPDATE_ERR_INTERNAL;

    if (s_update_in_progress)
        return UPDATE_ERR_UPDATE_IN_PROGRESS;
    s_update_in_progress = 1;

    struct update_info info;
    int rc = update_verify(path, &info);
    if (rc != UPDATE_OK) {
        dprintf(STDERR_FILENO, "playos-init: update_verify failed (%d: %s)\n",
                rc, update_reason_str(rc));
        s_update_in_progress = 0;
        return rc;
    }

    /* An unreadable boot.json once left `bs` uninitialised, so the apply
     * could pick the running slot and overwrite the live rootfs. */
    if (ensure_efi_ready(boot_json_path, efi_root) != 0) {
        dprintf(STDERR_FILENO,
                "playos-init: update: ESP/boot.json unavailable - refusing\n");
        s_update_in_progress = 0;
        return UPDATE_ERR_INTERNAL;
    }

    struct boot_slot_state bs;
    memset(&bs, 0, sizeof(bs));
    if (boot_slot_read(boot_json_path, &bs) != 0 ||
        (bs.active_slot != 'a' && bs.active_slot != 'b')) {
        dprintf(STDERR_FILENO,
                "playos-init: update: cannot read boot.json - refusing\n");
        s_update_in_progress = 0;
        return UPDATE_ERR_INTERNAL;
    }

    /* Sprint 46 / ADR-0016: once a boot manager is installed, a rootfs-only
     * update would pair the new rootfs with a stale boot payload. */
    if (info.payload_count == 1 && playos_boot_ab_present(efi_root)) {
        dprintf(STDERR_FILENO,
                "playos-init: update: boot-A/B install requires a v2 bundle\n");
        s_update_in_progress = 0;
        return UPDATE_ERR_BOOT_AB_REQUIRES_V2;
    }

    /* Prefer the running root over boot.json's active slot: applying an
     * update without rebooting leaves active_slot pointing at the freshly
     * written slot while the old one is still mounted as /. Writing the
     * "inactive" slot from boot.json in that state would pick the live
     * root and be refused below. */
    char running = detect_running_slot();
    if (running && running != bs.active_slot) {
        dprintf(STDERR_FILENO,
                "playos-init: update: booted slot %c differs from active "
                "slot %c — targeting slot %c for the next boot\n",
                running, bs.active_slot,
                update_choose_target_slot(bs.active_slot, running));
    }
    char inactive = update_choose_target_slot(bs.active_slot, running);
    char part_label[16];
    snprintf(part_label, sizeof(part_label), "playos-%c", inactive);

    char device[128];
    if (playos_find_partition_by_label(part_label, device, sizeof(device)) != 0) {
        dprintf(STDERR_FILENO, "playos-init: update: partition %s not found\n",
                part_label);
        s_update_in_progress = 0;
        return UPDATE_ERR_INTERNAL;
    }

    if (is_running_root(device)) {
        dprintf(STDERR_FILENO,
                "playos-init: update: refusing to write running slot %s\n",
                device);
        s_update_in_progress = 0;
        return UPDATE_ERR_INTERNAL;
    }

    if (update_write_payload(path, &info, device) != 0) {
        dprintf(STDERR_FILENO, "playos-init: update: payload write failed\n");
        s_update_in_progress = 0;
        return UPDATE_ERR_INTERNAL;
    }

    if (info.payload_count >= 2 &&
        write_boot_payload(path, &info, inactive, efi_root, manager_src) != 0) {
        dprintf(STDERR_FILENO,
                "playos-init: update: boot payload write failed\n");
        s_update_in_progress = 0;
        return UPDATE_ERR_INTERNAL;
    }

    /* EFI-side system files are updated by the bundle tooling out of band;
     * this stub keeps the init-side write path explicit for future work. */
    dprintf(STDERR_FILENO, "playos-init: update: write_efi (stub)\n");

    /* Advance the boot slot to the freshly-written inactive partition. */
    struct boot_slot_info *newactive =
        (inactive == 'b') ? &bs.slot_b : &bs.slot_a;
    snprintf(newactive->version, sizeof(newactive->version), "%s",
             info.version);
    newactive->boot_count = 0;
    snprintf(newactive->health, sizeof(newactive->health), "pending");

    bs.active_slot = inactive;
    if (boot_slot_write(boot_json_path, &bs) != 0) {
        dprintf(STDERR_FILENO, "playos-init: update: failed to write boot.json\n");
        s_update_in_progress = 0;
        return UPDATE_ERR_INTERNAL;
    }

    /* Selector is written last; attempts are reset first so a stale count
     * cannot fail the new slot on its first boot (ADR-0016 §5). */
    if (playos_boot_ab_present(efi_root)) {
        (void)playos_boot_attempts_reset(efi_root);
        if (playos_boot_selector_write(efi_root, inactive) != 0) {
            dprintf(STDERR_FILENO,
                    "playos-init: update: failed to write boot selector\n");
            s_update_in_progress = 0;
            return UPDATE_ERR_INTERNAL;
        }
    }

    sync();
    s_update_in_progress = 0;
    return UPDATE_OK;
}

int update_apply_at(const char *path, const char *boot_json_path)
{
    return update_apply_at_root(path, boot_json_path, "/EFI",
                                "/usr/lib/playos/bootx64.efi");
}

int update_apply(const char *path)
{
    return update_apply_at(path, PLAYOS_BOOT_JSON_PATH);
}
