/* SPDX-License-Identifier: MIT */
/*
 * tests/host/test_storage.c — Sprint 140 removable storage tests.
 *
 * Drives the pure/injectable helpers in src/removable.c against a fake
 * sysfs/dev tree and synthetic filesystem images (no real mounts).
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
#include "playos-init/removable.h"

/* removable.c references the PID 1 logging/IPC glue; these tests never call
 * the production tick, so harmless stubs keep the link clean. */
void playos_log_write(struct playos_init_state *s, const char *tag,
                      const char *fmt, ...)
{
    (void)s;
    (void)tag;
    (void)fmt;
}

void playos_ipc_emit_to_shell(struct playos_init_state *s, const char *type,
                              const char *extra_json)
{
    (void)s;
    (void)type;
    (void)extra_json;
}

static void
make_dir(const char *path)
{
    if (mkdir(path, 0755) != 0)
        assert(errno == EEXIST);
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
write_bytes(const char *path, const unsigned char *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

/* <root>/<a>/<b> ... creation helper for fixed path pieces. */
static void
make_path_dir(const char *root, const char *rel)
{
    char path[1024];

    snprintf(path, sizeof(path), "%s/%s", root, rel);
    make_dir(path);
}

static void
make_block_disk(const char *sys_root, const char *disk, const char *removable,
                const char *size)
{
    char rel[256];
    char path[1024];

    snprintf(rel, sizeof(rel), "block/%s", disk);
    make_path_dir(sys_root, rel);
    snprintf(path, sizeof(path), "%s/block/%s/removable", sys_root, disk);
    write_file(path, removable);
    snprintf(path, sizeof(path), "%s/block/%s/size", sys_root, disk);
    write_file(path, size);
}

static void
make_block_part(const char *sys_root, const char *disk, const char *part,
                const char *uevent)
{
    char rel[256];
    char path[1024];

    snprintf(rel, sizeof(rel), "block/%s", disk);
    make_path_dir(sys_root, rel);
    snprintf(rel, sizeof(rel), "block/%s/%s", disk, part);
    make_path_dir(sys_root, rel);
    if (uevent) {
        snprintf(path, sizeof(path), "%s/block/%s/%s/uevent", sys_root, disk,
                 part);
        write_file(path, uevent);
    }
}

static void
test_state_names(void)
{
    assert(strcmp(playos_removable_state_name(PLAYOS_REMOVABLE_EMPTY),
                  "empty") == 0);
    assert(strcmp(playos_removable_state_name(PLAYOS_REMOVABLE_MOUNTED),
                  "mounted") == 0);
    assert(strcmp(playos_removable_state_name(PLAYOS_REMOVABLE_EJECTED),
                  "ejected") == 0);
    assert(strcmp(playos_removable_state_name(PLAYOS_REMOVABLE_UNSUPPORTED),
                  "unsupported") == 0);
    assert(strcmp(playos_removable_state_name(PLAYOS_REMOVABLE_ERROR),
                  "error") == 0);

    struct playos_removable_info info;
    info.state = PLAYOS_REMOVABLE_MOUNTED;
    playos_removable_info_reset(&info);
    assert(info.state == PLAYOS_REMOVABLE_EMPTY);
    assert(info.device[0] == '\0');
    assert(info.total_bytes == 0);
}

static void
test_scan(void)
{
    char root[] = "/tmp/playos-test-storage-XXXXXX";
    char sys_root[1024], dev_root[1024];
    char disk[64], dev[128];
    const char *prot1[] = {"mmcblk0"};
    const char *prot_none[] = {};

    assert(mkdtemp(root) != NULL);
    snprintf(sys_root, sizeof(sys_root), "%s/sys", root);
    snprintf(dev_root, sizeof(dev_root), "%s/dev", root);
    make_dir(sys_root);
    make_dir(dev_root);
    make_path_dir(sys_root, "block");

    /* The real Ally shape: mmcblk* reports removable=0 — presence of the
     * node is what means "card inserted". */
    make_block_disk(sys_root, "mmcblk0", "0\n", "31116288\n");
    make_block_part(sys_root, "mmcblk0", "mmcblk0p1", "PARTN=1\n");
    /* USB card reader: sd* with removable=1. */
    make_block_disk(sys_root, "sda", "1\n", "2000000\n");
    /* Fixed SATA disk and loop devices must be ignored. */
    make_block_disk(sys_root, "sdb", "0\n", "2000000\n");
    make_block_disk(sys_root, "loop0", "0\n", "10\n");

    /* MMC preferred, first partition selected. */
    assert(playos_removable_scan(sys_root, dev_root, prot_none, 0, disk,
                                 sizeof(disk), dev, sizeof(dev)) == 1);
    assert(strcmp(disk, "mmcblk0") == 0);
    assert(strcmp(dev, "/tmp") != 0);
    assert(strstr(dev, "mmcblk0p1") != NULL);

    /* Protected (boot/data disk) excludes the MMC, USB reader wins. */
    assert(playos_removable_scan(sys_root, dev_root, prot1, 1, disk,
                                 sizeof(disk), dev, sizeof(dev)) == 1);
    assert(strcmp(disk, "sda") == 0);
    assert(strstr(dev, "sda") != NULL);
    assert(strstr(dev, "sda1") == NULL);

    /* A partition named playos-data protects the whole disk. */
    make_block_part(sys_root, "mmcblk0", "mmcblk0p1",
                    "PARTN=1\nPARTNAME=playos-data\n");
    assert(playos_removable_scan(sys_root, dev_root, prot_none, 0, disk,
                                 sizeof(disk), dev, sizeof(dev)) == 1);
    assert(strcmp(disk, "sda") == 0);

    /* No removable media → 0. */
    {
        char p[2048];
        snprintf(p, sizeof(p), "%s/block/sda/removable", sys_root);
        write_file(p, "0\n");
    }
    assert(playos_removable_scan(sys_root, dev_root, prot_none, 0, disk,
                                 sizeof(disk), dev, sizeof(dev)) == 0);
    assert(disk[0] == '\0');
    assert(dev[0] == '\0');

    /* Zero-size card node is not a card. */
    make_block_disk(sys_root, "mmcblk1", "0\n", "0\n");
    assert(playos_removable_scan(sys_root, dev_root, prot_none, 0, disk,
                                 sizeof(disk), dev, sizeof(dev)) == 0);

    {
        char cmd[1200];
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
        assert(system(cmd) == 0);
    }
}

static void
test_probe_fs(void)
{
    char root[] = "/tmp/playos-test-fs-XXXXXX";
    char path[1024];
    unsigned char img[2048];
    char fs[16], label[64];

    assert(mkdtemp(root) != NULL);

    /* FAT32 with a label. */
    memset(img, 0, sizeof(img));
    memcpy(img + 82, "FAT32   ", 8);
    memcpy(img + 71, "GAMES      ", 11);
    img[510] = 0x55;
    img[511] = 0xAA;
    snprintf(path, sizeof(path), "%s/fat32.img", root);
    write_bytes(path, img, 512);
    assert(playos_removable_probe_fs(path, fs, sizeof(fs), label,
                                     sizeof(label)) == 0);
    assert(strcmp(fs, "vfat") == 0);
    assert(strcmp(label, "GAMES") == 0);

    /* FAT16 with a label, and "NO NAME" collapses to "". */
    memset(img, 0, sizeof(img));
    memcpy(img + 54, "FAT16   ", 8);
    memcpy(img + 43, "SDCARD     ", 11);
    img[510] = 0x55;
    img[511] = 0xAA;
    snprintf(path, sizeof(path), "%s/fat16.img", root);
    write_bytes(path, img, 512);
    assert(playos_removable_probe_fs(path, fs, sizeof(fs), label,
                                     sizeof(label)) == 0);
    assert(strcmp(fs, "vfat") == 0);
    assert(strcmp(label, "SDCARD") == 0);

    memcpy(img + 43, "NO NAME    ", 11);
    write_bytes(path, img, 512);
    assert(playos_removable_probe_fs(path, fs, sizeof(fs), label,
                                     sizeof(label)) == 0);
    assert(label[0] == '\0');

    /* exFAT: boot sector + root cluster holding a 0x83 volume-label entry. */
    memset(img, 0, sizeof(img));
    memcpy(img + 3, "EXFAT   ", 8);
    img[510] = 0x55;
    img[511] = 0xAA;
    img[108] = 9;    /* bytes per sector = 512 */
    img[109] = 0;    /* sectors per cluster = 1 */
    img[88] = 2;     /* cluster heap offset */
    img[96] = 2;     /* root directory cluster */
    {
        unsigned char *rootc = img + 1024;
        rootc[0] = 0x83;   /* volume label entry */
        rootc[1] = 4;
        rootc[2] = 'C'; rootc[3] = 0;
        rootc[4] = 'A'; rootc[5] = 0;
        rootc[6] = 'R'; rootc[7] = 0;
        rootc[8] = 'D'; rootc[9] = 0;
    }
    snprintf(path, sizeof(path), "%s/exfat.img", root);
    write_bytes(path, img, 1536);
    assert(playos_removable_probe_fs(path, fs, sizeof(fs), label,
                                     sizeof(label)) == 0);
    assert(strcmp(fs, "exfat") == 0);
    assert(strcmp(label, "CARD") == 0);

    /* ext4: superblock at 1024, magic 0xEF53 at 0x38, label at 0x78. */
    memset(img, 0, sizeof(img));
    img[1024 + 0x38] = 0x53;
    img[1024 + 0x39] = 0xEF;
    memcpy(img + 1024 + 0x78, "LINUX", 5);
    snprintf(path, sizeof(path), "%s/ext4.img", root);
    write_bytes(path, img, 2048);
    assert(playos_removable_probe_fs(path, fs, sizeof(fs), label,
                                     sizeof(label)) == 0);
    assert(strcmp(fs, "ext4") == 0);
    assert(strcmp(label, "LINUX") == 0);

    /* Unknown/empty image → unsupported. */
    memset(img, 0, sizeof(img));
    snprintf(path, sizeof(path), "%s/none.img", root);
    write_bytes(path, img, 512);
    assert(playos_removable_probe_fs(path, fs, sizeof(fs), label,
                                     sizeof(label)) == 1);
    assert(fs[0] == '\0');

    /* Missing file → unsupported. */
    assert(playos_removable_probe_fs("/nonexistent/playos/card", fs,
                                     sizeof(fs), label, sizeof(label)) == 1);

    {
        char cmd[1200];
        snprintf(cmd, sizeof(cmd), "rm -rf '%s'", root);
        assert(system(cmd) == 0);
    }
}

static void
test_mount_options_and_json(void)
{
    char opts[64];
    char json[512];
    struct playos_removable_info info;

    assert(playos_removable_mount_options("vfat", opts, sizeof(opts)) == 0);
    assert(strcmp(opts, "iocharset=utf8,umask=022") == 0);
    assert(playos_removable_mount_options("exfat", opts, sizeof(opts)) == 0);
    assert(strcmp(opts, "iocharset=utf8,umask=022") == 0);
    assert(playos_removable_mount_options("ext4", opts, sizeof(opts)) == 0);
    assert(strcmp(opts, "norecovery") == 0);
    assert(playos_removable_mount_options("ntfs", opts, sizeof(opts)) != 0);
    assert(playos_removable_mount_options("vfat", opts, 4) != 0);

    playos_removable_info_reset(&info);
    assert(playos_removable_json(json, sizeof(json), &info) > 0);
    assert(strstr(json, "\"state\":\"empty\"") != NULL);
    assert(strstr(json, "\"device\":null") != NULL);
    assert(strstr(json, "\"mount_path\":null") != NULL);
    assert(strstr(json, "\"total_bytes\":0") != NULL);

    info.state = PLAYOS_REMOVABLE_MOUNTED;
    snprintf(info.device, sizeof(info.device), "/dev/mmcblk0p1");
    snprintf(info.fs, sizeof(info.fs), "vfat");
    snprintf(info.label, sizeof(info.label), "GAMES");
    info.total_bytes = 31914983424ULL;
    info.free_bytes = 12000000000ULL;
    assert(playos_removable_json(json, sizeof(json), &info) > 0);
    assert(strstr(json, "\"state\":\"mounted\"") != NULL);
    assert(strstr(json, "\"device\":\"/dev/mmcblk0p1\"") != NULL);
    assert(strstr(json, "\"fs\":\"vfat\"") != NULL);
    assert(strstr(json, "\"label\":\"GAMES\"") != NULL);
    assert(strstr(json, "\"mount_path\":\"/run/media/sdcard\"") != NULL);
    assert(strstr(json, "\"total_bytes\":31914983424") != NULL);
    assert(strstr(json, "\"free_bytes\":12000000000") != NULL);

    /* Mount-point verification: a plain directory (or a non-mount) must not
     * be mistaken for an active card mount (the tmpfs statvfs trap). */
    {
        char dir[] = "/tmp/playos-test-mount-XXXXXX";
        assert(mkdtemp(dir) != NULL);
        assert(playos_removable_mount_matches_device(dir,
                                                     "/dev/nonexistent") == 0);
        assert(playos_removable_mount_matches_device(dir, "/tmp") == 0);
        assert(playos_removable_mount_matches_device(NULL, "/dev/null") == 0);
        assert(playos_removable_mount_matches_device(dir, NULL) == 0);
        rmdir(dir);
    }

    /* Labels are escaped, and a tiny buffer reports overflow. */
    snprintf(info.label, sizeof(info.label), "A\"B\\C");
    assert(playos_removable_json(json, sizeof(json), &info) > 0);
    assert(strstr(json, "A\\\"B\\\\C") != NULL);
    assert(playos_removable_json(json, 16, &info) == -1);
}

int
main(void)
{
    test_state_names();
    test_scan();
    test_probe_fs();
    test_mount_options_and_json();
    printf("PASS: removable storage scan/probe/options/json\n");
    return 0;
}
