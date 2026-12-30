/**
 * CONFIG.CPP - Mivara app settings persistence
 *
 * key=value ini with '#' comments. Written atomically (tmp + rename).
 * Location: %LOCALAPPDATA%\Mivara\config.ini (Windows)
 *           $XDG_CONFIG_HOME/mivara/ or ~/.config/mivara/ (POSIX)
 */
#include "config.h"
#include "auth.h"

#include <atomic>
#include <cerrno>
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
#  include <fcntl.h>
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

/* Strict decimal integer parse: the whole token must be digits (with an
 * optional leading sign), so atoi-style prefixes like "1000abc" or values
 * that overflow int are rejected instead of silently truncated. */
bool parseIntStrict(const std::string &v, int &out)
{
    if (v.empty()) return false;
    size_t i = 0;
    if (v[0] == '+' || v[0] == '-') i = 1;
    if (i >= v.size()) return false;
    long long n = 0;
    for (size_t j = i; j < v.size(); j++) {
        if (v[j] < '0' || v[j] > '9') return false;
        n = n * 10 + (v[j] - '0');
        if (n > 2147483647LL) return false;
    }
    out = (v[0] == '-') ? (int)-n : (int)n;
    return true;
}

/* Same bound enforced by the sender --bitrate CLI and SETP patch path. */
const int BITRATE_KBPS_MAX = 100000;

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
        /* "raw" and "rle" are no longer GUI choices. Old config.ini files
         * must still yield a highlighted choice, so fold both into the
         * default H.264 instead of rejecting them. */
        if (val == "raw" || val == "rle")
            cfg.codec = "h264";
        else if (val == "auto" || val == "h264" || val == "h265" ||
                 val == "av1")
            cfg.codec = val;
    } else if (key == "hw_accel") {
        cfg.hw_accel = (val == "1") ? 1 : 0;
    } else if (key == "bitrate_kbps") {
        /* Match the sender --bitrate CLI / SETP validation (0..100000 kbps):
         * non-numeric values fall back to the default 0 (quality/CRF mode),
         * while numeric values outside the range are clamped so config.ini
         * can never pass sender an argument it rejects before connecting. */
        int v = 0;
        if (!parseIntStrict(val, v))
            v = 0;
        cfg.bitrate_kbps = clampInt(v, 0, BITRATE_KBPS_MAX);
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

bool configEnsureDir()
{
    return makeDirs(configDir());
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

namespace {

std::string deviceIdPath()
{
    return configDir() + DIR_SEP + "device.id";
}

bool idBytesNonZero(const uint8_t id[16])
{
    for (int i = 0; i < 16; i++)
        if (id[i] != 0) return true;
    return false;
}

enum IdReadStatus {
    ID_READ_OK,       /* valid 32-hex non-zero id decoded into out */
    ID_READ_MISSING,  /* file does not exist (or its parent does not) */
    ID_READ_CORRUPT,  /* opened and read, but the content is not a valid id */
    ID_READ_ERROR,    /* exists, but opening/reading failed: never replace */
};

/* A 32-hex-char single line; anything else (empty, truncated, all-zero) is
 * treated as corrupt so it regenerates instead of advertising a bogus
 * identity. An open/read failure is distinct: the file exists and must be
 * preserved (permissions, transient sharing lock, I/O error). */
IdReadStatus readDeviceId(const std::string &path, uint8_t out[16])
{
    errno = 0;
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        const int e = errno;
        if (e == ENOENT || e == ENOTDIR)
            return ID_READ_MISSING;
#ifdef _WIN32
        /* The CRT may map a sharing violation or ACL denial to EACCES; only
         * a genuinely absent path counts as missing. */
        const DWORD attr = GetFileAttributesA(path.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES) {
            const DWORD we = GetLastError();
            if (we == ERROR_FILE_NOT_FOUND || we == ERROR_PATH_NOT_FOUND)
                return ID_READ_MISSING;
        }
#endif
        return ID_READ_ERROR;
    }
    char buf[128] = {};
    const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    const bool readErr = ferror(f) != 0;
    fclose(f);
    if (readErr) return ID_READ_ERROR;
    const std::string s = trim(std::string(buf, n));
    uint8_t tmp[16] = {};
    if (!mivaraHexDecode(s, tmp, 16) || !idBytesNonZero(tmp))
        return ID_READ_CORRUPT;
    std::memcpy(out, tmp, 16);
    return ID_READ_OK;
}

/* Serialise device.id publication across processes so concurrent first
 * launches (the GUI-spawned receiver and a CLI receiver) agree on one id. */
struct DeviceIdLock
{
#ifdef _WIN32
    HANDLE h = nullptr;
#else
    int fd = -1;
#endif
    bool held = false;

    explicit DeviceIdLock(const std::string &lockPath)
    {
#ifdef _WIN32
        (void)lockPath;
        h = CreateMutexA(nullptr, FALSE, "MivaraDeviceId");
        if (!h) return;
        const DWORD r = WaitForSingleObject(h, 10000);
        held = (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED);
#else
        fd = open(lockPath.c_str(), O_RDWR | O_CREAT, 0600);
        if (fd < 0) return;
        struct flock fl = {};
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        int r = 0;
        do {
            r = fcntl(fd, F_SETLKW, &fl);
        } while (r != 0 && errno == EINTR);
        held = (r == 0);
#endif
    }

    ~DeviceIdLock()
    {
#ifdef _WIN32
        if (held) ReleaseMutex(h);
        if (h) CloseHandle(h);
#else
        if (fd >= 0) {
            if (held) {
                struct flock fl = {};
                fl.l_type = F_UNLCK;
                fl.l_whence = SEEK_SET;
                fcntl(fd, F_SETLK, &fl);
            }
            close(fd);
        }
#endif
    }
};

/* Write the id through a unique temp file. First-use publication is exclusive
 * (never replaces an existing file); replacing a corrupt file is atomic and
 * only done under DeviceIdLock so concurrent creators cannot diverge. */
bool writeDeviceId(const std::string &path, const uint8_t id[16], bool replace)
{
    const std::string hex = mivaraHexEncode(id, 16);
#ifdef _WIN32
    const unsigned long pid = (unsigned long)GetCurrentProcessId();
    const unsigned long tid = (unsigned long)GetCurrentThreadId();
#else
    static std::atomic<unsigned long> seq{0};
    const unsigned long pid = (unsigned long)getpid();
    const unsigned long tid = seq.fetch_add(1, std::memory_order_relaxed);
#endif
    const std::string tmp = path + ".mivara." + std::to_string(pid) + "." +
                            std::to_string(tid) + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fprintf(f, "%s\n", hex.c_str()) > 0;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        remove(tmp.c_str());
        return false;
    }
#ifdef _WIN32
    /* Without MOVEFILE_REPLACE_EXISTING the move fails if another instance
     * already published device.id. */
    if (!MoveFileExA(tmp.c_str(), path.c_str(),
                     replace ? MOVEFILE_REPLACE_EXISTING : 0)) {
        remove(tmp.c_str());
        return false;
    }
    return true;
#else
    if (replace) {
        if (rename(tmp.c_str(), path.c_str()) == 0)
            return true;
        remove(tmp.c_str());
        return false;
    }
    /* Exclusive publish: link fails with EEXIST if a winner already exists. */
    if (link(tmp.c_str(), path.c_str()) == 0) {
        remove(tmp.c_str());
        return true;
    }
    const int linkErr = errno;
    remove(tmp.c_str());
    if (linkErr == EEXIST)
        return false;
    /* Filesystems without hard links: fall back to an O_EXCL direct create. */
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0)
        return false;
    const std::string data = hex + "\n";
    size_t off = 0;
    bool wok = true;
    while (off < data.size()) {
        const ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            wok = false;
            break;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0) wok = false;
    if (!wok) remove(path.c_str());
    return wok;
#endif
}

} // namespace

bool deviceIdLoadOrCreate(uint8_t out[16], bool *persisted)
{
    if (persisted) *persisted = false;
    if (!out) return false;
    std::memset(out, 0, 16);
    const std::string path = deviceIdPath();
    const IdReadStatus first = readDeviceId(path, out);
    if (first == ID_READ_OK) {
        if (persisted) *persisted = true;
        return true;
    }
    if (first == ID_READ_ERROR)
        return false; /* unreadable existing file: keep it, report failure */

    const std::string dir = configDir();
    makeDirs(dir); /* best effort; writeDeviceId reports actual failures */
    DeviceIdLock lock(dir + DIR_SEP + "device.id.lock");

    /* Re-check under the lock: another process may have created the id while
     * we waited. A corrupt file is rebuilt; a missing one is created. */
    uint8_t existing[16] = {};
    const IdReadStatus again = readDeviceId(path, existing);
    if (again == ID_READ_OK) {
        std::memcpy(out, existing, 16);
        if (persisted) *persisted = true;
        return true;
    }
    if (again == ID_READ_ERROR)
        return false;

    uint8_t id[16] = {};
    if (!mivaraRandomBytes(id, sizeof(id)) || !idBytesNonZero(id))
        return false;

    /* Best-effort persistence: the caller still gets a usable id for this
     * process if the directory is read-only, but it will change after a
     * restart, so log/flag the failure through `persisted`. */
    bool wrote = false;
    if (again == ID_READ_CORRUPT) {
        /* Replacing the invalid file must not race another instance doing the
         * same; without the lock leave the file alone and stay in memory. */
        if (lock.held)
            wrote = writeDeviceId(path, id, true);
    } else {
        wrote = writeDeviceId(path, id, false);
    }
    if (!wrote) {
        /* A concurrent publisher may have won the race; adopt its id. */
        uint8_t winner[16] = {};
        const IdReadStatus after = readDeviceId(path, winner);
        if (after == ID_READ_OK) {
            std::memcpy(out, winner, 16);
            if (persisted) *persisted = true;
            return true;
        }
        if (after == ID_READ_ERROR)
            return false;
    }
    std::memcpy(out, id, sizeof(id));
    if (persisted) *persisted = wrote;
    return true;
}

/* ── remembered stitch side per peer ─────────────────────────────────────── */

namespace {

const size_t STITCH_SIDE_CAP = 64;

struct StitchSideRow {
    std::string dev_id;   /* 32 hex, empty for address-only peers */
    std::string ip;
    int port = 0;
    std::string side;     /* left|right|top|bottom */
};

std::string stitchSidePath()
{
    return configDir() + DIR_SEP + "stitch_side.ini";
}

std::string normStitchSide(const std::string &s)
{
    if (s == "left" || s == "right" || s == "top" || s == "bottom")
        return s;
    return std::string();
}

std::string normStitchDevId(const std::string &s)
{
    std::string t = trim(s);
    if (t.size() != 32) return std::string();
    for (size_t i = 0; i < t.size(); i++) {
        char c = t[i];
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return std::string();
        t[i] = c;
    }
    return t;
}

std::vector<StitchSideRow> loadStitchSides()
{
    std::vector<StitchSideRow> out;
    FILE *f = fopen(stitchSidePath().c_str(), "rb");
    if (!f) return out;
    char line[512];
    while (fgets(line, sizeof(line), f) && out.size() < STITCH_SIDE_CAP) {
        std::string s = trim(line);
        if (s.empty() || s[0] == '#') continue;
        std::vector<std::string> parts;
        size_t start = 0;
        while (true) {
            const size_t p = s.find('|', start);
            if (p == std::string::npos) {
                parts.push_back(s.substr(start));
                break;
            }
            parts.push_back(s.substr(start, p - start));
            start = p + 1;
        }
        if (parts.size() < 4) continue;
        StitchSideRow r;
        r.dev_id = normStitchDevId(parts[0]);
        r.ip = trim(parts[1]);
        r.port = atoi(trim(parts[2]).c_str());
        r.side = normStitchSide(trim(parts[3]));
        if (r.ip.empty() || r.port <= 0 || r.port > 65535 || r.side.empty())
            continue;
        if (!trim(parts[0]).empty() && r.dev_id.empty())
            continue;   /* malformed id column is not address-only */
        out.push_back(r);
    }
    fclose(f);
    return out;
}

bool writeStitchSides(const std::vector<StitchSideRow> &rows)
{
    if (!configEnsureDir())
        return false;

    const std::string path = stitchSidePath();
    const std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fputs("# dev_id|ip|port|side\n", f) != EOF;
    for (const auto &r : rows)
        if (fprintf(f, "%s|%s|%d|%s\n", r.dev_id.c_str(), r.ip.c_str(),
                    r.port, r.side.c_str()) < 0)
            ok = false;
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        remove(tmp.c_str());
        return false;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        remove(tmp.c_str());
        return false;
    }
#else
    if (rename(tmp.c_str(), path.c_str()) != 0) {
        remove(tmp.c_str());
        return false;
    }
#endif
    return true;
}

} // namespace

std::string stitchSideGet(const std::string &dev_id, const std::string &ip,
                          int port)
{
    const std::string id = normStitchDevId(dev_id);
    const std::vector<StitchSideRow> rows = loadStitchSides();
    if (!id.empty()) {
        for (const auto &r : rows)
            if (r.dev_id == id) return r.side;
        for (const auto &r : rows)
            if (r.dev_id.empty() && r.ip == ip && r.port == port)
                return r.side;
        return std::string();
    }
    for (const auto &r : rows)
        if (r.ip == ip && r.port == port) return r.side;
    return std::string();
}

void stitchSideSet(const std::string &dev_id, const std::string &ip, int port,
                   const std::string &side)
{
    const std::string id = normStitchDevId(dev_id);
    const std::string sd = normStitchSide(trim(side));
    if (sd.empty() || ip.empty() || port <= 0 || port > 65535) return;
    const std::vector<StitchSideRow> rows = loadStitchSides();
    /* If this device id already has a row, touch only that row (a different
     * address-only row at the same address belongs to another, legacy peer).
     * Otherwise an address-only row at this address is adopted into the id. */
    bool exact_id = false;
    if (!id.empty()) {
        for (const auto &r : rows)
            if (r.dev_id == id) {
                exact_id = true;
                break;
            }
    }
    std::vector<StitchSideRow> next;
    next.reserve(rows.size() + 1);
    StitchSideRow fresh;
    bool matched = false;
    for (const auto &r : rows) {
        const bool m =
            id.empty()
                ? (r.dev_id.empty() && r.ip == ip && r.port == port)
                : (exact_id
                       ? (r.dev_id == id)
                       : (r.dev_id.empty() && r.ip == ip && r.port == port));
        if (!m) {
            next.push_back(r);
            continue;
        }
        if (!matched) {
            fresh = r;
            matched = true;
        }
    }
    if (!matched) fresh = StitchSideRow{};
    if (!id.empty()) fresh.dev_id = id;
    fresh.ip = ip;
    fresh.port = port;
    fresh.side = sd;
    next.insert(next.begin(), fresh);
    if (next.size() > STITCH_SIDE_CAP) next.resize(STITCH_SIDE_CAP);
    if (!writeStitchSides(next))
        fprintf(stderr, "Warning: failed to save stitch_side.ini\n");
}
