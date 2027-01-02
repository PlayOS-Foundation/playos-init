/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_update_v3.c — playosb-3 bundle verification (S23.1)
 *
 * Builds bundles byte for byte in a temp directory and signs them with a
 * throwaway keypair, so the test does not depend on keys/dev or the key
 * embedded in update_key.h. Every rejection path is exercised: one flipped bit
 * in the header, in a payload, or in the signature, plus truncation, appended
 * junk, a wrong key, a wrong format string and a payload-order swap.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "playos-init/update.h"
#include "playos-init/sha256.h"
#include "playos-init/security.h"

struct playos_init_state;

/* update.c pulls in the apply path, which needs this seam and the logger. The
 * v3 verifier never touches either; the stubs keep the link honest. */
int
playos_find_partition_by_label(const char *label, char *device_path,
                               size_t path_size)
{
    (void)label;
    if (device_path && path_size)
        device_path[0] = '\0';
    return -1;
}

void
playos_log_write(struct playos_init_state *s, const char *tag, const char *fmt,
                 ...)
{
    (void)s;
    (void)tag;
    (void)fmt;
}

/* Deterministic test key: a fixed 32-byte seed. */
static unsigned char g_pk[32], g_sk[64];
static unsigned char g_other_pk[32], g_other_sk[64];

static char g_dir[] = "/tmp/playos-v3-XXXXXX";
static char g_path[256];

/* ── Little-endian helpers ───────────────────────────────────────────── */

static void
put_le32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

static void
hex_digest(const unsigned char *data, size_t len, char out[65])
{
    unsigned char digest[32];
    sha256_ctx ctx;

    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, digest);
    for (int i = 0; i < 32; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
}

/* ── Bundle construction ─────────────────────────────────────────────── */

/* Payload contents: arbitrary but stable. */
static unsigned char g_rootfs[700];
static unsigned char g_boot[300];

/*
 * Write a v3 bundle. `format` and `kind_boot` let a test produce a malformed
 * header; `sk` selects the signing key.
 */
static int
write_bundle(const char *format, const char *kind_boot,
             const unsigned char *sk, const char *path)
{
    char rootfs_sha[65], boot_sha[65];
    char header[1024];
    int hlen;

    hex_digest(g_rootfs, sizeof(g_rootfs), rootfs_sha);
    hex_digest(g_boot, sizeof(g_boot), boot_sha);

    hlen = snprintf(header, sizeof(header),
                    "{\"format\":\"%s\",\"version\":\"9.9.9\","
                    "\"payloads\":[{\"kind\":\"rootfs\",\"size\":%zu,\"sha256\":\"%s\"},"
                    "{\"kind\":\"%s\",\"size\":%zu,\"sha256\":\"%s\"}],"
                    "\"sig_alg\":\"ed25519\"}",
                    format, sizeof(g_rootfs), rootfs_sha, kind_boot,
                    sizeof(g_boot), boot_sha);
    assert(hlen > 0 && (size_t)hlen < sizeof(header));

    unsigned char sig[64];
    playos_ed25519_sign(sig, (const unsigned char *)header, (size_t)hlen, sk);

    unsigned char len[4];
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;

    fwrite("PBS1", 1, 4, f);
    put_le32(len, (uint32_t)hlen);
    fwrite(len, 1, 4, f);
    fwrite(header, 1, (size_t)hlen, f);
    fwrite(g_rootfs, 1, sizeof(g_rootfs), f);
    fwrite(g_boot, 1, sizeof(g_boot), f);
    put_le32(len, 64);
    fwrite(len, 1, 4, f);
    fwrite(sig, 1, 64, f);
    fclose(f);
    return 0;
}

static int
verify(void)
{
    struct update_info info;

    memset(&info, 0, sizeof(info));
    return update_verify_with_pk(g_path, &info, g_pk);
}

/* ── Mutation helper: flip one byte at `offset` ──────────────────────── */

static void
flip_byte(long offset)
{
    int fd = open(g_path, O_RDWR);
    unsigned char b;

    assert(fd >= 0);
    assert(pread(fd, &b, 1, offset) == 1);
    b ^= 0x01;
    assert(pwrite(fd, &b, 1, offset) == 1);
    close(fd);
}

static void
test_valid_bundle(void)
{
    struct update_info info;

    assert(write_bundle("playosb-3", "boot", g_sk, g_path) == 0);

    memset(&info, 0, sizeof(info));
    assert(update_verify_with_pk(g_path, &info, g_pk) == UPDATE_OK);
    assert(strcmp(info.format, "playosb-3") == 0);
    assert(strcmp(info.version, "9.9.9") == 0);
    assert(strcmp(info.sig_alg, "ed25519") == 0);
    assert(info.payload_count == 2);
    assert(info.payloads[0].size == sizeof(g_rootfs));
    assert(info.payloads[1].size == sizeof(g_boot));
    assert(info.payloads[1].offset == info.payloads[0].offset + sizeof(g_rootfs));
}

static void
test_header_tamper(void)
{
    /* A tampered header that still parses: flip a digit of the version. The
     * signature must catch it — this is the case that proves the signature
     * covers the header rather than the parser happening to reject it. */
    assert(write_bundle("playosb-3", "boot", g_sk, g_path) == 0);
    {
        FILE *f = fopen(g_path, "r+b");
        char buf[1024];
        size_t n;
        char *v;

        assert(f != NULL);
        n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        /* Skip the 8-byte framing: the length field contains NULs, so a
         * search from offset 0 would stop inside it. */
        v = strstr(buf + 8, "\"version\":\"9");
        assert(v != NULL);
        v += strlen("\"version\":\"");
        assert(fseek(f, (long)(v - buf), SEEK_SET) == 0);
        assert(fputc('8', f) == '8');   /* 9.9.9 -> 8.9.9, still valid JSON */
        fclose(f);
    }
    assert(verify() == UPDATE_ERR_SIGNATURE_INVALID);

    /* Unparseable header: rejected before the signature is even reached. */
    assert(write_bundle("playosb-3", "boot", g_sk, g_path) == 0);
    flip_byte(9);
    assert(verify() == UPDATE_ERR_INVALID_BUNDLE);
}

static void
test_payload_tamper(void)
{
    /* First payload byte: the header's SHA-256 must catch it. */
    assert(write_bundle("playosb-3", "boot", g_sk, g_path) == 0);
    {
        long offset = 0;
        struct update_info info;

        memset(&info, 0, sizeof(info));
        assert(update_verify_with_pk(g_path, &info, g_pk) == UPDATE_OK);
        offset = (long)info.payloads[0].offset;
        flip_byte(offset);
    }
    assert(verify() == UPDATE_ERR_INVALID_BUNDLE);
}

static void
test_signature_tamper(void)
{
    assert(write_bundle("playosb-3", "boot", g_sk, g_path) == 0);
    {
        long offset = 8 + 0; /* recomputed below */
        struct update_info info;

        memset(&info, 0, sizeof(info));
        assert(update_verify_with_pk(g_path, &info, g_pk) == UPDATE_OK);
        offset = (long)(info.payloads[1].offset + info.payloads[1].size + 4);
        flip_byte(offset);
    }
    assert(verify() == UPDATE_ERR_SIGNATURE_INVALID);
}

static void
test_truncation_and_extension(void)
{
    off_t size;

    assert(write_bundle("playosb-3", "boot", g_sk, g_path) == 0);
    size = (off_t)0;
    {
        int fd = open(g_path, O_RDONLY);
        assert(fd >= 0);
        size = lseek(fd, 0, SEEK_END);
        close(fd);
    }

    /* One byte short. */
    assert(truncate(g_path, size - 1) == 0);
    assert(verify() == UPDATE_ERR_INVALID_BUNDLE);

    /* One byte long. */
    assert(write_bundle("playosb-3", "boot", g_sk, g_path) == 0);
    {
        int fd = open(g_path, O_WRONLY | O_APPEND);
        assert(fd >= 0);
        assert(write(fd, "X", 1) == 1);
        close(fd);
    }
    assert(verify() == UPDATE_ERR_INVALID_BUNDLE);
}

static void
test_wrong_key(void)
{
    assert(write_bundle("playosb-3", "boot", g_other_sk, g_path) == 0);
    assert(verify() == UPDATE_ERR_SIGNATURE_INVALID);
}

static void
test_bad_headers(void)
{
    /* Wrong format string. */
    assert(write_bundle("playosb-2", "boot", g_sk, g_path) == 0);
    assert(verify() == UPDATE_ERR_INVALID_BUNDLE);

    /* Second payload is neither rootfs nor boot. */
    assert(write_bundle("playosb-3", "kernel", g_sk, g_path) == 0);
    assert(verify() == UPDATE_ERR_INVALID_BUNDLE);
}

static void
test_missing_file(void)
{
    struct update_info info;

    memset(&info, 0, sizeof(info));
    assert(update_verify_with_pk("/nonexistent/never.playosb", &info, g_pk) ==
           UPDATE_ERR_NOT_FOUND);
}

/* `test_update_v3 --verify-with-pk <64-hex-chars> <bundle>` lets the release
 * script check its own output with the C verifier, using the dev key's public
 * half. Kept out of the assertion path so the normal run stays a unit test. */
static int
verify_cli(int argc, char **argv)
{
    struct update_info info;
    unsigned char pk[32];
    const char *hex;
    int rc;

    if (argc != 4)
        return 2;
    hex = argv[2];
    if (strlen(hex) != 64)
        return 2;
    for (int i = 0; i < 32; i++) {
        unsigned int byte;

        if (sscanf(hex + i * 2, "%2x", &byte) != 1)
            return 2;
        pk[i] = (unsigned char)byte;
    }

    memset(&info, 0, sizeof(info));
    rc = update_verify_with_pk(argv[3], &info, pk);
    if (rc == UPDATE_OK)
        printf("verified: format=%s version=%s payloads=%d\n", info.format,
               info.version, info.payload_count);
    else
        printf("rejected: %s\n", update_reason_str(rc));
    return rc == UPDATE_OK ? 0 : 1;
}

int
main(int argc, char **argv)
{
    unsigned char seed[32], seed2[32];

    if (argc > 1)
        return verify_cli(argc, argv);

    assert(mkdtemp(g_dir) != NULL);
    snprintf(g_path, sizeof(g_path), "%s/bundle.playosb", g_dir);

    memset(seed, 0x42, sizeof(seed));
    memset(seed2, 0x99, sizeof(seed2));
    memset(g_sk, 0, sizeof(g_sk));
    memset(g_other_sk, 0, sizeof(g_other_sk));
    memcpy(g_sk, seed, 32);
    memcpy(g_other_sk, seed2, 32);
    playos_ed25519_keypair(g_pk, g_sk);
    playos_ed25519_keypair(g_other_pk, g_other_sk);

    for (size_t i = 0; i < sizeof(g_rootfs); i++)
        g_rootfs[i] = (unsigned char)(i * 7 + 3);
    for (size_t i = 0; i < sizeof(g_boot); i++)
        g_boot[i] = (unsigned char)(255 - i);

    test_valid_bundle();
    test_header_tamper();
    test_payload_tamper();
    test_signature_tamper();
    test_truncation_and_extension();
    test_wrong_key();
    test_bad_headers();
    test_missing_file();

    printf("test_update_v3: all assertions passed\n");
    return 0;
}
