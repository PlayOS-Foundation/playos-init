/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/update_client.c — internet update policy (Sprint 23.3)
 *
 * The helper does HTTP; this file decides. A check or download starts a child,
 * answers immediately, and completes when the helper reports over control.sock
 * (the playos-install-worker pattern). Nothing here blocks the main loop: the
 * only time-based action is the helper deadline, enforced in playos_update_tick().
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ipc.h"
#include "playos-init/init.h"
#include "playos-init/update_client.h"
#include "playos-init/update.h"
#include "playos-init/update_key.h"
#include "playos-init/update_policy.h"
#include "playos-init/security.h"
#include "playos-init/boot_slot.h"
#include "playos-init/sha256.h"
#include "playos-init/time_sync.h"
#include "playos-init/version.h"
#include "playos-init/ipc_handler.h"

/* Declared locally, as the other init subsystems do (logging.c defines it). */
extern void playos_log_write(struct playos_init_state *s, const char *tag,
                             const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

#define UPDATE_DIR          "/data/updates"
#define UPDATE_URL_PATH     "/data/config/update-url"
#define DEFAULT_MANIFEST_PROD \
    "https://github.com/PlayOS-Foundation/playos-refdistro/releases/latest/download/playos-update.json"
#define DEFAULT_MANIFEST_DEV \
    "https://github.com/PlayOS-Foundation/playos-refdistro/releases/download/dev-latest/playos-update.json"
#define HELPER_PATH         "/usr/bin/playos-update-fetch"
#define BUILD_INFO_PATH     "/etc/playos/build-info"
#define ALLOW_HTTP_MARKER   "/data/config/allow-http-update"
#define MANIFEST_MAX_BYTES  (256 * 1024)
#define BUNDLE_MAX_BYTES    (512LL * 1024 * 1024)
#define SPACE_MARGIN_BYTES  (16LL * 1024 * 1024)
#define HELPER_TIMEOUT_MS   (1830LL * 1000)   /* helper's own total is 1800 s */
#define EXIT_GRACE_MS       300               /* let a late message win the race */

/* ── Small JSON readers (flat object, like update.c) ────────────────── */

static int
json_str(const char *json, const char *key, char *out, size_t out_sz)
{
    char pat[48];
    const char *p;
    const char *end;
    size_t len;

    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (!p)
        return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p)
        return -1;
    p = strchr(p, '"');
    if (!p)
        return -1;
    end = strchr(p + 1, '"');
    if (!end)
        return -1;
    len = (size_t)(end - (p + 1));
    if (len >= out_sz)
        return -1;
    memcpy(out, p + 1, len);
    out[len] = '\0';
    return 0;
}

static int
json_ll(const char *json, const char *key, long long *out)
{
    char pat[48];
    const char *p;
    char *end = NULL;
    long long v;

    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (!p)
        return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p)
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

/* ── Channel and version ────────────────────────────────────────────── */

const char *
playos_update_channel(void)
{
    static char channel[16];
    static int loaded;
    FILE *f;
    char line[128];
    char *v;

    if (loaded)
        return channel;
    loaded = 1;
    snprintf(channel, sizeof(channel), "dev");

    f = fopen(BUILD_INFO_PATH, "r");
    if (!f)
        return channel;
    while (fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, "PLAYOS_CHANNEL=", 15) != 0)
            continue;
        v = line + 15;
        v[strcspn(v, "\r\n")] = '\0';
        if (strcmp(v, "dev") == 0 || strcmp(v, "prod") == 0)
            snprintf(channel, sizeof(channel), "%s", v);
        break;
    }
    fclose(f);
    return channel;
}

/* Version of the rootfs that is actually running. build-info is the truth;
 * boot.json can still hold the manufactured 0.1.0 default after a clean
 * install, which made the first check re-offer the installed version. */
static void
active_version(char *out, size_t out_sz)
{
    struct boot_slot_state st;

    out[0] = '\0';
    if (playos_build_info_version(BUILD_INFO_PATH, out, out_sz) == 0)
        return;
    if (boot_slot_read(PLAYOS_BOOT_JSON_PATH, &st) != 0)
        return;
    if (st.active_slot == 'b')
        snprintf(out, out_sz, "%s", st.slot_b.version);
    else
        snprintf(out, out_sz, "%s", st.slot_a.version);
}

/*
 * Resolve the manifest URL. An explicit URL wins; otherwise the first
 * non-empty line of /data/config/update-url, and failing that the channel's
 * default release asset. The default keeps the shell's Check button useful
 * with no configuration at all.
 */
static void
resolve_manifest_url(const char *url, char *out, size_t out_sz)
{
    const char *def;
    FILE *f;
    char line[512];

    if (url && url[0]) {
        snprintf(out, out_sz, "%s", url);
        return;
    }

    f = fopen(UPDATE_URL_PATH, "r");
    if (f != NULL) {
        while (fgets(line, sizeof(line), f) != NULL) {
            char *v = line;

            v[strcspn(v, "\r\n")] = '\0';
            while (*v == ' ' || *v == '\t')
                v++;
            if (*v != '\0') {
                snprintf(out, out_sz, "%s", v);
                fclose(f);
                return;
            }
        }
        fclose(f);
    }

    def = strcmp(playos_update_channel(), "prod") == 0
              ? DEFAULT_MANIFEST_PROD
              : DEFAULT_MANIFEST_DEV;
    snprintf(out, out_sz, "%s", def);
}

/* ── Events to the shell ────────────────────────────────────────────── */

static void
emit_check_result(struct playos_init_state *s, const char *status,
                  const char *version, long long size, const char *reason)
{
    char fields[640];

    if (reason)
        snprintf(fields, sizeof(fields),
                 "\"status\":\"%s\",\"version\":\"%s\",\"size\":%lld,"
                 "\"reason\":\"%s\"",
                 status, version ? version : "", size, reason);
    else
        snprintf(fields, sizeof(fields),
                 "\"status\":\"%s\",\"version\":\"%s\",\"size\":%lld",
                 status, version ? version : "", size);
    playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_UPDATE_CHECK_RESULT, fields);
}

static void
emit_error(struct playos_init_state *s, const char *step, const char *reason)
{
    char fields[160];

    snprintf(fields, sizeof(fields), "\"step\":\"%s\",\"reason\":\"%s\"",
             step, reason ? reason : "unknown");
    playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_UPDATE_ERROR, fields);
}

static void
emit_progress(struct playos_init_state *s, const char *step, int percent)
{
    char fields[96];

    snprintf(fields, sizeof(fields), "\"step\":\"%s\",\"percent\":%d", step,
             percent);
    playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_UPDATE_PROGRESS, fields);
}

static void
emit_download_complete(struct playos_init_state *s, const char *path,
                       const char *version, long long size)
{
    char fields[512];

    snprintf(fields, sizeof(fields),
             "\"path\":\"%s\",\"version\":\"%s\",\"size\":%lld", path,
             version ? version : "", size);
    playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_DOWNLOAD_COMPLETE, fields);
}

/* ── Helpers ────────────────────────────────────────────────────────── */

static long long
mono_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000L;
}

static int
sha256_file(const char *path, char out_hex[65])
{
    unsigned char buf[65536];
    unsigned char digest[32];
    sha256_ctx ctx;
    ssize_t n;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        return -1;
    sha256_init(&ctx);
    while ((n = read(fd, buf, sizeof(buf))) > 0)
        sha256_update(&ctx, buf, (size_t)n);
    close(fd);
    if (n < 0)
        return -1;

    sha256_final(&ctx, digest);
    for (int i = 0; i < 32; i++)
        snprintf(out_hex + i * 2, 3, "%02x", digest[i]);
    return 0;
}

/* Read at most cap-1 bytes into a NUL-terminated buffer. */
static long
read_small_file(const char *path, char *buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0)
        return -1;
    n = read(fd, buf, cap - 1);
    close(fd);
    if (n < 0)
        return -1;
    buf[n] = '\0';
    return (long)n;
}

static int
free_bytes(const char *path, long long *out)
{
    struct statvfs vfs;

    if (statvfs(path, &vfs) != 0)
        return -1;
    *out = (long long)vfs.f_bavail * (long long)vfs.f_frsize;
    return 0;
}

/* Forget the in-flight request; the helper is left to exit on its own so the
 * reap hook still recognises its PID. */
static void
finish_request(struct playos_init_state *s)
{
    s->update.phase = PLAYOS_UPDATE_IDLE;
    s->update.exited = 0;
    s->update.deadline_ms = 0;
    s->update.retry_ms = 0;
}

/* Stop a helper that has not reported yet. */
static void
abort_request(struct playos_init_state *s)
{
    if (s->update.pid > 0) {
        kill(s->update.pid, SIGTERM);
        s->update.pid = 0;
    }
    finish_request(s);
}

static void
remove_partials(struct playos_init_state *s)
{
    if (s->update.manifest[0])
        unlink(s->update.manifest);
    if (s->update.sig[0])
        unlink(s->update.sig);
    /* A resume partial belongs to a download; a failed check must keep it. */
    if (s->update.phase == PLAYOS_UPDATE_DOWNLOADING && s->update.part[0])
        unlink(s->update.part);
}

/* Keep the requested bundle and its resumable .part; drop other versions. */
static void
prune_staged(const char *keep)
{
    DIR *d = opendir(UPDATE_DIR);
    struct dirent *e;

    if (!d)
        return;
    while ((e = readdir(d)) != NULL) {
        char path[512];
        int is_keep;
        int is_keep_part;

        if (e->d_name[0] == '.')
            continue;
        if (!strstr(e->d_name, ".playosb"))
            continue;
        snprintf(path, sizeof(path), "%s/%s", UPDATE_DIR, e->d_name);
        is_keep = keep && strcmp(path, keep) == 0;
        is_keep_part = keep &&
            strncmp(path, keep, strlen(keep)) == 0 &&
            strcmp(path + strlen(keep), ".part") == 0;
        if (!is_keep && !is_keep_part)
            unlink(path);
    }
    closedir(d);
}

/* ── Preconditions ──────────────────────────────────────────────────── */

static int
preconditions(struct playos_init_state *s, const char **reason)
{
    time_t now = time(NULL);

    if (!playos_time_has_default_route()) {
        *reason = "no_network";
        return -1;
    }
    if (!playos_time_plausible(now)) {
        /* One attempt; the caller gets clock_invalid either way and can retry
         * once the sync lands. */
        playos_time_request_sync(s, 1);
        *reason = "clock_invalid";
        return -1;
    }
    return 0;
}

/* ── Starting the helper ────────────────────────────────────────────── */

static pid_t
spawn_helper(struct playos_init_state *s, char *const argv[])
{
    pid_t pid = fork();

    if (pid < 0) {
        playos_log_write(s, "update", "helper fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);

        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            if (devnull > STDERR_FILENO)
                close(devnull);
        }
        execv(HELPER_PATH, argv);
        _exit(127);
    }

    s->update.pid = pid;
    s->update.exited = 0;
    s->update.deadline_ms = mono_ms() + HELPER_TIMEOUT_MS;
    return pid;
}

static void
helper_argv(const char *mode, const char *url, const char *a1, const char *a2,
            const char *a3, const char *a4, long long request_id,
            char **argv, char *idbuf)
{
    int n = 0;

    snprintf(idbuf, 32, "%lld", request_id);

    argv[n++] = (char *)HELPER_PATH;
    argv[n++] = (char *)mode;
    argv[n++] = (char *)"--url";
    argv[n++] = (char *)url;
    if (a1) { argv[n++] = (char *)"--manifest-out"; argv[n++] = (char *)a1; }
    if (a2) { argv[n++] = (char *)"--sig-out"; argv[n++] = (char *)a2; }
    if (a3) { argv[n++] = (char *)"--part"; argv[n++] = (char *)a3; }
    if (a4) { argv[n++] = (char *)"--size"; argv[n++] = (char *)a4; }
    argv[n++] = (char *)"--request-id";
    argv[n++] = idbuf;
    if (access(ALLOW_HTTP_MARKER, F_OK) == 0)
        argv[n++] = (char *)"--allow-http";
    argv[n] = NULL;
}

/* ── Check ──────────────────────────────────────────────────────────── */

/* Start one child for the check URL already stored in s->update.url. */
static int
start_check_attempt(struct playos_init_state *s)
{
    char idbuf[32];
    char *argv[20];

    remove_partials(s);
    s->update.request_id++;
    s->update.check_attempts++;
    s->update.retry_ms = 0;
    snprintf(s->update.manifest, sizeof(s->update.manifest),
             "%s/.manifest.%lld", UPDATE_DIR, s->update.request_id);
    snprintf(s->update.sig, sizeof(s->update.sig), "%s.sig",
             s->update.manifest);

    helper_argv("check", s->update.url, s->update.manifest, s->update.sig,
                NULL, NULL, s->update.request_id, argv, idbuf);
    if (spawn_helper(s, argv) < 0)
        return -1;

    s->update.phase = PLAYOS_UPDATE_CHECKING;
    playos_log_write(s, "update", "check started (attempt %d) for %s",
                     s->update.check_attempts, s->update.url);
    return 0;
}

int
playos_update_check_start(struct playos_init_state *s, const char *url)
{
    const char *reason = NULL;
    char resolved[512];

    if (s->update.phase != PLAYOS_UPDATE_IDLE)
        return -1;
    resolve_manifest_url(url, resolved, sizeof(resolved));
    if (preconditions(s, &reason) != 0) {
        emit_check_result(s, "error", "", 0, reason);
        return -1;
    }

    snprintf(s->update.url, sizeof(s->update.url), "%s", resolved);
    s->update.check_attempts = 0;
    if (start_check_attempt(s) < 0) {
        emit_check_result(s, "error", "", 0, "internal");
        s->update.deadline_ms = 0;
        return -1;
    }
    return 0;
}

/* ── Download ───────────────────────────────────────────────────────── */

int
playos_update_download_start(struct playos_init_state *s, const char *url,
                             const char *sha256, long long size,
                             const char *version)
{
    const char *reason = NULL;
    char ubuf[512];
    char sbuf[65];
    char vbuf[64];
    long long sz;
    long long freeb = 0;
    char idbuf[32];
    char sizebuf[32];
    char *argv[20];

    if (s->update.phase != PLAYOS_UPDATE_IDLE)
        return -1;

    /* The shell only sends StartDownload; the verified manifest from the last
     * check supplies anything it does not carry. Copy into locals first: the
     * fallbacks alias the state fields we are about to overwrite. */
    snprintf(ubuf, sizeof(ubuf), "%s",
             (url && url[0]) ? url : s->update.url);
    snprintf(sbuf, sizeof(sbuf), "%s",
             (sha256 && strlen(sha256) == 64) ? sha256 : s->update.sha256);
    snprintf(vbuf, sizeof(vbuf), "%s",
             (version && version[0]) ? version : s->update.version);
    sz = (size > 0) ? size : s->update.size;

    /* Never combine a requested version with another version's URL/hash. */
    if (version && version[0] && s->update.version[0] &&
        strcmp(version, s->update.version) != 0) {
        emit_error(s, "download", "invalid_bundle");
        return -1;
    }

    if (!ubuf[0] || strlen(sbuf) != 64 || sz <= 0 || !vbuf[0]) {
        emit_error(s, "download", "invalid_bundle");
        return -1;
    }
    if (sz > BUNDLE_MAX_BYTES) {
        emit_error(s, "verify", "invalid_bundle");
        return -1;
    }
    if (preconditions(s, &reason) != 0) {
        emit_error(s, "download", reason);
        return -1;
    }
    if (free_bytes("/data", &freeb) == 0 && freeb < sz + SPACE_MARGIN_BYTES) {
        emit_error(s, "download", "insufficient_space");
        return -1;
    }

    snprintf(s->update.dest, sizeof(s->update.dest), "%s/%s.playosb",
             UPDATE_DIR, vbuf);
    if (access(s->update.dest, R_OK) == 0) {
        emit_error(s, "download", "bundle_staged");
        return -1;
    }
    prune_staged(s->update.dest);

    snprintf(s->update.url, sizeof(s->update.url), "%s", ubuf);
    snprintf(s->update.sha256, sizeof(s->update.sha256), "%s", sbuf);
    snprintf(s->update.version, sizeof(s->update.version), "%s", vbuf);
    s->update.size = sz;
    snprintf(s->update.part, sizeof(s->update.part), "%s.part",
             s->update.dest);
    /* Keep an existing .part: the helper resumes when the size allows and the
     * final SHA-256 still decides. */

    s->update.request_id++;
    snprintf(sizebuf, sizeof(sizebuf), "%lld", sz);
    helper_argv("download", s->update.url, NULL, NULL, s->update.part, sizebuf,
                s->update.request_id, argv, idbuf);
    if (spawn_helper(s, argv) < 0) {
        emit_error(s, "download", "internal");
        s->update.deadline_ms = 0;
        return -1;
    }

    s->update.phase = PLAYOS_UPDATE_DOWNLOADING;
    playos_log_write(s, "update", "download started for %s (%lld bytes)",
                     vbuf, sz);
    return 0;
}

int
playos_update_download_pause(struct playos_init_state *s)
{
    if (!s || s->update.phase != PLAYOS_UPDATE_DOWNLOADING)
        return -1;
    /* Keep the PID: the reap hook clears it when the helper exits. */
    if (s->update.pid > 0)
        kill(s->update.pid, SIGTERM);
    finish_request(s);
    playos_log_write(s, "update", "download paused (%s kept)",
                     s->update.part[0] ? s->update.part : "no partial");
    return 0;
}

int
playos_update_download_stop(struct playos_init_state *s)
{
    if (!s)
        return -1;
    if (s->update.phase == PLAYOS_UPDATE_DOWNLOADING) {
        if (s->update.pid > 0)
            kill(s->update.pid, SIGTERM);
        finish_request(s);
    } else if (s->update.phase != PLAYOS_UPDATE_IDLE) {
        return -1;
    }
    if (s->update.part[0])
        unlink(s->update.part);
    playos_log_write(s, "update", "download stopped (%s removed)",
                     s->update.part[0] ? s->update.part : "no partial");
    return 0;
}

/* ── Messages from the helper ───────────────────────────────────────── */

/* Verify the raw manifest signature and parse the signed bytes. */
static int
verify_manifest(const char *manifest_path, const char *sig_path, char *json,
                size_t json_cap)
{
    unsigned char sig[64];
    long mlen;
    ssize_t n;
    int fd;

    mlen = read_small_file(manifest_path, json, json_cap);
    if (mlen <= 0)
        return -1;

    fd = open(sig_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    n = read(fd, sig, sizeof(sig));
    close(fd);
    if (n != (ssize_t)sizeof(sig))
        return -1;

    if (playos_ed25519_verify(sig, (const unsigned char *)json,
                              (size_t)mlen, PLAYOS_UPDATE_PUBLIC_KEY) != 0)
        return -1;
    return 0;
}

static void
handle_fetched(struct playos_init_state *s)
{
    char *buf;
    char version[64] = {0};
    char channel[16] = {0};
    char url[512] = {0};
    char sha[65] = {0};
    char active[64] = {0};
    char dest[256];
    long long size = 0;

    if (s->update.phase != PLAYOS_UPDATE_CHECKING)
        return;

    buf = malloc(MANIFEST_MAX_BYTES);
    if (!buf) {
        emit_check_result(s, "error", "", 0, "internal");
        finish_request(s);
        return;
    }

    if (verify_manifest(s->update.manifest, s->update.sig, buf,
                        MANIFEST_MAX_BYTES) != 0) {
        emit_check_result(s, "error", "", 0, "manifest_signature_invalid");
        goto done;
    }
    if (json_str(buf, "version", version, sizeof(version)) != 0 ||
        json_str(buf, "channel", channel, sizeof(channel)) != 0 ||
        json_str(buf, "bundle_url", url, sizeof(url)) != 0 ||
        json_str(buf, "bundle_sha256", sha, sizeof(sha)) != 0 ||
        json_ll(buf, "bundle_size", &size) != 0) {
        emit_check_result(s, "error", "", 0, "invalid_bundle");
        goto done;
    }
    free(buf);
    buf = NULL;

    if (size <= 0 || size > BUNDLE_MAX_BYTES || strlen(sha) != 64) {
        emit_check_result(s, "error", version, 0, "invalid_bundle");
        goto done;
    }
    if (strcmp(channel, playos_update_channel()) != 0) {
        emit_check_result(s, "error", version, 0, "channel_mismatch");
        goto done;
    }

    active_version(active, sizeof(active));
    if (playos_version_compare(version, active) <= 0) {
        emit_check_result(s, "up_to_date", version, size, NULL);
        goto done;
    }

    snprintf(dest, sizeof(dest), "%s/%s.playosb", UPDATE_DIR, version);
    if (access(dest, R_OK) == 0) {
        emit_check_result(s, "staged", version, size, NULL);
        goto done;
    }

    /* Remember the signed fields so StartDownload needs only a version. */
    snprintf(s->update.url, sizeof(s->update.url), "%s", url);
    snprintf(s->update.sha256, sizeof(s->update.sha256), "%s", sha);
    snprintf(s->update.version, sizeof(s->update.version), "%s", version);
    s->update.size = size;

    emit_check_result(s, "update_available", version, size, NULL);

done:
    free(buf);
    remove_partials(s);
    finish_request(s);
}

static void
handle_progress(struct playos_init_state *s, const char *json)
{
    char step[32] = "download";
    long long percent = 0;

    if (s->update.phase != PLAYOS_UPDATE_DOWNLOADING)
        return;

    (void)json_str(json, "step", step, sizeof(step));
    if (json_ll(json, "percent", &percent) != 0)
        return;
    if (percent < 0)
        percent = 0;
    if (percent > 100)
        percent = 100;
    emit_progress(s, step, (int)percent);
}

static void
handle_complete(struct playos_init_state *s, const char *json)
{
    long long size = -1;
    char got[65];

    if (s->update.phase != PLAYOS_UPDATE_DOWNLOADING)
        return;

    /* The helper enforces this too; check again before hashing 140 MB. */
    (void)json_ll(json, "size", &size);
    if (size != s->update.size) {
        remove_partials(s);
        emit_error(s, "verify", "download_failed");
        finish_request(s);
        return;
    }

    if (sha256_file(s->update.part, got) != 0 ||
        strcmp(got, s->update.sha256) != 0) {
        remove_partials(s);
        emit_error(s, "verify", "checksum_mismatch");
        finish_request(s);
        return;
    }
    if (rename(s->update.part, s->update.dest) != 0) {
        playos_log_write(s, "update", "rename to %s failed: %s",
                         s->update.dest, strerror(errno));
        remove_partials(s);
        emit_error(s, "verify", "download_failed");
        finish_request(s);
        return;
    }

    emit_progress(s, "verify", 100);
    emit_download_complete(s, s->update.dest, s->update.version,
                           s->update.size);
    playos_log_write(s, "update", "staged %s", s->update.dest);
    finish_request(s);
}

static void
handle_fetch_error(struct playos_init_state *s, const char *json)
{
    char reason[64] = "unknown";

    (void)json_str(json, "reason", reason, sizeof(reason));

    if (s->update.phase == PLAYOS_UPDATE_CHECKING) {
        if (playos_update_check_should_retry(reason,
                                             s->update.check_attempts)) {
            playos_log_write(s, "update",
                             "check attempt %d failed (%s); retrying",
                             s->update.check_attempts, reason);
            remove_partials(s);
            s->update.deadline_ms = 0;
            s->update.exited = 0;
            s->update.retry_ms =
                mono_ms() + PLAYOS_UPDATE_CHECK_RETRY_DELAY_MS;
            return;
        }
        emit_check_result(s, "error", "", 0,
                          playos_update_check_result_reason(reason));
    } else if (s->update.phase == PLAYOS_UPDATE_DOWNLOADING) {
        emit_error(s, "download",
                   strcmp(reason, "tls_failed") == 0 ? "tls_failed"
                                                     : "download_failed");
    }
    playos_log_write(s, "update", "helper error: %s", reason);
    remove_partials(s);
    finish_request(s);
}

int
playos_update_handle_message(struct playos_init_state *s,
                             const struct playos_ipc_message *msg)
{
    long long rid = -1;
    const char *type = msg->type;

    if (!type)
        return 0;
    if (strcmp(type, PLAYOS_IPC_TYPE_UPDATE_FETCH_FETCHED) != 0 &&
        strcmp(type, PLAYOS_IPC_TYPE_UPDATE_FETCH_PROGRESS) != 0 &&
        strcmp(type, PLAYOS_IPC_TYPE_UPDATE_FETCH_COMPLETE) != 0 &&
        strcmp(type, PLAYOS_IPC_TYPE_UPDATE_FETCH_ERROR) != 0)
        return 0;

    /* A late message from a previous fetch must not move the current one. */
    if (json_ll(msg->json_raw, "request_id", &rid) != 0 ||
        rid != s->update.request_id)
        return 1;

    if (strcmp(type, PLAYOS_IPC_TYPE_UPDATE_FETCH_FETCHED) == 0)
        handle_fetched(s);
    else if (strcmp(type, PLAYOS_IPC_TYPE_UPDATE_FETCH_PROGRESS) == 0)
        handle_progress(s, msg->json_raw);
    else if (strcmp(type, PLAYOS_IPC_TYPE_UPDATE_FETCH_COMPLETE) == 0)
        handle_complete(s, msg->json_raw);
    else
        handle_fetch_error(s, msg->json_raw);
    return 1;
}

/* ── Lifecycle ──────────────────────────────────────────────────────── */

int
playos_update_child_exited(struct playos_init_state *s, pid_t pid,
                           int wstatus)
{
    int code = -1;
    int sig = 0;

    if (pid <= 0 || pid != s->update.pid)
        return 0;

    if (WIFEXITED(wstatus))
        code = WEXITSTATUS(wstatus);
    if (WIFSIGNALED(wstatus))
        sig = WTERMSIG(wstatus);

    s->update.pid = 0;

    /* A terminal message already finished this request: nothing to do but
     * let the next start clean up. */
    if (s->update.phase == PLAYOS_UPDATE_IDLE)
        return 1;

    /* A retry is armed; the next attempt starts once the retry deadline
     * passes and the helper PID is clear. */
    if (s->update.retry_ms != 0) {
        s->update.exited = 0;
        return 1;
    }

    s->update.exited = 1;
    /* The helper reports before it exits, so a message may still be sitting
     * in the socket. Give it a moment before calling this a failure. */
    s->update.deadline_ms = mono_ms() + EXIT_GRACE_MS;

    playos_log_write(s, "update", "helper exited (code=%d sig=%d)", code, sig);
    return 1;
}

void
playos_update_tick(struct playos_init_state *s)
{
    long long now;

    if (s->update.phase == PLAYOS_UPDATE_IDLE)
        return;

    now = mono_ms();
    if (s->update.phase == PLAYOS_UPDATE_CHECKING &&
        s->update.retry_ms != 0) {
        if (now < s->update.retry_ms)
            return;
        if (s->update.pid > 0)
            return; /* old helper has not been reaped yet */
        if (start_check_attempt(s) < 0) {
            emit_check_result(s, "error", "", 0, "internal");
            finish_request(s);
        }
        return;
    }
    if (s->update.deadline_ms == 0)
        return;
    if (now < s->update.deadline_ms)
        return;

    if (!s->update.exited)
        playos_log_write(s, "update", "helper deadline exceeded; killing %d",
                         (int)s->update.pid);

    if (s->update.phase == PLAYOS_UPDATE_CHECKING)
        emit_check_result(s, "error", "", 0, "manifest_fetch_failed");
    else
        emit_error(s, "download", "download_failed");

    remove_partials(s);
    abort_request(s);
}
