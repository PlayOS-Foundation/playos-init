/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_boot_slot.c — Sprint 11 boot slot + update verification
 *
 * Standalone host test. Links against boot_slot.c, update.c, sha256.c and
 * mount.c; mount.c is pulled in only to satisfy update_apply()'s partition
 * lookup symbol (playos_find_partition_by_label), which this test never
 * exercises.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <limits.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "playos-init/boot_slot.h"
#include "playos-init/update.h"
#include "playos-init/sha256.h"

static void le32_enc(uint32_t v, unsigned char out[4])
{
    out[0] = (unsigned char)(v & 0xff);
    out[1] = (unsigned char)((v >> 8) & 0xff);
    out[2] = (unsigned char)((v >> 16) & 0xff);
    out[3] = (unsigned char)((v >> 24) & 0xff);
}

/* Host-test seam for update_apply_at: return a temp file as the "partition"
 * that update_apply would write the payload into. */
static char g_partition_device[PATH_MAX];

int playos_find_partition_by_label(const char *label, char *device_path,
                                   size_t path_size)
{
    (void)label;
    if (device_path != NULL && path_size > 0)
        snprintf(device_path, path_size, "%s", g_partition_device);
    return g_partition_device[0] == '\0' ? -1 : 0;
}

int update_apply_at(const char *path, const char *boot_json_path);

static void read_file_into(const char *path, unsigned char *buf, size_t len)
{
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fread(buf, 1, len, f) == len);
    assert(fclose(f) == 0);
}

/*
 * Build a well-formed .playosb bundle in memory:
 *
 *   [0..3]   "PBS1"
 *   [4..7]   header length (LE)
 *   [8..]    header JSON
 *   [...]    payload
 *   [...]    sig length = 64 (LE)
 *   [...]    HMAC-SHA256 hex over head + header + payload
 */
static size_t build_bundle(unsigned char **out, const unsigned char *payload,
                           size_t payload_len)
{
    unsigned char digest[32];
    sha256_ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, payload, payload_len);
    sha256_final(&ctx, digest);

    char payload_hex[65];
    sha256_hex(digest, 32, payload_hex);

    char header[512];
    int hlen = snprintf(header, sizeof(header),
        "{\"format\":\"playosb-1\",\"version\":\"9.9.9\","
        "\"payload_size\":%zu,\"payload_sha256\":\"%s\","
        "\"sig_alg\":\"hmac-sha256-dev\"}",
        payload_len, payload_hex);
    assert(hlen > 0 && (size_t)hlen < sizeof(header));

    unsigned char head[8];
    memcpy(head, PLAYOS_UPDATE_MAGIC, 4);
    le32_enc((uint32_t)hlen, head + 4);

    unsigned char hmac[32];
    sha256_hmac_ctx hctx;
    sha256_hmac_init(&hctx, (const unsigned char *)PLAYOS_UPDATE_KEY,
                     strlen(PLAYOS_UPDATE_KEY));
    sha256_hmac_update(&hctx, head, 8);
    sha256_hmac_update(&hctx, (const unsigned char *)header, (size_t)hlen);
    sha256_hmac_update(&hctx, payload, payload_len);
    sha256_hmac_final(&hctx, hmac);

    char sig_hex[65];
    sha256_hex(hmac, 32, sig_hex);

    size_t total = 8 + (size_t)hlen + payload_len + 4 + 64;
    unsigned char *buf = malloc(total);
    assert(buf != NULL);

    size_t off = 0;
    memcpy(buf + off, head, 8); off += 8;
    memcpy(buf + off, header, (size_t)hlen); off += (size_t)hlen;
    memcpy(buf + off, payload, payload_len); off += payload_len;

    unsigned char slen[4];
    le32_enc(64, slen);
    memcpy(buf + off, slen, 4); off += 4;
    memcpy(buf + off, sig_hex, 64); off += 64;
    assert(off == total);

    *out = buf;
    return total;
}

static size_t build_bundle_v2(unsigned char **out,
                              const unsigned char *rootfs, size_t rootfs_len,
                              const unsigned char *boot, size_t boot_len)
{
    unsigned char d1[32], d2[32];
    sha256_ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, rootfs, rootfs_len);
    sha256_final(&ctx, d1);
    sha256_init(&ctx);
    sha256_update(&ctx, boot, boot_len);
    sha256_final(&ctx, d2);

    char h1[65], h2[65];
    sha256_hex(d1, 32, h1);
    sha256_hex(d2, 32, h2);

    char header[768];
    int hlen = snprintf(header, sizeof(header),
        "{\"format\":\"playosb-2\",\"version\":\"9.9.9\","
        "\"payloads\":[{\"kind\":\"rootfs\",\"size\":%zu,\"sha256\":\"%s\"},"
        "{\"kind\":\"boot\",\"size\":%zu,\"sha256\":\"%s\"}],"
        "\"sig_alg\":\"hmac-sha256-dev\"}",
        rootfs_len, h1, boot_len, h2);
    assert(hlen > 0 && (size_t)hlen < sizeof(header));

    unsigned char head[8];
    memcpy(head, PLAYOS_UPDATE_MAGIC, 4);
    le32_enc((uint32_t)hlen, head + 4);

    unsigned char hmac[32];
    sha256_hmac_ctx hctx;
    sha256_hmac_init(&hctx, (const unsigned char *)PLAYOS_UPDATE_KEY,
                     strlen(PLAYOS_UPDATE_KEY));
    sha256_hmac_update(&hctx, head, 8);
    sha256_hmac_update(&hctx, (const unsigned char *)header, (size_t)hlen);
    sha256_hmac_update(&hctx, rootfs, rootfs_len);
    sha256_hmac_update(&hctx, boot, boot_len);
    sha256_hmac_final(&hctx, hmac);

    char sig_hex[65];
    sha256_hex(hmac, 32, sig_hex);

    size_t total = 8 + (size_t)hlen + rootfs_len + boot_len + 4 + 64;
    unsigned char *buf = malloc(total);
    assert(buf != NULL);

    size_t off = 0;
    memcpy(buf + off, head, 8); off += 8;
    memcpy(buf + off, header, (size_t)hlen); off += (size_t)hlen;
    memcpy(buf + off, rootfs, rootfs_len); off += rootfs_len;
    memcpy(buf + off, boot, boot_len); off += boot_len;
    unsigned char slen[4];
    le32_enc(64, slen);
    memcpy(buf + off, slen, 4); off += 4;
    memcpy(buf + off, sig_hex, 64); off += 64;
    assert(off == total);

    *out = buf;
    return total;
}

static void write_file(const char *path, const unsigned char *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

static void make_default_state(struct boot_slot_state *st)
{
    memset(st, 0, sizeof(*st));
    st->v = 1;
    st->active_slot = 'a';
    snprintf(st->slot_a.version, sizeof(st->slot_a.version), "1.2.3");
    st->slot_a.boot_count = 0;
    snprintf(st->slot_a.health, sizeof(st->slot_a.health), "good");
    snprintf(st->slot_b.version, sizeof(st->slot_b.version), "0.9.0");
    st->slot_b.boot_count = 0;
    snprintf(st->slot_b.health, sizeof(st->slot_b.health), "empty");
}

static void test_boot_ab(const char *dir)
{
    char playos[PATH_MAX], efi_dir[PATH_MAX], efi_playos[PATH_MAX], p[PATH_MAX];
    snprintf(playos, sizeof(playos), "%s/playos", dir);
    snprintf(efi_dir, sizeof(efi_dir), "%s/EFI", dir);
    snprintf(efi_playos, sizeof(efi_playos), "%s/EFI/playos", dir);
    assert(mkdir(playos, 0755) == 0);
    assert(mkdir(efi_dir, 0755) == 0);
    assert(mkdir(efi_playos, 0755) == 0);

    assert(playos_boot_ab_present(dir) == 0);

    snprintf(p, sizeof(p), "%s/manager", playos);
    write_file(p, (const unsigned char *)"1\n", 2);
    snprintf(p, sizeof(p), "%s/boot-a.efi", efi_playos);
    write_file(p, (const unsigned char *)"x", 1);
    assert(playos_boot_ab_present(dir) == 1);

    assert(playos_boot_selector_read(dir) == 0);
    assert(playos_boot_selector_write(dir, 'b') == 0);
    assert(playos_boot_selector_read(dir) == 'b');
    assert(playos_boot_selector_write(dir, 'x') == -1);

    assert(playos_boot_attempts_reset(dir) == 0);
    snprintf(p, sizeof(p), "%s/boot-attempts", playos);
    char buf[8] = {0};
    int fd = open(p, O_RDONLY);
    assert(fd >= 0 && read(fd, buf, sizeof(buf) - 1) > 0);
    close(fd);
    assert(strcmp(buf, "0\n") == 0);

    snprintf(p, sizeof(p), "%s/boot-failed", playos);
    write_file(p, (const unsigned char *)"a\n", 2);
    assert(playos_boot_failed_take(dir) == 'a');
    assert(playos_boot_failed_take(dir) == 0);

    printf("PASS: boot A/B selector, attempts and failed marker\n");
}

int main(void)
{
    char tmpl[] = "/tmp/playos-bootslot-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    test_boot_ab(dir);

    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/boot.json", dir);

    /* 1. Missing file fills safe defaults and returns -1. */
    struct boot_slot_state st;
    int rc = boot_slot_read(path, &st);
    assert(rc == -1);
    assert(st.v == 1);
    assert(st.active_slot == 'a');
    assert(strcmp(st.slot_a.version, "0.1.0") == 0);
    assert(strcmp(st.slot_a.health, "good") == 0);
    assert(st.slot_a.boot_count == 0);
    assert(st.slot_b.version[0] == '\0');
    assert(strcmp(st.slot_b.health, "empty") == 0);
    printf("PASS: default/corrupt read fills safe defaults\n");

    /* 2. Write + read round-trip. */
    make_default_state(&st);
    st.active_slot = 'b';
    snprintf(st.slot_b.health, sizeof(st.slot_b.health), "pending");
    st.slot_b.boot_count = 2;
    assert(boot_slot_write(path, &st) == 0);

    struct boot_slot_state rt;
    assert(boot_slot_read(path, &rt) == 0);
    assert(rt.v == 1);
    assert(rt.active_slot == 'b');
    assert(strcmp(rt.slot_a.version, "1.2.3") == 0);
    assert(strcmp(rt.slot_a.health, "good") == 0);
    assert(strcmp(rt.slot_b.version, "0.9.0") == 0);
    assert(strcmp(rt.slot_b.health, "pending") == 0);
    assert(rt.slot_b.boot_count == 2);
    printf("PASS: write/read round-trip\n");

    /* 3. increment: healthy slot never rolls back. */
    make_default_state(&st);
    st.active_slot = 'a';
    st.slot_a.boot_count = 2;
    assert(strcmp(st.slot_a.health, "good") == 0);
    assert(boot_slot_write(path, &st) == 0);
    assert(boot_slot_increment(path, &st) == 0);
    assert(st.slot_a.boot_count == 3);
    printf("PASS: increment healthy slot (no rollback)\n");

    /* 4. increment: unhealthy slot rolls back once boot_count >= 3. */
    make_default_state(&st);
    st.active_slot = 'a';
    st.slot_a.boot_count = 3;
    snprintf(st.slot_a.health, sizeof(st.slot_a.health), "pending");
    assert(boot_slot_write(path, &st) == 0);
    assert(boot_slot_increment(path, &st) == 1);
    assert(st.slot_a.boot_count == 4);
    printf("PASS: increment unhealthy slot triggers rollback\n");

    /* 5. mark_good clears the counter and sets health. */
    make_default_state(&st);
    st.active_slot = 'a';
    st.slot_a.boot_count = 5;
    snprintf(st.slot_a.health, sizeof(st.slot_a.health), "bad");
    assert(boot_slot_write(path, &st) == 0);
    assert(boot_slot_mark_good(path, &st) == 0);
    assert(strcmp(st.slot_a.health, "good") == 0);
    assert(st.slot_a.boot_count == 0);
    printf("PASS: mark_good clears boot count\n");

    /* 6. rollback switches slot and puts the new slot in pending. */
    make_default_state(&st);
    st.active_slot = 'a';
    snprintf(st.slot_a.health, sizeof(st.slot_a.health), "good");
    snprintf(st.slot_b.version, sizeof(st.slot_b.version), "0.9.0");
    snprintf(st.slot_b.health, sizeof(st.slot_b.health), "empty");
    assert(boot_slot_rollback(path, &st) == 0);
    assert(st.active_slot == 'b');
    assert(strcmp(st.slot_a.health, "bad") == 0);
    assert(strcmp(st.slot_b.health, "pending") == 0);
    assert(st.slot_b.boot_count == 0);
    assert(strcmp(st.slot_b.version, "0.9.0") == 0);
    printf("PASS: rollback switches slot and sets pending\n");

    /* 7. update_verify accepts a valid bundle. */
    const char payload[] = "playos immutable update payload";
    unsigned char *bundle = NULL;
    size_t bundle_len = build_bundle(&bundle,
                                     (const unsigned char *)payload,
                                     sizeof(payload) - 1);

    char bundle_path[PATH_MAX];
    snprintf(bundle_path, sizeof(bundle_path), "%s/update.playosb", dir);
    write_file(bundle_path, bundle, bundle_len);

    struct update_info info;
    rc = update_verify(bundle_path, &info);
    assert(rc == UPDATE_OK);
    assert(strcmp(info.format, "playosb-1") == 0);
    assert(strcmp(info.version, "9.9.9") == 0);
    assert(info.payload_size == sizeof(payload) - 1);
    assert(strcmp(info.sig_alg, "hmac-sha256-dev") == 0);
    printf("PASS: update_verify accepts valid bundle\n");

    /* 8. Flipping a signature hex char is a signature failure. */
    unsigned char *bad = malloc(bundle_len);
    assert(bad != NULL);
    memcpy(bad, bundle, bundle_len);
    bad[bundle_len - 1] = (bad[bundle_len - 1] == 'a') ? 'b' : 'a';

    char bad_path[PATH_MAX];
    snprintf(bad_path, sizeof(bad_path), "%s/bad-sig.playosb", dir);
    write_file(bad_path, bad, bundle_len);
    rc = update_verify(bad_path, &info);
    assert(rc == UPDATE_ERR_SIGNATURE_INVALID);
    printf("PASS: update_verify rejects bad signature\n");

    /* 9. Corrupting the magic is an invalid bundle. */
    memcpy(bad, bundle, bundle_len);
    bad[0] = 'X';
    snprintf(bad_path, sizeof(bad_path), "%s/bad-magic.playosb", dir);
    write_file(bad_path, bad, bundle_len);
    rc = update_verify(bad_path, &info);
    assert(rc == UPDATE_ERR_INVALID_BUNDLE);
    printf("PASS: update_verify rejects bad magic\n");

    /* 9b. v2 bundle: two payloads verified, tampered boot payload rejected. */
    const unsigned char rootfs_pl[] = "ROOTFS-PAYLOAD-v2";
    const unsigned char boot_pl[] = "BOOT-EFI-PAYLOAD-v2";
    unsigned char *bundle2 = NULL;
    size_t bundle2_len = build_bundle_v2(
        &bundle2, rootfs_pl, sizeof(rootfs_pl) - 1,
        boot_pl, sizeof(boot_pl) - 1);
    char v2_path[PATH_MAX];
    snprintf(v2_path, sizeof(v2_path), "%s/v2.playosb", dir);
    write_file(v2_path, bundle2, bundle2_len);

    rc = update_verify(v2_path, &info);
    assert(rc == UPDATE_OK);
    assert(strcmp(info.format, "playosb-2") == 0);
    assert(info.payload_count == 2);
    assert(strcmp(info.payloads[0].kind, "rootfs") == 0);
    assert(strcmp(info.payloads[1].kind, "boot") == 0);
    assert(info.payload_size == sizeof(rootfs_pl) - 1);
    assert(info.payloads[1].offset ==
           info.payloads[0].offset + info.payloads[0].size);
    printf("PASS: update_verify accepts v2 rootfs+boot bundle\n");

    free(bad);
    bad = malloc(bundle2_len);
    assert(bad != NULL);
    memcpy(bad, bundle2, bundle2_len);
    bad[info.payloads[1].offset] ^= 0x01;
    snprintf(bad_path, sizeof(bad_path), "%s/v2-bad-boot.playosb", dir);
    write_file(bad_path, bad, bundle2_len);
    rc = update_verify(bad_path, &info);
    assert(rc == UPDATE_ERR_INVALID_BUNDLE);
    printf("PASS: update_verify rejects tampered boot payload\n");

    /* 9c. v2 apply on a manager-mode ESP writes boot-b, selector, attempts. */
    char esp[PATH_MAX], d[PATH_MAX], p2[PATH_MAX];
    char v2_slot[PATH_MAX], v2_boot[PATH_MAX];
    snprintf(esp, sizeof(esp), "%s/esp", dir);
    assert(mkdir(esp, 0755) == 0);
    snprintf(d, sizeof(d), "%s/EFI", esp); assert(mkdir(d, 0755) == 0);
    snprintf(d, sizeof(d), "%s/EFI/BOOT", esp); assert(mkdir(d, 0755) == 0);
    snprintf(d, sizeof(d), "%s/EFI/playos", esp); assert(mkdir(d, 0755) == 0);
    snprintf(d, sizeof(d), "%s/playos", esp); assert(mkdir(d, 0755) == 0);

    snprintf(p2, sizeof(p2), "%s/playos/manager", esp);
    write_file(p2, (const unsigned char *)"1\n", 2);
    snprintf(p2, sizeof(p2), "%s/EFI/playos/boot-a.efi", esp);
    write_file(p2, (const unsigned char *)"A", 1);
    snprintf(p2, sizeof(p2), "%s/playos/boot-slot", esp);
    write_file(p2, (const unsigned char *)"a\n", 2);
    snprintf(p2, sizeof(p2), "%s/playos/boot-attempts", esp);
    write_file(p2, (const unsigned char *)"2\n", 2);

    char mgr[PATH_MAX];
    snprintf(mgr, sizeof(mgr), "%s/manager.efi", dir);
    write_file(mgr, (const unsigned char *)"MGR", 3);

    snprintf(v2_slot, sizeof(v2_slot), "%s/slot-b-v2.raw", dir);
    write_file(v2_slot, (const unsigned char *)"OLD", 3);
    snprintf(g_partition_device, sizeof(g_partition_device), "%s", v2_slot);

    snprintf(v2_boot, sizeof(v2_boot), "%s/v2-apply-boot.json", dir);
    make_default_state(&st);
    assert(boot_slot_write(v2_boot, &st) == 0);
    assert(update_verify(v2_path, &info) == UPDATE_OK);
    rc = update_apply_at_root(v2_path, v2_boot, esp, mgr);
    assert(rc == UPDATE_OK);

    snprintf(p2, sizeof(p2), "%s/EFI/playos/boot-b.efi", esp);
    unsigned char bootbuf[64] = {0};
    read_file_into(p2, bootbuf, sizeof(boot_pl) - 1);
    assert(memcmp(bootbuf, boot_pl, sizeof(boot_pl) - 1) == 0);
    snprintf(p2, sizeof(p2), "%s/playos/boot-slot", esp);
    read_file_into(p2, bootbuf, 1);
    assert(bootbuf[0] == 'b');
    snprintf(p2, sizeof(p2), "%s/playos/boot-attempts", esp);
    read_file_into(p2, bootbuf, 2);
    assert(bootbuf[0] == '0' && bootbuf[1] == '\n');
    struct boot_slot_state updated;
    assert(boot_slot_read(v2_boot, &updated) == 0);
    assert(updated.active_slot == 'b');
    printf("PASS: v2 apply writes boot-b, selector and resets attempts\n");

    /* 9d. v1 rootfs-only is rejected once the manager exists. */
    rc = update_apply_at_root(bundle_path, v2_boot, esp, mgr);
    assert(rc == UPDATE_ERR_BOOT_AB_REQUIRES_V2);
    printf("PASS: v1 rejected in boot-A/B mode\n");

    /* 9e. An unreadable boot.json must refuse before touching any slot. */
    char missing_boot[PATH_MAX], untouched[PATH_MAX];
    const unsigned char keep[] = "KEEP";
    snprintf(missing_boot, sizeof(missing_boot), "%s/missing-boot.json", dir);
    snprintf(untouched, sizeof(untouched), "%s/untouched-slot.raw", dir);
    write_file(untouched, keep, sizeof(keep) - 1);
    snprintf(g_partition_device, sizeof(g_partition_device), "%s", untouched);
    rc = update_apply_at_root(v2_path, missing_boot, esp, mgr);
    assert(rc == UPDATE_ERR_INTERNAL);
    {
        unsigned char kbuf[4] = {0};
        read_file_into(untouched, kbuf, sizeof(keep) - 1);
        assert(memcmp(kbuf, keep, sizeof(keep) - 1) == 0);
    }
    printf("PASS: missing boot.json refused before writing any slot\n");

    /* 10. update_apply_at writes the payload into the inactive slot and
     * flips boot.json to that slot (active a -> b). */
    char apply_boot[PATH_MAX];
    snprintf(apply_boot, sizeof(apply_boot), "%s/apply-boot.json", dir);

    char slot_path[PATH_MAX];
    snprintf(slot_path, sizeof(slot_path), "%s/slot-b.raw", dir);

    const unsigned char old_slot[] = "OLD_SLOT_B_CONTENT_OLD_SLOT_B_CONTENT_OLD_SLOT_B";
    write_file(slot_path, old_slot, sizeof(old_slot) - 1);

    snprintf(g_partition_device, sizeof(g_partition_device), "%s", slot_path);

    make_default_state(&st);
    assert(boot_slot_write(apply_boot, &st) == 0);

    rc = update_apply_at(bundle_path, apply_boot);
    assert(rc == UPDATE_OK);

    struct boot_slot_state applied;
    assert(boot_slot_read(apply_boot, &applied) == 0);
    assert(applied.active_slot == 'b');
    assert(strcmp(applied.slot_b.version, "9.9.9") == 0);
    assert(strcmp(applied.slot_b.health, "pending") == 0);
    assert(applied.slot_b.boot_count == 0);
    assert(strcmp(applied.slot_a.version, "1.2.3") == 0);
    assert(strcmp(applied.slot_a.health, "good") == 0);
    printf("PASS: update_apply_at flips active slot and records pending\n");

    unsigned char written[64];
    size_t payload_len = sizeof(payload) - 1;
    read_file_into(slot_path, written, payload_len);
    assert(memcmp(written, payload, payload_len) == 0);
    printf("PASS: update_apply_at writes payload to inactive partition\n");

    /* 11. A bad-signature bundle is rejected before touching boot.json or the
     * inactive partition. */
    unsigned char *bad_sig = malloc(bundle_len);
    assert(bad_sig != NULL);
    memcpy(bad_sig, bundle, bundle_len);
    bad_sig[bundle_len - 1] = (bad_sig[bundle_len - 1] == 'a') ? 'b' : 'a';

    char bad_sig_path[PATH_MAX];
    snprintf(bad_sig_path, sizeof(bad_sig_path), "%s/apply-bad-sig.playosb", dir);
    write_file(bad_sig_path, bad_sig, bundle_len);

    make_default_state(&st);
    assert(boot_slot_write(apply_boot, &st) == 0);
    write_file(slot_path, old_slot, sizeof(old_slot) - 1);

    rc = update_apply_at(bad_sig_path, apply_boot);
    assert(rc == UPDATE_ERR_SIGNATURE_INVALID);

    assert(boot_slot_read(apply_boot, &applied) == 0);
    assert(applied.active_slot == 'a');
    assert(strcmp(applied.slot_b.health, "empty") == 0);
    printf("PASS: update_apply_at rejects bad signature without state change\n");

    /* 12. A bad-magic bundle is rejected before touching boot.json. */
    make_default_state(&st);
    assert(boot_slot_write(apply_boot, &st) == 0);

    rc = update_apply_at(bad_path, apply_boot);
    assert(rc == UPDATE_ERR_INVALID_BUNDLE);

    assert(boot_slot_read(apply_boot, &applied) == 0);
    assert(applied.active_slot == 'a');
    printf("PASS: update_apply_at rejects bad magic without state change\n");

    /* 13. The write target follows the running root, not a pending next-boot
     * slot left in boot.json by an applied-but-not-rebooted update. */
    assert(update_choose_target_slot('a', 'b') == 'a');
    assert(update_choose_target_slot('b', 'a') == 'b');
    assert(update_choose_target_slot('a', 'a') == 'b');
    assert(update_choose_target_slot('b', 'b') == 'a');
    assert(update_choose_target_slot('a', '\0') == 'b');
    printf("PASS: inactive slot avoids the running root after pending update\n");

    free(bad_sig);
    free(bad);
    free(bundle);

    /* Best-effort cleanup. */
    char p[PATH_MAX];
    snprintf(p, sizeof(p), "%s/boot.json", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/update.playosb", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/bad-sig.playosb", dir); unlink(p);
    snprintf(p, sizeof(p), "%s/bad-magic.playosb", dir); unlink(p);
    rmdir(dir);

    printf("\nAll boot slot + update verification tests passed.\n");
    return 0;
}
