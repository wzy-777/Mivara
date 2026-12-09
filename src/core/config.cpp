/**
 * CONFIG.CPP - Mivara app settings persistence
 *
 * key=value ini with '#' comments. Written atomically (tmp + rename).
 * Location: %LOCALAPPDATA%\Mivara\config.ini (Windows)
 *           $XDG_CONFIG_HOME/mivara/ or ~/.config/mivara/ (POSIX)
 */
#include "config.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shlobj.h>
#  include <direct.h>
#else
#  include <unistd.h>
#endif

namespace {

#ifdef _WIN32
const char *DIR_SEP = "\\";
#else
const char *DIR_SEP = "/";
#endif

bool dirExists(const std::string &p)
{
    struct stat st;
    return stat(p.c_str(), &st) == 0 && (st.st_mode & S_IFDIR) != 0;
}

bool makeDirs(const std::string &p)
{
    if (p.empty() || dirExists(p))
        return true;
    /* create parents first (LOCALAPPDATA\Mivara is one level, but be safe) */
    size_t start = 0;
#ifdef _WIN32
    if (p.size() >= 2 && p[1] == ':')
        start = 2;
#endif
    for (size_t i = start; i < p.size(); i++) {
        if (p[i] == '\\' || p[i] == '/') {
            if (i == 0 || (i == start && p[i] == p[start]))
                continue;
            std::string sub = p.substr(0, i);
            if (!dirExists(sub)) {
#ifdef _WIN32
                _mkdir(sub.c_str());
#else
                mkdir(sub.c_str(), 0755);
#endif
            }
        }
    }
#ifdef _WIN32
    _mkdir(p.c_str());
#else
    mkdir(p.c_str(), 0755);
#endif
    return dirExists(p);
}

std::string trim(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return std::string();
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

int clampInt(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* extend_res: "auto", or WxH with whole decimal tokens in the same range the
 * sender and the virtual display driver accept. */
bool validExtendRes(const std::string &v)
{
    if (v == "auto")
        return true;
    size_t x = v.find_first_of("xX");
    if (x == std::string::npos || x == 0 || x + 1 >= v.size())
        return false;
    std::string ws = v.substr(0, x), hs = v.substr(x + 1);
    if (ws.find_first_not_of("0123456789") != std::string::npos ||
        hs.find_first_not_of("0123456789") != std::string::npos)
        return false;
    if (ws.size() > 4 || hs.size() > 4)
        return false;
    long w = strtol(ws.c_str(), nullptr, 10);
    long h = strtol(hs.c_str(), nullptr, 10);
    /* Same bounds as the sender/driver path: even, sane, in range. */
    return w >= 320 && w <= 7680 && h >= 240 && h <= 4320 &&
           (w % 2) == 0 && (h % 2) == 0;
}

/* Unknown keys are ignored on purpose. In particular the legacy
 * "allow_receive" key is no longer applied: whether receiving is running is
 * a runtime state owned by the app, never a startup preference (only
 * auto_receive is persisted). Old config.ini files therefore keep loading
 * without error and the stale key has no effect. */
void applyKey(AppConfig &cfg, const std::string &key, const std::string &val)
{
    if (key == "codec") {
        /* "raw" was removed from the GUI; an old config.ini must still yield
         * a highlighted choice, so fold it into the remaining lossless codec
         * instead of rejecting the value and falling back to H.264. */
        if (val == "raw")
            cfg.codec = "rle";
        else if (val == "auto" || val == "h264" || val == "h265" ||
                 val == "av1" || val == "rle")
            cfg.codec = val;
    } else if (key == "hw_accel") {
        cfg.hw_accel = (val == "1") ? 1 : 0;
    } else if (key == "bitrate_kbps") {
        int v = atoi(val.c_str());
        if (v < 0) v = 0;
        cfg.bitrate_kbps = v;
    } else if (key == "quality") {
        cfg.quality = clampInt(atoi(val.c_str()), 0, 51);
    } else if (key == "fps_limit") {
        cfg.fps_limit = clampInt(atoi(val.c_str()), 1, 240);
    } else if (key == "scale_percent") {
        int v = atoi(val.c_str());
        /* accept only the offered steps, otherwise clamp into range */
        if (v != 50 && v != 75 && v != 100)
            v = clampInt(v, 25, 100);
        cfg.scale_percent = v;
    } else if (key == "chroma") {
        if (val == "420" || val == "444")
            cfg.chroma = val;
    } else if (key == "show_status_console") {
        cfg.show_status_console = (val == "1") ? 1 : 0;
    } else if (key == "show_log_window") {
        cfg.show_log_window = (val == "1") ? 1 : 0;
    } else if (key == "auto_start") {
        cfg.auto_start = (val == "1") ? 1 : 0;
    } else if (key == "auto_receive") {
        cfg.auto_receive = (val == "1") ? 1 : 0;
    } else if (key == "auto_check_update") {
        cfg.auto_check_update = (val == "1") ? 1 : 0;
    } else if (key == "theme") {
        /* unknown value → keep the default (system) rather than a broken mode */
        if (val == "light" || val == "dark" || val == "system")
            cfg.theme = val;
    } else if (key == "extend_res") {
        if (validExtendRes(val))
            cfg.extend_res = val;
    } else if (key == "vdd_mode_write") {
        /* "ask" was the old default and prompted on the first extend
         * session; the prompt is gone, so an old config upgrades to always. */
        if (val == "always" || val == "ask")
            cfg.vdd_mode_write = "always";
        else if (val == "never")
            cfg.vdd_mode_write = "never";
    } else if (key == "stitch_side") {
        /* unknown value → keep the default (right) rather than a broken edge */
        if (val == "left" || val == "right" || val == "top" || val == "bottom")
            cfg.stitch_side = val;
    } else if (key == "file_drop_send") {
        cfg.file_drop_send = (val == "1") ? 1 : 0;
    } else if (key == "file_drop_accept") {
        cfg.file_drop_accept = (val == "1") ? 1 : 0;
    } else if (key == "file_transfer_accept") {
        cfg.file_transfer_accept = (val == "1") ? 1 : 0;
    } else if (key == "file_transfer_detach") {
        cfg.file_transfer_detach = (val == "1") ? 1 : 0;
    } else if (key == "clipboard_sync") {
        cfg.clipboard_sync = (val == "1") ? 1 : 0;
    } else if (key == "auth_mode") {
        /* An unknown/corrupt value falls back to manual (fail closed); it can
         * never become "open" by accident. */
        if (val == "open" || val == "password" || val == "manual")
            cfg.auth_mode = val;
        else
            cfg.auth_mode = "manual";
    } else if (key == "auth_salt") {
        if (val.size() <= 64) cfg.auth_salt = val;   /* validated on use */
    } else if (key == "auth_hash") {
        if (val.size() <= 128) cfg.auth_hash = val;
    } else if (key == "auth_iter") {
        int v = atoi(val.c_str());
        cfg.auth_iter = clampInt(v, 1, 10000000);    /* validated on use */
    } else if (key == "tray_hint_shown") {
        cfg.tray_hint_shown = (val == "1") ? 1 : 0;
    } else if (key == "update_proxy") {
        /* Keep the raw value (bounded, no control characters): the updater
         * validates it and reports `proxy_config` instead of silently
         * connecting directly. */
        if (val.size() <= 256 && val.find_first_of("\r\n\t") == std::string::npos)
            cfg.update_proxy = val;
    } else if (key == "last_update_check") {
        /* runtime metadata: reject garbage and future clock skew */
        long long v = strtoll(val.c_str(), nullptr, 10);
        long long now = (long long)time(nullptr);
        if (v < 0 || v > now) v = 0;
        cfg.last_update_check = v;
    } else if (key == "last_update_ok") {
        long long v = strtoll(val.c_str(), nullptr, 10);
        long long now = (long long)time(nullptr);
        if (v < 0 || v > now) v = 0;
        cfg.last_update_ok = v;
    } else if (key == "last_update_fail") {
        long long v = strtoll(val.c_str(), nullptr, 10);
        long long now = (long long)time(nullptr);
        if (v < 0 || v > now) v = 0;
        cfg.last_update_fail = v;
    } else if (key == "last_update_remote") {
        if (val.size() <= 32 &&
            val.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                  "abcdefghijklmnopqrstuvwxyz0123456789._-") ==
                std::string::npos)
            cfg.last_update_remote = val;
    } else if (key == "last_seen_update_version") {
        if (!val.empty() && val.size() <= 32 &&
            val.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                  "abcdefghijklmnopqrstuvwxyz0123456789._-") ==
                std::string::npos)
            cfg.last_seen_update_version = val;
    } else if (key == "ignored_version") {
        if (!val.empty() && val.size() <= 32 &&
            val.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                  "abcdefghijklmnopqrstuvwxyz0123456789._-") ==
                std::string::npos)
            cfg.ignored_version = val;
    }
}

} // namespace

std::string configDir()
{
#ifdef _WIN32
    std::string base;
    const char *la = getenv("LOCALAPPDATA");
    if (la && *la)
        base = la;
    else {
        char buf[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathA(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, buf)) && buf[0])
            base = buf;
        else
            base = ".";
    }
    return base + "\\Mivara";
#else
    const char *xdg = getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        return std::string(xdg) + "/mivara";
    const char *home = getenv("HOME");
    if (home && *home)
        return std::string(home) + "/.config/mivara";
    return "./mivara";
#endif
}

std::string configPath()
{
    return configDir() + DIR_SEP + "config.ini";
}

bool configLoad(AppConfig &out)
{
    out = AppConfig(); /* defaults first */
    FILE *f = fopen(configPath().c_str(), "rb");
    if (!f)
        return true; /* missing file = defaults, success */

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#' || s[0] == ';')
            continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos)
            continue;
        std::string key = trim(s.substr(0, eq));
        std::string val = trim(s.substr(eq + 1));
        applyKey(out, key, val);
    }
    fclose(f);
    return true;
}

bool configSave(const AppConfig &cfg)
{
    std::string dir = configDir();
    if (!makeDirs(dir))
        return false;

    std::string path = configPath();
    std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f)
        return false;

    fputs("# Mivara settings\n", f);
    fprintf(f, "codec=%s\n", cfg.codec.c_str());
    fprintf(f, "hw_accel=%d\n", cfg.hw_accel ? 1 : 0);
    fprintf(f, "bitrate_kbps=%d\n", cfg.bitrate_kbps);
    fprintf(f, "quality=%d\n", clampInt(cfg.quality, 0, 51));
    fprintf(f, "fps_limit=%d\n", clampInt(cfg.fps_limit, 1, 240));
    fprintf(f, "scale_percent=%d\n", clampInt(cfg.scale_percent, 25, 100));
    fprintf(f, "chroma=%s\n", cfg.chroma.c_str());
    fprintf(f, "show_status_console=%d\n", cfg.show_status_console ? 1 : 0);
    fprintf(f, "show_log_window=%d\n", cfg.show_log_window ? 1 : 0);
    fprintf(f, "auto_start=%d\n", cfg.auto_start ? 1 : 0);
    fprintf(f, "auto_receive=%d\n", cfg.auto_receive ? 1 : 0);
    /* allow_receive is runtime-only and deliberately never written: a stale
     * key from an older config is dropped on the next save. */
    fprintf(f, "auto_check_update=%d\n", cfg.auto_check_update ? 1 : 0);
    fprintf(f, "theme=%s\n", cfg.theme.c_str());
    fprintf(f, "extend_res=%s\n", cfg.extend_res.c_str());
    fprintf(f, "vdd_mode_write=%s\n", cfg.vdd_mode_write.c_str());
    fprintf(f, "stitch_side=%s\n", cfg.stitch_side.c_str());
    fprintf(f, "file_drop_send=%d\n", cfg.file_drop_send ? 1 : 0);
    fprintf(f, "file_drop_accept=%d\n", cfg.file_drop_accept ? 1 : 0);
    fprintf(f, "file_transfer_accept=%d\n", cfg.file_transfer_accept ? 1 : 0);
    fprintf(f, "file_transfer_detach=%d\n", cfg.file_transfer_detach ? 1 : 0);
    fprintf(f, "clipboard_sync=%d\n", cfg.clipboard_sync ? 1 : 0);
    /* ── 接收与安全 ────────────────────────────────────────────────────────
     * Only the policy spelling and the KDF record are written; the password
     * itself is never persisted (see auth.h). */
    fprintf(f, "auth_mode=%s\n", cfg.auth_mode.c_str());
    if (!cfg.auth_salt.empty())
        fprintf(f, "auth_salt=%s\n", cfg.auth_salt.c_str());
    if (!cfg.auth_hash.empty())
        fprintf(f, "auth_hash=%s\n", cfg.auth_hash.c_str());
    fprintf(f, "auth_iter=%d\n", cfg.auth_iter);
    fprintf(f, "tray_hint_shown=%d\n", cfg.tray_hint_shown ? 1 : 0);
    /* POSIX updater only; Windows keeps WinHTTP's system proxy. */
    fputs("# update_proxy (Linux/macOS): empty = follow "
          "https_proxy/all_proxy/http_proxy; direct = never use a proxy; "
          "e.g. http://127.0.0.1:7890\n", f);
    fprintf(f, "update_proxy=%s\n", cfg.update_proxy.c_str());
    fprintf(f, "last_update_check=%lld\n", cfg.last_update_check);
    fprintf(f, "last_update_ok=%lld\n", cfg.last_update_ok);
    fprintf(f, "last_update_fail=%lld\n", cfg.last_update_fail);
    fprintf(f, "last_update_remote=%s\n", cfg.last_update_remote.c_str());
    fprintf(f, "last_seen_update_version=%s\n",
            cfg.last_seen_update_version.c_str());
    fprintf(f, "ignored_version=%s\n", cfg.ignored_version.c_str());
    fclose(f);

#ifdef _WIN32
    /* MoveFileEx replaces in one step; remove()+rename() would leave the old
     * config.ini deleted when the rename fails. */
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        remove(tmp.c_str());
        return false;
    }
    return true;
#else
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
    return true;
#endif
}
