/**
 * CONFIG.H - Mivara app settings (key=value ini, held by the GUI app)
 *
 * The GUI (app) owns the config file and passes values to sender/receiver
 * via command line; children are stateless.
 */
#ifndef MIVARA_CONFIG_H
#define MIVARA_CONFIG_H

#include <cstdint>
#include <string>

struct AppConfig
{
    std::string codec = "h264";      /* auto|h264|h265|av1 (auto=>h264; legacy raw/rle=>h264) */
    int hw_accel = 1;                /* 1 = prefer hardware encoding */
    int bitrate_kbps = 0;            /* 0 = quality/CRF mode */
    int quality = 23;                /* 0..51 */
    int fps_limit = 60;              /* 1..240 */
    int scale_percent = 100;         /* 25..100 */
    std::string chroma = "420";      /* 420|444 */
    int show_status_console = 0;     /* 1 = classic cmd console for children */
    int show_log_window = 0;         /* 1 = auto-open the log window */
#ifdef _WIN32
    int auto_start = 1;              /* 1 = launch at logon (Task Scheduler;
                                        verified by read-back after apply).
                                        Default on; Windows-only. */
#else
    int auto_start = 0;              /* auto-start is Windows-only */
#endif
    int auto_receive = 1;            /* the ONLY persisted startup preference:
                                        1 = enter receive mode on app open.
                                        Default on. */
    int allow_receive = 1;           /* runtime mirror only — NOT persisted and
                                        NOT read from config.ini. Whether the
                                        receiver is running lives in the app's
                                        recv state; at startup only
                                        auto_receive decides whether to start
                                        receiving. */
    int auto_check_update = 1;       /* 1 = check for updates on app open */
    std::string theme = "system";    /* light|dark|system (GUI appearance) */
    std::string extend_res = "auto"; /* extend mode VDD size: auto|WxH
                                        (auto = the receiver's resolution) */
    std::string vdd_mode_write = "always"; /* extend mode: always|never (legacy ask→always) –
                                           may Mivara add the receiver's
                                           resolution to vdd_settings.xml? */
    std::string stitch_side = "right";  /* 拼接: left|right|top|bottom –
                                           default edge for a device with no
                                           remembered side. Per-device choices
                                           live in stitch_side.ini keyed by the
                                           receiver's dev_id (see
                                           stitchSideGet/stitchSideSet) */
    int file_drop_send = 1;             /* stitch: 1 = edge drag copies files
                                           to the peer (default on) */
    int file_drop_accept = 1;           /* stitch: 1 = accept incoming files
                                           (default on) */
    int file_transfer_accept = 1;       /* 17086: 1 = allow authorized peers to
                                           browse, upload and download files
                                           (default on) */
    int clipboard_sync = 1;             /* 17088: 1 = sync the text clipboard
                                           with the peer during a video/stitch
                                           session (default on) */
    int file_transfer_detach = 0;       /* 1 = open the file-transfer page in
                                           its own window (next open only;
                                           the page's 分离 button toggles it
                                           for the current session) */
    /* ── 接收与安全 ────────────────────────────────────────────────────────
     * Connection policy. New installs default to open (允许任意连接); this is
     * a deliberate product decision, not a fail-open fallback: an unknown or
     * corrupt value in config.ini still reads as manual in applyKey(). */
    std::string auth_mode = "open";     /* open|password|manual */
    std::string auth_salt;              /* 32 hex chars, 16 bytes */
    std::string auth_hash;              /* 64 hex chars — PBKDF2 output, NOT
                                           the password (see auth.h) */
    int auth_iter = 120000;             /* PBKDF2-HMAC-SHA256 iterations */
    int tray_hint_shown = 0;            /* one-time "still running in tray" hint */
    /* Updater proxy (POSIX only; Windows keeps WinHTTP's system proxy).
     * empty = follow https_proxy/HTTPS_PROXY/all_proxy/ALL_PROXY/http_proxy
     * (and no_proxy); "direct" = never use a proxy; otherwise a proxy URL
     * such as http://127.0.0.1:7890 or socks5h://127.0.0.1:1080. */
    std::string update_proxy;
    long long last_update_check = 0; /* unix seconds of the last attempt (runtime metadata) */
    long long last_update_ok = 0;    /* unix seconds of the last SUCCESSFUL check */
    long long last_update_fail = 0;  /* unix seconds of the last FAILED check; a
                                        short automatic retry backoff */
    std::string last_update_remote;  /* tag from the last successful check */
    std::string last_seen_update_version; /* anti-rollback high-water (bare) */
    std::string ignored_version;     /* e.g. "v0.9.2"; runtime metadata */
};

/** Directory holding config.ini / history.ini (created on demand). */
std::string configDir();
/** Recursively create configDir() (including missing parents). Returns true
 *  when the directory exists afterwards. */
bool configEnsureDir();
/** Full path of config.ini. */
std::string configPath();

/** Fill out with defaults, then override from disk if present.
 *  Missing file is success (defaults stand). */
bool configLoad(AppConfig &out);
/** Atomic write: tmp file + rename. */
bool configSave(const AppConfig &cfg);

/** Load this user's persistent random 16-byte device id from device.id in
 *  configDir(); create and persist a fresh random id on first use or when the
 *  file is missing/invalid. It is intentionally per-installation (not a
 *  hardware id): it survives IP changes and app upgrades, and changes only if
 *  the file is lost. An existing file that cannot be opened or read
 *  (permissions, transient sharing lock) is never replaced: the function
 *  returns false with out zeroed instead. Also returns false when the CSPRNG
 *  is unavailable. `persisted`, when given, reports whether the id is on disk;
 *  an unwritable directory still returns the in-memory id with false. */
bool deviceIdLoadOrCreate(uint8_t out[16], bool *persisted = nullptr);

/** Remembered stitch direction per controlled peer (stitch_side.ini in
 *  configDir(), separate from history.ini so pruning/deleting history keeps
 *  the preference). Entries are keyed by the receiver's persistent dev_id
 *  when known, with ip:port fallback for peers that never sent one or before
 *  the first handshake. Side strings are "left"|"right"|"top"|"bottom";
 *  stitchSideGet returns empty when nothing is remembered. */
std::string stitchSideGet(const std::string &dev_id, const std::string &ip,
                          int port);
void stitchSideSet(const std::string &dev_id, const std::string &ip, int port,
                   const std::string &side);

#endif
