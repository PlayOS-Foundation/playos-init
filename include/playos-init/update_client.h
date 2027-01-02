/* SPDX-License-Identifier: MIT */
/*
 * playos-init/include/playos-init/update_client.h — internet update policy
 * (Sprint 23.3)
 *
 * init owns verification, staging and apply; the download itself happens in
 * /usr/bin/playos-update-fetch, which reports over control.sock. This module
 * turns those messages into the shell-facing UpdateCheckResult/UpdateProgress/
 * DownloadComplete/UpdateError events.
 */
#ifndef PLAYOS_INIT_UPDATE_CLIENT_H
#define PLAYOS_INIT_UPDATE_CLIENT_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "playos-init/init.h"

struct playos_ipc_message;

/* Begin a check. Returns 0 when the helper was started (the result arrives as
 * an event), -1 when a precondition failed and the reason was already sent.
 * `url` may be NULL/empty: init then uses the first line of
 * /data/config/update-url, else the channel's default release manifest. */
int  playos_update_check_start(struct playos_init_state *s, const char *url);

/* Begin a download of a manifest-described bundle. */
int  playos_update_download_start(struct playos_init_state *s, const char *url,
                                  const char *sha256, long long size,
                                  const char *version);

/* Pause the active download: stop the helper but keep the .part so a later
 * playos_update_download_start() with the cached version resumes it. */
int  playos_update_download_pause(struct playos_init_state *s);

/* Stop the active/paused download and discard its .part. */
int  playos_update_download_stop(struct playos_init_state *s);

/* Route a helper message (UpdateFetch*). Returns 1 when it was one of ours. */
int  playos_update_handle_message(struct playos_init_state *s,
                                  const struct playos_ipc_message *msg);

/* Reap hook: returns 1 when `pid` was the update helper. */
int  playos_update_child_exited(struct playos_init_state *s, pid_t pid,
                                int wstatus);

/* Enforce the helper deadline. Call from the main loop. */
void playos_update_tick(struct playos_init_state *s);

/* Channel baked into this image ("dev" when build-info is missing). */
const char *playos_update_channel(void);

#endif /* PLAYOS_INIT_UPDATE_CLIENT_H */
