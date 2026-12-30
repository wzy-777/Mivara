/**
 * UPDATE.CPP – in-app update check + one-click updater (GUI app only)
 *
 * Design notes (see AGENTS.md / docs/agents/architecture.md / installer.md):
 *  - The authoritative check is a signed latest.json (+ .minisig) fetched from
 *    the public distribution repository wzy-777/Mivara-Releases on GitHub:
 *    https://github.com/wzy-777/Mivara-Releases/releases/latest/download/latest.json
 *    plus the same signed bytes mirrored by the Gitee distribution repository
 *    (Zhiyuan_WZY/Mivara-Releases, raw/master/latest.json) and the official
 *    site (https://mivara.link/downloads/latest.json). The Ed25519 key is
 *    pinned in update_pubkey.h and never fetched. The signed manifest names
 *    this platform's URL(s), SHA-256 and size; nothing is guessed from the tag.
 *  - Signature, schema, key-id, URL-policy or version-rollback failures are
 *    fail-closed. The legacy releases/latest 302 + SHA256SUMS*.txt path is
 *    kept only for clients that predate the manifest and as a diagnostic; a
 *    manifest-capable build never uses it to authorize an in-app install.
 *  - All sources are compile-time constants; a manifest and its signature must
 *    come from the same source. Two valid manifests for the same version must
 *    agree on this platform's SHA-256/size, otherwise manifest_conflict (their
 *    signed URL lists may differ per mirror). api.github.com is deliberately
 *    NOT used (60/h unauthenticated).
 *  - When every signed asset URL fails, the downloader falls back to the Gitee
 *    release attachments listed in gitee-assets-<tag>.txt at the Gitee
 *    distribution repository root (unsigned locator; the SHA-256/size from
 *    the signed manifest are still enforced).
 *  - Windows and Linux download the package themselves; macOS (and POSIX
 *    builds on architectures without release artifacts) only checks and hands
 *    the release page to the desktop browser.
 *  - Windows uses WinHTTP (with its automatic/system proxy). POSIX uses
 *    libcurl in-process (no popen/PATH dependency); the proxy is the
 *    config.ini `update_proxy` value when set, otherwise https_proxy /
 *    HTTPS_PROXY / all_proxy / ALL_PROXY / http_proxy, with no_proxy honored.
 *    TLS verification is never disabled, redirects are HTTPS-only and must
 *    stay on the GitHub/Gitee/site allow-list, and curl's error buffer is
 *    copied into UpdateInfo::error_log for app.log.
 *  - The verified raw manifest + signature are cached in the updater's private
 *    directory and re-verified on load. A failed refresh with a cached newer
 *    release returns Available+stale with the signed asset metadata, so it
 *    stays downloadable; a tag-only cache is display-only. The app persists
 *    last_seen_update_version for anti-rollback.
 *  - Windows installer DACL/path checks are unchanged: the installer is
 *    written into %ProgramData%\Mivara\Updates with a protected DACL, reparse
 *    points are rejected, and the hash is re-verified before ShellExecute.
 *    Linux stages in a private $XDG_CACHE_HOME/mivara/updates and re-checks
 *    the hash in the detached helper. Only a User-Agent is sent; nothing is
 *    uploaded.
 *
 * Local diagnostics (never built by the makefile, cf. ports.cpp -DPORTS_MAIN):
 *   gcc -O2 -Isrc/update -c src/update/tweetnacl.c -o bin/tweetnacl.o
 *   g++ -std=c++17 -DWIN32_LEAN_AND_MEAN -DUPDATE_TEST_MAIN -Isrc -Isrc/core -Isrc/update \
 *       src/update/update.cpp src/core/auth.cpp src/update/update_manifest.cpp \
 *       src/update/update_signature.cpp src/update/tweetnacl_random.cpp \
 *       bin/tweetnacl.o -o bin/upd_test.exe \
 *       -lwinhttp -lshell32 -lbcrypt -ladvapi32 -lpthread
 *   g++ -std=c++17 -DUPDATE_TEST_MAIN -Isrc -Isrc/core -Isrc/update \
 *       src/update/update.cpp src/core/auth.cpp src/update/update_manifest.cpp \
 *       src/update/update_signature.cpp src/update/tweetnacl_random.cpp \
 *       bin/tweetnacl.o -o bin/upd_test \
 *       -lcurl -lpthread
 *   bin/upd_test.exe unit | check [proxy] | stale <cached> [proxy] |
 *                   manifest <json> <sig> | cache <json> <sig> | site |
 *                   download <tag> [asset] | hash <file>
 *   (`site` probes the Windows fallback manifest endpoint only; POSIX reads
 *   https_proxy/http_proxy from the environment unless a config-style proxy
 *   argument is given, e.g. "direct" or http://127.0.0.1:7890. `stale` seeds
 *   the cached release and expects the refresh to fail, exercising the
 *   Available+stale path. `manifest` verifies a local latest.json/.minisig
 *   pair with the pinned key and prints the selected platform asset.)
 */
#include "update.h"
#include "update_manifest.h"
#include "update_signature.h"
#include "auth.h"      /* incremental SHA-256 (POSIX downloads + hash CLI) */
#include "version.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0601
#  endif
#  include <windows.h>
#  include <aclapi.h>
#  include <bcrypt.h>
#  include <sddl.h>
#  include <shellapi.h>
#  include <shlobj.h>
#  include <winhttp.h>
#else
#  include <curl/curl.h>
#  include <cerrno>
#  include <climits>
#  include <dirent.h>
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

/* The Linux in-app updater is built only for the architectures the release
 * pipeline publishes. Other POSIX builds (macOS, exotic arches) keep the
 * check + browser hand-off path. */
#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#  define MIVARA_LINUX_UPDATER 1
#endif

#ifdef MIVARA_LINUX_UPDATER
extern char **environ;   /* envp built before fork so the helper gets a fixed PATH */
#endif

namespace {

/* ── fixed endpoints ─────────────────────────────────────────────────────── */
/* Public distribution repositories (source repository may be private). */
#define MIVARA_GITHUB_RELEASE_REPO "wzy-777/Mivara-Releases"
#define MIVARA_GITEE_OWNER "Zhiyuan_WZY"
#define MIVARA_GITEE_REPO "Mivara-Releases"
#define MIVARA_GITEE_RAW_BRANCH "master"
const char *const kLatestUrl   = "https://github.com/" MIVARA_GITHUB_RELEASE_REPO "/releases/latest";
const char *const kTagPrefix   = "https://github.com/" MIVARA_GITHUB_RELEASE_REPO "/releases/tag/";
const char *const kPathPrefix  = "/" MIVARA_GITHUB_RELEASE_REPO "/releases/download/";
const char *const kAssetName   = "Mivara-Setup.exe";      /* fixed-name asset */
const char *const kSumsName    = "SHA256SUMS.txt";
const long long   kMaxAsset    = 512LL * 1024 * 1024;     /* sanity cap */
const long long   kMaxSums     = 64LL * 1024;

/* Official site. Its sync script mirrors the installer, SHA256SUMS.txt,
 * latest.txt (legacy Windows fallback) and, from phase 2 on, the signed
 * latest.json + latest.json.minisig under /downloads/. */
#ifndef MIVARA_SITE_HOST
#  define MIVARA_SITE_HOST "mivara.link"
#endif
const char *const kSiteHost     = MIVARA_SITE_HOST;
#ifdef _WIN32
const wchar_t *const kSiteHostW = L"" MIVARA_SITE_HOST;
#endif
const char *const kSiteManifest = "/downloads/latest.txt";
const char *const kSiteAsset    = "/downloads/Mivara-Setup.exe";
const char *const kSiteSums     = "/downloads/SHA256SUMS.txt";

/* Signed update manifest. GitHub's releases/latest/download/<asset> resolves
 * the latest release asset; the Gitee distribution repository keeps the same
 * signed bytes at its root (raw/master, 302 to raw.giteeusercontent.com) and
 * the site mirrors them under /downloads/. A Gitee attachment locator map
 * (unsigned; only select URLs, hash/size still come from the signed manifest)
 * is written per release to the Gitee repository root. */
const char *const kManifestName        = "latest.json";
const char *const kManifestSigName     = "latest.json.minisig";
const char *const kManifestGithubPath  = "/" MIVARA_GITHUB_RELEASE_REPO "/releases/latest/download/latest.json";
const char *const kManifestGithubSigPath = "/" MIVARA_GITHUB_RELEASE_REPO "/releases/latest/download/latest.json.minisig";
const char *const kManifestGiteePath   = "/" MIVARA_GITEE_OWNER "/" MIVARA_GITEE_REPO "/raw/" MIVARA_GITEE_RAW_BRANCH "/latest.json";
const char *const kManifestGiteeSigPath = "/" MIVARA_GITEE_OWNER "/" MIVARA_GITEE_REPO "/raw/" MIVARA_GITEE_RAW_BRANCH "/latest.json.minisig";
const char *const kManifestSitePath    = "/downloads/latest.json";
const char *const kManifestSiteSigPath = "/downloads/latest.json.minisig";
const char *const kManifestGithubUrl   = "https://github.com/" MIVARA_GITHUB_RELEASE_REPO "/releases/latest/download/latest.json";
const char *const kManifestGithubSigUrl = "https://github.com/" MIVARA_GITHUB_RELEASE_REPO "/releases/latest/download/latest.json.minisig";
const char *const kManifestGiteeUrl    = "https://gitee.com" "/" MIVARA_GITEE_OWNER "/" MIVARA_GITEE_REPO "/raw/" MIVARA_GITEE_RAW_BRANCH "/latest.json";
const char *const kManifestGiteeSigUrl = "https://gitee.com" "/" MIVARA_GITEE_OWNER "/" MIVARA_GITEE_REPO "/raw/" MIVARA_GITEE_RAW_BRANCH "/latest.json.minisig";
const char *const kManifestSiteUrl     = "https://mivara.link/downloads/latest.json";
const char *const kManifestSiteSigUrl  = "https://mivara.link/downloads/latest.json.minisig";
const long long   kMaxManifest         = 64LL * 1024;
const long long   kMaxSignature        = 4LL * 1024;
const long long   kMaxGiteeMap         = 16LL * 1024;
#ifdef _WIN32
/* GitHub is considered "too slow" (and the site is preferred) past these. */
const long long   kSlowCheckMs  = 8000;
const long long   kSlowAssetMs  = 10000;   /* transfer window ...            */
const long long   kSlowAssetMin = 100LL * 1024; /* ... under 100 KiB = stalled */
#endif

#ifdef MIVARA_LINUX_UPDATER
const char *const kLinuxSumsName = "SHA256SUMS-linux.txt";
#  if defined(__x86_64__)
const char *const kLinuxArch = "x86_64";
const char *const kDebArch   = "amd64";
#  else
const char *const kLinuxArch = "aarch64";
const char *const kDebArch   = "arm64";
#  endif
#endif

/* ── worker state (single worker thread; UI polls) ───────────────────────── */
std::mutex        s_mtx;              /* guards s_info/s_source/s_proxy/s_cachedTag */
UpdateInfo        s_info;
std::string       s_source = "github"; /* source of the current operation */
std::string       s_proxy;             /* POSIX updater proxy ("" = env) */
std::string       s_cachedTag;         /* last successfully checked release */
std::string       s_seenVersion;       /* anti-rollback high-water (bare) */
/* Asset metadata is carried from the manifest check into the download
 * worker so a cancelled/failed download can be retried without losing the
 * signed URLs/hash. Guarded by s_mtx. */
std::vector<std::string> s_dl_urls;
std::string       s_dl_sha;
long long         s_dl_size = 0;
bool              s_dl_from_manifest = false;
bool              s_dl_installable = false;
bool              s_dl_required = false;
std::string       s_dl_notes;
std::string       s_dl_seen;

/* Raw diagnostic of the last POSIX request. Only the worker thread touches
 * it; finishState() copies it into UpdateInfo::error_log for the UI/log. */
thread_local std::string t_httpLog;
std::atomic<bool> s_running{false};
std::atomic<bool> s_done{false};
std::atomic<bool> s_abort{false};
std::atomic<int>  s_percent{-1};
std::atomic<bool> s_launched{false};   /* the installer was handed over already */
std::mutex        s_reqMtx;            /* guards s_activeReq */
#ifdef _WIN32
HINTERNET         s_activeReq = nullptr;   /* request currently in flight */
#endif

/* Owns the worker thread. Declared after the state it touches so that it is
 * destroyed first: a joinable std::thread at static-destruction time would
 * call std::terminate, and this must hold for every possible exit path - not
 * only the one that remembers to call updateJoin(). */
struct Worker {
    std::thread th;
    ~Worker()
    {
        s_abort = true;
        if (th.joinable()) th.join();
    }
};
Worker s_worker;

/* ── small string helpers ────────────────────────────────────────────────── */
std::string lower(const std::string &s)
{
    std::string o = s;
    for (char &c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

std::string stripV(const std::string &tag)
{
    return (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) ? tag.substr(1) : tag;
}

bool isHex64(const std::string &s)
{
    if (s.size() != 64) return false;
    for (char c : s)
        if (!std::isxdigit((unsigned char)c)) return false;
    return true;
}

/* Strict numeric version: 2..4 dot-separated components of 1..4 digits each
 * without leading zeros; an optional -pre/+build suffix is accepted but
 * ignored for the comparison. Tolerance is deliberate: a maintainer typo in a
 * tag must not blind every client (a rejected tag = "no update" forever). */
bool parseVersion(const std::string &s, int parts[4], int &n)
{
    n = 0;
    size_t i = 0;
    for (;;) {
        if (n >= 4) return false;
        size_t start = i;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
        size_t len = i - start;
        if (len == 0 || len > 4) return false;
        if (len > 1 && s[start] == '0') return false;
        int v = 0;
        for (size_t k = start; k < i; k++) v = v * 10 + (s[k] - '0');
        parts[n++] = v;
        if (i < s.size() && s[i] == '.') { i++; continue; }
        break;
    }
    if (n < 2) return false;
    if (i == s.size()) return true;
    if (s[i] != '-' && s[i] != '+') return false;
    if (i + 1 >= s.size()) return false;
    for (size_t k = i + 1; k < s.size(); k++) {
        char c = s[k];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_'))
            return false;
    }
    return true;
}

int cmpVersion(const std::string &a, const std::string &b)
{
    int pa[4] = {0, 0, 0, 0}, pb[4] = {0, 0, 0, 0}, na = 0, nb = 0;
    if (!parseVersion(a, pa, na) || !parseVersion(b, pb, nb)) return 0;
    int n = na > nb ? na : nb;
    for (int i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
    }
    return 0;
}

/* A tag is only ever used to build a URL / file name after passing this. */
bool validTagChars(const std::string &tag)
{
    if (tag.size() < 3 || tag.size() > 40) return false;
    for (char c : tag) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_'))
            return false;
    }
    return true;
}

/* Log URL without its query: release-asset redirects carry short-lived
 * signed parameters, and app.log should not accumulate them. */
std::string logUrl(const std::string &u)
{
    const size_t q = u.find('?');
    return (q == std::string::npos) ? u : u.substr(0, q) + "?...";
}

#ifdef _WIN32
/* Combined allow-list for manifest-driven URLs (GitHub + Gitee + site).
 * The individual predicates live in update_manifest.cpp so the parser and
 * the transport cannot disagree. */
bool updateHostAllowed(const std::string &h)
{
    return updateGithubHostAllowed(h) || updateGiteeHostAllowed(h) ||
           updateSiteHostAllowed(h);
}
bool hostAllowed(const std::string &h) { return updateGithubHostAllowed(h); }
bool siteHostAllowed(const std::string &h) { return updateSiteHostAllowed(h); }

/* Split a validated https URL into host + request path (query kept, fragment
 * dropped) and the explicit port when one is present (updateUrlAllowed has
 * already accepted ports 1..65535). Used by the WinHTTP manifest-asset
 * download; WinHttpConnect must receive the same port libcurl would use. */
bool splitHttpsUrl(const std::string &url, std::string &host, std::string &path,
                   INTERNET_PORT &port)
{
    if (!updateUrlAllowed(url, &host)) return false;
    port = INTERNET_DEFAULT_HTTPS_PORT;
    const size_t auth_start = 8;   /* after "https://" */
    size_t auth_end = auth_start;
    while (auth_end < url.size() && url[auth_end] != '/' &&
           url[auth_end] != '?' && url[auth_end] != '#')
        auth_end++;
    const size_t colon =
        auth_end > auth_start ? url.rfind(':', auth_end - 1) : std::string::npos;
    if (colon != std::string::npos && colon >= auth_start) {
        const std::string ps = url.substr(colon + 1, auth_end - colon - 1);
        if (ps.empty() || ps.size() > 5 ||
            ps.find_first_not_of("0123456789") != std::string::npos)
            return false;
        const long p = std::strtol(ps.c_str(), nullptr, 10);
        if (p < 1 || p > 65535) return false;
        port = (INTERNET_PORT)p;
    }
    const size_t slash = url.find('/', 8);
    path = slash == std::string::npos ? std::string("/") : url.substr(slash);
    const size_t frag = path.find('#');
    if (frag != std::string::npos) path.resize(frag);
    return true;
}
#endif

/* Update the failure text of the current state without publishing a
 * completion (used for launch failures, where no operation finished). */
#if defined(_WIN32) || defined(MIVARA_LINUX_UPDATER)
void setDetail(const std::string &detail)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    s_info.detail = detail;
}
#endif

/* Closing a request handle is the documented way to cancel an in-flight
 * synchronous WinHTTP call. Without it 取消下载/退出 would have to wait out the
 * receive timeout (the read loop only checks s_abort between receives).
 * Ownership handshake: whoever clears s_activeReq closes the handle exactly
 * once - the canceller here, or the request's own destructor. */
void cancelActiveRequest()
{
#ifdef _WIN32
    HINTERNET r = nullptr;
    {
        std::lock_guard<std::mutex> lk(s_reqMtx);
        r = s_activeReq;
        s_activeReq = nullptr;
    }
    if (r) WinHttpCloseHandle(r);
#endif
}

void finishState(UpdateState st, const std::string &detail, bool isDl,
                 const std::string &tag, const std::string &path = "",
                 const std::string &sha = "", bool stale = false,
                 const UpdateInfo *extra = nullptr)
{
    UpdateInfo out;
    out.state = st;
    out.is_download = isDl;
    out.stale = stale;
    out.remote_tag = tag;
    out.version = stripV(tag);
    out.install_path = path;
    out.sha256 = sha;
    out.detail = detail;
    out.error_log = t_httpLog;
    if (extra) {
        out.from_manifest = extra->from_manifest;
        out.installable = extra->installable;
        out.required = extra->required;
        out.asset_urls = extra->asset_urls;
        out.asset_sha256 = extra->asset_sha256;
        out.asset_size = extra->asset_size;
        out.notes = extra->notes;
        out.manifest_seen = extra->manifest_seen;
    }
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        out.source = s_source;
        /* A download completion keeps the signed asset metadata captured by
         * startWorker, so 取消/失败 can retry without a new check. */
        if (isDl) {
            out.from_manifest = s_dl_from_manifest;
            out.installable = s_dl_installable;
            out.required = s_dl_required;
            out.asset_urls = s_dl_urls;
            out.asset_sha256 = s_dl_sha;
            out.asset_size = s_dl_size;
            out.notes = s_dl_notes;
            out.manifest_seen = s_dl_seen;
        }
        s_info = out;
    }
    s_percent = -1;
    s_running = false;
    s_done = true;
}

/* Which origin the current operation is using ("github" / "gitee" / "site" /
 * "cache"). Set by the check before it finishes and handed back to the download
 * worker. */
void setSource(const std::string &src)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    s_source = src;
}
#ifdef _WIN32
std::string currentSource()   /* the Windows download worker picks a source */
{
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_source;
}
#endif

std::string cachedTag()
{
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_cachedTag;
}
void setCachedTag(const std::string &tag)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    s_cachedTag = validTagChars(tag) ? tag : std::string();
}

std::string seenVersion()
{
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_seenVersion;
}
void setSeenVersionIfHigher(const std::string &version)
{
    if (version.empty()) return;
    std::lock_guard<std::mutex> lk(s_mtx);
    if (s_seenVersion.empty() ||
        updateVersionGreater(version, s_seenVersion))
        s_seenVersion = stripV(version);
}

#ifdef _WIN32

/* ── Win32 string helpers (paths are UTF-8 in our API, wide in Win32) ────── */
std::wstring u82w(const std::string &s)
{
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

std::string w2u8(const std::wstring &w)
{
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

/* RAII WinHTTP handle chain */
struct HttpChain {
    HINTERNET session = nullptr, conn = nullptr, req = nullptr;
    ~HttpChain()
    {
        if (req) {
            bool mine = false;
            {
                std::lock_guard<std::mutex> lk(s_reqMtx);
                if (s_activeReq == req) { s_activeReq = nullptr; mine = true; }
            }
            if (mine) WinHttpCloseHandle(req);  /* else the canceller closed it */
        }
        if (conn) WinHttpCloseHandle(conn);
        if (session) WinHttpCloseHandle(session);
    }
};

const char *mapNetError(unsigned long e)
{
    switch (e) {
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:      return "net_dns";
    case ERROR_WINHTTP_CANNOT_CONNECT:         return "net_connect";
    case ERROR_WINHTTP_CONNECTION_ERROR:       return "net_connect";
    case ERROR_WINHTTP_TIMEOUT:                return "net_timeout";
    case ERROR_WINHTTP_SECURE_FAILURE:         return "net_tls";
    case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:return "net_tls";
    default:                                   return "net_other";
    }
}

const char *abortOr(const char *e) { return s_abort ? "aborted" : e; }

/* Open + send one GET to https://<host><path>. Redirect handling is explicit:
 * the check needs the raw 302, the downloads follow but must land on an
 * allowed host over HTTPS (verified from the final URL before any body byte is
 * read). Certificate verification is never disabled (no SECURITY_FLAG_IGNORE_*,
 * no cert callback) and no protocol mask is pinned - see the note in the body
 * explaining why schannel's own policy is left authoritative.
 * 'recvMs' is per blocking receive: it must be generous for the multi-MB asset
 * (each 64 KiB chunk gets its own budget) and short for the tiny responses. */
bool httpOpen(HttpChain &h, const std::wstring &host, const std::string &path,
              bool follow, int recvMs, const char **err,
              INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT)
{
    std::string ua = std::string("Mivara-UpdateCheck/") + MIVARA_VERSION;
    std::wstring wua = u82w(ua);
    h.session = WinHttpOpen(wua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h.session)
        h.session = WinHttpOpen(wua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h.session) { *err = "winhttp_init"; return false; }

    /* resolve / connect / send(TLS handshake happens here) / receive.
     * Measured github.com first-contact on this machine: ~1.5 s, so the old
     * 800 ms send budget produced spurious «请求超时» on flaky links.
     *
     * Deliberately NOT calling WinHttpSetOption(WINHTTP_OPTION_SECURE_PROTOCOLS):
     * pinning the mask to TLS1.2|TLS1.3 was measured to make ~1 in 4 requests
     * stall for the full 4 s connect+send budget (ERROR_WINHTTP_TIMEOUT) on
     * this machine, and it never added a guarantee - its return value is
     * ignored and schannel's own protocol policy is authoritative anyway
     * (GitHub additionally requires TLS >= 1.2 server-side). Verification is
     * never disabled: no SECURITY_FLAG_IGNORE_*, no certificate callback. */
    WinHttpSetTimeouts(h.session, 2000, 2000, 2000, recvMs);
    h.conn = WinHttpConnect(h.session, host.c_str(), port, 0);
    if (!h.conn) { *err = mapNetError(GetLastError()); return false; }

    std::wstring wpath = u82w(path);
    h.req = WinHttpOpenRequest(h.conn, L"GET", wpath.c_str(), nullptr, WINHTTP_NO_REFERER,
                               WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!h.req) { *err = "winhttp_init"; return false; }
    {
        /* Register immediately: from here on every early return is closed by
         * the HttpChain destructor (or by a canceller), never leaked. */
        std::lock_guard<std::mutex> lk(s_reqMtx);
        s_activeReq = h.req;
    }

    DWORD df = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    WinHttpSetOption(h.req, WINHTTP_OPTION_DISABLE_FEATURE, &df, sizeof(df));

    DWORD rp = follow ? WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP
                      : WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(h.req, WINHTTP_OPTION_REDIRECT_POLICY, &rp, sizeof(rp))) {
        *err = "winhttp_init";   /* fail closed: the redirect guarantee depends on it */
        return false;
    }
    if (s_abort) { *err = "aborted"; return false; }
    if (!WinHttpSendRequest(h.req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
        *err = abortOr(mapNetError(GetLastError()));
        return false;
    }
    if (!WinHttpReceiveResponse(h.req, nullptr)) {
        *err = abortOr(mapNetError(GetLastError()));
        return false;
    }
    return true;
}

/* Every non-fallback request goes to GitHub. */
bool httpOpen(HttpChain &h, const std::string &path, bool follow, int recvMs,
              const char **err)
{
    return httpOpen(h, L"github.com", path, follow, recvMs, err);
}

bool httpFinalUrlOk(HttpChain &h, bool (*hostOk)(const std::string &),
                    const char **err)
{
    wchar_t url[2048] = {0};
    DWORD len = sizeof(url);
    if (!WinHttpQueryOption(h.req, WINHTTP_OPTION_URL, url, &len) || !url[0]) {
        *err = "bad_response";
        return false;
    }
    std::string a = w2u8(url);
    if (a.compare(0, 8, "https://") != 0) { *err = "bad_response"; return false; }
    /* Take the whole authority first, then split it. Stopping the host scan at
     * the port colon would read "https://github.com:443@evil.com/x" as
     * github.com while the bytes actually come from evil.com — the authority is
     * everything up to the first '/', and userinfo is never something GitHub
     * emits, so anything containing '@' is rejected outright. */
    const char *auth = a.c_str() + 8;
    size_t al = 0;
    while (auth[al] && auth[al] != '/' && auth[al] != '?' &&
           auth[al] != '#' && al < 255) al++;
    const std::string authority(auth, al);
    if (authority.find('@') != std::string::npos) { *err = "bad_response"; return false; }
    const size_t colon = authority.rfind(':');
    std::string host = authority;
    if (colon != std::string::npos) {
        host = authority.substr(0, colon);
        const std::string ps = authority.substr(colon + 1);
        if (ps.empty() || ps.size() > 5 ||
            ps.find_first_not_of("0123456789") != std::string::npos) {
            *err = "bad_response";
            return false;
        }
        const long p = std::strtol(ps.c_str(), nullptr, 10);
        if (p < 1 || p > 65535) { *err = "bad_response"; return false; }
    }
    if (!hostOk(host)) { *err = "bad_response"; return false; }
    return true;
}

bool httpStatusOk(HttpChain &h, long long &contentLen, const char **err)
{
    DWORD status = 0, len = sizeof(status);
    if (!WinHttpQueryHeaders(h.req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX)) {
        *err = "bad_response";
        return false;
    }
    if (status == 404) { *err = "not_found"; return false; }
    if (status != 200) { *err = "bad_response"; return false; }
    DWORD cl = 0;
    len = sizeof(cl);
    if (WinHttpQueryHeaders(h.req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &cl, &len, WINHTTP_NO_HEADER_INDEX))
        contentLen = (long long)cl;
    else
        contentLen = -1;
    return true;
}

/* ── SHA-256 (CNG) ───────────────────────────────────────────────────────── */
struct Sha256 {
    BCRYPT_ALG_HANDLE  alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> obj;
    bool ok = false;

    bool init()
    {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
            return false;
        DWORD cb = 0, cbObj = 0;
        if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&cbObj,
                                              sizeof(cbObj), &cb, 0)))
            return false;
        obj.resize(cbObj);
        if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, obj.data(), cbObj, nullptr, 0, 0)))
            return false;
        ok = true;
        return true;
    }
    void update(const void *d, size_t n)
    {
        if (ok && n) BCryptHashData(hash, (PUCHAR)d, (ULONG)n, 0);
    }
    bool finish(std::string &hex)
    {
        if (!ok) return false;
        unsigned char out[32];
        if (!BCRYPT_SUCCESS(BCryptFinishHash(hash, out, sizeof(out), 0))) return false;
        static const char *hx = "0123456789abcdef";
        hex.clear();
        for (int i = 0; i < 32; i++) { hex += hx[out[i] >> 4]; hex += hx[out[i] & 15]; }
        return true;
    }
    ~Sha256()
    {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
};

/* ── body streaming ──────────────────────────────────────────────────────── */
/* 'slowMs'/'slowMin': while streaming an asset, a transfer that moves fewer
 * than 'slowMin' bytes in 'slowMs' is declared stalled ("net_slow") so the
 * worker can fall back to the official site instead of hanging on a throttled
 * GitHub connection. Small responses pass 0 and keep no watchdog. */
bool httpReadBody(HttpChain &h, HANDLE file, std::string *body, long long maxBody,
                  bool hash, std::string &shaHex, long long &got, long long total,
                  const char **err, long long slowMs = 0, long long slowMin = 0)
{
    using Clock = std::chrono::steady_clock;
    const Clock::time_point started = Clock::now();
    Sha256 sha;
    if (hash && !sha.init()) { *err = "internal"; return false; }
    std::vector<unsigned char> buf(64 * 1024);
    for (;;) {
        if (s_abort) { *err = "aborted"; return false; }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(h.req, &avail)) { *err = abortOr(mapNetError(GetLastError())); return false; }
        if (avail == 0) break;
        DWORD want = avail > buf.size() ? (DWORD)buf.size() : avail;
        DWORD read = 0;
        if (!WinHttpReadData(h.req, buf.data(), want, &read)) { *err = abortOr(mapNetError(GetLastError())); return false; }
        if (read == 0) break;
        if (got + (long long)read > kMaxAsset) { *err = "too_big"; return false; }
        if (body && maxBody > 0 && got + (long long)read > maxBody) { *err = "too_big"; return false; }
        if (file) {
            DWORD written = 0;
            if (!WriteFile(file, buf.data(), read, &written, nullptr) || written != read) {
                *err = "file_io";
                return false;
            }
        }
        if (body) body->append((const char *)buf.data(), read);
        if (hash) sha.update(buf.data(), read);
        got += read;
        if (slowMs > 0 && slowMin > 0 && got < slowMin) {
            const long long elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - started).count();
            if (elapsed > slowMs) { *err = "net_slow"; return false; }
        }
        if (total > 0) s_percent = (int)(got * 100 / total);
    }
    if (hash && !sha.finish(shaHex)) { *err = "internal"; return false; }
    return true;
}

/* Small in-memory GET (SHA256SUMS.txt / the site manifest). */
bool fetchSmallFrom(const std::wstring &host, bool (*hostOk)(const std::string &),
                    const std::string &path, std::string &body, const char **err)
{
    HttpChain h;
    if (!httpOpen(h, host, path, true, 2000, err)) return false;
    if (!httpFinalUrlOk(h, hostOk, err)) return false;
    long long clen = -1;
    if (!httpStatusOk(h, clen, err)) return false;
    if (clen > kMaxSums) { *err = "too_big"; return false; }
    long long got = 0;
    std::string dummy;
    return httpReadBody(h, nullptr, &body, kMaxSums, false, dummy, got, clen, err);
}

bool fetchSmall(const std::string &path, std::string &body, const char **err)
{
    return fetchSmallFrom(L"github.com", hostAllowed, path, body, err);
}

/* Download an installer to `file` (already opened for writing); hash while
 * streaming and require an exact Content-Length match. Both sources use the
 * same stall watchdog. */
bool fetchAssetFrom(const std::wstring &host, bool (*hostOk)(const std::string &),
                    const std::string &path, HANDLE file, std::string &shaHex,
                    long long &got, const char **err,
                    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT)
{
    HttpChain h;
    /* 5 s per 64 KiB chunk: a stalled or slower-than-12 KiB/s link fails with a
       clear message instead of hanging the UI, but ordinary throttled links
       still complete (the check's 2 s budget would abort them). The watchdog
       additionally aborts a transfer that has moved less than kSlowAssetMin
       after kSlowAssetMs, so the worker can switch sources. */
    if (!httpOpen(h, host, path, true, 5000, err, port)) return false;
    if (!httpFinalUrlOk(h, hostOk, err)) return false;
    long long clen = -1;
    if (!httpStatusOk(h, clen, err)) return false;
    if (clen <= 0 || clen > kMaxAsset) { *err = "bad_response"; return false; }
    s_percent = 0;
    if (!httpReadBody(h, file, nullptr, 0, true, shaHex, got, clen, err,
                      kSlowAssetMs, kSlowAssetMin))
        return false;
    if (got != clen) { *err = "size_mismatch"; return false; }
    return true;
}

/* The official-site tiny GETs (manifest, sums). */
bool fetchSiteSmall(const std::string &path, std::string &body, const char **err)
{
    return fetchSmallFrom(kSiteHostW, siteHostAllowed, path, body, err);
}

/* ── protected download directory ────────────────────────────────────────── */
std::string updatesDirUtf8()
{
    wchar_t base[MAX_PATH] = {0};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, base)) || !base[0])
        return std::string();
    return w2u8(std::wstring(base) + L"\\Mivara\\Updates");
}

/* Applies O:BA plus a protected DACL to a file or directory: SYSTEM and
 * Administrators full, Users read/execute. Owner and DACL are read back after
 * every change. New installers are created inside the protected directory and
 * secured individually, so a medium-integrity process cannot pre-plant one or
 * replace it between verification and launch. */
bool lockDownPath(const std::wstring &path)
{
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:BAD:P(A;OICI;GA;;;SY)(A;OICI;GA;;;BA)(A;OICI;GRGX;;;BU)",
            SDDL_REVISION_1, &sd, nullptr))
        return false;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    BOOL present = FALSE, deflt = FALSE;
    if (!GetSecurityDescriptorOwner(sd, &owner, &deflt) ||
        !GetSecurityDescriptorDacl(sd, &present, &dacl, &deflt) || !present) {
        LocalFree(sd);
        return false;
    }
    std::wstring buf = path;   /* SetNamedSecurityInfo may write to the buffer */
    DWORD rc = SetNamedSecurityInfoW(&buf[0], SE_FILE_OBJECT,
                                     OWNER_SECURITY_INFORMATION |
                                         DACL_SECURITY_INFORMATION |
                                         PROTECTED_DACL_SECURITY_INFORMATION,
                                     owner, nullptr, dacl, nullptr);
    LocalFree(sd);
    if (rc != ERROR_SUCCESS) return false;

    /* Trust nothing: read it back. Without elevation the API can succeed while
     * silently leaving the owner unchanged (measured), and an owner keeps
     * implicit WRITE_DAC - so a directory we did not really take over must not
     * be used to stage a binary we are going to execute.
     *
     * DACL_SECURITY_INFORMATION is required here, not just OWNER: the returned
     * descriptor contains only the parts that were asked for, so an OWNER-only
     * read-back yields a control word with neither SE_DACL_PRESENT nor
     * SE_DACL_PROTECTED set. Testing the protected bit against it is false even
     * when the DACL really is protected - measured on Windows 11 26300 against
     * a directory whose DACL was just written protected: OWNER-only reports
     * ctrl=0x8000 (DACL_PRESENT=0), OWNER|DACL reports ctrl=0x9404
     * (DACL_PRESENT=1, DACL_PROTECTED=1). Without this the whole in-app
     * download path fails at its first step with "file_io". */
    PSID want = nullptr;
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    if (!AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                  DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &want))
        return false;
    PSID actualOwner = nullptr;
    PSECURITY_DESCRIPTOR got = nullptr;
    std::wstring buf2 = path;
    bool ok = false;
    if (GetNamedSecurityInfoW(&buf2[0], SE_FILE_OBJECT,
                              OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                              &actualOwner, nullptr, nullptr, nullptr,
                              &got) == ERROR_SUCCESS &&
        actualOwner) {
        SECURITY_DESCRIPTOR_CONTROL ctrl = 0;
        DWORD rev = 0;
        ok = EqualSid(actualOwner, want) != 0 &&
             GetSecurityDescriptorControl(got, &ctrl, &rev) != 0 &&
             (ctrl & SE_DACL_PROTECTED) != 0;
    }
    if (got) LocalFree(got);
    FreeSid(want);
    return ok;
}

/* Creates %ProgramData%\Mivara\Updates and locks both levels down. Locking only
 * ...\Updates would leave the parent under the control of whoever created it
 * first, and a standard user can create folders under ProgramData. */
bool ensureUpdatesDir(std::wstring &dirOut, const char **err)
{
    wchar_t base[MAX_PATH] = {0};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, base)) || !base[0]) {
        *err = "file_io";
        return false;
    }
    const std::wstring parent = std::wstring(base) + L"\\Mivara";
    const std::wstring dir = parent + L"\\Updates";
    for (const std::wstring &p : {parent, dir}) {
        if (!CreateDirectoryW(p.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            *err = "file_io";
            return false;
        }
        DWORD attr = GetFileAttributesW(p.c_str());
        if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY) ||
            (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
            *err = "file_io";
            return false;
        }
        /* Fail closed: without a locked-down directory we do not stage a
         * binary we are going to execute. */
        if (!lockDownPath(p)) {
            *err = "file_io";
            return false;
        }
    }
    dirOut = dir;
    return true;
}

/* ── transports ──────────────────────────────────────────────────────────── */
bool checkLatest(std::string &tag_out, const char **err)
{
    HttpChain h;
    if (!httpOpen(h, "/" MIVARA_GITHUB_RELEASE_REPO "/releases/latest", false, 2000, err))
        return false;

    DWORD status = 0, len = sizeof(status);
    if (!WinHttpQueryHeaders(h.req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX)) {
        *err = "bad_response";
        return false;
    }
    if (status != 301 && status != 302 && status != 303) { *err = "bad_response"; return false; }

    wchar_t loc[1024] = {0};
    len = sizeof(loc);
    if (!WinHttpQueryHeaders(h.req, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                             loc, &len, WINHTTP_NO_HEADER_INDEX) || !loc[0]) {
        *err = "bad_response";
        return false;
    }
    std::string a = w2u8(loc);
    if (a.compare(0, strlen(kTagPrefix), kTagPrefix) != 0) { *err = "bad_response"; return false; }
    if (!updateParseReleaseLocation(a, tag_out)) { *err = "bad_version"; return false; }
    return true;
}

bool fetchAssetToFileFrom(const std::wstring &host, bool (*hostOk)(const std::string &),
                          const std::string &assetPath, const std::wstring &fileW,
                          std::string &shaHex, long long &got, const char **err,
                          INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT)
{
    const DWORD attr = GetFileAttributesW(fileW.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) || (attr & FILE_ATTRIBUTE_DIRECTORY) ||
            !DeleteFileW(fileW.c_str())) {
            *err = "file_io";
            return false;
        }
    }
    HANDLE f = CreateFileW(fileW.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) { *err = "file_io"; return false; }
    if (!lockDownPath(fileW)) {
        CloseHandle(f);
        DeleteFileW(fileW.c_str());
        *err = "file_io";
        return false;
    }
    const bool ok = fetchAssetFrom(host, hostOk, assetPath, f, shaHex, got, err, port);
    CloseHandle(f);
    return ok;
}

bool fetchAssetToFile(const std::string &assetPath, const std::wstring &fileW,
                      std::string &shaHex, long long &got, const char **err)
{
    return fetchAssetToFileFrom(L"github.com", hostAllowed, assetPath, fileW,
                                shaHex, got, err);
}

/* Official-site reads: the manifest names the version; the sums file and the
 * fixed-name installer are the same release as the one the manifest names. */
bool siteCheck(std::string &version_out, const char **err)
{
    std::string body;
    if (!fetchSiteSmall(kSiteManifest, body, err)) return false;
    if (!updateParseSiteManifest(body, version_out)) { *err = "bad_version"; return false; }
    return true;
}

bool siteVersionIs(const std::string &tag, const char **err)
{
    std::string v;
    if (!siteCheck(v, err)) return false;
    return v == stripV(tag);
}

bool siteFetchAssetToFile(const std::wstring &fileW, std::string &shaHex,
                          long long &got, const char **err)
{
    return fetchAssetToFileFrom(kSiteHostW, siteHostAllowed, kSiteAsset, fileW,
                                shaHex, got, err);
}

std::string sumsPathFor(const std::string &tag)
{
    return std::string(kPathPrefix) + tag + "/" + kSumsName;
}
std::string assetPathFor(const std::string &tag)
{
    return std::string(kPathPrefix) + tag + "/" + kAssetName;
}

#else /* ── POSIX ────────────────────────────────────────────────────────────── */

/* ── in-process HTTP (libcurl) ─────────────────────────────────────────────
 * The check and every Linux download share this layer. Invariants:
 *  - HTTPS only, certificate and host verification always on;
 *  - redirects are followed manually, at most kMaxRedirects hops, and the
 *    next URL is validated before it is requested. A body from an
 *    off-allow-list hop is therefore never read, matching the WinHTTP path;
 *  - connect/total deadlines, a body-size cap and a write sink that hashes
 *    while streaming (no sha256sum subprocess);
 *  - the multi interface is polled every 100 ms so 取消下载/退出 stays
 *    responsive. curl_multi_poll() is avoided on purpose: macOS 10.15 ships
 *    libcurl 7.64, while curl_multi_wait() has existed since 7.28.
 */

const int kMaxRedirects = 10;

struct CurlCtx {
    std::string      *body = nullptr;
    int               fd = -1;
    MivaraSha256Ctx  *sha = nullptr;
    long long         max = 0;
    long long         got = 0;
    bool              discard = false;   /* redirect/proxy body */
    bool              too_big = false;
    bool              io_error = false;
    long              status = 0;
    std::string       location;
    long long         content_len = -1;
};

struct HttpReply {
    long        status = 0;
    std::string location;
    long long   content_len = -1;
};

bool curlReady()
{
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        ok = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    });
    return ok;
}

std::string trimCopy(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::string();
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

size_t curlWriteCb(char *ptr, size_t size, size_t nmemb, void *ud)
{
    CurlCtx *c = (CurlCtx *)ud;
    const size_t n = size * nmemb;
    if (c->max > 0 && c->got + (long long)n > c->max) {
        c->too_big = true;
        return 0;
    }
    if (c->discard) {
        c->got += (long long)n;
        return n;
    }
    if (c->fd >= 0) {
        size_t off = 0;
        while (off < n) {
            const ssize_t w = write(c->fd, ptr + off, n - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                c->io_error = true;
                return 0;
            }
            off += (size_t)w;
        }
    }
    if (c->body) c->body->append(ptr, n);
    if (c->sha) mivaraSha256Update(c->sha, ptr, n);
    c->got += (long long)n;
    return n;
}

size_t curlHeaderCb(char *buf, size_t size, size_t nitems, void *ud)
{
    CurlCtx *c = (CurlCtx *)ud;
    const size_t n = size * nitems;
    const std::string line(buf, n);
    if (line.compare(0, 5, "HTTP/") == 0) {
        const size_t sp = line.find(' ');
        c->status = (sp == std::string::npos)
                        ? 0 : strtol(line.c_str() + sp + 1, nullptr, 10);
        c->content_len = -1;
        /* Redirect (and proxy CONNECT) bodies are not the response we want. */
        c->discard = (c->status != 200);
        return n;
    }
    if (line.size() > 9 && lower(line.substr(0, 9)) == "location:")
        c->location = trimCopy(line.substr(9));
    else if (line.size() > 15 && lower(line.substr(0, 15)) == "content-length:")
        c->content_len = strtoll(trimCopy(line.substr(15)).c_str(), nullptr, 10);
    return n;
}

int curlProgressCb(void *ud, curl_off_t dltotal, curl_off_t dlnow,
                   curl_off_t, curl_off_t)
{
    (void)ud;
    if (s_abort) return 1;
    if (dltotal > 0) s_percent = (int)(dlnow * 100 / dltotal);
    return 0;
}

/* Proxy values: empty and "direct" are valid; otherwise a URL with a known
 * scheme, or host:port (curl treats it as an HTTP proxy). Whitespace and
 * control characters are rejected: a typo must be reported, never silently
 * turned into a direct connection. */
bool proxyValueValid(const std::string &v)
{
    if (v.empty() || v == "direct") return true;
    if (v.size() > 256) return false;
    for (unsigned char ch : v)
        if (ch <= 0x20 || ch == 0x7f) return false;
    const size_t p = v.find("://");
    if (p != std::string::npos) {
        const std::string scheme = lower(v.substr(0, p));
        return scheme == "http" || scheme == "https" || scheme == "socks4" ||
               scheme == "socks4a" || scheme == "socks5" || scheme == "socks5h";
    }
    return v.find(':') != std::string::npos;
}

std::string proxySetting()
{
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_proxy;
}

/* Effective proxy for one operation. source records where it came from (for
 * the diagnostic; the value itself is never logged). Empty proxy = direct. */
bool resolveProxy(std::string &proxy, std::string &source)
{
    proxy.clear();
    const std::string cfg = proxySetting();
    if (!cfg.empty()) {
        source = "config";
        if (!proxyValueValid(cfg)) return false;
        if (cfg != "direct") proxy = cfg;
        return true;
    }
    /* https_proxy is the variable libcurl itself would use for an HTTPS URL.
     * http_proxy is accepted as an explicit fallback (curl does not do that
     * on its own; many desktops only export http_proxy). Uppercase HTTP_PROXY
     * is deliberately not read, matching curl's CGI-safety rule. */
    static const char *const kNames[] = {
        "https_proxy", "HTTPS_PROXY", "all_proxy", "ALL_PROXY", "http_proxy",
    };
    for (const char *name : kNames) {
        const char *v = getenv(name);
        if (!v || !*v) continue;
        source = name;
        if (!proxyValueValid(v)) return false;
        /* Match the config branch: "direct" means no proxy, not a host named
         * "direct" (libcurl would otherwise try to resolve and connect to it). */
        if (std::strcmp(v, "direct") != 0) proxy = v;
        return true;
    }
    source = "none";
    proxy.clear();
    return true;
}

std::string noProxyValue()
{
    const char *v = getenv("no_proxy");
    if (v && *v) return v;
    v = getenv("NO_PROXY");
    return (v && *v) ? std::string(v) : std::string();
}

/* HTTPS only, no userinfo, host on the GitHub+site allow-list (shared with
 * the manifest parser). */
bool urlAllowed(const std::string &url, std::string &host)
{
    return updateUrlAllowed(url, &host);
}

const char *mapHttpStatus(long status)
{
    if (status == 404) return "not_found";
    if (status == 403) return "http_403";
    if (status == 407) return "proxy_auth";
    if (status == 429) return "http_429";
    if (status >= 500 && status <= 599) return "http_5xx";
    if (status >= 400 && status <= 499) return "http_4xx";
    return "bad_response";
}

const char *mapCurlError(CURLcode rc, bool viaProxy)
{
    switch (rc) {
    case CURLE_UNSUPPORTED_PROTOCOL:
    case CURLE_URL_MALFORMAT:
        return viaProxy ? "proxy_config" : "bad_response";
    case CURLE_COULDNT_RESOLVE_PROXY: return "proxy_dns";
    case CURLE_COULDNT_RESOLVE_HOST:  return "net_dns";
    case CURLE_COULDNT_CONNECT:       return viaProxy ? "proxy_connect" : "net_connect";
    case CURLE_OPERATION_TIMEDOUT:    return "net_timeout";
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_PEER_FAILED_VERIFICATION:
    case CURLE_SSL_CACERT_BADFILE:    return "net_tls";
    case CURLE_TOO_MANY_REDIRECTS:    return "redirect_too_many";
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_PARTIAL_FILE:          return "net_reset";
    case CURLE_ABORTED_BY_CALLBACK:   return "aborted";
    case CURLE_WRITE_ERROR:           return "file_io";
    case CURLE_FILESIZE_EXCEEDED:     return "too_big";
#if LIBCURL_VERSION_NUM >= 0x074A00
    case CURLE_PROXY:                 return viaProxy ? "proxy_auth" : "net_other";
#endif
    default:                          return "net_other";
    }
}

/* CURLOPT_PROTOCOLS/REDIR_PROTOCOLS are deprecated from 7.85 in favour of
 * the _STR forms; using whichever the build's headers provide keeps -Wall
 * quiet on new distros and still builds on macOS's older libcurl. */
void setHttpsOnly(CURL *e)
{
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(e, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(e, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(e, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
}

/* One request, no redirect following. Returns false on a transport error or
 * when the total deadline passed; the caller inspects ctx.status otherwise. */
bool curlOnce(const std::string &url, long connectMs, long timeoutMs,
              long long maxBody, CurlCtx &ctx, const std::string &ua,
              const std::string &proxy, const std::string &noProxy,
              CURLcode &rcOut, int &multiErr, std::string &errBuf)
{
    CURL *e = curl_easy_init();
    if (!e) { rcOut = CURLE_FAILED_INIT; return false; }

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(e, CURLOPT_URL, url.c_str());
    curl_easy_setopt(e, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(e, CURLOPT_CONNECTTIMEOUT_MS, connectMs);
    curl_easy_setopt(e, CURLOPT_TIMEOUT_MS, timeoutMs);
    curl_easy_setopt(e, CURLOPT_FOLLOWLOCATION, 0L);
    setHttpsOnly(e);
    curl_easy_setopt(e, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(e, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(e, CURLOPT_USERAGENT, ua.c_str());
    curl_easy_setopt(e, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, curlWriteCb);
    curl_easy_setopt(e, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(e, CURLOPT_HEADERFUNCTION, curlHeaderCb);
    curl_easy_setopt(e, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(e, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(e, CURLOPT_XFERINFOFUNCTION, curlProgressCb);
    curl_easy_setopt(e, CURLOPT_XFERINFODATA, &ctx);
    /* "" explicitly disables proxying, including libcurl's own env lookup. */
    curl_easy_setopt(e, CURLOPT_PROXY, proxy.c_str());
    curl_easy_setopt(e, CURLOPT_NOPROXY, noProxy.c_str());
    if (maxBody > 0)
        curl_easy_setopt(e, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)maxBody);
    if (maxBody == kMaxAsset) {
        /* A stalled asset transfer should fail with a timeout well before the
         * 600 s total budget; 1 B/s for 30 s means the link is dead. */
        curl_easy_setopt(e, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(e, CURLOPT_LOW_SPEED_TIME, 30L);
    }

    CURLM *m = curl_multi_init();
    if (!m) {
        curl_easy_cleanup(e);
        rcOut = CURLE_FAILED_INIT;
        return false;
    }
    curl_multi_add_handle(m, e);
    multiErr = CURLM_OK;

    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline =
        Clock::now() + std::chrono::milliseconds(timeoutMs);
    bool done = false;
    CURLcode rc = CURLE_OK;
    for (;;) {
        if (s_abort) { rc = CURLE_ABORTED_BY_CALLBACK; break; }
        int running = 0;
        const CURLMcode mc = curl_multi_perform(m, &running);
        if (mc != CURLM_OK) {
            multiErr = (int)mc;
            rc = CURLE_FAILED_INIT;
            break;
        }
        if (!running) { done = true; break; }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - Clock::now()).count();
        if (left <= 0) { rc = CURLE_OPERATION_TIMEDOUT; break; }
        const int waitMs = left > 100 ? 100 : (int)left;
        const CURLMcode mw = curl_multi_wait(m, nullptr, 0, waitMs, nullptr);
        if (mw != CURLM_OK) {
            multiErr = (int)mw;
            rc = CURLE_FAILED_INIT;
            break;
        }
    }
    if (done) {
        int msgs = 0;
        CURLMsg *msg = nullptr;
        while ((msg = curl_multi_info_read(m, &msgs)) != nullptr) {
            if (msg->msg == CURLMSG_DONE) { rc = msg->data.result; break; }
        }
    }
    curl_multi_remove_handle(m, e);
    curl_multi_cleanup(m);
    curl_easy_cleanup(e);
    rcOut = rc;
    if (!done) return false;
    errBuf.assign(errbuf);
    return rc == CURLE_OK;
}

/* Shared GET. follow=false returns the raw 3xx (the check reads Location);
 * follow=true walks validated redirects and only returns on a 200. */
bool httpGet(const std::string &url, bool follow, long connectMs, long totalMs,
             long long maxBody, int fd, bool hash, std::string *bodyOut,
             std::string &shaHex, long long &got, HttpReply &reply,
             const std::string &ua, const char **err)
{
    t_httpLog.clear();
    got = 0;
    if (bodyOut) bodyOut->clear();
    if (!curlReady()) {
        *err = "internal";
        t_httpLog = "curl_global_init failed";
        return false;
    }
    std::string proxy, proxySrc;
    if (!resolveProxy(proxy, proxySrc)) {
        *err = "proxy_config";
        t_httpLog = "invalid proxy setting (" + proxySrc + ")";
        return false;
    }
    const std::string noProxy = noProxyValue();
    const bool viaProxy = !proxy.empty();

    MivaraSha256Ctx sha;
    if (hash) mivaraSha256Init(&sha);

    using Clock = std::chrono::steady_clock;
    const Clock::time_point deadline =
        Clock::now() + std::chrono::milliseconds(totalMs);
    std::string current = url;
    for (int hop = 0; hop <= kMaxRedirects; hop++) {
        std::string host;
        if (!urlAllowed(current, host)) {
            *err = (hop == 0) ? "bad_response" : "redirect_bad";
            t_httpLog = "url not allowed: " + logUrl(current);
            return false;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - Clock::now()).count();
        if (left <= 0) {
            *err = "net_timeout";
            t_httpLog = "total timeout; url=" + logUrl(current);
            return false;
        }

        CurlCtx ctx;
        ctx.body = bodyOut;
        ctx.fd = fd;
        ctx.sha = hash ? &sha : nullptr;
        ctx.max = maxBody;

        CURLcode rc = CURLE_OK;
        int multiErr = CURLM_OK;
        std::string errbuf;
        const bool ok = curlOnce(current, connectMs, (long)left, maxBody, ctx,
                                 ua, proxy, noProxy, rc, multiErr, errbuf);
        if (!ok) {
            if (ctx.too_big) *err = "too_big";
            else if (ctx.io_error) *err = "file_io";
            else if (s_abort) *err = "aborted";
            else *err = mapCurlError(rc, viaProxy);
            t_httpLog = "curl=" + std::to_string((int)rc) +
                        (errbuf.empty() ? "" : " (" + errbuf + ")");
            if (multiErr != CURLM_OK)
                t_httpLog += "; multi=" + std::to_string(multiErr);
            t_httpLog += "; proxy=" + proxySrc + "; url=" + logUrl(current);
            if (ctx.too_big) t_httpLog += "; body too large";
            if (ctx.io_error) t_httpLog += "; write failed";
            return false;
        }

        reply.status = ctx.status;
        reply.location = ctx.location;
        reply.content_len = ctx.content_len;
        t_httpLog = "status=" + std::to_string(ctx.status) +
                    "; url=" + logUrl(current) + "; proxy=" + proxySrc;
        if (ctx.content_len > 0)
            t_httpLog += "; bytes=" + std::to_string(ctx.got);

        if (ctx.status >= 300 && ctx.status <= 399) {
            if (!follow) { got = ctx.got; return true; }
            if (ctx.location.empty()) { *err = "bad_response"; return false; }
            /* Relative redirects are not emitted by our endpoints; refusing
             * them keeps the "validate before requesting" guarantee simple. */
            std::string nextHost;
            if (!urlAllowed(ctx.location, nextHost)) {
                *err = "redirect_bad";
                t_httpLog += "; bad redirect: " + logUrl(ctx.location);
                return false;
            }
            current = ctx.location;
            continue;
        }
        if (ctx.status != 200) { *err = mapHttpStatus(ctx.status); return false; }

        got = ctx.got;
        if (hash) {
            uint8_t out[32];
            mivaraSha256Final(&sha, out);
            shaHex = mivaraHexEncode(out, 32);
        }
        return true;
    }
    *err = "redirect_too_many";
    return false;
}

bool checkLatest(std::string &tag_out, const char **err)
{
    HttpReply reply;
    long long got = 0;
    std::string sha;
    if (!httpGet(kLatestUrl, false, 4000, 8000, kMaxSums, -1, false, nullptr,
                 sha, got, reply,
                 std::string("Mivara-UpdateCheck/") + MIVARA_VERSION, err))
        return false;
    if (reply.status != 301 && reply.status != 302 && reply.status != 303) {
        *err = "bad_response";
        return false;
    }
    if (reply.location.compare(0, strlen(kTagPrefix), kTagPrefix) != 0) {
        *err = "bad_response";
        return false;
    }
    if (!updateParseReleaseLocation(reply.location, tag_out)) {
        *err = "bad_version";
        return false;
    }
    return true;
}

#ifdef MIVARA_LINUX_UPDATER
/* ── Linux in-app updater helpers ───────────────────────────────────────── */

/* Fixed system directories only: never resolve privileged or verification
 * tools from the user's PATH (~/.local/bin, ~/bin, or an empty/relative entry
 * would let a same-UID process plant a fake pkexec/sha256sum/apt-get/tar).
 * Every component of the resolved directory must be root-owned and closed to
 * group/other writers; a root-owned symlink such as /bin -> /usr/bin is
 * accepted only after its target passes the same check. */
bool trustedDirPath(const std::string &dir)
{
    struct stat lst;
    if (lstat(dir.c_str(), &lst) != 0 || lst.st_uid != 0) return false;
    if (!S_ISDIR(lst.st_mode) && !S_ISLNK(lst.st_mode)) return false;
    char resolved[PATH_MAX];
    if (!::realpath(dir.c_str(), resolved)) return false;
    const std::string r(resolved);
    if (r.empty() || r[0] != '/') return false;
    std::string prefix;
    size_t pos = 1;
    for (;;) {
        const size_t slash = r.find('/', pos);
        const std::string part = r.substr(
            pos, slash == std::string::npos ? std::string::npos : slash - pos);
        if (!part.empty()) {
            prefix += "/" + part;
            struct stat st;
            if (stat(prefix.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) ||
                st.st_uid != 0 || (st.st_mode & 022) != 0)
                return false;
        }
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return true;
}

/* Root-owned regular executable, not writable by group/other. Tool candidates
 * reject symlinks outright; the fixed /bin/sh allow-list tolerates the normal
 * sh -> dash link only because the link itself and its resolved target live in
 * validated root-owned directories. */
bool trustedExecutable(const std::string &path, bool allowFinalLink)
{
    struct stat lst;
    if (lstat(path.c_str(), &lst) != 0 || lst.st_uid != 0) return false;
    struct stat st;
    if (S_ISLNK(lst.st_mode)) {
        if (!allowFinalLink) return false;
        if (stat(path.c_str(), &st) != 0) return false;
        char resolved[PATH_MAX];
        if (!::realpath(path.c_str(), resolved)) return false;
        const std::string r(resolved);
        const size_t slash = r.find_last_of('/');
        if (slash == std::string::npos ||
            !trustedDirPath(slash == 0 ? std::string("/") : r.substr(0, slash)))
            return false;
    } else {
        st = lst;
    }
    return S_ISREG(st.st_mode) && st.st_uid == 0 && (st.st_mode & 022) == 0 &&
           access(path.c_str(), X_OK) == 0;
}

std::string trustedToolPath(const char *name)
{
    if (!name || !*name || std::strchr(name, '/')) return std::string();
    static const char *const kDirs[] = { "/usr/bin", "/bin" };
    for (const char *d : kDirs) {
        if (!trustedDirPath(d)) continue;
        const std::string p = std::string(d) + "/" + name;
        if (trustedExecutable(p, false)) return p;
    }
    return std::string();
}

/* PATH value handed to the helper/root scripts: only validated system
 * directories, so no tool they run can be resolved from a user-writable dir. */
std::string trustedPathValue()
{
    static const char *const kDirs[] = { "/usr/bin", "/bin" };
    std::string path;
    for (const char *d : kDirs) {
        if (!trustedDirPath(d)) continue;
        if (!path.empty()) path += ':';
        path += d;
    }
    return path;
}

/* In-process SHA-256 (auth.cpp); no sha256sum/PATH dependency. */
bool sha256FilePosix(const std::string &path, std::string &hex_out)
{
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    MivaraSha256Ctx c;
    mivaraSha256Init(&c);
    unsigned char buf[64 * 1024];
    for (;;) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) { mivaraSha256Update(&c, buf, (size_t)n); continue; }
        if (n < 0 && errno == EINTR) continue;
        const bool ok = (n == 0);
        close(fd);
        if (!ok) return false;
        uint8_t out[32];
        mivaraSha256Final(&c, out);
        hex_out = mivaraHexEncode(out, 32);
        return true;
    }
}

std::string exePathReal()
{
    char buf[PATH_MAX];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return std::string();
    buf[n] = '\0';
    return std::string(buf);
}

/* The .deb installs app at /usr/lib/mivara/app; install.sh uses
 * <prefix>/lib/mivara/bin/app (even with --prefix /usr), so the exact path
 * distinguishes the two layouts. */
bool isDebLayout(const std::string &exe)
{
    return exe == "/usr/lib/mivara/app";
}

std::string linuxAssetName()
{
    if (isDebLayout(exePathReal()))
        return std::string("Mivara-linux-") + kDebArch + ".deb";
    return std::string("Mivara-linux-") + kLinuxArch + ".tar.gz";
}

/* kPathPrefix is host-relative for the Windows WinHTTP helpers; curl needs
 * the absolute URL. */
std::string linuxDownloadUrl(const std::string &tag, const std::string &name)
{
    return std::string("https://github.com") + kPathPrefix + tag + "/" + name;
}

struct LinuxInstallTarget {
    bool        deb = false;
    std::string prefix;     /* tar installs only */
    std::string relaunch;   /* absolute launcher path */
};

bool linuxInstallTargetFor(LinuxInstallTarget &t)
{
    const std::string exe = exePathReal();
    t.deb = isDebLayout(exe);
    if (t.deb) {
        t.relaunch = access("/usr/bin/mivara", X_OK) == 0 ? "/usr/bin/mivara" : exe;
        return !t.relaunch.empty();
    }
    static const char kSuffix[] = "/lib/mivara/bin/app";
    const size_t sl = sizeof(kSuffix) - 1;
    if (exe.size() > sl && exe.compare(exe.size() - sl, sl, kSuffix) == 0) {
        t.prefix = exe.substr(0, exe.size() - sl);
    } else {
        const char *home = getenv("HOME");
        const std::string h = (home && home[0] == '/') ? std::string(home) : std::string();
        if (!h.empty() &&
            access((h + "/.local/lib/mivara/bin/app").c_str(), X_OK) == 0)
            t.prefix = h + "/.local";
        else if (access("/usr/local/lib/mivara/bin/app", X_OK) == 0)
            t.prefix = "/usr/local";
        else
            t.prefix = h.empty() ? std::string("/usr/local") : h + "/.local";
    }
    if (t.prefix.empty() || t.prefix[0] != '/') return false;
    t.relaunch = t.prefix + "/bin/mivara";
    return true;
}

bool prefixWritable(const std::string &prefix)
{
    if (access(prefix.c_str(), W_OK) == 0) return true;
    const size_t slash = prefix.find_last_of('/');
    const std::string parent = (slash == std::string::npos || slash == 0)
                                   ? std::string("/") : prefix.substr(0, slash);
    return access(parent.c_str(), W_OK) == 0;
}

/* Both directory levels are owned by this user and closed to group/other.
 * A pre-existing level is chmod'ed rather than rejected so an upgrade from
 * an older release keeps working; symlinks and foreign owners fail closed. */
bool privateDirOk(const std::string &p, bool &missing)
{
    struct stat st;
    missing = false;
    if (lstat(p.c_str(), &st) != 0) {
        if (errno == ENOENT) missing = true;
        return false;
    }
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode) || st.st_uid != geteuid())
        return false;
    if ((st.st_mode & 077) != 0) {
        if (chmod(p.c_str(), 0700) != 0) return false;
        if (lstat(p.c_str(), &st) != 0) return false;
    }
    return S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode) && (st.st_mode & 077) == 0;
}

bool ensurePrivateDir(const std::string &p, const char **err)
{
    bool missing = false;
    if (privateDirOk(p, missing)) return true;
    if (!missing) { *err = "file_io"; return false; }
    if (mkdir(p.c_str(), 0700) != 0 && errno != EEXIST) {
        *err = "file_io";
        return false;
    }
    if (!privateDirOk(p, missing)) { *err = "file_io"; return false; }
    return true;
}

bool ensureLinuxUpdatesDir(std::string &dirOut, const char **err)
{
    const char *xdg = getenv("XDG_CACHE_HOME");
    std::string base;
    if (xdg && xdg[0] == '/') base = xdg;
    else {
        const char *home = getenv("HOME");
        if (!home || home[0] != '/') { *err = "file_io"; return false; }
        base = std::string(home) + "/.cache";
    }
    struct stat st;
    if (lstat(base.c_str(), &st) != 0) {
        if (errno != ENOENT || (mkdir(base.c_str(), 0700) != 0 && errno != EEXIST)) {
            *err = "file_io";
            return false;
        }
    } else if (!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        *err = "file_io";
        return false;
    }
    const std::string parent = base + "/mivara";
    const std::string dir = parent + "/updates";
    if (!ensurePrivateDir(parent, err) || !ensurePrivateDir(dir, err)) return false;
    dirOut = dir;
    return true;
}

/* Small in-memory GET (SHA256SUMS-linux.txt): no temporary file and no
 * shell-out. */
bool fetchLinuxSmall(const std::string &url, std::string &body, const char **err)
{
    HttpReply reply;
    long long got = 0;
    std::string sha;
    if (!httpGet(url, true, 4000, 8000, kMaxSums, -1, false, &body, sha, got,
                 reply, std::string("Mivara-Updater/") + MIVARA_VERSION, err))
        return false;
    if (body.empty() || body.size() > (size_t)kMaxSums) {
        *err = "bad_response";
        return false;
    }
    return true;
}

/* Stream an asset into our private updates directory while hashing it. The
 * file is created O_EXCL|O_NOFOLLOW 0600, so a pre-planted symlink or file in
 * the (user-owned, 0700) directory cannot redirect the write. */
bool fetchLinuxAssetToFile(const std::string &url, const std::string &file,
                           std::string &shaHex, long long &got, const char **err)
{
    unlink(file.c_str());
    const int fd = open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW,
                        0600);
    if (fd < 0) { *err = "file_io"; return false; }

    HttpReply reply;
    long long bytes = 0;
    std::string sha;
    const bool ok = httpGet(url, true, 10000, 600000, kMaxAsset, fd, true,
                            nullptr, sha, bytes, reply,
                            std::string("Mivara-Updater/") + MIVARA_VERSION, err);
    const int closed = close(fd);
    if (!ok || closed != 0) {
        unlink(file.c_str());
        if (ok) *err = "file_io";
        return false;
    }
    if (reply.content_len <= 0) {
        unlink(file.c_str());
        *err = "bad_response";
        return false;
    }
    if (bytes != reply.content_len || bytes > kMaxAsset) {
        unlink(file.c_str());
        *err = "size_mismatch";
        return false;
    }
    if (!isHex64(sha)) {
        unlink(file.c_str());
        *err = "internal";
        return false;
    }
    shaHex = sha;
    got = bytes;
    return true;
}

std::string shellQuote(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 2);
    out += '\'';
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += '\'';
    return out;
}

/* The privileged half of a Linux install. It is passed to `pkexec
 * /bin/sh -c` inline (never read from a user-writable file), runs with a
 * fixed root-only PATH, copies the package into a fresh root-owned 0700
 * directory, re-hashes that exact root-owned copy and only then installs or
 * extracts it. A same-UID process may still race the user-owned source path,
 * but it cannot alter the immutable copy the root side hashes and uses. */
std::string buildRootHelperScript(bool deb, const std::string &safePath)
{
    std::string s;
    s.reserve(2048);
    s += "set -eu\n";
    s += "PATH=" + shellQuote(safePath) + "\n";
    s += "export PATH\n";
    s += "pkg=$1\n";
    s += "expect=$2\n";
    s += "sumtool=$3\n";
    if (deb) {
        s += "aptget=$4\n";
    } else {
        s += "tar=$4\n";
        s += "prefix=$5\n";
    }
    s += "case \"$expect\" in\n";
    s += "  ''|*[!0-9a-f]*) echo 'invalid expected checksum' >&2; exit 70 ;;\n";
    s += "esac\n";
    s += "if [ \"${#expect}\" -ne 64 ]; then\n";
    s += "  echo 'invalid expected checksum' >&2\n";
    s += "  exit 70\n";
    s += "fi\n";
    s += "if [ -L \"$pkg\" ] || [ ! -f \"$pkg\" ]; then\n";
    s += "  echo 'package is not a regular file' >&2\n";
    s += "  exit 70\n";
    s += "fi\n";
    /* Strict permissions only for the private temp copy; restore a normal
     * umask before apt-get/tar/install.sh create installed system files. */
    s += "umask 077\n";
    s += "tmp=$(mktemp -d /tmp/mivara-update.XXXXXX 2>/dev/null || mktemp -d /run/mivara-update.XXXXXX 2>/dev/null || true)\n";
    s += "case \"$tmp\" in\n";
    s += "  /tmp/mivara-update.??????|/run/mivara-update.??????" ") ;;\n";
    s += "  *) echo 'cannot create a private temporary directory' >&2; exit 70 ;;\n";
    s += "esac\n";
    s += "cleanup() { rm -rf \"$tmp\"; }\n";
    s += "trap cleanup 0\n";
    s += "trap 'exit 129' HUP\n";
    s += "trap 'exit 130' INT\n";
    s += "trap 'exit 143' TERM\n";
    s += (deb ? "copy=\"$tmp/pkg.deb\"\n" : "copy=\"$tmp/pkg.tar.gz\"\n");
    s += "cp \"$pkg\" \"$copy\" || { echo 'package copy failed' >&2; exit 70; }\n";
    s += "chmod 600 \"$copy\" || { echo 'package chmod failed' >&2; exit 70; }\n";
    s += "sumline=$(\"$sumtool\" \"$copy\" 2>/dev/null) || sumline=\"\"\n";
    s += "got=\"${sumline%% *}\"\n";
    s += "if [ \"$got\" != \"$expect\" ]; then\n";
    s += "  echo 'checksum mismatch; refusing to install' >&2\n";
    s += "  exit 71\n";
    s += "fi\n";
    s += "umask 022\n";
    if (deb) {
        s += "DEBIAN_FRONTEND=noninteractive \"$aptget\" install -y \"$copy\"\n";
    } else {
        s += "mkdir \"$tmp/x\" || exit 70\n";
        s += "\"$tar\" -xzf \"$copy\" -C \"$tmp/x\" || { echo 'extract failed' >&2; exit 72; }\n";
        s += "inst=\"\"\n";
        s += "if [ -f \"$tmp/x/install.sh\" ] && [ ! -L \"$tmp/x/install.sh\" ]; then\n";
        s += "  inst=\"$tmp/x/install.sh\"\n";
        s += "else\n";
        s += "  for f in \"$tmp/x\"/*/install.sh; do\n";
        s += "    if [ -f \"$f\" ] && [ ! -L \"$f\" ]; then inst=\"$f\"; break; fi\n";
        s += "  done\n";
        s += "fi\n";
        s += "if [ -z \"$inst\" ]; then\n";
        s += "  echo 'install.sh not found in archive' >&2\n";
        s += "  exit 73\n";
        s += "fi\n";
        s += "/bin/sh \"$inst\" --prefix \"$prefix\"\n";
    }
    s += "exit 0\n";
    return s;
}

/* Generates the detached installer. Kept as a pure string builder so the
 * diagnostic CLI can print it and `sh -n` it without installing anything. */
std::string buildLinuxHelperScript(const std::string &pkg, bool deb,
                                   const std::string &prefix,
                                   const std::string &relaunch,
                                   const std::string &log,
                                   const std::string &sha,
                                   const std::string &sumtool,
                                   const std::string &pkexec,
                                   const std::string &aptget,
                                   const std::string &tar,
                                   const std::string &safePath = "/usr/bin:/bin")
{
    const std::string rootscript = buildRootHelperScript(deb, safePath);
    std::string script;
    script.reserve(8192);
    script += "#!/bin/sh\n";
    script += "# Mivara update helper (generated; safe to delete).\n";
    script += "set -u\n";
    script += "PATH=" + shellQuote(safePath) + "\n";
    script += "export PATH\n";
    script += "status=1\n";
    script += "pid=\"$1\"\n";
    script += "i=0\n";
    script += "while kill -0 \"$pid\" 2>/dev/null; do\n";
    script += "  i=$((i + 1)); [ \"$i\" -ge 600 ] && break; sleep 0.1\n";
    script += "done\n";
    script += "sleep 0.5\n";
    script += "pkg=" + shellQuote(pkg) + "\n";
    script += "log=" + shellQuote(log) + "\n";
    script += "relaunch=" + shellQuote(relaunch) + "\n";
    script += "expect=" + shellQuote(sha) + "\n";
    script += "sumtool=" + shellQuote(sumtool) + "\n";
    script += "pkexec=" + shellQuote(pkexec) + "\n";
    script += "rootscript=" + shellQuote(rootscript) + "\n";
    script += ": >\"$log\" 2>/dev/null || true\n";
    if (deb) {
        script += "aptget=" + shellQuote(aptget) + "\n";
        script += "if [ \"$(id -u)\" -eq 0 ]; then\n";
        script += "  /bin/sh -c \"$rootscript\" mivara-update \"$pkg\" \"$expect\" \"$sumtool\" \"$aptget\" >>\"$log\" 2>&1\n";
        script += "  status=$?\n";
        script += "elif [ -n \"$pkexec\" ]; then\n";
        script += "  \"$pkexec\" /bin/sh -c \"$rootscript\" mivara-update \"$pkg\" \"$expect\" \"$sumtool\" \"$aptget\" >>\"$log\" 2>&1\n";
        script += "  status=$?\n";
        script += "else\n";
        script += "  echo 'pkexec not found' >>\"$log\"\n";
        script += "fi\n";
    } else {
        script += "tar=" + shellQuote(tar) + "\n";
        script += "prefix=" + shellQuote(prefix) + "\n";
        script += "need_root=0\n";
        script += "if [ \"$(id -u)\" -eq 0 ]; then need_root=1\n";
        script += "elif [ ! -w \"$prefix\" ] && [ ! -w \"$(dirname \"$prefix\")\" ]; then need_root=1\n";
        script += "fi\n";
        script += "if [ \"$need_root\" -eq 1 ]; then\n";
        script += "  if [ \"$(id -u)\" -eq 0 ]; then\n";
        script += "    /bin/sh -c \"$rootscript\" mivara-update \"$pkg\" \"$expect\" \"$sumtool\" \"$tar\" \"$prefix\" >>\"$log\" 2>&1\n";
        script += "    status=$?\n";
        script += "  elif [ -n \"$pkexec\" ]; then\n";
        script += "    \"$pkexec\" /bin/sh -c \"$rootscript\" mivara-update \"$pkg\" \"$expect\" \"$sumtool\" \"$tar\" \"$prefix\" >>\"$log\" 2>&1\n";
        script += "    status=$?\n";
        script += "  else\n";
        script += "    echo 'pkexec not found' >>\"$log\"\n";
        script += "  fi\n";
        script += "else\n";
        script += "  tmp=$(mktemp -d /tmp/mivara-update.XXXXXX 2>/dev/null || true)\n";
        script += "  case \"$tmp\" in /tmp/mivara-update.??????" ") ;; *) tmp=\"\" ;; esac\n";
        script += "  if [ -z \"$tmp\" ]; then\n";
        script += "    echo 'cannot create a private temporary directory' >>\"$log\"\n";
        script += "  else\n";
        script += "    copy=\"$tmp/pkg.tar.gz\"\n";
        script += "    sumline=\"\"\n";
        script += "    copy_ok=0\n";
        script += "    if cp \"$pkg\" \"$copy\" 2>>\"$log\"; then copy_ok=1; fi\n";
        script += "    if [ \"$copy_ok\" -eq 1 ]; then\n";
        script += "      chmod 600 \"$copy\" 2>/dev/null || true\n";
        script += "      sumline=$(\"$sumtool\" \"$copy\" 2>/dev/null) || sumline=\"\"\n";
        script += "    fi\n";
        script += "    got=\"${sumline%% *}\"\n";
        script += "    if [ \"$copy_ok\" -ne 1 ]; then\n";
        script += "      echo 'package copy failed' >>\"$log\"\n";
        script += "    elif [ \"$got\" != \"$expect\" ]; then\n";
        script += "      echo 'checksum mismatch; refusing to install' >>\"$log\"\n";
        script += "    elif mkdir \"$tmp/x\" 2>/dev/null && \"$tar\" -xzf \"$copy\" -C \"$tmp/x\" >>\"$log\" 2>&1; then\n";
        script += "      inst=\"\"\n";
        script += "      if [ -f \"$tmp/x/install.sh\" ] && [ ! -L \"$tmp/x/install.sh\" ]; then\n";
        script += "        inst=\"$tmp/x/install.sh\"\n";
        script += "      else\n";
        script += "        for f in \"$tmp/x\"/*/install.sh; do\n";
        script += "          if [ -f \"$f\" ] && [ ! -L \"$f\" ]; then inst=\"$f\"; break; fi\n";
        script += "        done\n";
        script += "      fi\n";
        script += "      if [ -n \"$inst\" ]; then\n";
        script += "        /bin/sh \"$inst\" --prefix \"$prefix\" >>\"$log\" 2>&1\n";
        script += "        status=$?\n";
        script += "      else\n";
        script += "        echo 'install.sh not found in archive' >>\"$log\"\n";
        script += "      fi\n";
        script += "    fi\n";
        script += "    rm -rf \"$tmp\"\n";
        script += "  fi\n";
        script += "fi\n";
    }
    script += "if [ \"$status\" -eq 0 ] && [ -x \"$relaunch\" ]; then\n";
    script += "  nohup \"$relaunch\" </dev/null >/dev/null 2>&1 &\n";
    script += "fi\n";
    script += "exit \"$status\"\n";
    return script;
}

/* The app cannot replace its own executable (ETXTBSY) and apt must run as
 * root, so hand the verified package to a detached helper: it waits for this
 * process to exit, installs, and relaunches Mivara on success. */
bool launchLinuxInstaller()
{
    UpdateInfo ui = updateGetInfo();
    if (ui.state != UpdateState::Downloaded || ui.install_path.empty() ||
        ui.sha256.empty())
        return false;

    /* A hand-over failure must publish a Failed/download result: the UI then
     * offers 重试 (re-download) instead of keeping an install button that may
     * point at a deleted package or a permanently missing pkexec/apt-get/tar. */
    auto fail = [&](const char *reason) {
        finishState(UpdateState::Failed, reason, true, ui.remote_tag);
        return false;
    };

    std::string dir;
    const char *err = nullptr;
    if (!ensureLinuxUpdatesDir(dir, &err)) return fail("file_io");

    /* The path must be a direct child of our private directory. */
    const std::string base = dir + "/";
    if (ui.install_path.compare(0, base.size(), base) != 0 ||
        ui.install_path.find('/', base.size()) != std::string::npos) {
        return fail("file_io");
    }
    struct stat st;
    if (lstat(ui.install_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        S_ISLNK(st.st_mode) || st.st_uid != geteuid()) {
        return fail("file_io");
    }
    std::string hex;
    if (!sha256FilePosix(ui.install_path, hex) || lower(hex) != lower(ui.sha256)) {
        unlink(ui.install_path.c_str());
        return fail("hash_mismatch");
    }

    /* Resolve every privileged or verification tool only from fixed,
     * root-owned system directories (never from the user's PATH): a planted
     * pkexec/sha256sum/apt-get/tar in ~/.local/bin or the current directory
     * must never run after a normal-looking polkit prompt. */
    const std::string sumtool = trustedToolPath("sha256sum");
    const std::string safePath = trustedPathValue();
    if (sumtool.empty() || safePath.empty() || !trustedDirPath("/bin") ||
        !trustedExecutable("/bin/sh", true))
        return fail("file_io");

    LinuxInstallTarget t;
    if (!linuxInstallTargetFor(t)) return fail("file_io");

    const bool asRoot = (geteuid() == 0);
    const std::string pkexec = trustedToolPath("pkexec");
    const std::string aptget = t.deb ? trustedToolPath("apt-get") : std::string();
    const std::string tar = t.deb ? std::string() : trustedToolPath("tar");
    if (t.deb && aptget.empty()) return fail("no_apt");
    if (!t.deb && tar.empty()) return fail("no_tar");
    const bool needRoot = t.deb || !prefixWritable(t.prefix);
    if (!asRoot && needRoot && pkexec.empty()) return fail("no_pkexec");

    const std::string log = dir + "/install.log";
    const std::string script = buildLinuxHelperScript(
        ui.install_path, t.deb, t.prefix, t.relaunch, log, lower(ui.sha256),
        sumtool, pkexec, aptget, tar, safePath);

    /* Pass the helper inline through `sh -c` instead of staging an
     * install-update.sh in the user-writable cache directory: a same-UID
     * process could replace that file before the child reopened it, and the
     * script contains the expected hash and the root helper. The script is
     * ~10 KiB, far below Linux's 128 KiB per-argument MAX_ARG_STRLEN. */

    /* Prepare the helper's environment (fixed PATH) before fork() so the
     * child only has to execve(); never mutate the environment in a
     * multi-threaded child between fork and exec. */
    std::vector<std::string> envStore;
    for (char **e = environ; e && *e; ++e) {
        if (std::strncmp(*e, "PATH=", 5) == 0) continue;
        envStore.emplace_back(*e);
    }
    envStore.emplace_back("PATH=" + safePath);
    std::vector<char *> envp;
    envp.reserve(envStore.size() + 1);
    for (std::string &e : envStore) envp.push_back(&e[0]);
    envp.push_back(nullptr);

    /* A CLOEXEC pipe reports EOF once exec succeeds and a byte when it does
     * not, so a missing /bin/sh is reported instead of silently ignored. */
    int fds[2];
    if (pipe(fds) != 0) return fail("launch_failed");
    (void)fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    char pidbuf[32];
    std::snprintf(pidbuf, sizeof(pidbuf), "%ld", (long)getpid());
    /* sh -c takes $0 then $1: the helper's pid="$1" sees pidbuf. Built before
     * fork so the child performs only async-signal-safe calls. */
    const char *argv[] = { "/bin/sh", "-c", script.c_str(), "mivara-helper",
                           pidbuf, nullptr };
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return fail("launch_failed");
    }
    if (pid == 0) {
        close(fds[0]);
        (void)setsid();
        execve("/bin/sh", const_cast<char *const *>(argv),
               const_cast<char *const *>(envp.data()));
        const char c = 1;
        const ssize_t ignored = write(fds[1], &c, 1);
        (void)ignored;
        _exit(127);
    }
    close(fds[1]);
    char c = 0;
    ssize_t rn = 0;
    do { rn = read(fds[0], &c, 1); } while (rn < 0 && errno == EINTR);
    close(fds[0]);
    if (rn == 1) return fail("launch_failed");
    setDetail("");
    return true;
}

/* Remove packages left by an earlier run. A file younger than a day may be
 * the one the current UI is about to install, so it stays. */
void sweepLinuxUpdates()
{
    std::string dir;
    const char *err = nullptr;
    if (!ensureLinuxUpdatesDir(dir, &err)) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    const time_t now = std::time(nullptr);
    struct dirent *e;
    while ((e = readdir(d)) != nullptr) {
        const std::string name = e->d_name;
        const bool ours = (name.rfind("Mivara-linux-", 0) == 0) ||
                          (name.rfind("mivara_", 0) == 0) ||
                          (name.rfind(".sums-", 0) == 0) ||
                          (name.rfind(".manifest-", 0) == 0) ||
                          name == "install-update.sh";
        if (!ours) continue;
        const std::string p = dir + "/" + name;
        struct stat st;
        if (lstat(p.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (now - st.st_mtime < 86400) continue;
        unlink(p.c_str());
    }
    closedir(d);
}
#endif /* MIVARA_LINUX_UPDATER */

#endif /* _WIN32 */

/* ── signed manifest check ─────────────────────────────────────────────── */
enum ManifestHost { MH_GITHUB, MH_GITEE, MH_SITE };

struct ManifestSource {
    const char *name;
    const char *json_path;
    const char *sig_path;
    const char *json_url;
    const char *sig_url;
    ManifestHost host;
};

const ManifestSource kManifestSources[] = {
    {"github", kManifestGithubPath, kManifestGithubSigPath,
     kManifestGithubUrl, kManifestGithubSigUrl, MH_GITHUB},
    {"gitee", kManifestGiteePath, kManifestGiteeSigPath,
     kManifestGiteeUrl, kManifestGiteeSigUrl, MH_GITEE},
    {"site", kManifestSitePath, kManifestSiteSigPath,
     kManifestSiteUrl, kManifestSiteSigUrl, MH_SITE},
};

struct ManifestCheck {
    bool          ok = false;
    UpdateManifest manifest;
    std::string   source;
    std::string   json;
    std::string   sig;
    std::string   err = "manifest_missing";
    std::string   log;
};

/* Platform key used in latest.json. x86_64/aarch64 tar and deb layouts map to
 * the fixed keys the release script generates; macOS has no in-app asset. */
std::string manifestPlatformKey()
{
#ifdef _WIN32
    return "windows-x86_64";
#elif defined(MIVARA_LINUX_UPDATER)
    if (isDebLayout(exePathReal()))
        return std::string("linux-") + kDebArch + "-deb";
    return std::string("linux-") + kLinuxArch;
#else
    return std::string();
#endif
}

bool fetchManifestPart(const ManifestSource &src, bool signature,
                       std::string &body, const char **err)
{
#ifdef _WIN32
    const std::wstring host = src.host == MH_SITE
                                  ? kSiteHostW
                                  : (src.host == MH_GITEE ? L"gitee.com" : L"github.com");
    return fetchSmallFrom(host, updateHostAllowed,
                          signature ? src.sig_path : src.json_path, body, err);
#else
    HttpReply reply;
    long long got = 0;
    std::string sha;
    const std::string ua = std::string("Mivara-UpdateCheck/") + MIVARA_VERSION;
    return httpGet(signature ? src.sig_url : src.json_url, true, 4000, 8000,
                   signature ? kMaxSignature : kMaxManifest, -1, false, &body,
                   sha, got, reply, ua, err);
#endif
}

bool manifestHardError(const std::string &err)
{
    return err == "signature_missing" || err == "signature_bad" ||
           err == "signature_invalid" || err == "signature_key" ||
           err == "signature_unsupported" || err == "signature_no_key" ||
           err == "manifest_bad" || err == "manifest_rollback" ||
           err == "manifest_conflict";
}

bool transientManifestError(const char *err)
{
    if (!err) return false;
    return !strcmp(err, "net_timeout") || !strcmp(err, "net_connect") ||
           !strcmp(err, "net_dns") || !strcmp(err, "net_reset") ||
           !strcmp(err, "proxy_dns") || !strcmp(err, "proxy_connect") ||
           !strcmp(err, "proxy_auth") || !strcmp(err, "net_other");
}

/* Fetch + verify + parse one source. A manifest and its signature must come
 * from the same source and are never mixed. */
bool fetchAndCheckManifest(const ManifestSource &src, ManifestCheck &out)
{
    std::string json, sig;
    const char *e = nullptr;
    if (!fetchManifestPart(src, false, json, &e)) {
        out.err = (e && !strcmp(e, "not_found")) ? "manifest_missing"
                                                 : (e ? e : "manifest_missing");
        out.log = std::string(src.name) + ":manifest=" + out.err + "[" +
                  t_httpLog + "]; ";
        return false;
    }
    if (!fetchManifestPart(src, true, sig, &e)) {
        out.err = (e && !strcmp(e, "not_found")) ? "signature_missing"
                                                 : (e ? e : "signature_missing");
        out.log = std::string(src.name) + ":signature=" + out.err + "[" +
                  t_httpLog + "]; ";
        return false;
    }
    if (!updateSignatureVerify(json, sig, &e)) {
        out.err = e ? e : "signature_invalid";
        out.log = std::string(src.name) + ":verify=" + out.err + "[" +
                  t_httpLog + "]; ";
        return false;
    }
    UpdateManifest m;
    std::string why;
    if (!updateManifestParse(json, m, why)) {
        out.err = "manifest_bad";
        out.log = std::string(src.name) + ":parse=" + why + "[" + t_httpLog +
                  "]; ";
        return false;
    }
    const std::string seen = seenVersion();
    if (!seen.empty() && updateVersionGreater(seen, m.version)) {
        out.err = "manifest_rollback";
        out.log = std::string(src.name) + ":rollback(seen=" + seen + "); ";
        return false;
    }
    out.ok = true;
    out.manifest = std::move(m);
    out.source = src.name;
    out.json = std::move(json);
    out.sig = std::move(sig);
    out.log = std::string(src.name) + ":ok; ";
    return true;
}

/* Try GitHub, Gitee, then the official site. A valid manifest from any is
 * enough; manifests for the same (highest) version must agree on this
 * platform's SHA-256 and size, otherwise manifest_conflict. Their signed URL
 * lists may differ per mirror. Failure returns an error token with security
 * errors taking precedence over network errors. */
bool checkManifestSources(ManifestCheck &best, std::string &err)
{
    ManifestCheck hits[3];
    int n = 0;
    std::string log, hard_err, net_err;
    for (const ManifestSource &src : kManifestSources) {
        ManifestCheck r;
        if (fetchAndCheckManifest(src, r)) {
            if (n < 3) hits[n++] = std::move(r);
        } else {
            if (manifestHardError(r.err)) {
                if (hard_err.empty()) hard_err = r.err;
            } else if (net_err.empty()) {
                net_err = r.err;
            }
            log += r.log;
        }
    }
    if (n > 0) {
        std::string hit_logs;
        for (int i = 0; i < n; i++) hit_logs += hits[i].log;
        /* Compare before moving: moving a hit empties its manifest, so every
         * later version/hash comparison must happen first. */
        int highest = 0;
        for (int i = 1; i < n; i++)
            if (updateVersionGreater(hits[i].manifest.version,
                                     hits[highest].manifest.version))
                highest = i;
        const std::string best_ver = hits[highest].manifest.version;
        const std::string pk = manifestPlatformKey();
        int pick = -1;
        UpdateManifestAsset ref;
        bool have_ref = false;
        for (int i = 0; i < n; i++) {
            if (hits[i].manifest.version != best_ver) continue;
            UpdateManifestAsset a;
            const bool have = !pk.empty() &&
                              updateManifestAsset(hits[i].manifest, pk, a);
            if (!have) {
                if (pick < 0) pick = i;   /* fallback if none names the platform */
                continue;
            }
            if (have_ref) {
                if (a.sha256 != ref.sha256 || a.size != ref.size) {
                    err = "manifest_conflict";
                    t_httpLog = log + hit_logs + "conflict; ";
                    return false;
                }
            } else {
                ref = a;
                have_ref = true;
                pick = i;
            }
        }
        if (pick < 0) pick = highest;
        best = std::move(hits[pick]);
        /* Collect every source log for diagnostics. */
        best.log = log + hit_logs;
        err.clear();
        t_httpLog = best.log;
        return true;
    }
    err = !hard_err.empty() ? hard_err : (!net_err.empty() ? net_err
                                                           : "manifest_missing");
    t_httpLog = log;
    return false;
}

/* ── Gitee attachment locator ──────────────────────────────────────────── */
/* The signed manifest carries the trusted hash/size and GitHub/site asset
 * URLs. Gitee release attachment IDs are only known after upload, so the
 * publisher writes gitee-assets-<tag>.txt at the Gitee distribution
 * repository root: "filename=https://gitee.com/.../attach_files/<id>/download".
 * The locator is unsigned; it only selects a Gitee-controlled HTTPS URL, and
 * the downloaded bytes must still match the signed SHA-256 and size. */
std::string giteeMapPath(const std::string &tag)
{
    return std::string("/") + MIVARA_GITEE_OWNER + "/" + MIVARA_GITEE_REPO +
           "/raw/" MIVARA_GITEE_RAW_BRANCH "/gitee-assets-" + tag + ".txt";
}

bool fetchGiteeAssetMap(const std::string &tag, std::string &body,
                        const char **err)
{
    const std::string path = giteeMapPath(tag);
#ifdef _WIN32
    return fetchSmallFrom(L"gitee.com", updateGiteeHostAllowed, path, body, err);
#else
    HttpReply reply;
    long long got = 0;
    std::string sha;
    const std::string ua = std::string("Mivara-UpdateCheck/") + MIVARA_VERSION;
    return httpGet(std::string("https://gitee.com") + path, true, 4000, 8000,
                   kMaxGiteeMap, -1, false, &body, sha, got, reply, ua, err);
#endif
}

bool resolveGiteeAssetUrl(const std::string &tag, const std::string &assetName,
                          std::string &urlOut, const char **err)
{
    urlOut.clear();
    std::string body;
    const char *e = nullptr;
    if (!fetchGiteeAssetMap(tag, body, &e)) {
        if (err) *err = e ? e : "bad_response";
        return false;
    }
    if (!updateParseGiteeAssetMap(body, assetName, urlOut)) {
        if (err) *err = "no_gitee_asset";
        return false;
    }
    return true;
}

void finishManifestAvailable(const ManifestCheck &r, bool stale, const char *err)
{
    const UpdateManifest &m = r.manifest;
    UpdateInfo extra;
    extra.from_manifest = true;
    extra.manifest_seen = m.version;
    extra.required = !m.min_supported.empty() &&
                     updateVersionGreater(m.min_supported, MIVARA_VERSION);
    extra.notes = m.notes;

    UpdateManifestAsset asset;
    const std::string platform = manifestPlatformKey();
    const bool have = !platform.empty() &&
                      updateManifestAsset(m, platform, asset);
    extra.installable = have;
    if (have) {
        extra.asset_urls = asset.urls;
        extra.asset_sha256 = asset.sha256;
        extra.asset_size = asset.size;
    }

    setSeenVersionIfHigher(m.version);
    setSource(r.source);
    const std::string detail = stale
        ? (err ? err : "manifest_bad")
        : (have ? std::string() : std::string("no_arch_asset"));
    finishState(UpdateState::Available, detail, false, m.tag, "", "", stale,
                &extra);
}

void finishManifestUpToDate(const ManifestCheck &r)
{
    UpdateInfo extra;
    extra.from_manifest = true;
    extra.manifest_seen = r.manifest.version;
    extra.notes = r.manifest.notes;
    setSeenVersionIfHigher(r.manifest.version);
    setSource(r.source);
    finishState(UpdateState::UpToDate, "", false, "", "", "", false, &extra);
}

/* ── signed-manifest cache (best effort) ───────────────────────────────────
 * The raw bytes and signature are stored in the updater's private directory
 * and re-verified on load, so a local tamper cannot turn into a trusted
 * asset. The cache is what keeps the phase-1 "stale release remains
 * downloadable" behavior without trusting tag-derived URLs. */

#ifdef _WIN32
bool writeCacheFileW(const std::wstring &path, const std::string &data)
{
    const std::wstring tmp = path + L".tmp";
    /* Refuse a pre-planted reparse point/directory at the temp path; only a
     * leftover regular temp file from a crashed write may be removed. */
    const DWORD existing = GetFileAttributesW(tmp.c_str());
    if (existing != INVALID_FILE_ATTRIBUTES) {
        if ((existing & (FILE_ATTRIBUTE_REPARSE_POINT |
                         FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
            !DeleteFileW(tmp.c_str()))
            return false;
    }
    /* CREATE_NEW + OPEN_REPARSE_POINT: the write cannot follow a symlink that
     * appears after the attribute check. Read/write sharing admits
     * lockDownPath's security-descriptor open on the same file. */
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(f, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT |
                                  FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
        !lockDownPath(tmp)) {
        CloseHandle(f);
        DeleteFileW(tmp.c_str());
        return false;
    }
    DWORD wrote = 0;
    const bool ok = WriteFile(f, data.data(), (DWORD)data.size(), &wrote,
                              nullptr) && wrote == (DWORD)data.size();
    FlushFileBuffers(f);
    CloseHandle(f);
    if (!ok || !lockDownPath(tmp)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    /* Replace the final name only with a regular file; a pre-planted link is
     * unlinked as a link (DeleteFileW never follows it) before the rename. */
    const DWORD cur = GetFileAttributesW(path.c_str());
    if (cur != INVALID_FILE_ATTRIBUTES) {
        if ((cur & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            DeleteFileW(tmp.c_str());
            return false;
        }
        if ((cur & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
            !DeleteFileW(path.c_str())) {
            DeleteFileW(tmp.c_str());
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return lockDownPath(path);
}

bool readCacheFileW(const std::wstring &path, std::string &out, size_t max)
{
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) ||
        (attr & FILE_ATTRIBUTE_REPARSE_POINT))
        return false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 ||
        sz.QuadPart > (LONGLONG)max) {
        CloseHandle(f);
        return false;
    }
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    const bool ok = ReadFile(f, &out[0], (DWORD)out.size(), &got, nullptr) &&
                    got == out.size();
    CloseHandle(f);
    return ok;
}

bool saveManifestCache(const std::string &json, const std::string &sig)
{
    std::wstring dir;
    const char *e = nullptr;
    if (!ensureUpdatesDir(dir, &e)) return false;
    return writeCacheFileW(dir + L"\\latest.json", json) &&
           writeCacheFileW(dir + L"\\latest.json.minisig", sig);
}

bool loadManifestCache(std::string &json, std::string &sig)
{
    std::wstring dir;
    const char *e = nullptr;
    if (!ensureUpdatesDir(dir, &e)) return false;
    return readCacheFileW(dir + L"\\latest.json", json, kMaxManifest) &&
           readCacheFileW(dir + L"\\latest.json.minisig", sig, kMaxSignature);
}
#elif defined(MIVARA_LINUX_UPDATER)
bool saveManifestCache(const std::string &json, const std::string &sig)
{
    std::string dir;
    const char *e = nullptr;
    if (!ensureLinuxUpdatesDir(dir, &e)) return false;
    auto put = [&](const char *name, const std::string &data, size_t max) {
        if (data.empty() || data.size() > max) return false;
        const std::string tmp = dir + "/.manifest-" +
                                std::to_string((long)getpid()) + "-" + name;
        const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC |
                                            O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        size_t off = 0;
        bool ok = true;
        while (off < data.size()) {
            const ssize_t w = write(fd, data.data() + off, data.size() - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (close(fd) != 0) ok = false;
        if (!ok) { unlink(tmp.c_str()); return false; }
        if (rename(tmp.c_str(), (dir + "/" + name).c_str()) != 0) {
            unlink(tmp.c_str());
            return false;
        }
        return true;
    };
    return put(kManifestName, json, kMaxManifest) &&
           put(kManifestSigName, sig, kMaxSignature);
}

bool loadManifestCache(std::string &json, std::string &sig)
{
    std::string dir;
    const char *e = nullptr;
    if (!ensureLinuxUpdatesDir(dir, &e)) return false;
    auto get = [&](const char *name, std::string &out, size_t max) {
        const std::string p = dir + "/" + name;
        const int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return false;
        struct stat st;
        if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
            (size_t)st.st_size > max) {
            close(fd);
            return false;
        }
        out.resize((size_t)st.st_size);
        size_t off = 0;
        while (off < out.size()) {
            const ssize_t n = read(fd, &out[off], out.size() - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                close(fd);
                return false;
            }
            if (n == 0) break;
            off += (size_t)n;
        }
        close(fd);
        return off == out.size();
    };
    return get(kManifestName, json, kMaxManifest) &&
           get(kManifestSigName, sig, kMaxSignature);
}
#else
bool saveManifestCache(const std::string &json, const std::string &sig)
{
    (void)json;
    (void)sig;
    return false;
}
bool loadManifestCache(std::string &json, std::string &sig)
{
    (void)json;
    (void)sig;
    return false;
}
#endif

bool loadCachedManifest(ManifestCheck &out, std::string &err)
{
    std::string json, sig;
    if (!loadManifestCache(json, sig)) { err = "manifest_missing"; return false; }
    const char *e = nullptr;
    if (!updateSignatureVerify(json, sig, &e)) {
        err = e ? e : "signature_invalid";
        return false;
    }
    UpdateManifest m;
    std::string why;
    if (!updateManifestParse(json, m, why)) { err = "manifest_bad"; return false; }
    const std::string seen = seenVersion();
    if (!seen.empty() && updateVersionGreater(seen, m.version)) {
        err = "manifest_rollback";
        return false;
    }
    out.ok = true;
    out.manifest = std::move(m);
    out.source = "cache";
    out.json = std::move(json);
    out.sig = std::move(sig);
    out.log = "cache:ok; ";
    return true;
}

/* ── worker bodies ───────────────────────────────────────────────────────── */
/* One retry, only for errors that are demonstrably transient: measured on this
 * machine, github.com direct reachability fails roughly one request in two
 * during bad windows while succeeding milliseconds later. A bad response or a
 * bad version must NOT be retried - that is a decision, not a hiccup. */
bool transientNetError(const char *err)
{
    if (!err) return false;
    return !strcmp(err, "net_timeout") || !strcmp(err, "net_connect") ||
           !strcmp(err, "net_dns");
}

void workerCheck()
{
    t_httpLog.clear();
    ManifestCheck best;
    std::string err;
    bool ok = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (s_abort) {
            finishState(UpdateState::Failed, "aborted", false, "");
            return;
        }
        err.clear();
        ok = checkManifestSources(best, err);
        if (ok || !transientManifestError(err.c_str())) break;
        if (attempt == 0) {
#ifdef _WIN32
            Sleep(500);
#else
            usleep(500000);
#endif
        }
    }

    if (ok) {
        const bool newer =
            updateVersionGreater(best.manifest.version, MIVARA_VERSION);
        setCachedTag(newer ? best.manifest.tag : std::string());
        /* Keep the verified bytes so a later refresh failure can still offer
         * this release without trusting tag-derived metadata. */
        saveManifestCache(best.json, best.sig);
        t_httpLog = best.log;
        if (newer)
            finishManifestAvailable(best, false, nullptr);
        else
            finishManifestUpToDate(best);
        return;
    }

    if (s_abort) {
        finishState(UpdateState::Failed, "aborted", false, "");
        return;
    }

    const std::string manifest_log = t_httpLog;

    /* Last known good manifest: re-verified from the private cache. */
    ManifestCheck cached;
    std::string cache_err;
    if (loadCachedManifest(cached, cache_err) &&
        updateVersionGreater(cached.manifest.version, MIVARA_VERSION)) {
        t_httpLog = manifest_log + " cache:ok; source_error=" + err;
        finishManifestAvailable(cached, true, err.c_str());
        return;
    }

    /* A tag from an earlier check has no signed asset metadata: display it
     * as stale, but 打开下载页 is the only action. */
    const std::string tag_only = cachedTag();
    const std::string seen = seenVersion();
    if (!tag_only.empty() && updateVersionGreater(tag_only, MIVARA_VERSION) &&
        (seen.empty() || !updateVersionGreater(seen, tag_only))) {
        t_httpLog = manifest_log + " cache=tag-only " + tag_only;
        finishState(UpdateState::Available, err, false, tag_only, "", "", true);
        return;
    }

    /* The legacy 302 check is a diagnostic only: it can tell the user a newer
     * release exists, but it never authorizes an in-app install. */
    std::string legacy_tag;
    const char *legacy_err = nullptr;
    const bool legacy_ok = checkLatest(legacy_tag, &legacy_err);
    t_httpLog = manifest_log + "; legacy=" +
                (legacy_ok ? legacy_tag : (legacy_err ? legacy_err : "?"));
    if (legacy_ok && updateVersionGreater(legacy_tag, MIVARA_VERSION))
        finishState(UpdateState::Failed, "manifest_unverified", false,
                    legacy_tag);
    else
        finishState(UpdateState::Failed, err, false, "");
}

#ifdef _WIN32
/* A failure worth retrying against the other source. A hash mismatch never
 * qualifies: that is the integrity check talking, and switching origins must
 * not paper over it. */
bool sourceRetryWorthy(const char *err)
{
    if (!err) return true;
    if (transientNetError(err)) return true;
    return !strcmp(err, "net_slow") || !strcmp(err, "not_found") ||
           !strcmp(err, "no_sums");
}

void workerDownload(std::string tag)
{
    const char *err = nullptr;
    t_httpLog.clear();

    if (!validTagChars(tag)) {
        finishState(UpdateState::Failed, "bad_version", true, tag);
        return;
    }
    std::wstring dir;
    if (!ensureUpdatesDir(dir, &err)) {
        finishState(UpdateState::Failed, err ? err : "file_io", true, tag);
        return;
    }

    const std::wstring fileW = dir + L"\\Mivara-Setup-" + u82w(stripV(tag)) + L".exe";

    /* Signed-manifest path: the URL/hash/size come from the verified
     * manifest, never from tag guessing or a same-origin sums file. */
    const UpdateInfo ui = updateGetInfo();
    if (ui.from_manifest) {
        if (!ui.installable || ui.asset_urls.empty() ||
            !isHex64(ui.asset_sha256) || ui.asset_size <= 0) {
            finishState(UpdateState::Failed, "no_arch_asset", true, tag);
            return;
        }
        std::string lastErr = "net_other";
        std::string mismatchErr;
        std::string dl_log;
        bool hardStop = false;
        bool giteeResolved = false, giteeTried = false, giteeOk = false;
        std::string giteeUrl;

        auto tryUrl = [&](const std::string &url) -> bool {
            if (s_abort) return false;
            std::string host, path;
            INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
            if (!splitHttpsUrl(url, host, path, port)) {
                lastErr = "bad_response";
                dl_log += "url=" + logUrl(url) + " err=bad_url; ";
                return false;
            }
            std::string sha;
            long long got = 0;
            const char *e = nullptr;
            const bool dl = fetchAssetToFileFrom(u82w(host), updateHostAllowed,
                                                 path, fileW, sha, got, &e, port);
            dl_log += "url=" + logUrl(url) + " err=" +
                      (dl ? "ok" : (e ? e : "?")) + "; ";
            if (dl && got == ui.asset_size &&
                lower(sha) == lower(ui.asset_sha256)) {
                t_httpLog = dl_log;
                finishState(UpdateState::Downloaded, "", true, tag,
                            w2u8(fileW), lower(ui.asset_sha256));
                return true;
            }
            if (dl) {
                if (mismatchErr.empty())
                    mismatchErr = (got != ui.asset_size) ? "size_mismatch"
                                                         : "hash_mismatch";
            } else if (e) {
                lastErr = e;
                if (!strcmp(e, "file_io") || !strcmp(e, "too_big"))
                    hardStop = true;
            }
            DeleteFileW(fileW.c_str());
            return false;
        };
        auto tryGitee = [&]() -> bool {
            if (giteeTried) return false;
            giteeTried = true;
            if (!giteeResolved) {
                giteeResolved = true;
                const char *ge = nullptr;
                giteeOk = resolveGiteeAssetUrl(tag, kAssetName, giteeUrl, &ge);
                dl_log += "gitee_map=" +
                          std::string(giteeOk ? "ok" : (ge ? ge : "?")) + "; ";
            }
            if (!giteeOk) return false;
            return tryUrl(giteeUrl);
        };

        const bool preferGitee = (ui.source == "gitee");
        bool finished = preferGitee && tryGitee();
        for (const std::string &url : ui.asset_urls) {
            if (finished || s_abort || hardStop) break;
            std::string host;
            /* Normal order: GitHub URL(s), then the Gitee mirror, then the
             * official-site mirror. When the Gitee manifest was the one that
             * answered the check, try Gitee first. */
            if (!preferGitee && updateUrlAllowed(url, &host) &&
                updateSiteHostAllowed(host)) {
                if (tryGitee()) { finished = true; break; }
                if (hardStop) break;
            }
            if (tryUrl(url)) { finished = true; break; }
        }
        if (!finished && !s_abort && !hardStop) finished = tryGitee();
        if (finished) return;
        DeleteFileW(fileW.c_str());
        t_httpLog = dl_log;
        if (s_abort || lastErr == "aborted")
            finishState(UpdateState::Available, "cancelled", true, tag);
        else
            finishState(UpdateState::Failed,
                        !mismatchErr.empty() ? mismatchErr : lastErr, true, tag);
        return;
    }

    const bool siteFirst = (currentSource() == "site");
    std::string lastErr = "internal";

    /* One source, end to end: its sums file anchors the hash, its asset is the
     * one hashed. The two origins are never mixed for a single attempt. */
    auto attemptSource = [&](bool useSite) -> bool {
        std::string sums, expect;
        const char *e = nullptr;
        const bool sumsOk = useSite ? fetchSiteSmall(kSiteSums, sums, &e)
                                    : fetchSmall(sumsPathFor(tag), sums, &e);
        if (s_abort) return false;
        if (!sumsOk) {
            lastErr = (!e || !strcmp(e, "not_found")) ? "no_sums" : e;
            return false;
        }
        if (!updateParseSha256Sums(sums, kAssetName, expect)) {
            lastErr = "no_sums";
            return false;
        }

        /* one transient retry per source; no resume, so it restarts */
        std::string sha;
        long long got = 0;
        bool dlOk = false;
        for (int attempt = 0; attempt < 2; attempt++) {
            if (s_abort) return false;
            e = nullptr;
            sha.clear();
            got = 0;
            dlOk = useSite ? siteFetchAssetToFile(fileW, sha, got, &e)
                           : fetchAssetToFile(assetPathFor(tag), fileW, sha, got, &e);
            if (dlOk || !transientNetError(e)) break;
            DeleteFileW(fileW.c_str());
            if (attempt == 0) Sleep(500);
        }
        if (!dlOk) {
            DeleteFileW(fileW.c_str());
            lastErr = e ? e : "internal";
            return false;
        }
        if (lower(sha) != lower(expect)) {
            DeleteFileW(fileW.c_str());
            lastErr = "hash_mismatch";
            return false;
        }
        finishState(UpdateState::Downloaded, "", true, tag, w2u8(fileW), lower(expect));
        return true;
    };

    bool done = attemptSource(siteFirst);
    if (!done && !s_abort && sourceRetryWorthy(lastErr.c_str())) {
        /* Switching to the site is allowed only for the same release, so its
         * manifest has to name the tag we are installing. Switching back to
         * GitHub needs no check: its URL is built from this exact tag. */
        const char *merr = nullptr;
        if (siteFirst || siteVersionIs(tag, &merr)) done = attemptSource(!siteFirst);
    }
    if (done) return;

    DeleteFileW(fileW.c_str());
    if (s_abort) finishState(UpdateState::Available, "cancelled", true, tag);
    else         finishState(UpdateState::Failed, lastErr.c_str(), true, tag);
}
#elif defined(MIVARA_LINUX_UPDATER)
void workerDownload(std::string tag)
{
    const char *err = nullptr;
    t_httpLog.clear();

    if (!validTagChars(tag)) {
        finishState(UpdateState::Failed, "bad_version", true, tag);
        return;
    }
    std::string dir;
    if (!ensureLinuxUpdatesDir(dir, &err)) {
        finishState(UpdateState::Failed, err ? err : "file_io", true, tag);
        return;
    }

    const std::string assetName = linuxAssetName();

    /* Signed-manifest path: URL/hash/size come from the verified manifest. */
    const UpdateInfo ui = updateGetInfo();
    if (ui.from_manifest) {
        if (!ui.installable || ui.asset_urls.empty() ||
            !isHex64(ui.asset_sha256) || ui.asset_size <= 0) {
            finishState(UpdateState::Failed, "no_arch_asset", true, tag);
            return;
        }
        const std::string file = dir + "/" + assetName;
        std::string lastErr = "net_other";
        std::string mismatchErr;
        std::string dl_log;
        bool hardStop = false;
        bool giteeResolved = false, giteeTried = false, giteeOk = false;
        std::string giteeUrl;

        auto tryUrl = [&](const std::string &url) -> bool {
            if (s_abort) return false;
            std::string sha;
            long long got = 0;
            const char *e = nullptr;
            dl_log += "url=" + logUrl(url) + " ";
            const bool dl = fetchLinuxAssetToFile(url, file, sha, got, &e);
            dl_log += t_httpLog + "; ";
            if (dl && got == ui.asset_size &&
                lower(sha) == lower(ui.asset_sha256)) {
                t_httpLog = dl_log;
                finishState(UpdateState::Downloaded, "", true, tag, file,
                            lower(ui.asset_sha256));
                return true;
            }
            if (dl) {
                if (mismatchErr.empty())
                    mismatchErr = (got != ui.asset_size) ? "size_mismatch"
                                                         : "hash_mismatch";
            } else if (e) {
                lastErr = e;
                if (!strcmp(e, "file_io") || !strcmp(e, "too_big"))
                    hardStop = true;
            }
            unlink(file.c_str());
            return false;
        };
        auto tryGitee = [&]() -> bool {
            if (giteeTried) return false;
            giteeTried = true;
            if (!giteeResolved) {
                giteeResolved = true;
                const char *ge = nullptr;
                giteeOk = resolveGiteeAssetUrl(tag, assetName, giteeUrl, &ge);
                dl_log += "gitee_map=" +
                          std::string(giteeOk ? "ok" : (ge ? ge : "?")) +
                          " [" + t_httpLog + "]; ";
            }
            if (!giteeOk) return false;
            return tryUrl(giteeUrl);
        };

        const bool preferGitee = (ui.source == "gitee");
        bool finished = preferGitee && tryGitee();
        for (const std::string &url : ui.asset_urls) {
            if (finished || s_abort || hardStop) break;
            std::string host;
            /* Normal order: GitHub URL(s), then the Gitee mirror, then the
             * official-site mirror. When the Gitee manifest answered the
             * check, try Gitee first. */
            if (!preferGitee && updateUrlAllowed(url, &host) &&
                updateSiteHostAllowed(host)) {
                if (tryGitee()) { finished = true; break; }
                if (hardStop) break;
            }
            if (tryUrl(url)) { finished = true; break; }
        }
        if (!finished && !s_abort && !hardStop) finished = tryGitee();
        if (finished) return;
        unlink(file.c_str());
        t_httpLog = dl_log;
        if (s_abort)
            finishState(UpdateState::Available, "cancelled", true, tag);
        else
            finishState(UpdateState::Failed,
                        !mismatchErr.empty() ? mismatchErr : lastErr, true, tag);
        return;
    }

    const std::string sumsUrl = linuxDownloadUrl(tag, kLinuxSumsName);
    const std::string assetUrl = linuxDownloadUrl(tag, assetName);

    /* 1. hash anchor first — without it we never execute anything. The
     * checksum file also tells us whether this architecture's package exists,
     * so an unsupported arch fails before a 25 MB download. */
    std::string sums, expect;
    bool sumsOk = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (s_abort) { finishState(UpdateState::Available, "cancelled", true, tag); return; }
        err = nullptr;
        sumsOk = fetchLinuxSmall(sumsUrl, sums, &err);
        if (sumsOk || !transientNetError(err)) break;
        if (attempt == 0) usleep(500000);
    }
    if (!sumsOk) {
        /* a cancel that lands here is still a clean cancel, not a failure */
        if (s_abort) { finishState(UpdateState::Available, "cancelled", true, tag); return; }
        const bool missing = (!err || !strcmp(err, "not_found"));
        finishState(UpdateState::Failed, missing ? "no_sums" : err, true, tag);
        return;
    }
    if (!updateParseSha256Sums(sums, assetName, expect)) {
        finishState(UpdateState::Failed, "no_arch_asset", true, tag);
        return;
    }
    if (s_abort) { finishState(UpdateState::Available, "cancelled", true, tag); return; }

    /* 2. download + hash (one retry on a transient network error) */
    const std::string file = dir + "/" + assetName;
    std::string sha;
    long long got = 0;
    bool dlOk = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (s_abort) { finishState(UpdateState::Available, "cancelled", true, tag); return; }
        err = nullptr;
        sha.clear();
        got = 0;
        dlOk = fetchLinuxAssetToFile(assetUrl, file, sha, got, &err);
        if (dlOk || !transientNetError(err)) break;
        unlink(file.c_str());
        if (attempt == 0) usleep(500000);
    }
    if (!dlOk) {
        unlink(file.c_str());
        if (s_abort) finishState(UpdateState::Available, "cancelled", true, tag);
        else         finishState(UpdateState::Failed, err ? err : "internal", true, tag);
        return;
    }

    /* 3. content verification */
    if (lower(sha) != lower(expect)) {
        unlink(file.c_str());
        finishState(UpdateState::Failed, "hash_mismatch", true, tag);
        return;
    }
    if (s_abort) { finishState(UpdateState::Available, "cancelled", true, tag); return; }
    finishState(UpdateState::Downloaded, "", true, tag, file, lower(expect));
}
#endif

void threadMain(bool download, std::string tag)
{
#if defined(_WIN32) || defined(MIVARA_LINUX_UPDATER)
    if (download) { workerDownload(tag); return; }
#endif
    (void)download;
    (void)tag;
    workerCheck();
}

bool startWorker(bool download, const std::string &tag,
                 const std::string &source = "github")
{
    bool expected = false;
    if (!s_running.compare_exchange_strong(expected, true)) return false;
    if (s_worker.th.joinable()) s_worker.th.join();
    s_abort = false;
    s_done = false;
    s_percent = -1;
    s_launched = false;
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        const UpdateInfo prev = s_info;
        s_info = UpdateInfo{};
        s_info.state = download ? UpdateState::Downloading : UpdateState::Checking;
        s_info.is_download = download;
        s_info.remote_tag = tag;
        s_info.version = stripV(tag);
        /* A download keeps the origin the check chose; a fresh check starts on
         * GitHub and may switch. */
        s_source = download ? (source.empty() ? "github" : source) : "github";
        s_info.source = s_source;
        if (download) {
            s_dl_urls = prev.asset_urls;
            s_dl_sha = prev.asset_sha256;
            s_dl_size = prev.asset_size;
            s_dl_from_manifest = prev.from_manifest;
            s_dl_installable = prev.installable;
            s_dl_required = prev.required;
            s_dl_notes = prev.notes;
            s_dl_seen = prev.manifest_seen;
            s_info.from_manifest = s_dl_from_manifest;
            s_info.installable = s_dl_installable;
            s_info.required = s_dl_required;
            s_info.asset_urls = s_dl_urls;
            s_info.asset_sha256 = s_dl_sha;
            s_info.asset_size = s_dl_size;
            s_info.notes = s_dl_notes;
            s_info.manifest_seen = s_dl_seen;
        } else {
            s_dl_urls.clear();
            s_dl_sha.clear();
            s_dl_size = 0;
            s_dl_from_manifest = false;
            s_dl_installable = false;
            s_dl_required = false;
            s_dl_notes.clear();
            s_dl_seen.clear();
        }
    }
    try {
        s_worker.th = std::thread(threadMain, download, tag);
    } catch (const std::system_error &) {
        {
            std::lock_guard<std::mutex> lk(s_mtx);
            s_info = UpdateInfo{};
            s_info.state = UpdateState::Failed;
            s_info.is_download = download;
            s_info.detail = "internal";
            if (download) {
                s_info.remote_tag = tag;
                s_info.version = stripV(tag);
                s_info.from_manifest = s_dl_from_manifest;
                s_info.installable = s_dl_installable;
                s_info.required = s_dl_required;
                s_info.asset_urls = s_dl_urls;
                s_info.asset_sha256 = s_dl_sha;
                s_info.asset_size = s_dl_size;
                s_info.notes = s_dl_notes;
                s_info.manifest_seen = s_dl_seen;
            }
        }
        s_running = false;
        s_done = true;   /* still deliver the failure through updateTake() */
        return false;
    }
    return true;
}

} // namespace

/* ── public API ──────────────────────────────────────────────────────────── */
bool updateDownloadSupported()
{
#if defined(_WIN32) || defined(MIVARA_LINUX_UPDATER)
    return true;
#else
    return false;
#endif
}

std::string updateErrorText(const std::string &detail)
{
    if (detail == "winhttp_init")   return "初始化失败";
    if (detail == "net_dns")        return "DNS 解析失败";
    if (detail == "net_connect")    return "无法连接服务器";
    if (detail == "net_timeout")    return "请求超时";
    if (detail == "net_slow")       return "下载速度过慢";
    if (detail == "net_tls")        return "安全连接失败";
    if (detail == "net_reset")      return "连接被重置";
    if (detail == "net_other")      return "网络错误";
    if (detail == "proxy_dns")      return "代理服务器地址解析失败";
    if (detail == "proxy_connect")  return "无法连接代理服务器";
    if (detail == "proxy_auth")     return "代理服务器需要认证";
    if (detail == "proxy_config")   return "代理设置无效";
    if (detail == "redirect_bad")   return "重定向地址不安全";
    if (detail == "redirect_too_many") return "重定向次数过多";
    if (detail == "http_403")       return "服务器拒绝访问（403）";
    if (detail == "http_429")       return "请求过于频繁（429）";
    if (detail == "http_4xx")       return "服务器返回错误（4xx）";
    if (detail == "http_5xx")       return "服务器暂时不可用（5xx）";
    if (detail == "manifest_missing") return "未找到更新清单（请打开下载页）";
    if (detail == "manifest_bad")   return "更新清单格式异常";
    if (detail == "manifest_unverified") return "无法验证更新信息（请打开下载页）";
    if (detail == "manifest_rollback") return "更新清单版本回退（已拒绝）";
    if (detail == "manifest_conflict") return "多个更新源的清单不一致（已拒绝）";
    if (detail == "signature_missing") return "未找到更新签名";
    if (detail == "signature_bad")  return "更新签名格式异常";
    if (detail == "signature_invalid") return "更新签名校验失败";
    if (detail == "signature_key")  return "更新签名密钥不匹配";
    if (detail == "signature_unsupported") return "更新签名算法不支持";
    if (detail == "signature_no_key") return "未配置更新签名公钥";
    if (detail == "bad_response")   return "服务器响应异常";
    if (detail == "bad_version")    return "版本号格式异常";
    if (detail == "not_found")      return "下载地址不存在（请用浏览器下载）";
    if (detail == "no_sums")        return "未找到校验文件（请用浏览器下载）";
    if (detail == "no_arch_asset")  return "当前架构暂无安装包（请用浏览器下载）";
    if (detail == "size_mismatch")  return "下载不完整";
    if (detail == "hash_mismatch")  return "校验失败，安装包已删除";
    if (detail == "too_big")        return "响应数据过大";
    if (detail == "file_io")        return "文件读写失败";
    if (detail == "launch_failed")  return "启动安装程序失败，请重试";
    if (detail == "no_curl")        return "未找到 curl";
    if (detail == "no_pkexec")      return "未找到 pkexec，无法提权安装";
    if (detail == "no_apt")         return "未找到 apt-get，无法安装";
    if (detail == "no_tar")         return "未找到 tar，无法解压安装包";
    if (detail == "aborted")        return "已取消";
    return "内部错误";
}

void updateSetProxy(const std::string &proxy)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    s_proxy = proxy;
}

void updateSetCachedResult(const std::string &tag)
{
    setCachedTag(tag);
}

void updateSetSeenVersion(const std::string &version)
{
    const std::string v = stripV(version);
    std::lock_guard<std::mutex> lk(s_mtx);
    s_seenVersion = (updateVersionValid(v) && validTagChars(v))
                        ? v : std::string();
}

bool updateCheckStart()
{
    return startWorker(false, std::string());
}

bool updateDownloadStart()
{
#if defined(_WIN32) || defined(MIVARA_LINUX_UPDATER)
    UpdateInfo ui = updateGetInfo();
    /* Available: the normal path. Failed after a download attempt: 「重试」
     * restarts the download for the same tag instead of forcing a re-check. */
    const bool retry = (ui.state == UpdateState::Failed && ui.is_download);
    if (ui.state != UpdateState::Available && !retry) return false;
    /* Only a verified manifest asset (or a preserved download retry) may be
     * downloaded. A legacy tag with no signed metadata is display-only. */
    if (!ui.installable) return false;
    if (!validTagChars(ui.remote_tag)) return false;
    return startWorker(true, ui.remote_tag, ui.source);
#else
    return false;
#endif
}

void updateDownloadCancel()
{
    s_abort = true;
    cancelActiveRequest();
}

bool updateTake(UpdateInfo &out)
{
    if (!s_done.exchange(false)) return false;
    std::lock_guard<std::mutex> lk(s_mtx);
    out = s_info;
    return true;
}

UpdateInfo updateGetInfo()
{
    std::lock_guard<std::mutex> lk(s_mtx);
    return s_info;
}

int updateProgress()
{
    return s_percent.load();
}

void updateJoin()
{
    s_abort = true;
    cancelActiveRequest();       /* unblock an in-flight receive right away */
    if (s_worker.th.joinable()) s_worker.th.join();
}

void updateStartupSweep()
{
#ifdef _WIN32
    std::string dir = updatesDirUtf8();
    if (dir.empty()) return;
    std::wstring wdir = u82w(dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((wdir + L"\\Mivara-Setup-*.exe").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER nowU, wU;
    nowU.LowPart = now.dwLowDateTime;
    nowU.HighPart = now.dwHighDateTime;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        wU.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        wU.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        /* a fresh file may belong to an installer the user is running now */
        if (nowU.QuadPart >= wU.QuadPart &&
            (nowU.QuadPart - wU.QuadPart) / 10000000ULL < 600)
            continue;
        DeleteFileW((wdir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#elif defined(MIVARA_LINUX_UPDATER)
    sweepLinuxUpdates();
#endif
}

bool updateOpenReleasePage()
{
#ifdef _WIN32
    /* This process runs elevated (VDD manifest). Launching the browser
     * directly would hand it the admin token, so hand off through
     * explorer.exe, which runs at medium integrity and forwards to the
     * default browser. The executable is named by its FULL path: a bare
     * "explorer.exe" would be resolved from the current directory first and a
     * planted copy there would run with this process's admin token. The URL is
     * a compile-time constant. */
    wchar_t windir[MAX_PATH] = {0};
    if (!GetWindowsDirectoryW(windir, MAX_PATH) || !windir[0]) return false;
    std::wstring exe = std::wstring(windir) + L"\\explorer.exe";
    std::string args = std::string("\"") + kLatestUrl + "\"";
    std::wstring wargs = u82w(args);
    HINSTANCE r = ShellExecuteW(nullptr, L"open", exe.c_str(), wargs.c_str(), nullptr,
                                SW_SHOWNORMAL);
    return (INT_PTR)r > 32;
#else
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        execlp("xdg-open", "xdg-open", kLatestUrl, (char *)nullptr);
        execlp("open", "open", kLatestUrl, (char *)nullptr);
        _exit(127);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return false;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
#endif
}

#ifdef _WIN32
static bool hashFileHandle(HANDLE f, std::string &hex_out)
{
    Sha256 h;
    if (!h.init()) return false;
    LARGE_INTEGER zero = {};
    if (!SetFilePointerEx(f, zero, nullptr, FILE_BEGIN)) return false;
    std::vector<unsigned char> buf(64 * 1024);
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(f, buf.data(), (DWORD)buf.size(), &read, nullptr)) return false;
        if (read == 0) break;
        h.update(buf.data(), read);
    }
    return h.finish(hex_out);
}
#endif

bool updateLaunchInstaller()
{
#ifdef _WIN32
    if (s_launched) return false;
    UpdateInfo ui = updateGetInfo();
    if (ui.state != UpdateState::Downloaded || ui.install_path.empty() || ui.sha256.empty())
        return false;
    const std::wstring wpath = u82w(ui.install_path);
    HANDLE f = INVALID_HANDLE_VALUE;
    const auto reject = [&](const char *reason) {
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        DeleteFileW(wpath.c_str());
        finishState(UpdateState::Failed, reason, true, ui.remote_tag);
        return false;
    };
    const DWORD attr = GetFileAttributesW(wpath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) ||
        (attr & FILE_ATTRIBUTE_REPARSE_POINT) || !lockDownPath(wpath))
        return reject("file_io");
    f = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (f == INVALID_HANDLE_VALUE) return reject("file_io");
    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(f, &info) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) return reject("file_io");
    std::string hex;
    if (!hashFileHandle(f, hex) || lower(hex) != lower(ui.sha256))
        return reject("hash_mismatch");
    /* Silent update: no wizard and no task page. The shortcut and both VDD
       tasks are explicitly deselected so an update never recreates a shortcut
       the user removed or forces a driver reinstall. mivaraupdate=1 tells
       Mivara.iss this is the app's own update: it still auto-updates an older
       bundled VDD driver (unattended winget setups skip VDD) and relaunches
       the updated app when Setup finishes. */
    const std::wstring wargs = u82w(
        "/SP- /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /CLOSEAPPLICATIONS "
        "/MERGETASKS=\"!desktopicon,!installvdd,!reinstallvdd\" /mivaraupdate=1");
    /* The handle denies write/delete sharing until ShellExecute returns, and
       the protected owner/DACL keeps it locked after the hand-over. */
    HINSTANCE r = ShellExecuteW(nullptr, L"open", wpath.c_str(), wargs.c_str(), nullptr,
                                SW_SHOWNORMAL);
    CloseHandle(f);
    if ((INT_PTR)r <= 32) {
        setDetail("launch_failed");
        return false;
    }
    s_launched = true;
    setDetail("");
    return true;
#elif defined(MIVARA_LINUX_UPDATER)
    return launchLinuxInstaller();
#else
    return false;
#endif
}

/* ── pure helpers ────────────────────────────────────────────────────────── */
bool updateParseReleaseLocation(const std::string &location, std::string &tag_out)
{
    const std::string prefix = kTagPrefix;
    if (location.size() <= prefix.size() + 2) return false;
    if (location.compare(0, prefix.size(), prefix) != 0) return false;
    std::string rest = location.substr(prefix.size());
    if (rest[0] != 'v') return false;
    std::string ver = rest.substr(1);
    int parts[4], n = 0;
    if (!parseVersion(ver, parts, n)) return false;
    if (!validTagChars(rest)) return false;
    tag_out = rest;
    return true;
}

bool updateParseSiteManifest(const std::string &text, std::string &version_out)
{
    version_out.clear();
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                                 line.back() == '\t'))
            line.pop_back();
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos || line[b] == '#') continue;
        const size_t eq = line.find('=', b);
        if (eq == std::string::npos) continue;
        std::string key = lower(line.substr(b, eq - b));
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        if (key != "version") continue;
        std::string value = line.substr(eq + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            value.erase(value.begin());
        if (!value.empty() && (value[0] == 'v' || value[0] == 'V')) value.erase(0, 1);
        int parts[4], n = 0;
        if (!parseVersion(value, parts, n) || n < 2) return false;
        if (!validTagChars(value)) return false;
        version_out = value;
        return true;
    }
    return false;
}

bool updateVersionGreater(const std::string &remote_tag, const std::string &current)
{
    return cmpVersion(stripV(remote_tag), current) > 0;
}

bool updateVersionValid(const std::string &version)
{
    int parts[4], n = 0;
    return parseVersion(stripV(version), parts, n);
}

bool updateParseSha256Sums(const std::string &text, const std::string &filename,
                           std::string &hex_out)
{
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                                 line.back() == '\t'))
            line.pop_back();
        if (line.empty()) continue;
        size_t sp = line.find_first_of(" \t");
        if (sp == std::string::npos) continue;
        std::string hash = line.substr(0, sp);
        size_t s2 = line.find_first_not_of(" \t", sp);
        if (s2 == std::string::npos) continue;
        std::string name = line.substr(s2);
        if (name.size() > 1 && name[0] == '*') name = name.substr(1);
        if (isHex64(hash) && name == filename) {
            hex_out = lower(hash);
            return true;
        }
    }
    return false;
}

/* Gitee attachment locator map (gitee-assets-<tag>.txt): one "name=url" line
 * per asset, '#' comment lines ignored. Only HTTPS URLs on Gitee-controlled
 * hosts are accepted; the locator is unsigned and only selects a URL, while
 * the downloaded bytes must still match the signed manifest's SHA-256/size. */
bool updateParseGiteeAssetMap(const std::string &text,
                              const std::string &assetName,
                              std::string &url_out)
{
    url_out.clear();
    if (assetName.empty() || text.empty() ||
        text.size() > (size_t)kMaxGiteeMap)
        return false;
    if (assetName.find('=') != std::string::npos ||
        assetName.find_first_of("\r\n") != std::string::npos)
        return false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() &&
               (line.back() == '\r' || line.back() == ' ' ||
                line.back() == '\t'))
            line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq != assetName.size() ||
            line.compare(0, eq, assetName) != 0)
            continue;
        const std::string url = line.substr(eq + 1);
        if (url.size() <= 8 || url.size() > 2048) return false;
        for (unsigned char c : url)
            if (c <= 0x20 || c == 0x7f) return false;
        std::string host;
        if (!updateUrlAllowed(url, &host) || !updateGiteeHostAllowed(host))
            return false;
        url_out = url;
        return true;
    }
    return false;
}

bool updateFileSha256(const std::string &path, std::string &hex_out)
{
#ifdef _WIN32
    HANDLE f = CreateFileW(u82w(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const bool ok = hashFileHandle(f, hex_out);
    CloseHandle(f);
    return ok;
#elif defined(MIVARA_LINUX_UPDATER)
    return sha256FilePosix(path, hex_out);
#else
    /* Other POSIX builds never download an installer, so there is nothing to
     * hash; the launcher path is Windows/Linux-only. */
    (void)path;
    (void)hex_out;
    return false;
#endif
}

/* ── local diagnostic CLI (never built by the makefile) ─────────────────── */
#ifdef UPDATE_TEST_MAIN
static int s_fail = 0;
static void expect(bool ok, const char *what)
{
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) s_fail++;
}
#ifdef MIVARA_LINUX_UPDATER
/* Used by the Linux download branches, which run on this thread. The worker
 * path (check) carries the log through UpdateInfo::error_log instead. */
static void printHttpLog()
{
    if (!t_httpLog.empty()) std::printf("error_log=%s\n", t_httpLog.c_str());
}
#endif

/* Wait for the worker and print one completion. Returns 0 fresh success,
 * 1 failure, 2 timeout, 3 Available+stale (the refresh failed but a cached
 * newer release is still offered). */
static int waitForCheckResult()
{
    for (int i = 0; i < 200; ++i) {
        UpdateInfo ui;
        if (updateTake(ui)) {
            std::printf("state=%d tag=%s version=%s source=%s stale=%d detail=%s\n",
                        (int)ui.state, ui.remote_tag.c_str(), ui.version.c_str(),
                        ui.source.c_str(), (int)ui.stale, ui.detail.c_str());
            if (!ui.error_log.empty())
                std::printf("error_log=%s\n", ui.error_log.c_str());
            if (ui.stale) return 3;
            return ui.state == UpdateState::Failed ? 1 : 0;
        }
#ifdef _WIN32
        Sleep(100);
#else
        usleep(100000);
#endif
    }
    std::printf("timeout\n");
    return 2;
}
int main(int argc, char **argv)
{
    std::string mode = (argc > 1) ? argv[1] : "unit";
    if (mode == "unit") {
        std::string tag;
        std::string pfx = kTagPrefix;
        expect(updateParseReleaseLocation(pfx + "v0.9.1", tag) && tag == "v0.9.1", "location ok");
        expect(updateParseReleaseLocation(pfx + "v0.9.10", tag) && tag == "v0.9.10", "location two digits");
        expect(!updateParseReleaseLocation("", tag), "location empty");
        expect(!updateParseReleaseLocation("http://github.com/wzy-777/Mivara-Releases/releases/tag/v0.9.1", tag), "location http");
        expect(!updateParseReleaseLocation("https://github.com.evil.com/wzy-777/Mivara-Releases/releases/tag/v0.9.1", tag), "location lookalike host");
        expect(!updateParseReleaseLocation(pfx + "v0.9.1/", tag), "location trailing slash");
        expect(!updateParseReleaseLocation(pfx + "v0.9.1?x=1", tag), "location query");
        expect(!updateParseReleaseLocation(pfx + "v01.2.3", tag), "location leading zero");
        expect(!updateParseReleaseLocation(pfx + "v1.2.3.4.5", tag), "location five parts");
        expect(!updateParseReleaseLocation(pfx + "v1.2.x", tag), "location junk");
        expect(!updateParseReleaseLocation(pfx + "v", tag), "location bare v");
        expect(updateParseReleaseLocation(pfx + "v1.2", tag), "location two parts tolerated");
        expect(updateParseReleaseLocation(pfx + "v0.9.1-rc1", tag) && tag == "v0.9.1-rc1", "location pre-release");
        expect(updateVersionGreater("v0.9.10", "0.9.9"), "0.9.10 > 0.9.9");
        expect(!updateVersionGreater("v0.9.1", "0.9.1"), "equal is not greater");
        expect(!updateVersionGreater("v0.9.1-rc1", "0.9.1"), "pre-release of same version is not greater");
        expect(updateVersionGreater("v1.0", "0.9.9"), "1.0 > 0.9.9");
        expect(updateVersionGreater("v0.10.0", "0.9.1"), "0.10.0 > 0.9.1");
        expect(!updateVersionGreater("v0.8.9", "0.9.1"), "older is not greater");
#ifndef _WIN32
        std::string host;
        expect(urlAllowed("https://github.com/x", host) && host == "github.com",
               "redirect github https");
        expect(urlAllowed("https://release-assets.githubusercontent.com/x", host),
               "redirect githubusercontent https");
        expect(urlAllowed("https://gitee.com/Zhiyuan_WZY/Mivara-Releases/raw/master/latest.json", host) &&
                   host == "gitee.com",
               "gitee raw https");
        expect(urlAllowed("https://raw.giteeusercontent.com/Zhiyuan_WZY/Mivara-Releases/raw/master/latest.json?signature=x", host) &&
                   host == "raw.giteeusercontent.com",
               "gitee usercontent redirect");
        expect(!urlAllowed("https://gitee.com.evil.com/x", host),
               "gitee lookalike rejected");
        expect(!urlAllowed("https://evilgitee.com/x", host),
               "gitee suffix lookalike rejected");
        expect(!urlAllowed("http://github.com/x", host), "redirect http rejected");
        expect(!urlAllowed("https://github.com.evil.com/x", host),
               "redirect lookalike rejected");
        expect(!urlAllowed("https://github.com:443@evil.com/x", host),
               "redirect userinfo rejected");
        expect(!urlAllowed("https://evil.com/github.com", host),
               "redirect foreign host rejected");
        expect(!urlAllowed("/relative", host), "redirect relative rejected");
        expect(proxyValueValid(""), "proxy empty");
        expect(proxyValueValid("direct"), "proxy direct");
        expect(proxyValueValid("http://127.0.0.1:7890"), "proxy http");
        expect(proxyValueValid("socks5h://127.0.0.1:1080"), "proxy socks5h");
        expect(proxyValueValid("127.0.0.1:7890"), "proxy host:port");
        expect(!proxyValueValid("http://bad host:1"), "proxy whitespace rejected");
        expect(!proxyValueValid("ftp://127.0.0.1:21"), "proxy scheme rejected");
        expect(!strcmp(mapHttpStatus(404), "not_found"), "http 404 token");
        expect(!strcmp(mapHttpStatus(403), "http_403"), "http 403 token");
        expect(!strcmp(mapHttpStatus(407), "proxy_auth"), "http 407 token");
        expect(!strcmp(mapHttpStatus(429), "http_429"), "http 429 token");
        expect(!strcmp(mapHttpStatus(503), "http_5xx"), "http 5xx token");
        expect(!strcmp(mapHttpStatus(418), "http_4xx"), "http 4xx token");
        expect(updateUrlAllowed("https://mivara.link/downloads/latest.json"),
               "manifest site url allowed");
        expect(updateUrlAllowed("https://gitee.com/Zhiyuan_WZY/Mivara-Releases/releases/attach_files/1/download"),
               "manifest gitee url allowed");
        const std::string manifest =
            "{\"schema\":1,\"version\":\"0.13.0\",\"tag\":\"v0.13.0\","
            "\"min_supported\":\"0.11.0\","
            "\"platforms\":{\"linux-x86_64\":{"
            "\"urls\":[\"https://github.com/x/y\"],"
            "\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
            "\"size\":123}}}";
        UpdateManifest mm;
        std::string why;
        expect(updateManifestParse(manifest, mm, why) && mm.version == "0.13.0" &&
                   mm.platforms.size() == 1,
               "manifest valid");
        expect(updateManifestParse(
                   "{\"schema\":1,\"version\":\"0.13.0\",\"tag\":\"v0.13.0\","
                   "\"platforms\":{\"x\":{\"urls\":[\"https://gitee.com/Zhiyuan_WZY/Mivara-Releases/releases/attach_files/1/download\",\"https://mivara.link/downloads/Mivara-Setup.exe\"],"
                   "\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                   "\"size\":1}}}",
                   mm, why),
               "manifest gitee + site urls");
        expect(!updateManifestParse("{}", mm, why), "manifest empty");
        expect(!updateManifestParse("{\"schema\":1,\"schema\":1}", mm, why),
               "manifest duplicate key");
        expect(!updateManifestParse(
                   "{\"schema\":1,\"version\":\"0.13.0\",\"tag\":\"v0.13.0\","
                   "\"platforms\":{\"x\":{\"urls\":[\"http://github.com/x\"],"
                   "\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                   "\"size\":1}}}",
                   mm, why),
               "manifest http url");
        expect(!updateManifestParse(
                   "{\"schema\":1,\"version\":\"0.13.0\",\"tag\":\"v0.13.0\","
                   "\"platforms\":{\"x\":{\"urls\":[\"https://evil.com/x\"],"
                   "\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                   "\"size\":1}}}",
                   mm, why),
               "manifest foreign host");
        expect(!updateManifestParse(
                   "{\"schema\":1,\"version\":\"0.13.0\",\"tag\":\"v0.13.0\","
                   "\"platforms\":{\"x\":{\"urls\":[\"https://github.com/x\"],"
                   "\"sha256\":\"abc\",\"size\":1}}}",
                   mm, why),
               "manifest bad hash");
        expect(!updateManifestParse(manifest + "x", mm, why), "manifest trailing");
        {
            std::string badmin = manifest;
            const std::string from = "\"min_supported\":\"0.11.0\"";
            const size_t p = badmin.find(from);
            expect(p != std::string::npos, "manifest min fixture");
            if (p != std::string::npos) {
                badmin.replace(p, from.size(), "\"min_supported\":\"0.14.0\"");
                expect(!updateManifestParse(badmin, mm, why),
                       "manifest min > version");
            }
        }
#endif
        {
            std::string host;
            expect(updateUrlAllowed("https://gitee.com/Zhiyuan_WZY/Mivara-Releases/raw/master/latest.json", &host) &&
                       host == "gitee.com",
                   "gitee raw url allowed");
            expect(updateUrlAllowed("https://raw.giteeusercontent.com/Zhiyuan_WZY/Mivara-Releases/raw/master/latest.json?signature=x", &host) &&
                       host == "raw.giteeusercontent.com",
                   "gitee raw redirect allowed");
            expect(!updateUrlAllowed("https://gitee.com.evil.com/x", &host),
                   "gitee lookalike rejected");
            expect(updateUrlAllowed("https://file.gitee.com/x", &host),
                   "gitee subdomain allowed for CDN redirects");
            expect(!updateUrlAllowed("https://evilgitee.com/x", &host),
                   "gitee suffix lookalike rejected");
            UpdateManifest gm;
            std::string gwhy;
            expect(updateManifestParse(
                       "{\"schema\":1,\"version\":\"0.13.0\",\"tag\":\"v0.13.0\","
                       "\"platforms\":{\"x\":{\"urls\":[\"https://gitee.com/Zhiyuan_WZY/Mivara-Releases/releases/attach_files/1/download\"],"
                       "\"sha256\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
                       "\"size\":1}}}",
                       gm, gwhy),
                   "manifest gitee url allowed");
        }
        std::string sv;
        expect(updateParseSiteManifest("version=0.12.5\n", sv) && sv == "0.12.5", "site manifest version");
        expect(updateParseSiteManifest("version=v0.12.5\r\ntag=v0.12.5\r\n", sv) && sv == "0.12.5", "site manifest v + crlf");
        expect(updateParseSiteManifest("# comment\npage=https://x/\nversion=9.9.9\n", sv) && sv == "9.9.9", "site manifest other keys");
        expect(!updateParseSiteManifest("", sv), "site manifest empty");
        expect(!updateParseSiteManifest("version=\n", sv), "site manifest empty value");
        expect(!updateParseSiteManifest("version=1\n", sv), "site manifest one part");
        expect(!updateParseSiteManifest("version=1.x\n", sv), "site manifest junk");
        expect(!updateParseSiteManifest("version=1.2.3?x=1\n", sv), "site manifest query junk");
        expect(!updateParseSiteManifest("version=1.2.3.4.5\n", sv), "site manifest five parts");
        expect(!updateParseSiteManifest("version=01.2.3\n", sv), "site manifest leading zero");
        std::string hex;
        std::string h64(64, 'a');
        expect(updateParseSha256Sums(h64 + "  Mivara-Setup.exe\n", "Mivara-Setup.exe", hex) && hex == h64, "sums plain");
        expect(updateParseSha256Sums("dead\r\n" + h64 + " *Mivara-Setup.exe\r\n", "Mivara-Setup.exe", hex), "sums binary marker + crlf");
        expect(!updateParseSha256Sums(h64 + "  Mivara-Setup-0.9.1.exe\n", "Mivara-Setup.exe", hex), "sums other file");
        expect(!updateParseSha256Sums("abc  Mivara-Setup.exe\n", "Mivara-Setup.exe", hex), "sums short hash");
        std::string gurl;
        const std::string giteeUrl =
            "https://gitee.com/Zhiyuan_WZY/Mivara-Releases/releases/attach_files/42/download";
        expect(updateParseGiteeAssetMap(
                   "# Mivara v0.15.2\nMivara-Setup-0.15.2.exe=" + giteeUrl + "\nMivara-Setup.exe=" + giteeUrl + "\r\n",
                   "Mivara-Setup.exe", gurl) &&
                   gurl == giteeUrl,
               "gitee map lookup");
        expect(!updateParseGiteeAssetMap("Mivara-Setup.exe=https://evil.com/x\n",
                                         "Mivara-Setup.exe", gurl),
               "gitee map foreign host rejected");
        expect(!updateParseGiteeAssetMap("Mivara-Setup.exe=http://gitee.com/x\n",
                                         "Mivara-Setup.exe", gurl),
               "gitee map http rejected");
        expect(!updateParseGiteeAssetMap("Mivara-Setup-0.15.2.exe=" + giteeUrl + "\n",
                                         "Mivara-Setup.exe", gurl),
               "gitee map other asset rejected");
        expect(!updateParseGiteeAssetMap("Mivara-Setup.exe=" + giteeUrl + " x\n",
                                         "Mivara-Setup.exe", gurl),
               "gitee map whitespace rejected");
        std::printf(s_fail ? "FAILURES: %d\n" : "ALL PASS\n", s_fail);
        return s_fail;
    }
    if (mode == "check") {
        /* `check [proxy]` exercises the config path without the GUI;
         * "direct" and a URL behave exactly as config.ini's update_proxy. */
        if (argc > 2) updateSetProxy(argv[2]);
        updateCheckStart();
        return waitForCheckResult();
    }
    if (mode == "cache" && argc > 3) {
        auto read = [](const char *path, std::string &out, size_t max) {
            std::ifstream f(path, std::ios::binary);
            if (!f) return false;
            out.assign(std::istreambuf_iterator<char>(f),
                       std::istreambuf_iterator<char>());
            return f.good() && out.size() <= max;
        };
        std::string json, sig;
        if (!read(argv[2], json, kMaxManifest) ||
            !read(argv[3], sig, kMaxSignature)) {
            std::printf("cannot read %s / %s\n", argv[2], argv[3]);
            return 2;
        }
        const bool saved = saveManifestCache(json, sig);
        std::printf("cache saved=%d\n", (int)saved);
        return saved ? 0 : 1;
    }
    if (mode == "manifest" && argc > 3) {
        auto read = [](const char *path, std::string &out, size_t max) {
            std::ifstream f(path, std::ios::binary);
            if (!f) return false;
            out.assign(std::istreambuf_iterator<char>(f),
                       std::istreambuf_iterator<char>());
            return f.good() && out.size() <= max;
        };
        std::string json, sig;
        if (!read(argv[2], json, kMaxManifest) ||
            !read(argv[3], sig, kMaxSignature)) {
            std::printf("cannot read %s / %s\n", argv[2], argv[3]);
            return 2;
        }
        const char *err = nullptr;
        const bool verified = updateSignatureVerify(json, sig, &err);
        UpdateManifest m;
        std::string why;
        const bool parsed = updateManifestParse(json, m, why);
        std::printf("verify=%d err=%s parse=%d why=%s version=%s tag=%s platforms=%zu\n",
                    (int)verified, err ? err : "-", (int)parsed, why.c_str(),
                    m.version.c_str(), m.tag.c_str(), m.platforms.size());
        UpdateManifestAsset a;
        const std::string pk = manifestPlatformKey();
        if (parsed && !pk.empty() && updateManifestAsset(m, pk, a))
            std::printf("asset[%s] urls=%zu sha=%s size=%lld\n", pk.c_str(),
                        a.urls.size(), a.sha256.c_str(), a.size);
        return verified && parsed ? 0 : 1;
    }
    if (mode == "stale" && argc > 2) {
        /* `stale <cached-tag> [proxy]`: seed the display cache and force a
         * failed refresh (normally with a dead proxy) to exercise the
         * Available+stale path. */
        updateSetCachedResult(argv[2]);
        if (argc > 3) updateSetProxy(argv[3]);
        updateCheckStart();
        return waitForCheckResult() == 3 ? 0 : 1;
    }
#ifdef _WIN32
    if (mode == "site") {
        /* Exercise the official fallback's manifest endpoint only. */
        std::string v;
        const char *err = nullptr;
        const bool ok = siteCheck(v, &err);
        std::printf("site ok=%d version=%s err=%s\n", (int)ok, v.c_str(),
                    err ? err : "-");
        return ok ? 0 : 1;
    }
    if (mode == "site-download" && argc > 2) {
        /* Full fallback path: manifest version, site sums, site asset, hash. */
        const std::string tag = argv[2];
        const char *err = nullptr;
        std::string v;
        if (!siteCheck(v, &err) || v != stripV(tag)) {
            std::printf("site manifest: version=%s want=%s err=%s\n", v.c_str(),
                        stripV(tag).c_str(), err ? err : "mismatch");
            return 1;
        }
        std::string sums, expect;
        if (!fetchSiteSmall(kSiteSums, sums, &err) ||
            !updateParseSha256Sums(sums, kAssetName, expect)) {
            std::printf("site sums failed: %s\n", err ? err : "no_sums");
            return 1;
        }
        std::wstring dir;
        const char *td = getenv("MIVARA_UPD_TEST_DIR");
        if (td && *td) dir = u82w(td);
        else if (!ensureUpdatesDir(dir, &err)) {
            std::printf("dir failed: %s\n", err ? err : "?");
            return 1;
        }
        const std::wstring fileW = dir + L"\\site-probe-" + u82w(stripV(tag)) + L".exe";
        std::string sha;
        long long got = 0;
        const bool ok = siteFetchAssetToFile(fileW, sha, got, &err);
        std::printf("site download ok=%d bytes=%lld sha256=%s expect=%s err=%s\n",
                    (int)ok, got, sha.c_str(), expect.c_str(), err ? err : "-");
        return (ok && lower(sha) == lower(expect)) ? 0 : 1;
    }
#endif
    if (mode == "download" && argc > 2) {
        std::string tag = argv[2];
#ifdef _WIN32
        std::wstring dir;
        const char *err = nullptr;
        /* test-only escape hatch: the production directory is admin-only by
         * design, so an unelevated test run cannot write into it */
        const char *td = getenv("MIVARA_UPD_TEST_DIR");
        if (td && *td) dir = u82w(td);
        else if (!ensureUpdatesDir(dir, &err)) { std::printf("dir failed: %s\n", err); return 1; }
        std::wstring f = dir + L"\\probe-" + u82w(stripV(tag)) + L".exe";
        std::string sha;
        long long got = 0;
        bool ok = fetchAssetToFile(assetPathFor(tag), f, sha, got, &err);
        std::printf("download ok=%d bytes=%lld sha256=%s err=%s\n", (int)ok, got,
                    sha.c_str(), err ? err : "-");
        return ok ? 0 : 1;
#elif defined(MIVARA_LINUX_UPDATER)
        /* `download <tag> [asset]` lets a test fetch any published asset (the
         * running arch's package by default) without touching the GUI state. */
        const char *td = getenv("MIVARA_UPD_TEST_DIR");
        std::string dir;
        const char *err = nullptr;
        if (td && *td) {
            dir = td;
            mkdir(dir.c_str(), 0700);
        } else if (!ensureLinuxUpdatesDir(dir, &err)) {
            std::printf("dir failed: %s\n", err);
            return 1;
        }
        const std::string asset = (argc > 3) ? argv[3] : linuxAssetName();
        const std::string sumsUrl = linuxDownloadUrl(tag, kLinuxSumsName);
        const std::string assetUrl = linuxDownloadUrl(tag, asset);
        std::string sums, expect;
        if (!fetchLinuxSmall(sumsUrl, sums, &err)) {
            std::printf("sums failed: %s\n", err ? err : "-");
            printHttpLog();
            return 1;
        }
        if (!updateParseSha256Sums(sums, asset, expect)) {
            std::printf("asset %s not listed in %s\n", asset.c_str(), kLinuxSumsName);
            return 1;
        }
        std::printf("expected=%s\n", expect.c_str());
        const std::string file = dir + "/" + asset;
        std::string sha;
        long long got = 0;
        if (!fetchLinuxAssetToFile(assetUrl, file, sha, got, &err)) {
            std::printf("download failed: %s\n", err ? err : "-");
            printHttpLog();
            return 1;
        }
        const bool match = lower(sha) == lower(expect);
        std::printf("download ok bytes=%lld sha256=%s match=%d\n", got, sha.c_str(),
                    (int)match);
        return match ? 0 : 1;
#else
        std::printf("download not supported on this platform\n");
        return 1;
#endif
    }
    if (mode == "helper" && argc > 2) {
#if defined(MIVARA_LINUX_UPDATER)
        const bool deb = (std::strcmp(argv[2], "deb") == 0);
        const std::string base = "/tmp/o'brien dir";
        const std::string script = deb
            ? buildLinuxHelperScript(base + "/Mivara-linux-arm64.deb", true, "",
                                     "/usr/bin/mivara", base + "/install.log",
                                     std::string(64, 'a'), "/usr/bin/sha256sum",
                                     "/usr/bin/pkexec", "/usr/bin/apt-get", "")
            : buildLinuxHelperScript(base + "/Mivara-linux-aarch64.tar.gz", false,
                                     base + "/.local", base + "/.local/bin/mivara",
                                     base + "/install.log", std::string(64, 'a'),
                                     "/usr/bin/sha256sum", "/usr/bin/pkexec", "",
                                     "/usr/bin/tar");
        std::printf("%s", script.c_str());
        return 0;
#else
        std::printf("helper not supported on this platform\n");
        return 1;
#endif
    }
    if (mode == "hash" && argc > 2) {
        std::string hex;
        if (!updateFileSha256(argv[2], hex)) { std::printf("hash failed\n"); return 1; }
        std::printf("%s\n", hex.c_str());
        return 0;
    }
    std::printf("usage: %s unit|check [proxy]|stale <cached> [proxy]|"
                "manifest <json> <sig>|cache <json> <sig>|"
                "download <tag> [asset]|helper deb|tar|hash <file>\n",
                argv[0]);
    return 2;
}
#endif /* UPDATE_TEST_MAIN */
