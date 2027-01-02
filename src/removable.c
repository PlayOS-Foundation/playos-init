/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/removable.c — removable SD card storage (Sprint 140)
 *
 * Discovery, filesystem probing, read-only mounting and the safe-eject latch
 * for the ROG Ally microSD slot (Genesys Logic GL9755, bound by sdhci-pci once
 * the kernel carries CONFIG_MMC/SDHCI_PCI) and USB card readers.
 *
 * Cards are mounted read-only at /run/media/sdcard: PlayOS never writes,
 * formats or fsck's a card. The mount is owned by PID 1; the shell reads the
 * state from QueryStatus and asks for EjectRemovable.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <ctype.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/mount.h>
#include <sys/sysmacros.h>

#include "playos-init/init.h"
#include "playos-init/removable.h"
#include "ipc.h"

#define REMOVABLE_PROTECTED_MAX 8
#define REMOVABLE_NAME_MAX      32
#define REMOVABLE_MOUNT_DIR     "/run/media"
#define REMOVABLE_EXFAT_CLUSTER_CAP (128U * 1024U)

/* Forward declarations (supersets of supervisor.c / ipc_handler.c). */
void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
void playos_ipc_emit_to_shell(struct playos_init_state *s, const char *type,
                              const char *extra_json);

/* Module-local runtime state (single-threaded init loop). */
struct playos_removable_runtime {
    struct playos_removable_info info;
    int  latched;                 /* ejected by request until card removed */
    int  mounted;                 /* our mount is active at MOUNT_POINT */
    char mounted_dev[128];        /* device currently mounted */
};

static struct playos_removable_runtime g_rem;

/* ── Small helpers ─────────────────────────────────────────────────── */

const char *playos_removable_state_name(int state)
{
    switch (state) {
    case PLAYOS_REMOVABLE_EMPTY:       return "empty";
    case PLAYOS_REMOVABLE_MOUNTED:     return "mounted";
    case PLAYOS_REMOVABLE_EJECTED:     return "ejected";
    case PLAYOS_REMOVABLE_UNSUPPORTED: return "unsupported";
    case PLAYOS_REMOVABLE_ERROR:       return "error";
    default:                           return "empty";
    }
}

void playos_removable_info_reset(struct playos_removable_info *info)
{
    if (!info)
        return;
    memset(info, 0, sizeof(*info));
    info->state = PLAYOS_REMOVABLE_EMPTY;
}

/* Read the first line of a small sysfs attribute into out (trimmed). */
static int read_attr(const char *path, char *out, size_t out_sz)
{
    FILE *f;
    size_t n;

    if (!path || !out || out_sz == 0)
        return -1;
    f = fopen(path, "r");
    if (!f)
        return -1;
    if (!fgets(out, (int)out_sz, f)) {
        fclose(f);
        out[0] = '\0';
        return -1;
    }
    fclose(f);
    n = strlen(out);
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return 0;
}

/* Read a whole small text file (e.g. a uevent file) into out. */
static int read_small_file(const char *path, char *out, size_t out_sz)
{
    FILE *f;
    size_t total = 0;

    if (!path || !out || out_sz == 0)
        return -1;
    f = fopen(path, "r");
    if (!f)
        return -1;
    while (total + 1 < out_sz) {
        size_t n = fread(out + total, 1, out_sz - 1 - total, f);
        if (n == 0)
            break;
        total += n;
    }
    fclose(f);
    out[total] = '\0';
    return total > 0 ? 0 : -1;
}

/* Read `len` bytes at `off` from a file or block device. */
static int read_at(const char *path, unsigned long long off, void *buf,
                   size_t len)
{
    int fd;
    size_t got = 0;

    if (!path || !buf || len == 0)
        return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (lseek(fd, (off_t)off, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    while (got < len) {
        ssize_t n = read(fd, (char *)buf + got, len - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    return got == len ? 0 : -1;
}

static unsigned int le32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* Copy a fixed-width on-disk label, trim spaces/NULs, drop "NO NAME". */
static void copy_label(const char *raw, size_t raw_len, char *out,
                       size_t out_sz)
{
    char tmp[32];
    size_t n;
    char *start;

    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!raw)
        return;
    n = raw_len < sizeof(tmp) - 1 ? raw_len : sizeof(tmp) - 1;
    memcpy(tmp, raw, n);
    tmp[n] = '\0';
    while (n > 0 && (tmp[n - 1] == ' ' || tmp[n - 1] == '\0'))
        tmp[--n] = '\0';
    start = tmp;
    while (*start == ' ')
        start++;
    if (!*start || strcmp(start, "NO NAME") == 0)
        return;
    snprintf(out, out_sz, "%s", start);
}

/* ── Disk classification ───────────────────────────────────────────── */

static int is_mmcblk_disk(const char *name)
{
    const char *p;

    if (!name || strncmp(name, "mmcblk", 6) != 0 || !name[6])
        return 0;
    for (p = name + 6; *p; p++) {
        if (!isdigit((unsigned char)*p))
            return 0;
    }
    return 1;
}

static int is_skipped_disk(const char *name)
{
    static const char *const prefixes[] = {
        "loop", "ram", "zram", "sr", "nbd", "fd", NULL
    };
    int i;

    for (i = 0; prefixes[i]; i++) {
        if (strncmp(name, prefixes[i], strlen(prefixes[i])) == 0)
            return 1;
    }
    return 0;
}

/* Bounded copy for names coming out of readdir (may exceed our buffer). */
static void set_name(char *dst, size_t dst_sz, const char *src)
{
    size_t n;

    if (!dst || dst_sz == 0)
        return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    n = strlen(src);
    if (n >= dst_sz)
        n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static int list_contains(const char *const *list, int count,
                         const char *name)
{
    int i;

    if (!list)
        return 0;
    for (i = 0; i < count; i++) {
        if (list[i] && strcmp(list[i], name) == 0)
            return 1;
    }
    return 0;
}

/* Partition number of `entry` for `disk`, or -1 when entry is not a
 * partition of that disk (mmcblk0p1, sda1). */
static int partition_number(const char *disk, const char *entry)
{
    size_t dl = strlen(disk);
    const char *p;
    const char *q;
    int num = 0;

    if (strncmp(entry, disk, dl) != 0 || entry[dl] == '\0')
        return -1;
    p = entry + dl;
    if (is_mmcblk_disk(disk)) {
        if (*p != 'p')
            return -1;
        p++;
    }
    if (!*p)
        return -1;
    for (q = p; *q; q++) {
        if (!isdigit((unsigned char)*q))
            return -1;
    }
    num = atoi(p);
    return num > 0 ? num : -1;
}

/* Read the ext4 volume label of a device node, if it is an ext4
 * filesystem. Returns 1 when the label matches "playos-data". */
static int part_is_playos_data(const char *sys_root, const char *dev_root,
                               const char *disk, const char *part)
{
    char path[PATH_MAX];
    char buf[512];
    char label[32];
    unsigned char sb[256];

    snprintf(path, sizeof(path), "%s/block/%s/%s/uevent", sys_root, disk,
             part);
    if (read_small_file(path, buf, sizeof(buf)) == 0) {
        if (strstr(buf, "PARTNAME=playos-data") != NULL)
            return 1;
    }

    snprintf(path, sizeof(path), "%s/%s", dev_root, part);
    if (read_at(path, 1024, sb, sizeof(sb)) == 0 &&
        sb[0x38] == 0x53 && sb[0x39] == 0xEF) {
        copy_label((const char *)sb + 0x78, 16, label, sizeof(label));
        if (strcmp(label, "playos-data") == 0)
            return 1;
    }
    return 0;
}

int playos_removable_scan(const char *sys_root, const char *dev_root,
                          const char *const *protected_list,
                          int protected_count,
                          char *disk_out, size_t disk_sz,
                          char *dev_out, size_t dev_sz)
{
    char block_dir[PATH_MAX];
    char best_disk[REMOVABLE_NAME_MAX] = "";
    char best_part[REMOVABLE_NAME_MAX] = "";
    int have = 0;
    DIR *d;
    struct dirent *de;

    if (disk_out && disk_sz > 0)
        disk_out[0] = '\0';
    if (dev_out && dev_sz > 0)
        dev_out[0] = '\0';
    if (!sys_root || !dev_root)
        return -1;

    snprintf(block_dir, sizeof(block_dir), "%s/block", sys_root);
    d = opendir(block_dir);
    if (!d)
        return 0;

    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        char path[PATH_MAX];
        char disk_dir[PATH_MAX];
        char szbuf[32];
        char part[REMOVABLE_NAME_MAX] = "";
        int is_mmc;
        int part_num = 0;
        int protected_by_part = 0;
        DIR *pd;
        struct dirent *pe;
        unsigned long long sectors;

        if (name[0] == '.')
            continue;
        if (is_skipped_disk(name))
            continue;

        is_mmc = is_mmcblk_disk(name);
        if (!is_mmc) {
            char rem[16];

            snprintf(path, sizeof(path), "%s/block/%s/removable", sys_root,
                     name);
            if (read_attr(path, rem, sizeof(rem)) != 0 ||
                strcmp(rem, "1") != 0)
                continue;
        }

        snprintf(path, sizeof(path), "%s/block/%s/size", sys_root, name);
        if (read_attr(path, szbuf, sizeof(szbuf)) != 0)
            continue;
        sectors = strtoull(szbuf, NULL, 10);
        if (sectors == 0)
            continue;

        if (list_contains(protected_list, protected_count, name))
            continue;

        snprintf(disk_dir, sizeof(disk_dir), "%s/block/%s", sys_root, name);
        pd = opendir(disk_dir);
        if (pd) {
            while ((pe = readdir(pd)) != NULL) {
                int num = partition_number(name, pe->d_name);
                if (num < 0)
                    continue;
                if (part_is_playos_data(sys_root, dev_root, name,
                                        pe->d_name)) {
                    protected_by_part = 1;
                    break;
                }
                if (part[0] == '\0' || num < part_num) {
                    part_num = num;
                    set_name(part, sizeof(part), pe->d_name);
                }
            }
            closedir(pd);
        }
        if (protected_by_part)
            continue;

        /* Prefer an MMC slot over a USB reader, then alphabetical. */
        if (!have ||
            (is_mmc && !is_mmcblk_disk(best_disk)) ||
            (is_mmc == is_mmcblk_disk(best_disk) &&
             strcmp(name, best_disk) < 0)) {
            set_name(best_disk, sizeof(best_disk), name);
            set_name(best_part, sizeof(best_part), part[0] ? part : name);
            have = 1;
        }
    }
    closedir(d);

    if (!have)
        return 0;
    if (disk_out && disk_sz > 0)
        snprintf(disk_out, disk_sz, "%s", best_disk);
    if (dev_out && dev_sz > 0)
        snprintf(dev_out, dev_sz, "%s/%s", dev_root, best_part);
    return 1;
}

/* ── Filesystem probing ────────────────────────────────────────────── */

/* exFAT keeps its volume label as a 0x83 entry in the root directory. */
static void exfat_read_label(const char *dev_path, const unsigned char *boot,
                             size_t boot_len, char *label, size_t label_sz)
{
    unsigned int bps_shift;
    unsigned int spc_shift;
    unsigned int cluster_heap;
    unsigned int root_cluster;
    unsigned long long bps;
    unsigned long long cluster_bytes;
    unsigned long long off;
    unsigned long long i;
    unsigned char *buf;

    if (!label || label_sz == 0)
        return;
    label[0] = '\0';
    if (boot_len < 128)
        return;

    bps_shift = boot[108];
    spc_shift = boot[109];
    cluster_heap = le32(boot + 88);
    root_cluster = le32(boot + 96);
    if (bps_shift < 9 || bps_shift > 12 || spc_shift > 20)
        return;

    bps = 1ULL << bps_shift;
    cluster_bytes = bps << spc_shift;
    if (cluster_bytes == 0 || cluster_bytes > REMOVABLE_EXFAT_CLUSTER_CAP)
        return;
    off = ((unsigned long long)cluster_heap +
           (root_cluster > 1 ? (unsigned long long)root_cluster - 2 : 0)) *
          bps;

    buf = malloc((size_t)cluster_bytes);
    if (!buf)
        return;
    if (read_at(dev_path, off, buf, (size_t)cluster_bytes) == 0) {
        for (i = 0; i + 32 <= cluster_bytes; i += 32) {
            const unsigned char *e = buf + i;
            unsigned int len;
            unsigned int c;
            char tmp[16];
            size_t o = 0;

            if (e[0] == 0x00)
                break;
            if (e[0] != 0x83)
                continue;
            len = e[1];
            if (len > 11)
                len = 11;
            for (c = 0; c < len && o + 1 < sizeof(tmp); c++) {
                unsigned int ch = (unsigned int)e[2 + c * 2] |
                                  ((unsigned int)e[3 + c * 2] << 8);
                if (ch == 0)
                    break;
                tmp[o++] = ch < 0x80 ? (char)ch : '?';
            }
            tmp[o] = '\0';
            copy_label(tmp, o, label, label_sz);
            break;
        }
    }
    free(buf);
}

int playos_removable_probe_fs(const char *dev_path, char *fs_out, size_t fs_sz,
                              char *label_out, size_t label_sz)
{
    unsigned char boot[512];
    unsigned char sb[256];

    if (fs_out && fs_sz > 0)
        fs_out[0] = '\0';
    if (label_out && label_sz > 0)
        label_out[0] = '\0';
    if (!dev_path || !fs_out || fs_sz == 0)
        return 1;
    if (read_at(dev_path, 0, boot, sizeof(boot)) != 0)
        return 1;

    if (boot[510] == 0x55 && boot[511] == 0xAA) {
        if (memcmp(boot + 3, "EXFAT   ", 8) == 0) {
            snprintf(fs_out, fs_sz, "exfat");
            exfat_read_label(dev_path, boot, sizeof(boot), label_out,
                             label_sz);
            return 0;
        }
        if (memcmp(boot + 54, "FAT", 3) == 0) {
            snprintf(fs_out, fs_sz, "vfat");
            copy_label((const char *)boot + 43, 11, label_out, label_sz);
            return 0;
        }
        if (memcmp(boot + 82, "FAT", 3) == 0) {
            snprintf(fs_out, fs_sz, "vfat");
            copy_label((const char *)boot + 71, 11, label_out, label_sz);
            return 0;
        }
    }

    if (read_at(dev_path, 1024, sb, sizeof(sb)) == 0 &&
        sb[0x38] == 0x53 && sb[0x39] == 0xEF) {
        snprintf(fs_out, fs_sz, "ext4");
        copy_label((const char *)sb + 0x78, 16, label_out, label_sz);
        return 0;
    }
    return 1;
}

int playos_removable_mount_options(const char *fs, char *out, size_t out_sz)
{
    int n;

    if (!fs || !out || out_sz == 0)
        return -1;
    if (strcmp(fs, "vfat") == 0 || strcmp(fs, "exfat") == 0)
        n = snprintf(out, out_sz, "iocharset=utf8,umask=022");
    else if (strcmp(fs, "ext4") == 0)
        n = snprintf(out, out_sz, "norecovery");
    else {
        out[0] = '\0';
        return -1;
    }
    if (n < 0 || (size_t)n >= out_sz) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

/* ── JSON ──────────────────────────────────────────────────────────── */

static int json_escape(char *out, size_t out_sz, const char *in)
{
    size_t o = 0;

    for (; in && *in; in++) {
        unsigned char c = (unsigned char)*in;
        char esc[8];
        size_t need = 1;

        if (c == '"' || c == '\\') {
            esc[0] = '\\';
            esc[1] = (char)c;
            need = 2;
        } else if (c >= 0x20 && c < 0x7F) {
            esc[0] = (char)c;
        } else {
            int n = snprintf(esc, sizeof(esc), "\\u%04x", c);
            need = n > 0 ? (size_t)n : 0;
        }
        if (o + need >= out_sz)
            return -1;
        memcpy(out + o, esc, need);
        o += need;
    }
    if (out_sz == 0)
        return -1;
    out[o] = '\0';
    return (int)o;
}

int playos_removable_json(char *buf, size_t sz,
                          const struct playos_removable_info *info)
{
    char dev[256];
    char fs[64];
    char label[256];
    int n;

    if (!buf || sz == 0 || !info)
        return -1;
    if (info->state == PLAYOS_REMOVABLE_MOUNTED) {
        if (json_escape(dev, sizeof(dev), info->device) < 0 ||
            json_escape(fs, sizeof(fs), info->fs) < 0 ||
            json_escape(label, sizeof(label), info->label) < 0)
            return -1;
        n = snprintf(buf, sz,
            "{\"state\":\"%s\",\"device\":\"%s\",\"fs\":\"%s\","
            "\"label\":\"%s\",\"mount_path\":\"%s\","
            "\"total_bytes\":%llu,\"free_bytes\":%llu}",
            playos_removable_state_name(info->state), dev, fs, label,
            PLAYOS_REMOVABLE_MOUNT_POINT, info->total_bytes,
            info->free_bytes);
    } else {
        n = snprintf(buf, sz,
            "{\"state\":\"%s\",\"device\":null,\"fs\":null,"
            "\"label\":null,\"mount_path\":null,"
            "\"total_bytes\":0,\"free_bytes\":0}",
            playos_removable_state_name(info->state));
    }
    if (n < 0 || (size_t)n >= sz)
        return -1;
    return n;
}

/* ── Production glue (PID 1) ───────────────────────────────────────── */

static void collect_protected(char list[][REMOVABLE_NAME_MAX], int *count)
{
    static const char *const paths[] = {"/", "/data", "/EFI", NULL};
    int i;

    *count = 0;
    for (i = 0; paths[i]; i++) {
        struct stat st;
        char link[PATH_MAX];
        char real[PATH_MAX];
        char *p;
        size_t n;

        if (stat(paths[i], &st) != 0)
            continue;
        snprintf(link, sizeof(link), "%s/dev/block/%u:%u",
                 PLAYOS_REMOVABLE_SYS_ROOT, (unsigned)major(st.st_dev),
                 (unsigned)minor(st.st_dev));
        if (!realpath(link, real))
            continue;
        p = strstr(real, "/block/");
        if (!p)
            continue;
        p += 7;
        n = strcspn(p, "/");
        if (n == 0 || n >= REMOVABLE_NAME_MAX)
            continue;
        if (*count >= REMOVABLE_PROTECTED_MAX)
            break;
        memcpy(list[*count], p, n);
        list[*count][n] = '\0';
        (*count)++;
    }
}

static int stat_mount_sizes(const char *mnt, unsigned long long *total,
                            unsigned long long *freeb)
{
    struct statvfs v;
    unsigned long long unit;

    if (statvfs(mnt, &v) != 0)
        return -1;
    unit = v.f_frsize ? (unsigned long long)v.f_frsize
                      : (unsigned long long)v.f_bsize;
    *total = (unsigned long long)v.f_blocks * unit;
    *freeb = (unsigned long long)v.f_bavail * unit;
    return 0;
}

/* Verify the mount point still carries the filesystem of `dev_path`.
 * statvfs() alone succeeds against the parent tmpfs if the card mount was
 * removed externally, so compare the mount's st_dev with the block device's
 * st_rdev. */
int playos_removable_mount_matches_device(const char *mount_point,
                                          const char *dev_path)
{
    struct stat mst;
    struct stat dst;

    if (!mount_point || !dev_path)
        return 0;
    if (stat(mount_point, &mst) != 0 || stat(dev_path, &dst) != 0)
        return 0;
    if (!S_ISBLK(dst.st_mode))
        return 0;
    return mst.st_dev == dst.st_rdev;
}

static void publish_info(struct playos_init_state *s,
                         const struct playos_removable_info *next)
{
    int changed;
    char obj[512];
    char fields[640];

    changed = g_rem.info.state != next->state ||
              strcmp(g_rem.info.device, next->device) != 0 ||
              strcmp(g_rem.info.fs, next->fs) != 0 ||
              strcmp(g_rem.info.label, next->label) != 0 ||
              g_rem.info.total_bytes != next->total_bytes ||
              g_rem.info.free_bytes != next->free_bytes;
    g_rem.info = *next;
    if (!changed)
        return;

    if (next->state == PLAYOS_REMOVABLE_MOUNTED) {
        playos_log_write(s, "storage",
                         "removable state=mounted device=%s fs=%s label=%s at %s",
                         next->device, next->fs, next->label,
                         PLAYOS_REMOVABLE_MOUNT_POINT);
    } else {
        playos_log_write(s, "storage", "removable state=%s",
                         playos_removable_state_name(next->state));
    }

    if (playos_removable_json(obj, sizeof(obj), next) > 0) {
        snprintf(fields, sizeof(fields), "\"removable\":%s", obj);
        playos_ipc_emit_to_shell(s, PLAYOS_IPC_TYPE_REMOVABLE_STORAGE_CHANGED,
                                 fields);
    }
}

void playos_removable_tick(struct playos_init_state *s)
{
    char prot[REMOVABLE_PROTECTED_MAX][REMOVABLE_NAME_MAX];
    const char *prot_ptr[REMOVABLE_PROTECTED_MAX];
    int nprot = 0;
    int i;
    char disk[REMOVABLE_NAME_MAX];
    char dev[128];
    int found;
    struct playos_removable_info next;
    char fs[16];
    char label[64];
    char opts[64];
    unsigned long long total = 0;
    unsigned long long freeb = 0;

    if (!s)
        return;

    collect_protected(prot, &nprot);
    for (i = 0; i < nprot; i++)
        prot_ptr[i] = prot[i];

    found = playos_removable_scan(PLAYOS_REMOVABLE_SYS_ROOT,
                                  PLAYOS_REMOVABLE_DEV_ROOT,
                                  nprot > 0 ? prot_ptr : NULL, nprot,
                                  disk, sizeof(disk), dev, sizeof(dev));
    playos_removable_info_reset(&next);

    if (found != 1) {
        if (g_rem.mounted) {
            (void)umount2(PLAYOS_REMOVABLE_MOUNT_POINT, 0);
            g_rem.mounted = 0;
            g_rem.mounted_dev[0] = '\0';
        }
        g_rem.latched = 0;
        publish_info(s, &next);
        return;
    }

    if (g_rem.latched) {
        next.state = PLAYOS_REMOVABLE_EJECTED;
        publish_info(s, &next);
        return;
    }

    if (g_rem.mounted && strcmp(g_rem.mounted_dev, dev) == 0) {
        if (playos_removable_mount_matches_device(PLAYOS_REMOVABLE_MOUNT_POINT,
                                                  dev) &&
            stat_mount_sizes(PLAYOS_REMOVABLE_MOUNT_POINT, &total, &freeb) ==
                0) {
            next = g_rem.info;
            next.total_bytes = total;
            next.free_bytes = freeb;
            publish_info(s, &next);
            return;
        }
        /* Mount vanished underneath us: fall through and re-mount. */
        g_rem.mounted = 0;
        g_rem.mounted_dev[0] = '\0';
    } else if (g_rem.mounted) {
        (void)umount2(PLAYOS_REMOVABLE_MOUNT_POINT, 0);
        g_rem.mounted = 0;
        g_rem.mounted_dev[0] = '\0';
    }

    if (playos_removable_probe_fs(dev, fs, sizeof(fs), label,
                                  sizeof(label)) != 0 ||
        playos_removable_mount_options(fs, opts, sizeof(opts)) != 0) {
        next.state = PLAYOS_REMOVABLE_UNSUPPORTED;
        publish_info(s, &next);
        return;
    }

    (void)mkdir(REMOVABLE_MOUNT_DIR, 0755);
    (void)mkdir(PLAYOS_REMOVABLE_MOUNT_POINT, 0755);
    if (mount(dev, PLAYOS_REMOVABLE_MOUNT_POINT, fs, MS_RDONLY, opts) != 0) {
        int saved = errno;

        {
            int was_error = (g_rem.info.state == PLAYOS_REMOVABLE_ERROR);
            next.state = PLAYOS_REMOVABLE_ERROR;
            publish_info(s, &next);
            if (!was_error)
                playos_log_write(s, "storage",
                                 "removable mount %s (%s) failed: %s", dev,
                                 fs, strerror(saved));
        }
        return;
    }

    g_rem.mounted = 1;
    snprintf(g_rem.mounted_dev, sizeof(g_rem.mounted_dev), "%s", dev);
    (void)stat_mount_sizes(PLAYOS_REMOVABLE_MOUNT_POINT, &total, &freeb);

    next.state = PLAYOS_REMOVABLE_MOUNTED;
    snprintf(next.device, sizeof(next.device), "%s", dev);
    snprintf(next.fs, sizeof(next.fs), "%s", fs);
    snprintf(next.label, sizeof(next.label), "%s", label);
    next.total_bytes = total;
    next.free_bytes = freeb;
    publish_info(s, &next);
}

void playos_removable_after_resume(struct playos_init_state *s)
{
    if (!s)
        return;
    if (g_rem.mounted) {
        (void)umount2(PLAYOS_REMOVABLE_MOUNT_POINT, 0);
        g_rem.mounted = 0;
        g_rem.mounted_dev[0] = '\0';
    }
    g_rem.latched = 0;
}

int playos_removable_eject(struct playos_init_state *s, char *reason,
                           size_t reason_sz)
{
    struct playos_removable_info next;

    if (reason && reason_sz > 0)
        reason[0] = '\0';
    if (!s || !g_rem.mounted ||
        g_rem.info.state != PLAYOS_REMOVABLE_MOUNTED) {
        if (reason && reason_sz > 0)
            snprintf(reason, reason_sz, "no_card");
        return -1;
    }
    if (umount2(PLAYOS_REMOVABLE_MOUNT_POINT, 0) != 0) {
        int saved = errno;

        if (reason && reason_sz > 0)
            snprintf(reason, reason_sz, saved == EBUSY ? "busy" : "failed");
        playos_log_write(s, "storage", "removable eject failed: %s",
                         strerror(saved));
        return -1;
    }
    g_rem.mounted = 0;
    g_rem.mounted_dev[0] = '\0';
    g_rem.latched = 1;

    playos_removable_info_reset(&next);
    next.state = PLAYOS_REMOVABLE_EJECTED;
    publish_info(s, &next);
    return 0;
}

const struct playos_removable_info *playos_removable_get(void)
{
    return &g_rem.info;
}

int playos_removable_status_json(char *buf, size_t sz)
{
    return playos_removable_json(buf, sz, &g_rem.info);
}
