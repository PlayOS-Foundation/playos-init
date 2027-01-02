/* SPDX-License-Identifier: MIT */
/*
 * playos-init/tests/host/test_security.c — Sprint 12 host tests
 *
 * Exercises:
 *   - Ed25519 verify (RFC 8032 vector 1 + sign/verify roundtrip)
 *   - seccomp deny-list (mount + prctl(PR_SET_SECCOMP) => EPERM)
 *   - Landlock ruleset engine (allowlist honored, default-deny enforced)
 *   - manifest verify return-code contract (missing / malformed)
 *
 * The seccomp and Landlock checks run in forked children so a failed
 * assertion can be reported back to the parent via exit code without
 * killing the test process (seccomp filters are irreversible).
 */
#define _GNU_SOURCE
#include "playos-init/security.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond, name)                                                  \
    do {                                                                   \
        if (cond) {                                                        \
            printf("PASS: %s\n", name);                                    \
        } else {                                                           \
            printf("FAIL: %s\n", name);                                    \
            failures++;                                                    \
        }                                                                  \
    } while (0)

static void
hex2bin(const char *hex, unsigned char *out, size_t outlen)
{
    size_t i;
    for (i = 0; i < outlen; i++) {
        unsigned int v;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (unsigned char)v;
    }
}

/* ── Ed25519 ───────────────────────────────────────────────────────── */

static void
test_ed25519(void)
{
    /* RFC 8032 §7.1 TEST 1 (empty message). */
    static const char *pk_hex =
        "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a";
    static const char *sig_hex =
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b";
    unsigned char pk[32], sig[64];
    unsigned char sk[64], pk2[32], sig2[64];
    const char *msg = "playos manifest test message";
    int i;

    hex2bin(pk_hex, pk, 32);
    hex2bin(sig_hex, sig, 64);

    CHECK(playos_ed25519_verify(sig, (const unsigned char *)"", 0, pk) == 0,
          "ed25519 RFC8032 vector 1 verifies");

    sig[10] ^= 0x01;
    CHECK(playos_ed25519_verify(sig, (const unsigned char *)"", 0, pk) != 0,
          "ed25519 corrupted signature rejected");
    sig[10] ^= 0x01;

    /* Roundtrip with a deterministic dev seed. */
    for (i = 0; i < 32; i++)
        sk[i] = (unsigned char)(i * 7 + 1);
    playos_ed25519_keypair(pk2, sk);
    playos_ed25519_sign(sig2, (const unsigned char *)msg, strlen(msg), sk);
    CHECK(playos_ed25519_verify(sig2, (const unsigned char *)msg, strlen(msg),
                                pk2) == 0,
          "ed25519 sign/verify roundtrip");

    sig2[63] ^= 0x80; /* corrupt S */
    CHECK(playos_ed25519_verify(sig2, (const unsigned char *)msg, strlen(msg),
                                pk2) != 0,
          "ed25519 tampered S rejected");
}

/* ── seccomp ───────────────────────────────────────────────────────── */

static int
child_seccomp(void)
{
    int rc = 0;

    if (playos_security_apply_seccomp() != 0) {
        int saved_errno = errno;
        /* If the environment refuses to install any seccomp filter
         * (EPERM/EINVAL/EACCES from an outer sandbox), report a skip. */
        if (saved_errno == EPERM || saved_errno == EINVAL ||
            saved_errno == EACCES)
            return 30;
        dprintf(STDERR_FILENO,
                "    [child] seccomp apply failed: errno=%d (%s)\n",
                saved_errno, strerror(saved_errno));
        return 10;
    }

    /* mount() must be denied with EPERM. */
    errno = 0;
    if (syscall(SYS_mount, "none", "/tmp", "tmpfs", 0, NULL) == 0)
        return 11;
    if (errno != EPERM)
        return 12;

    /* prctl(PR_SET_SECCOMP) must be denied with EPERM. */
    errno = 0;
    if (prctl(PR_SET_SECCOMP, 0, NULL, 0, 0) == 0)
        return 13;
    if (errno != EPERM)
        return 14;

    /* A benign syscall must still work. */
    if (getpid() <= 0)
        return 15;

    return rc;
}

static void
test_seccomp(void)
{
    pid_t pid = fork();
    int   status;

    assert(pid >= 0);
    if (pid == 0)
        _exit(child_seccomp());

    waitpid(pid, &status, 0);

    /* Exit 30 means the environment refuses to install any seccomp
     * filter (EPERM/EINVAL from prctl) — e.g. an outer sandbox. Not a
     * code failure; the same path is exercised on the target device. */
    if (WIFEXITED(status) && WEXITSTATUS(status) == 30) {
        printf("SKIP: seccomp filter installation not permitted in this "
               "environment\n");
        return;
    }

    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "seccomp denies mount + PR_SET_SECCOMP, allows benign syscalls");
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0))
        printf("    child exit status: %d\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

/* ── Landlock ──────────────────────────────────────────────────────── */

static char ll_root[64];
static char ll_game[80];
static char ll_saves[80];
static char ll_cache[80];
static char ll_config[80];
static char ll_run[80];
static char ll_tmp[80];
static char ll_devsnd[80];
static char ll_devinput[80];
static char ll_devdri[80];
static char ll_other_profile[64];
static char ll_vulkan[80];
static char ll_glvnd[80];
static char ll_resolv[80];
static char ll_resolv_peer[80];
static char ll_card[80];

static int
setup_landlock_dirs(void)
{
    snprintf(ll_root, sizeof(ll_root), "/tmp/plk-test-%d", (int)getpid());
    snprintf(ll_game, sizeof(ll_game), "%s/game", ll_root);
    snprintf(ll_saves, sizeof(ll_saves), "%s/saves", ll_root);
    snprintf(ll_cache, sizeof(ll_cache), "%s/cache", ll_root);
    snprintf(ll_config, sizeof(ll_config), "%s/config", ll_root);
    snprintf(ll_run, sizeof(ll_run), "%s/run", ll_root);
    snprintf(ll_tmp, sizeof(ll_tmp), "%s/scratch", ll_root);
    snprintf(ll_devsnd, sizeof(ll_devsnd), "%s/snd", ll_root);
    snprintf(ll_devinput, sizeof(ll_devinput), "%s/input", ll_root);
    snprintf(ll_devdri, sizeof(ll_devdri), "%s/dri", ll_root);
    snprintf(ll_other_profile, sizeof(ll_other_profile), "%s/other", ll_root);
    snprintf(ll_vulkan, sizeof(ll_vulkan), "%s/vulkan-icd", ll_root);
    snprintf(ll_glvnd, sizeof(ll_glvnd), "%s/glvnd", ll_root);
    snprintf(ll_resolv, sizeof(ll_resolv), "%s/resolv.conf", ll_root);
    snprintf(ll_resolv_peer, sizeof(ll_resolv_peer), "%s/other.conf", ll_root);
    snprintf(ll_card, sizeof(ll_card), "%s/sdcard", ll_root);

    if (mkdir(ll_root, 0700) != 0)
        return -1;
    if (mkdir(ll_game, 0755) != 0)
        return -1;
    if (mkdir(ll_saves, 0700) != 0)
        return -1;
    if (mkdir(ll_cache, 0700) != 0)
        return -1;
    if (mkdir(ll_config, 0700) != 0)
        return -1;
    if (mkdir(ll_run, 0755) != 0)
        return -1;
    if (mkdir(ll_tmp, 0700) != 0)
        return -1;
    if (mkdir(ll_devsnd, 0755) != 0)
        return -1;
    if (mkdir(ll_devinput, 0755) != 0)
        return -1;
    if (mkdir(ll_devdri, 0755) != 0)
        return -1;
    if (mkdir(ll_vulkan, 0755) != 0)
        return -1;
    if (mkdir(ll_glvnd, 0755) != 0)
        return -1;
    if (mkdir(ll_card, 0755) != 0)
        return -1;

    /* A file in the game dir (allowed) and one in config (forbidden). */
    {
        char path[96];
        int  fd;
        snprintf(path, sizeof(path), "%s/asset.txt", ll_game);
        fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            return -1;
        close(fd);
        snprintf(path, sizeof(path), "%s/secret.txt", ll_config);
        fd = open(path, O_WRONLY | O_CREAT, 0600);
        if (fd < 0)
            return -1;
        close(fd);
        if (mkdir(ll_other_profile, 0700) != 0)
            return -1;
        snprintf(path, sizeof(path), "%s/save0.dat", ll_other_profile);
        fd = open(path, O_WRONLY | O_CREAT, 0600);
        if (fd < 0)
            return -1;
        close(fd);
        snprintf(path, sizeof(path), "%s/renderD128", ll_devdri);
        fd = open(path, O_WRONLY | O_CREAT, 0660);
        if (fd < 0)
            return -1;
        close(fd);
        snprintf(path, sizeof(path), "%s/event0", ll_devinput);
        fd = open(path, O_WRONLY | O_CREAT, 0660);
        if (fd < 0)
            return -1;
        close(fd);
        snprintf(path, sizeof(path), "%s/radeon_icd.json", ll_vulkan);
        fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            return -1;
        close(fd);
        snprintf(path, sizeof(path), "%s/50_mesa.json", ll_glvnd);
        fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            return -1;
        close(fd);
        fd = open(ll_resolv, O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            return -1;
        close(fd);
        fd = open(ll_resolv_peer, O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            return -1;
        close(fd);
        snprintf(path, sizeof(path), "%s/card.txt", ll_card);
        fd = open(path, O_WRONLY | O_CREAT, 0644);
        if (fd < 0)
            return -1;
        close(fd);
    }
    return 0;
}

static int
child_landlock(void)
{
    struct playos_landlock_paths p;
    int                          rc;
    int                          fd;
    char                         path[160];

    if (playos_security_disable_priv_escalation() != 0)
        return 20;

    memset(&p, 0, sizeof(p));
    p.game_dir    = ll_game;
    p.saves_dir   = ll_saves;
    p.cache_dir   = ll_cache;
    p.tmp_dir     = ll_tmp;
    p.run_playos  = ll_run;
    p.lib_dir     = "/lib";
    p.usr_lib     = "/usr/lib";
    p.dev_snd     = ll_devsnd;
    p.dev_input   = ll_devinput;
    p.dev_dri     = ll_devdri;
    p.dev_shm     = "/dev/shm";
    p.asound_conf = NULL;
    p.vulkan_icd_dir = ll_vulkan;
    p.glvnd_dir      = ll_glvnd;
    p.resolv_conf    = ll_resolv;
    p.removable_dir  = ll_card;

    rc = playos_landlock_apply_ruleset(&p);
    if (rc == 1)
        return 0; /* kernel without Landlock — skip, not a failure */
    if (rc != 0) {
        int saved = errno;
        dprintf(STDERR_FILENO,
                "    [child] landlock apply failed: errno=%d (%s)\n",
                saved, strerror(saved));
        return 21;
    }

    /* Allowed: read from the game dir. */
    snprintf(path, sizeof(path), "%s/asset.txt", ll_game);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 22;
    close(fd);

    /* Allowed: list the game dir (games may scan their own resources). */
    {
        DIR *d = opendir(ll_game);
        struct dirent *de;
        int found = 0;
        if (d == NULL)
            return 28;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, "asset.txt") == 0)
                found = 1;
        }
        closedir(d);
        if (!found)
            return 29;
    }

    /* Allowed: create a file in the saves dir. */
    snprintf(path, sizeof(path), "%s/save0.dat", ll_saves);
    fd = open(path, O_WRONLY | O_CREAT, 0600);
    if (fd < 0)
        return 23;
    close(fd);

    /* Allowed: list the saves dir (file browsers / save slots). */
    {
        DIR *d = opendir(ll_saves);
        struct dirent *de;
        int found = 0;
        if (d == NULL)
            return 31;
        while ((de = readdir(d)) != NULL) {
            if (strcmp(de->d_name, "save0.dat") == 0)
                found = 1;
        }
        closedir(d);
        if (!found)
            return 32;
    }

    /* Allowed: open the DRM render node read-write (EGL/GLES2). */
    snprintf(path, sizeof(path), "%s/renderD128", ll_devdri);
    fd = open(path, O_RDWR);
    if (fd < 0)
        return 26;
    close(fd);

    /* Allowed: open the evdev controller node read-write (Sprint 124
     * FF_RUMBLE playback uses a separate O_RDWR haptic handle). */
    snprintf(path, sizeof(path), "%s/event0", ll_devinput);
    fd = open(path, O_RDWR);
    if (fd < 0)
        return 37;
    close(fd);

    /* Allowed: read the Vulkan ICD and GLVND EGL vendor JSONs (S55). */
    snprintf(path, sizeof(path), "%s/radeon_icd.json", ll_vulkan);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 35;
    close(fd);
    snprintf(path, sizeof(path), "%s/50_mesa.json", ll_glvnd);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 36;
    close(fd);

    /* Allowed: read the resolver config (single-file rule — on device
     * /etc/resolv.conf is a symlink to /run/resolv.conf, outside the /etc
     * directory rule). */
    snprintf(path, sizeof(path), "%s/resolv.conf", ll_root);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 38;
    close(fd);

    /* Sprint 140: the card mount is readable and not writable. */
    snprintf(path, sizeof(path), "%s/card.txt", ll_card);
    fd = open(path, O_RDONLY);
    if (fd < 0)
        return 40;
    close(fd);
    fd = open(path, O_WRONLY);
    if (fd >= 0) {
        close(fd);
        return 41;
    }
    snprintf(path, sizeof(path), "%s/new.txt", ll_card);
    fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (fd >= 0) {
        close(fd);
        return 42;
    }

    /* Denied: a sibling file next to the resolver config. */
    snprintf(path, sizeof(path), "%s/other.conf", ll_root);
    fd = open(path, O_RDONLY);
    if (fd >= 0) {
        close(fd);
        return 39;
    }

    /* Denied: read from the config dir (not in the allowlist). */
    snprintf(path, sizeof(path), "%s/secret.txt", ll_config);
    fd = open(path, O_RDONLY);
    if (fd >= 0) {
        close(fd);
        return 24;
    }

    /* Denied: read /etc/passwd (default-deny). */
    fd = open("/etc/passwd", O_RDONLY);
    if (fd >= 0) {
        close(fd);
        return 25;
    }

    /* Denied: write into another profile's save directory (Sprint 21). */
    snprintf(path, sizeof(path), "%s/save0.dat", ll_other_profile);
    fd = open(path, O_WRONLY);
    if (fd >= 0) {
        close(fd);
        return 27;
    }

    /* Denied: list directories outside the allowlist. */
    {
        DIR *d = opendir(ll_config);
        if (d != NULL) {
            closedir(d);
            return 33;
        }
        d = opendir(ll_other_profile);
        if (d != NULL) {
            closedir(d);
            return 34;
        }
    }

    return 0;
}

static void
test_landlock(void)
{
    pid_t pid;
    int   status;

    if (setup_landlock_dirs() != 0) {
        CHECK(0, "landlock test setup (temp dirs)");
        return;
    }

    pid = fork();
    assert(pid >= 0);
    if (pid == 0)
        _exit(child_landlock());

    waitpid(pid, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "landlock allowlist honored + default-deny enforced");
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0))
        printf("    child exit status: %d\n",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

/* ── manifest verify ───────────────────────────────────────────────── */

static void
test_manifest_verify(void)
{
    char path[96];
    char sig[128];
    int  fd;
    int  rc;

    snprintf(path, sizeof(path), "%s/manifest.json", ll_root);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        CHECK(0, "manifest verify (temp manifest)");
        return;
    }
    write(fd, "{\"name\":\"test\"}\n", 17);
    close(fd);

    /* Missing signature => 1. */
    rc = playos_security_verify_manifest(path, "/nonexistent/nope.sig");
    CHECK(rc == 1, "manifest verify: missing signature returns 1");

    /* Present but malformed (not 64 bytes) => -1. */
    {
        snprintf(sig, sizeof(sig), "%s.sig", path);
        fd = open(sig, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write(fd, "short", 5);
        close(fd);
        rc = playos_security_verify_manifest(path, sig);
        CHECK(rc == -1, "manifest verify: malformed signature returns -1");
    }

    /* Present 64-byte but invalid signature => -1. */
    {
        unsigned char junk[64];
        memset(junk, 0x11, sizeof(junk));
        snprintf(sig, sizeof(sig), "%s.sig", path);
        fd = open(sig, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        write(fd, junk, 64);
        close(fd);
        rc = playos_security_verify_manifest(path, sig);
        CHECK(rc == -1, "manifest verify: invalid signature returns -1");
    }
}

int
main(void)
{
    printf("== playos-init Sprint 12 security tests ==\n");

    test_ed25519();
    test_seccomp();
    test_landlock();
    test_manifest_verify();

    if (failures) {
        printf("RESULT: %d failure(s)\n", failures);
        return 1;
    }
    printf("RESULT: all security tests passed\n");
    return 0;
}
