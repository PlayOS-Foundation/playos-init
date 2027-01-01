/*
 * PlayOS Runtime IPC — Public Header
 *
 * Defines the wire-format framing, message types, lifecycle events,
 * and all public API declarations for the playos-ipc static library.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef PLAYOS_IPC_H
#define PLAYOS_IPC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Framing constants ─────────────────────────────────────── */

/** 4-byte magic sentinel at the start of every frame: "PLOS" */
#define PLAYOS_IPC_MAGIC 0x504C4F53U

/** Maximum allowed JSON body size in bytes (64 KiB). */
#define PLAYOS_IPC_MAX_BODY 65536U

/** Current protocol version — inserted as "v" in every message. */
#define PLAYOS_IPC_PROTOCOL_VERSION 1

/* ── Message type strings ──────────────────────────────────── */

#define PLAYOS_IPC_TYPE_QUERY_STATUS        "QueryStatus"
#define PLAYOS_IPC_TYPE_LAUNCH_GAME         "LaunchGame"
#define PLAYOS_IPC_TYPE_TERMINATE_GAME      "TerminateGame"
#define PLAYOS_IPC_TYPE_SHUTDOWN            "Shutdown"
#define PLAYOS_IPC_TYPE_REBOOT              "Reboot"
#define PLAYOS_IPC_TYPE_START_INSTALLER        "StartInstaller"
#define PLAYOS_IPC_TYPE_START_INSTALLER_ACK    "StartInstallerAck"
#define PLAYOS_IPC_TYPE_START_INSTALLER_ERROR  "StartInstallerError"
#define PLAYOS_IPC_TYPE_STATUS_REPORT       "StatusReport"
#define PLAYOS_IPC_TYPE_GAME_STARTED        "GameStarted"
#define PLAYOS_IPC_TYPE_GAME_EXITED         "GameExited"
#define PLAYOS_IPC_TYPE_GAME_CRASHED        "GameCrashed"
#define PLAYOS_IPC_TYPE_ERROR               "Error"
#define PLAYOS_IPC_TYPE_PROTOCOL_ERROR      "ProtocolError"
#define PLAYOS_IPC_TYPE_LAUNCH_GAME_ACK     "LaunchGameAck"
#define PLAYOS_IPC_TYPE_LAUNCH_GAME_ERROR   "LaunchGameError"
#define PLAYOS_IPC_TYPE_TERMINATE_GAME_ACK  "TerminateGameAck"
#define PLAYOS_IPC_TYPE_SHELL_READY        "ShellReady"
#define PLAYOS_IPC_TYPE_FACTORY_RESET          "FactoryReset"
#define PLAYOS_IPC_TYPE_FACTORY_RESET_COMPLETE "FactoryResetComplete"
#define PLAYOS_IPC_TYPE_FACTORY_RESET_ERROR    "FactoryResetError"
/* shell (recovery menu) → init: switch to the other A/B slot and reboot.
 * init owns the boot.json schema and rollback semantics; the shell must not
 * edit /EFI/playos/boot.json directly (Sprint 14). */
#define PLAYOS_IPC_TYPE_ROLLBACK_SLOT          "RollbackSlot"

/* ── Local user profiles (Sprint 21) ─────────────────────────── */
#define PLAYOS_IPC_TYPE_LIST_PROFILES            "ListProfiles"
#define PLAYOS_IPC_TYPE_PROFILES_REPORT          "ProfilesReport"
#define PLAYOS_IPC_TYPE_CREATE_PROFILE           "CreateProfile"
#define PLAYOS_IPC_TYPE_PROFILE_CREATED          "ProfileCreated"
#define PLAYOS_IPC_TYPE_UPDATE_PROFILE           "UpdateProfile"
#define PLAYOS_IPC_TYPE_PROFILE_UPDATED          "ProfileUpdated"
#define PLAYOS_IPC_TYPE_DELETE_PROFILE           "DeleteProfile"
#define PLAYOS_IPC_TYPE_PROFILE_DELETED          "ProfileDeleted"
#define PLAYOS_IPC_TYPE_SET_ACTIVE_PROFILE       "SetActiveProfile"
#define PLAYOS_IPC_TYPE_ACTIVE_PROFILE_CHANGED   "ActiveProfileChanged"
#define PLAYOS_IPC_TYPE_PROFILE_ERROR            "ProfileError"

/* ── PlayOSUniverse account daemon (Sprint 25) ───────────────── */
/* daemon -> init: update profiles.json linked_account_id */
#define PLAYOS_IPC_TYPE_ACCOUNT_LINK_CHANGED      "AccountLinkChanged"
/* init -> daemon: bind a per-game socketpair fd (SCM_RIGHTS) */
#define PLAYOS_IPC_TYPE_ACCOUNT_GAME_BIND         "AccountGameBind"

/* ── Compositor control (Sprint 7) ─────────────────────────── */
/* init → compositor */
#define PLAYOS_IPC_TYPE_SET_EXPECTED_GAME    "SetExpectedGame"
#define PLAYOS_IPC_TYPE_CLEAR_EXPECTED_GAME  "ClearExpectedGame"
#define PLAYOS_IPC_TYPE_FORCE_TERMINATE_GAME "ForceTerminateGame"
#define PLAYOS_IPC_TYPE_SHOW_OVERLAY         "ShowOverlay"
#define PLAYOS_IPC_TYPE_HIDE_OVERLAY         "HideOverlay"
/* compositor → init */
#define PLAYOS_IPC_TYPE_GAME_SURFACE_READY   "GameSurfaceReady"
#define PLAYOS_IPC_TYPE_COMPOSITOR_STATE_CHANGED "CompositorStateChanged"

/* ── Power / thermal (Sprint 9) ─────────────────────────────── */
/* game/overlay → init */
#define PLAYOS_IPC_TYPE_SET_PERF_PROFILE       "SetPerfProfile"
#define PLAYOS_IPC_TYPE_SET_HARDWARE_POLICY    "SetHardwarePolicy"
#define PLAYOS_IPC_TYPE_SUSPEND                "Suspend"
/* init → shell (async events) */
#define PLAYOS_IPC_TYPE_THERMAL_STATE_CHANGED  "ThermalStateChanged"
#define PLAYOS_IPC_TYPE_PERF_PROFILE_CHANGED   "PerfProfileChanged"

/* ── Removable storage — microSD card (Sprint 140) ─────────── */
/* shell → init: unmount the card and latch until it is removed */
#define PLAYOS_IPC_TYPE_EJECT_REMOVABLE       "EjectRemovable"
/* init → shell: QueryStatus.removable changed */
#define PLAYOS_IPC_TYPE_REMOVABLE_STORAGE_CHANGED "RemovableStorageChanged"

/* ── Developer companion (Sprint 114, dev images only) ─────── */
#define PLAYOS_IPC_TYPE_DEV_STATUS          "DevStatus"
#define PLAYOS_IPC_TYPE_DEV_STATUS_REPORT   "DevStatusReport"
#define PLAYOS_IPC_TYPE_DEV_SET_SSH         "DevSetSsh"
#define PLAYOS_IPC_TYPE_DEV_RESTART_SSH     "DevRestartSsh"
#define PLAYOS_IPC_TYPE_DEV_SET_DEVD        "DevSetDevd"
#define PLAYOS_IPC_TYPE_DEV_RESTART_DEVD    "DevRestartDevd"

/* ── System time (Sprint 47, ADR-0017) ────────────────────── */
/* shell/devd -> init; replies come back on the same connection like QueryStatus */
#define PLAYOS_IPC_TYPE_TIME_STATUS        "TimeStatus"
#define PLAYOS_IPC_TYPE_TIME_STATUS_RESULT "TimeStatusResult"
#define PLAYOS_IPC_TYPE_SYNC_CLOCK         "SyncClock"
#define PLAYOS_IPC_TYPE_SET_CLOCK          "SetClock"

/* ── Updates (Sprint 11) ───────────────────────────────────── */
/* shell → init */
#define PLAYOS_IPC_TYPE_APPLY_UPDATE       "ApplyUpdate"
#define PLAYOS_IPC_TYPE_APPLY_UPDATE_ACK   "ApplyUpdateAck"
#define PLAYOS_IPC_TYPE_APPLY_UPDATE_ERROR "ApplyUpdateError"
#define PLAYOS_IPC_TYPE_CHECK_FOR_UPDATE   "CheckForUpdate"
#define PLAYOS_IPC_TYPE_START_DOWNLOAD     "StartDownload"
#define PLAYOS_IPC_TYPE_PAUSE_DOWNLOAD     "PauseDownload"
#define PLAYOS_IPC_TYPE_STOP_DOWNLOAD      "StopDownload"
/* init → shell (async events) */
#define PLAYOS_IPC_TYPE_UPDATE_PROGRESS    "UpdateProgress"
#define PLAYOS_IPC_TYPE_UPDATE_CHECK_RESULT "UpdateCheckResult"
#define PLAYOS_IPC_TYPE_DOWNLOAD_COMPLETE   "DownloadComplete"
#define PLAYOS_IPC_TYPE_UPDATE_COMPLETE    "UpdateComplete"

/* ── Update fetch helper (Sprint 23.3) ──────────────────────────────────
 * /usr/bin/playos-update-fetch reports here over control.sock, exactly like
 * playos-install-worker: init owns policy and relays to the shell. These are
 * internal to the trusted side and never sent to a client. */
#define PLAYOS_IPC_TYPE_UPDATE_FETCH_FETCHED   "UpdateFetchFetched"
#define PLAYOS_IPC_TYPE_UPDATE_FETCH_PROGRESS  "UpdateFetchProgress"
#define PLAYOS_IPC_TYPE_UPDATE_FETCH_COMPLETE  "UpdateFetchComplete"
#define PLAYOS_IPC_TYPE_UPDATE_FETCH_ERROR     "UpdateFetchError"

/* ── Install progress (Sprint 14.5-T2) ──────────────────────────────────
 * PrepareInstall asks init to validate the target and release its mounts
 * *before* the shell commits to a progress screen, so a doomed install fails
 * while the user is still on the picker. The screen-less worker then reports
 * InstallProgress / InstallComplete / InstallError, which init relays to the
 * registered shell listener - the shell never talks to the worker, exactly as
 * the update path relays UpdateProgress. */
#define PLAYOS_IPC_TYPE_PREPARE_INSTALL        "PrepareInstall"
#define PLAYOS_IPC_TYPE_PREPARE_INSTALL_ACK    "PrepareInstallAck"
#define PLAYOS_IPC_TYPE_PREPARE_INSTALL_ERROR  "PrepareInstallError"
#define PLAYOS_IPC_TYPE_INSTALL_PROGRESS       "InstallProgress"
#define PLAYOS_IPC_TYPE_INSTALL_COMPLETE       "InstallComplete"
#define PLAYOS_IPC_TYPE_INSTALL_ERROR          "InstallError"
#define PLAYOS_IPC_TYPE_UPDATE_ERROR       "UpdateError"

/* ── Networking (Sprint 16) ──────────────────────────────────────────────
 * The shell asks init, init relays to the trusted playos-net bridge, and the
 * bridge answers on the same connection. Scanning/connecting is a system
 * capability: games are not in playos-trusted and never reach these. */
/* shell → init (relayed to playos-net) */
#define PLAYOS_IPC_TYPE_SCAN_NETWORKS          "ScanNetworks"
#define PLAYOS_IPC_TYPE_CONNECT_NETWORK        "ConnectNetwork"
#define PLAYOS_IPC_TYPE_DISCONNECT_NETWORK     "DisconnectNetwork"
#define PLAYOS_IPC_TYPE_NETWORK_STATUS         "NetworkStatus"
/* playos-net → shell */
#define PLAYOS_IPC_TYPE_SCAN_RESULTS           "ScanResults"
#define PLAYOS_IPC_TYPE_CONNECT_NETWORK_ACK    "ConnectNetworkAck"
#define PLAYOS_IPC_TYPE_CONNECT_NETWORK_ERROR  "ConnectNetworkError"
#define PLAYOS_IPC_TYPE_NETWORK_STATUS_REPORT  "NetworkStatusReport"
/* playos-net → shell (async) */
#define PLAYOS_IPC_TYPE_NETWORK_STATE_CHANGED  "NetworkStateChanged"
/* shell → init: full supervised Wi-Fi/network stack restart (S114) */
#define PLAYOS_IPC_TYPE_NETWORK_RESTART         "NetworkRestart"

/* shell/devd → init → playos-net: delete a stored profile (Sprint 48) */
#define PLAYOS_IPC_TYPE_FORGET_NETWORK         "ForgetNetwork"
#define PLAYOS_IPC_TYPE_FORGET_NETWORK_ACK     "ForgetNetworkAck"
#define PLAYOS_IPC_TYPE_FORGET_NETWORK_ERROR   "ForgetNetworkError"

/* ── Bluetooth (Sprint 99, ADR-0025) ────────────────────────── */
#define PLAYOS_IPC_TYPE_BT_STATUS           "BtStatus"
#define PLAYOS_IPC_TYPE_BT_STATUS_REPORT    "BtStatusReport"
#define PLAYOS_IPC_TYPE_BT_SET_POWERED      "BtSetPowered"
#define PLAYOS_IPC_TYPE_BT_START_DISCOVERY  "BtStartDiscovery"
#define PLAYOS_IPC_TYPE_BT_STOP_DISCOVERY   "BtStopDiscovery"
#define PLAYOS_IPC_TYPE_BT_PAIR             "BtPair"
#define PLAYOS_IPC_TYPE_BT_CONNECT          "BtConnect"
#define PLAYOS_IPC_TYPE_BT_DISCONNECT       "BtDisconnect"
#define PLAYOS_IPC_TYPE_BT_FORGET           "BtForget"

/* ── Text entry / OSK (Sprint 17, ADR-0013) ──────────────────────────────────
 * A client asks for text; playos-overlay renders the keyboard and owns the edit
 * buffer; only the committed string crosses back, to the requester. Trusted clients
 * reach init on control.sock; games reach the compositor on their playos-v1
 * connection. See playos-spec/src/runtime-ipc.md. */
#define PLAYOS_IPC_TYPE_REQUEST_TEXT          "RequestText"
#define PLAYOS_IPC_TYPE_TEXT_REQUEST_STATE    "TextRequestState"
#define PLAYOS_IPC_TYPE_TEXT_CHANGED          "TextChanged"
#define PLAYOS_IPC_TYPE_TEXT_COMMITTED        "TextCommitted"
#define PLAYOS_IPC_TYPE_TEXT_CANCELLED        "TextCancelled"
#define PLAYOS_IPC_TYPE_SHOW_KEYBOARD         "ShowKeyboard"


/* ── Lifecycle event constants ─────────────────────────────── */

/* These byte values MUST match the PlayOSLifecycleEvent enum in
 * playos/playos_lifecycle.h (FOREGROUND=0 … TERMINATE=4) so the single
 * byte written by playos_lifecycle_send_event() maps directly onto the
 * game-side enum. */
#define PLAYOS_LIFECYCLE_FOREGROUND 0x00U
#define PLAYOS_LIFECYCLE_BACKGROUND 0x01U
#define PLAYOS_LIFECYCLE_SUSPEND    0x02U
#define PLAYOS_LIFECYCLE_RESUME     0x03U
#define PLAYOS_LIFECYCLE_TERMINATE  0x04U

/* ── Wire-format structs ───────────────────────────────────── */

/**
 * On-wire binary frame.
 *
 * Followed immediately by `length` bytes of UTF-8 JSON body
 * (no trailing NUL).
 */
struct playos_ipc_frame {
    uint32_t magic;   /**< Must equal PLAYOS_IPC_MAGIC */
    uint32_t length;  /**< Byte count of `body` (little-endian) */
    char     body[];  /**< Flexible array — JSON follows */
};

/**
 * Parsed, in-memory representation of an IPC message.
 *
 * Callers must call playos_ipc_message_free() when done.
 */
struct playos_ipc_message {
    int         version;   /**< "v" field from JSON */
    const char *type;      /**< "type" field from JSON (borrowed pointer) */
    char       *json_raw;  /**< Owned copy of the full JSON body */
    size_t      json_len;  /**< Byte length of json_raw (excl. NUL) */
};

/* ── Framing API ───────────────────────────────────────────── */

/**
 * Read one framed message from `fd` into caller-allocated `out`.
 *
 * @param fd   File descriptor to read from.
 * @param out  Pre-allocated buffer large enough for header + max body.
 * @param max  Total size of `out` buffer.
 * @return     Total bytes placed in `out` (header + body) on success,
 *             0 on clean EOF before any data, -1 on error.
 */
int playos_ipc_frame_read(int fd, struct playos_ipc_frame *out, size_t max);

/**
 * Write a parsed message to `fd` as a framed binary message.
 *
 * @param fd   File descriptor to write to.
 * @param msg  Message to serialize and send.
 * @return     0 on success, -1 on error.
 */
int playos_ipc_frame_write(int fd, const struct playos_ipc_message *msg);

/**
 * Validate a received frame.
 *
 * Checks magic == PLAYOS_IPC_MAGIC and length <= PLAYOS_IPC_MAX_BODY.
 *
 * @param frame  Frame to validate.
 * @return       0 if valid, -1 otherwise.
 */
int playos_ipc_frame_validate(const struct playos_ipc_frame *frame);

/**
 * Free all heap allocations inside a parsed message.
 *
 * Safe to call with a zero-filled message or after a failed parse.
 */
void playos_ipc_message_free(struct playos_ipc_message *msg);

/* ── Message parsing / building ────────────────────────────── */

/**
 * Parse a raw JSON body into a playos_ipc_message.
 *
 * Only extracts "v" (int) and "type" (string).  The full JSON body
 * is copied into msg->json_raw for later use, and the type string
 * is separately allocated.
 *
 * The caller must free the message with playos_ipc_message_free().
 *
 * @param raw  Raw JSON body bytes (not NUL-terminated).
 * @param len  Length of `raw` in bytes.
 * @param out  Output message struct (caller-allocated).
 * @return     0 on success, -1 on parse failure.
 */
int playos_ipc_message_parse(const char *raw, size_t len,
                             struct playos_ipc_message *out);

/**
 * Build a message from a version + type string.
 *
 * Produces JSON: {"v": version, "type": TYPE}
 * If `extra_json` is non-NULL, its content is spliced in:
 *   {"v": version, "type": TYPE, EXTRA}
 *
 * The caller owns the returned message and must free it with
 * playos_ipc_message_free().
 *
 * @param version    Protocol version (usually PLAYOS_IPC_PROTOCOL_VERSION).
 * @param type       Message type string (e.g. PLAYOS_IPC_TYPE_LAUNCH_GAME).
 * @param extra_json Optional extra fields as JSON fragment (without
 *                   surrounding braces), e.g. `"game_id":"foo"`.
 *                   Pass NULL for no extra fields.
 * @param out        Output message struct (caller-allocated).
 * @return           0 on success, -1 on allocation failure.
 */
int playos_ipc_message_from_type(int version, const char *type,
                                 const char *extra_json,
                                 struct playos_ipc_message *out);

/* ── Server-side socket helpers ────────────────────────────── */

/**
 * Create a listening SOCK_SEQPACKET Unix socket.
 *
 * Binds to `path`, sets mode 0660, and chowns to root:group_name.
 *
 * @param path       Filesystem path for the socket (e.g. /run/playos/control.sock).
 * @param group_name Group name to own the socket.
 * @return           Listening fd on success, -1 on error.
 */
int playos_ipc_server_create(const char *path, const char *group_name);

/**
 * Accept one client connection on a server socket.
 *
 * @param server_fd  Listening socket fd.
 * @return           Client fd on success, -1 on error.
 */
int playos_ipc_server_accept(int server_fd);

/**
 * Verify that the peer on `client_fd` belongs to `group_name`.
 *
 * Uses SO_PEERCRED and getgrnam().
 *
 * @param client_fd  Connected client fd.
 * @param group_name Expected UNIX group name.
 * @return           0 if authorized, -1 if not (or on error).
 */
int playos_ipc_server_check_peer(int client_fd, const char *group_name);

/**
 * Close a server socket and unlink its path.
 *
 * @param server_fd  Listening socket fd.
 * @param path       Path to unlink.
 * @return           0 on success, -1 on error.
 */
int playos_ipc_server_close(int server_fd, const char *path);

/**
 * Create a listening SOCK_SEQPACKET Unix socket owned by the calling user
 * (Sprint 135, playos-session host). No chown is attempted; the socket is
 * created with mode 0600 and only same-uid peers are accepted via
 * playos_ipc_server_check_peer_uid().
 *
 * @param path       Filesystem path for the socket.
 * @return           Listening fd on success, -1 on error.
 */
int playos_ipc_server_create_owned(const char *path);

/**
 * Verify that the peer on `client_fd` has the same uid as this process.
 *
 * @param client_fd  Connected client fd.
 * @return           0 if same uid, -1 otherwise (or on error).
 */
int playos_ipc_server_check_peer_uid(int client_fd);

/* ── Client-side socket helpers ────────────────────────────── */

/**
 * Connect to a SOCK_SEQPACKET Unix socket.
 *
 * @param path  Socket path to connect to.
 * @return      Connected fd on success, -1 on error.
 */
int playos_ipc_client_connect(const char *path);

/**
 * Send a framed message over a client connection.
 *
 * Convenience wrapper around playos_ipc_frame_write().
 *
 * @param fd   Connected socket fd.
 * @param msg  Message to send.
 * @return     0 on success, -1 on error.
 */
int playos_ipc_client_send(int fd, const struct playos_ipc_message *msg);

/**
 * Receive and parse a framed message from a client connection.
 *
 * @param fd   Connected socket fd.
 * @param out  Output message struct (caller-allocated).
 * @param max  Maximum total frame size (header + body).
 * @return     Total frame bytes read on success, 0 on clean EOF, -1 on error.
 */
int playos_ipc_client_recv(int fd, struct playos_ipc_message *out, size_t max);

/* ── Lifecycle fd helpers ──────────────────────────────────── */

/**
 * Create a pipe pair for lifecycle event delivery.
 *
 * The write end stays with playos-init; the read end is passed
 * to the game process via PLAYOS_LIFECYCLE_FD.
 *
 * @param read_fd   [out] Read end of the pipe.
 * @param write_fd  [out] Write end of the pipe.
 * @return          0 on success, -1 on error.
 */
int playos_lifecycle_create(int *read_fd, int *write_fd);

/**
 * Send a single-byte lifecycle event.
 *
 * @param write_fd  Write end of the lifecycle pipe.
 * @param event     One of PLAYOS_LIFECYCLE_* constants.
 * @return          0 on success, -1 on error.
 */
int playos_lifecycle_send_event(int write_fd, uint8_t event);

#ifdef __cplusplus
}
#endif

#endif /* PLAYOS_IPC_H */
