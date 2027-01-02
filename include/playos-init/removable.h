/* SPDX-License-Identifier: MIT */
/*
 * playos-init/removable.h — removable SD card storage (Sprint 140)
 *
 * playos-init discovers a removable card (microSD via mmcblk*, or a USB
 * card reader's removable sd* disk), probes its filesystem by magic bytes and
 * mounts it read-only at /run/media/sdcard. The shell reads the state from
 * QueryStatus and may ask for a safe eject (EjectRemovable) over control.sock.
 *
 * The pure helpers take explicit roots so host tests can drive them against a
 * fake sysfs/dev tree without mounting anything.
 */
#ifndef PLAYOS_INIT_REMOVABLE_H
#define PLAYOS_INIT_REMOVABLE_H

#include <stddef.h>

struct playos_init_state;

#define PLAYOS_REMOVABLE_MOUNT_POINT "/run/media/sdcard"
#define PLAYOS_REMOVABLE_SYS_ROOT    "/sys"
#define PLAYOS_REMOVABLE_DEV_ROOT    "/dev"

/* Wire value of QueryStatus.removable.state. */
enum playos_removable_state {
    PLAYOS_REMOVABLE_EMPTY = 0,   /* no card inserted */
    PLAYOS_REMOVABLE_MOUNTED,     /* card mounted read-only */
    PLAYOS_REMOVABLE_EJECTED,     /* unmounted by request; latched until removal */
    PLAYOS_REMOVABLE_UNSUPPORTED, /* card present, filesystem not supported */
    PLAYOS_REMOVABLE_ERROR        /* probe/mount failed */
};

struct playos_removable_info {
    int  state;                 /* enum playos_removable_state */
    char device[128];           /* /dev/mmcblk0p1 (empty unless mounted) */
    char fs[16];                /* vfat | exfat | ext4 (empty unless mounted) */
    char label[64];             /* volume label or "" */
    unsigned long long total_bytes;
    unsigned long long free_bytes;
};

const char *playos_removable_state_name(int state);
void playos_removable_info_reset(struct playos_removable_info *info);

/*
 * Find the removable card in <sys_root>/block.
 *
 * A candidate is either an mmcblk<digits> disk (MMC never sets
 * GENHD_FL_REMOVABLE, so /sys/block/mmcblk0/removable reads 0; the node exists
 * only while a card is inserted) or an sd* disk whose //sys/block/<disk>/
 * removable reads 1 (USB card reader). Disks with size 0, disks named in
 * `protected` (the disks backing /, /data, the ESP) and disks with a partition
 * named/labelled playos-data are skipped.
 *
 * Returns 1 and fills disk_out / dev_out (first partition, else whole disk),
 * 0 when no card is present, -1 on bad arguments.
 */
int playos_removable_scan(const char *sys_root, const char *dev_root,
                          const char *const *protected_list,
                          int protected_count,
                          char *disk_out, size_t disk_sz,
                          char *dev_out, size_t dev_sz);

/*
 * Probe a card filesystem by magic bytes. Returns 0 and fills fs_out/label_out
 * for vfat, exfat or ext4; returns 1 when the filesystem is unsupported or the
 * device is unreadable (fs_out is set to "").
 */
int playos_removable_probe_fs(const char *dev_path, char *fs_out, size_t fs_sz,
                              char *label_out, size_t label_sz);

/* Mount data string for a probed filesystem; -1 for an unsupported one. */
int playos_removable_mount_options(const char *fs, char *out, size_t out_sz);

/* 1 when mount_point is still a mount of the block device dev_path. */
int playos_removable_mount_matches_device(const char *mount_point,
                                          const char *dev_path);

/* Serialise struct playos_removable_info as the QueryStatus.removable JSON
 * object. Returns the length written (excluding NUL) or -1 on overflow. */
int playos_removable_json(char *buf, size_t sz,
                          const struct playos_removable_info *info);

/* ── Production glue (PID 1) ───────────────────────────────────────── */

/* 1 Hz housekeeping tick + boot probe: discover, mount, refresh or unmount. */
void playos_removable_tick(struct playos_init_state *s);

/* Called after s2idle resume: drop the mount and latch so the next tick
 * re-probes whatever card is now inserted. */
void playos_removable_after_resume(struct playos_init_state *s);

/* Safe eject: unmount and latch until the card is removed. Returns 0 when
 * unmounted, -1 with reason (no_card | busy | failed). */
int playos_removable_eject(struct playos_init_state *s, char *reason,
                           size_t reason_sz);

const struct playos_removable_info *playos_removable_get(void);

/* Serialise the current state for QueryStatus.removable (same as
 * playos_removable_json(..., playos_removable_get())). */
int playos_removable_status_json(char *buf, size_t sz);

#endif /* PLAYOS_INIT_REMOVABLE_H */
