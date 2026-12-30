/**
 * RECEIVER.CPP - SCREEN EXTENDER DISPLAY, SSDP ADVERTISING, GPU SERVICE
 *
 * Cross-platform: Windows (Winsock2) / Linux / macOS (POSIX).
 *
 * Screen Extender Mode
 * --------------------
 * When the sender sends MODE_TRUE_EXTEND, the receiver opens a BORDERLESS
 * FULLSCREEN window that covers its entire display, presenting itself as a
 * seamless second monitor. The streamed content is a REAL desktop space on
 * the sender (a virtual display managed automatically by the sender), so
 * windows and the mouse cursor genuinely move across.
 *
 * In extend mode the window:
 *  - Is borderless and positioned at (0, 0) on the receiver display
 *  - Covers the full receiver display (SDL_WINDOW_FULLSCREEN_DESKTOP)
 *  - Has no title bar or window chrome, so it looks like a real monitor
 *  - Opens above other windows (one-shot raise, never always-on-top)
 *
 * Mirror mode also opens borderless fullscreen by default; F11 in either
 * mode drops back to a normal resizable window (original behaviour).
 *
 * Handshake: protocol v2 (proto.h). The first u32 must be TVHS_MAGIC —
 * anything else is a legacy peer and is rejected with a visible error.
 *   sender → receiver : HsRequestV2  (48 bytes)
 *   receiver → sender : HsResponseV2 (36 bytes, status = HsStatus)
 * Stream frames: u32 pkt_size + payload (RAW / one coded AU).
 * Control: u32 CTRL_MARKER + u32 CtrlType + body (CTRL_RESIZE = HsRequestV2).
 *
 * Cross-platform notes
 * --------------------
 * - plat_sock_t / PLAT_VALID / PLAT_CLOSE unify all socket use.
 * - ACCEPT_LEN_T = int (Windows) / socklen_t (POSIX).
 * - Signal: SetConsoleCtrlHandler (Windows) / sigaction (POSIX).
 * - SDL_WINDOW_FULLSCREEN_DESKTOP is cross-platform in SDL2.
 */

#include <iostream>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <thread>
#include <chrono>
#include <cstdint>
#include <atomic>
#include <iomanip>
#include <algorithm>
#include <ctime>
#include <string>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <memory>
#include <sstream>

#include <SDL2/SDL.h>
#ifdef _WIN32
#include <SDL2/SDL_syswm.h>   /* SDL_GetWindowWMInfo for the one-shot raise */
#endif
#include "auth.h"
#include "clipboard.h"
#include "config.h"
#include "discover.h"
#include "drop.h"
#include "filexfer.h"
#include "kvm.h"
#include "ports.h"
#include "proto.h"
#include "codec.h"
#include "statout.h"
#include "version.h"

/* ── Platform headers ───────────────────────────────────────────────────── */
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
typedef SOCKET plat_sock_t;
#define PLAT_INVALID INVALID_SOCKET
#define PLAT_CLOSE(s) closesocket(s)
#define PLAT_VALID(s) ((s) != INVALID_SOCKET)
#define ACCEPT_LEN_T int
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
typedef int plat_sock_t;
#define PLAT_INVALID (-1)
#define PLAT_CLOSE(s) close(s)
#define PLAT_VALID(s) ((s) >= 0)
#define ACCEPT_LEN_T socklen_t
#endif

#ifdef __linux__
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#endif

/* ── ANSI colours ───────────────────────────────────────────────────────── */
#ifdef _WIN32
#define COLOR_RESET ""
#define COLOR_RED ""
#define COLOR_GREEN ""
#define COLOR_YELLOW ""
#define COLOR_BLUE ""
#define COLOR_MAGENTA ""
#define COLOR_CYAN ""
#define COLOR_WHITE ""
#define COLOR_BOLD ""
#else
#define COLOR_RESET "\033[0m"
#define COLOR_RED "\033[31m"
#define COLOR_GREEN "\033[32m"
#define COLOR_YELLOW "\033[33m"
#define COLOR_BLUE "\033[34m"
#define COLOR_MAGENTA "\033[35m"
#define COLOR_CYAN "\033[36m"
#define COLOR_WHITE "\033[37m"
#define COLOR_BOLD "\033[1m"
#endif

/* ── Display mode constants (must match sender.cpp) ─────────────────────── */
#define MODE_MIRROR 0u
#define MODE_TRUE_EXTEND 1u

/* ── Constants ──────────────────────────────────────────────────────────── */
#define TCP_STREAM_PORT 17081
#define BYTES_PER_PIXEL 3
#define SSDP_ADDR "239.255.255.250"
#define SSDP_PORT 11900
#define MAX_FRAME_BYTES (7680u * 4320u * 3u)

/* 1 MB receive window: enough for the bandwidth-delay product of a LAN or
 * Wi-Fi link, small enough that a decoding hiccup cannot hide seconds of
 * stale frames in the kernel. The sender paces frames; it does not need a
 * 4 MB pipe. */
static const int SOCK_BUF = 1 * 1024 * 1024;

/* ── Globals ─────────────────────────────────────────────────────────────── */
static int SCREEN_WIDTH = 1920; /* sender's resolution     */
static int SCREEN_HEIGHT = 1080;
static int TARGET_FPS = 60;
static uint32_t DISPLAY_MODE = MODE_MIRROR;

/* This receiver's own display size (queried via SDL2) */
static int MY_DISPLAY_WIDTH = 1920;
static int MY_DISPLAY_HEIGHT = 1080;

static std::atomic<bool> g_running{true};

/* Display size cache readable from the handshake workers. SDL may only be
 * touched on the main thread, so queryMyDisplaySize() (main thread) updates
 * this cache and the workers only read it. Width and height are published as
 * one 64-bit value so a worker can never pair a new width with an old height. */
static std::atomic<uint64_t> g_disp_cache{((uint64_t)1920 << 32) | 1080u};

static void dispCacheSet(int w, int h)
{
    g_disp_cache.store(((uint64_t)(uint32_t)w << 32) | (uint32_t)h,
                       std::memory_order_relaxed);
}

static void dispCacheGet(int &w, int &h)
{
    const uint64_t v = g_disp_cache.load(std::memory_order_relaxed);
    w = (int)(uint32_t)(v >> 32);
    h = (int)(uint32_t)v;
}

/* ══════════════════════════════════════════════════════════════════════════
 * CONNECTION AUTHORIZATION (PRD: 接收与安全)
 * ══════════════════════════════════════════════════════════════════════════ */

/* The policy is read from config.ini, not from argv: the password record must
 * never appear on a command line or in the process list. The file is the same
 * one the GUI writes, and the children run with the same environment. */
struct RxPolicy
{
    MivaraAuthMode mode = MIVARA_AUTH_MANUAL;
    uint8_t  salt[16] = {};
    uint8_t  hash[32] = {};
    uint32_t iter = 0;
    bool     record_ok = false;   /* password mode: record present + valid */
    bool     accept_files = false;/* stitch: offer the 17085 file-drop channel */
    bool     file_send = false;   /* stitch: allow reverse drag copy (send) */
    bool     accept_file_transfer = false; /* 17086: browse/upload/download */
    bool     clipboard_sync = false; /* 17088: text clipboard sync during a
                                        video/stitch session */
    std::string why;              /* diagnostic when !record_ok */
};

/* Written by applyPolicy and read by the 17084 session thread. */
static bool kvmPolicyHook(MivaraAuthMode *mode, uint8_t salt[16],
                          uint8_t hash[32], uint32_t *iterations,
                          bool *record_ok, void *ctx);
static KvmApprovalResult kvmApproveHook(const char *ip, const char *device,
                                        intptr_t client, void *ctx);
static FtApprovalResult ftApproveHook(const char *ip, const char *device,
                                      intptr_t client, void *ctx);
static KvmTargetAuth g_kvm_auth = {kvmPolicyHook, kvmApproveHook, 0, 0, nullptr};
static FtTargetAuth g_ft_auth = {kvmPolicyHook, ftApproveHook, 0, nullptr};

/* ── clipboard channel (17088) admission ────────────────────────────────────
 * The service admits only the address that currently owns a live video (17081)
 * or stitch (17084) session, so the clipboard inherits the session's
 * authorization and never asks for a second password/approval. The video
 * session sets it from the main thread; the stitch target reports through the
 * KvmTargetAuth::session_notify hook. */
static ClipTargetAuth g_clip_auth;
static std::mutex g_clip_peer_mtx;
static std::string g_clip_peer_ip;
static uint64_t g_clip_peer_gen = 0;

/* Each authorization carries a generation. An ending session may only clear
 * the authorization it installed: a delayed cleanup from an old stitch
 * session must not wipe a new video session from the same address. */
static uint64_t clipSetPeer(const std::string &ip)
{
    std::lock_guard<std::mutex> lk(g_clip_peer_mtx);
    g_clip_peer_ip = ip;
    return ++g_clip_peer_gen;
}

static void clipClearPeer(const std::string &ip, uint64_t gen)
{
    std::lock_guard<std::mutex> lk(g_clip_peer_mtx);
    if (gen && g_clip_peer_gen == gen && g_clip_peer_ip == ip)
        g_clip_peer_ip.clear();
}

static bool clipPeerAllowedHook(const char *ip, void *ctx)
{
    (void)ctx;
    if (!ip || !*ip) return false;
    std::lock_guard<std::mutex> lk(g_clip_peer_mtx);
    return !g_clip_peer_ip.empty() && g_clip_peer_ip == ip;
}

static void clipSessionNotifyHook(const char *ip, int active, void *ctx)
{
    (void)ctx;
    if (!ip || !*ip) return;
    /* serveClient() calls active=1 and active=0 on its own session thread, so
     * the generation of this stitch session stays scoped to it. */
    static thread_local uint64_t session_gen = 0;
    if (active) {
        session_gen = clipSetPeer(ip);
    } else if (session_gen) {
        clipClearPeer(ip, session_gen);
        session_gen = 0;
    }
}

static std::mutex g_policy_mtx;
static RxPolicy g_policy;

/* Serializes STAT writes: handshake workers, the session thread and the
 * service threads all print. It is the process-wide mutex shared with
 * kvm.cpp, drop.cpp and clipboard.cpp, so never call mivaraStatWrite() (or
 * mivaraStatErrWrite()) while holding it. */
static std::mutex &g_stat_mtx = mivaraStatMutex();

/* Persistent random per-install device id (device.id next to config.ini).
 * Sent in the 17081 grant and the 17084 KvmReply so senders can group connection
 * history across IP changes; all-zero means unavailable. */
static uint8_t g_device_id[16] = {};

/* Rejects handshakes beyond this many concurrent workers (fixed pool). */
#define RX_WORKERS 4

/* Sessions authorized by a handshake worker and waiting for the main thread
 * (SDL must run on the main thread). */
struct GrantedSession
{
    plat_sock_t sock = PLAT_INVALID;
    std::string ip;
    std::string device;
    HsRequestV2 req = {};
    std::unique_ptr<Decoder> decoder;
    CodecId codec = CODEC_RAW;
    uint8_t token[HS_TOKEN_BYTES] = {};
    /* Cross-mode slot (17081 + 17084) owned by this session; the main loop
     * releases it when the session ends. */
    MivaraSessionLease lease = {};
};

/* Releases a claimed cross-mode slot on every early handshake return. The
 * claim is handed over to GrantedSession only once the session is queued. */
struct SessionLeaseGuard
{
    MivaraSessionLease lease;
    SessionLeaseGuard() = default;
    explicit SessionLeaseGuard(const MivaraSessionLease &l) : lease(l) {}
    SessionLeaseGuard(const SessionLeaseGuard &) = delete;
    SessionLeaseGuard &operator=(const SessionLeaseGuard &) = delete;
    ~SessionLeaseGuard()
    {
        if (lease.epoch)
            mivaraSessionRelease(lease);
    }
    /** Claim once; a second call is a no-op. */
    bool acquire(MivaraSessionKind kind, int ttl_ms)
    {
        if (lease.epoch) return true;
        return mivaraSessionClaim(kind, ttl_ms, &lease);
    }
    void dismiss() { lease = MivaraSessionLease{}; }
};

static std::mutex g_sess_mtx;
static std::condition_variable g_sess_cv;
static std::deque<GrantedSession> g_sess_q;

/* Admitted 17081 connections waiting for a handshake worker. The per-source
 * admission is taken in the accept loop and released when handshakeOne()
 * returns, so a stalled source cannot park several workers or queue slots.
 * A same-source newcomer may replace a stale pre-approval admission; the
 * admission id lets the replaced worker release only its own generation. */
struct PendingHandshake
{
    plat_sock_t sock = PLAT_INVALID;
    std::string ip;
    uint64_t id = 0;
};
static std::deque<PendingHandshake> g_handshake_q;

/* Disconnect request from the GUI (RX|disconnect). */
static std::mutex g_active_mtx;
static plat_sock_t g_active_client = PLAT_INVALID;
static std::atomic<bool> g_disconnect_req{false};

/* Manual approval bookkeeping. Entries are keyed by (ip, device): a second
 * connection from the same sender while its prompt is open waits on the same
 * decision instead of opening a second prompt (PRD: 重复请求合并). */
struct Approval
{
    uint32_t id = 0;
    std::string ip;
    std::string device;
    std::string purpose;       /* "video" (17081) | "stitch" (17084) | "files" (17086) */
    int waiters = 1;
    /* 0 open, 1 allow, -1 deny, -2 timeout, -3 receiver shutting down,
     * -4 peer hung up / sent before approval. */
    int decision = 0;
    bool granted = false;      /* allow consumed by one waiter */
    int64_t deadline_ms = 0;
    bool announced = false;    /* STAT pending emitted */
};

static std::mutex g_appr_mtx;
static std::condition_variable g_appr_cv;
static std::vector<std::unique_ptr<Approval>> g_apprs;
static std::atomic<uint32_t> g_next_appr_id{1};

/* Password failures are counted by the process-wide throttle in auth.cpp: the
 * 17081, 17084 and 17086 handshakes share one connection password, so alternating
 * ports must not grant independent budgets (issue 14). */

/* GUI mode: stdout/stdin are pipes owned by the launcher (app). */
static bool g_gui_mode = false;

static int64_t steadyMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
        .count();
}

/* Stop callback handed to the C sidecar services (17083 / 17085 / 17088).  It reads
   the one existing shutdown flag, so these services stay in sync with the
   SDL loop, the console handler and the POSIX signal handler. */
extern "C" int mivara_service_should_stop(void)
{
    return g_running ? 0 : 1;
}

/* ── Platform signal handler ─────────────────────────────────────────────── */
static void requestSessionDisconnect();

#ifdef _WIN32
static BOOL WINAPI consoleHandler(DWORD sig)
{
    if (sig == CTRL_C_EVENT || sig == CTRL_BREAK_EVENT ||
        sig == CTRL_CLOSE_EVENT)
    {
        g_running = false;
        /* Wake a session blocked in recv() so the main thread can clean up. */
        requestSessionDisconnect();
        return TRUE;
    }
    return FALSE;
}
#else
static void sigHandler(int)
{
    g_running = false;
    /* Keep the handler async-signal-safe; dispatcherLoop() notices the stop
     * flag and shuts down the active session socket from its own thread. */
}
#endif

/* ── I/O helpers ─────────────────────────────────────────────────────────── */
static int recv_all(plat_sock_t s, void *buf, size_t len)
{
    char *p = (char *)buf;
    size_t got = 0;
    while (got < len)
    {
        int n = (int)recv(s, p + got, (int)(len - got), 0);
        if (n <= 0)
            return -1;
        got += (size_t)n;
    }
    return 0;
}

/* True when another stream byte is already pending. Used to coalesce display
 * work only; coded AUs are still decoded in order to preserve references. */
static bool stream_input_pending(plat_sock_t s)
{
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    struct timeval zero = {0, 0};
#ifdef _WIN32
    const int sel = select(0, &rd, nullptr, nullptr, &zero);
#else
    const int sel = select((int)s + 1, &rd, nullptr, nullptr, &zero);
#endif
    return sel > 0 && FD_ISSET(s, &rd);
}

static int send_all_p(plat_sock_t s, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    size_t sent = 0;
    while (sent < len)
    {
        int n = (int)send(s, p + sent, (int)(len - sent), 0);
        if (n <= 0)
            return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* ── Machine-readable status lines (same contract as the sender) ─────────── */
static void emitRxStat(const char *event, const std::string &extra)
{
    std::string line = std::string("STAT|event=") + event;
    if (!extra.empty()) {
        line += '|';
        line += extra;
    }
    mivaraStatWrite(line);
}

/* The 17085 worker writes its own machine-readable lines. */
static void dropStatSink(const char *line)
{
    mivaraStatWrite(std::string("STAT|") + line);
}

/* ── authorization policy ────────────────────────────────────────────────── */

/* Load config.ini and derive the policy. A missing key follows the AppConfig
 * default (open); an unknown/corrupt mode is manual (fail closed). A malformed
 * password record keeps password mode but marks it unusable so every handshake
 * is refused with HS_ERR_AUTH_CONFIG — never silently downgraded to "open". */
static RxPolicy loadPolicyFromConfig()
{
    RxPolicy p;
    AppConfig cfg;
    configLoad(cfg);

    MivaraAuthMode mode = MIVARA_AUTH_MANUAL;
    if (!mivaraAuthModeFromKey(cfg.auth_mode, mode))
        mode = MIVARA_AUTH_MANUAL;          /* unknown key → manual */
    p.mode = mode;
    p.iter = (uint32_t)cfg.auth_iter;
    p.accept_files = cfg.file_drop_accept != 0;
    p.file_send = cfg.file_drop_send != 0;
    p.accept_file_transfer = cfg.file_transfer_accept != 0;
    p.clipboard_sync = cfg.clipboard_sync != 0;

    if (mode == MIVARA_AUTH_PASSWORD) {
        uint8_t salt[16] = {}, hash[32] = {};
        std::string why;
        if (!mivaraHexDecode(cfg.auth_salt, salt, sizeof(salt)))
            why = "密码记录缺失或损坏";
        else if (!mivaraHexDecode(cfg.auth_hash, hash, sizeof(hash)))
            why = "密码记录缺失或损坏";
        else if (!mivaraAuthRecordUsable(hash, salt, p.iter, &why))
            /* why set by the helper */;
        if (why.empty()) {
            std::memcpy(p.salt, salt, sizeof(salt));
            std::memcpy(p.hash, hash, sizeof(hash));
            p.record_ok = true;
        } else {
            p.record_ok = false;
            p.why = why;
        }
    }
    return p;
}

static const char *policyKey(const RxPolicy &p)
{
    return mivaraAuthModeKey(p.mode);
}

/* Replace the policy atomically and tell the GUI. `announce_error` is false on
 * the startup path: the auth_config error is emitted after the ready line so a
 * corrupt record ends as a fatal state instead of being covered by "ready"
 * (issue 8). A reload always announces it, because there is no ready to follow. */
static void applyPolicy(const RxPolicy &p, bool announce_error = true)
{
    {
        std::lock_guard<std::mutex> lk(g_policy_mtx);
        g_policy = p;
    }
    g_kvm_auth.accept_files.store(p.accept_files ? 1 : 0,
                                  std::memory_order_relaxed);
    g_kvm_auth.file_send.store(p.file_send ? 1 : 0,
                               std::memory_order_relaxed);
    g_ft_auth.enabled.store(p.accept_file_transfer ? 1 : 0,
                            std::memory_order_relaxed);
    g_clip_auth.enabled.store(p.clipboard_sync ? 1 : 0,
                              std::memory_order_relaxed);
    emitRxStat("policy", std::string("mode=") + policyKey(p) +
                             (p.mode == MIVARA_AUTH_PASSWORD
                                  ? (p.record_ok ? "|record=ok" : "|record=bad")
                                  : ""));
    if (announce_error && p.mode == MIVARA_AUTH_PASSWORD && !p.record_ok)
        emitRxStat("error", "msg=auth_config");
}

static void reloadPolicyFromConfig()
{
    applyPolicy(loadPolicyFromConfig(), true);
}

static RxPolicy currentPolicy()
{
    std::lock_guard<std::mutex> lk(g_policy_mtx);
    return g_policy;
}

/* Copy of the current policy after the handshake response is built. */
static bool policyRefusesAll(const RxPolicy &p)
{
    return p.mode == MIVARA_AUTH_PASSWORD && !p.record_ok;
}

/* ── session token (shared with the 17083 service) ──────────────────────────
 * The grant path installs the token through mivaraSessionTokenInstall() before
 * it is disclosed, and clears it with mivaraSessionTokenClearIf() so an ending
 * session cannot wipe a newer one. Only the final shutdown clears blindly. */
static void clearSessionToken()
{
    static const uint8_t zero[HS_TOKEN_BYTES] = {};
    mivaraSessionTokenSet(zero);
}

/* ══════════════════════════════════════════════════════════════════════════
 * MANUAL APPROVAL (每次手动授权)
 * ══════════════════════════════════════════════════════════════════════════ */

#define APPROVAL_TIMEOUT_MS 30000

enum ApprovalResult
{
    APPROVAL_ALLOW = 0,
    APPROVAL_DENY,
    APPROVAL_TIMEOUT,
    APPROVAL_CANCELLED,  /* peer vanished, receiver shutting down */
    APPROVAL_FAILED,     /* no human was asked (no interactive desktop) */
    APPROVAL_BUSY        /* another device's prompt is already open */
};

/* Only one native prompt may exist at a time (one MessageBox / one stdin
 * prompt). A second request is answered "busy" instead of stacking dialogs. */
static std::atomic<bool> g_native_prompt_open{false};

/* Ask the local user without the GUI. Only used when the receiver was started
 * by hand; the app path uses STAT/stdin below. */
static ApprovalResult nativeManualPrompt(const std::string &ip,
                                         const std::string &device,
                                         plat_sock_t client,
                                         const char *purpose = "video")
{
    const bool stitch = purpose && std::strcmp(purpose, "stitch") == 0;
    const bool files = purpose && std::strcmp(purpose, "files") == 0;
    if (g_native_prompt_open.exchange(true)) return APPROVAL_BUSY;
    struct PromptGuard {
        ~PromptGuard() { g_native_prompt_open = false; }
    } prompt_guard;
    /* Nothing may already be queued: a peer that sends before approval is
     * either broken or hostile. */
    char sink[1];
#ifdef _WIN32
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(client, &rd);
    struct timeval zero = {0, 0};
    if (select(0, &rd, nullptr, nullptr, &zero) > 0) {
        if (recv(client, sink, sizeof(sink), MSG_PEEK) == 0)
            return APPROVAL_CANCELLED;
    }

    std::wstring wdev(device.begin(), device.end());
    std::wstring wip(ip.begin(), ip.end());
    std::wstring msg = L"设备「" + wdev + L"」(" + wip + L") 请求" +
                       (files ? L"文件传输（浏览、上传和下载文件）"
                              : stitch ? L"拼接控制（键盘与鼠标）"
                                       : L"投屏 / 扩展连接") +
                       L"到此电脑。\n\n"
                       L"仅在你信任这台设备时选择「是」。30 秒内未选择将自动拒绝。";
    const DWORD owner_tid = GetCurrentThreadId();
    std::atomic<bool> done{false};
    std::atomic<int> reason{0};      /* 1 timeout, 2 peer, 3 shutdown */
    /* One monotonic deadline for the watcher and for the decision below. A
     * click that arrives after it must never create a session (issue 21). */
    const int64_t start = steadyMs();
    std::thread watcher([&] {
        int why = 0;
        while (!done.load()) {
            if (!g_running.load()) { why = 3; break; }
            if (steadyMs() - start >= APPROVAL_TIMEOUT_MS) { why = 1; break; }
            fd_set fds;
            FD_ZERO(&fds);
            FD_SET(client, &fds);
            struct timeval tv = {0, 100000};
            if (select(0, &fds, nullptr, nullptr, &tv) < 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            }
            if (FD_ISSET(client, &fds)) {
                const int n = recv(client, sink, sizeof(sink), 0);
                if (n == 0) { why = 2; break; }
                if (n < 0) {
                    const int err = WSAGetLastError();
                    if (err != WSAEWOULDBLOCK && err != WSAETIMEDOUT &&
                        err != WSAEINTR) { why = 2; break; }
                }
            }
        }
        if (done.load()) return;
        reason = why ? why : 1;
        const int64_t give_up = steadyMs() + 3000;
        for (;;) {
            struct RxDismiss { DWORD tid; int posted; } ctx{owner_tid, 0};
            EnumThreadWindows(owner_tid, [](HWND h, LPARAM lp) -> BOOL {
                RxDismiss *c = (RxDismiss *)lp;
                wchar_t cls[64] = L"";
                if (GetClassNameW(h, cls, 64) && wcscmp(cls, L"#32770") == 0) {
                    PostMessageW(h, WM_COMMAND,
                                 MAKEWPARAM(IDNO, BN_CLICKED), 0);
                    ++c->posted;
                }
                return TRUE;
            }, (LPARAM)&ctx);
            if (ctx.posted || steadyMs() >= give_up) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
    const int r = MessageBoxW(nullptr, msg.c_str(), L"Mivara - 连接请求",
                              MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 |
                                  MB_TOPMOST | MB_SETFOREGROUND);
    done = true;
    if (watcher.joinable()) watcher.join();
    /* The deadline wins over IDYES: the watcher may have already expired but
     * not yet dismissed the dialog when the user clicked "是". */
    if (reason.load() == 1 || steadyMs() - start >= APPROVAL_TIMEOUT_MS)
        return APPROVAL_TIMEOUT;
    if (reason.load() == 2 || reason.load() == 3) return APPROVAL_CANCELLED;
    if (r == IDYES) return APPROVAL_ALLOW;
    if (r == IDNO) return APPROVAL_DENY;
    return APPROVAL_FAILED;
#else
    /* POSIX: prompt on the terminal. select() gives the 30 s auto-deny and
     * also notices a closed stdin (EOF -> fail closed). */
    std::fprintf(stderr,
                 "\nMivara: 设备「%s」(%s) 请求%s。允许? [y/N] (30 秒后自动拒绝) ",
                 device.c_str(), ip.c_str(),
                 files ? "文件传输（浏览、上传和下载文件）"
                       : stitch ? "拼接控制（键盘与鼠标）" : "投屏 / 扩展连接");
    std::fflush(stderr);

    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(0, &rd);
    struct timeval tv = {APPROVAL_TIMEOUT_MS / 1000, 0};
    const int64_t start = steadyMs();
    const int sel = select(1, &rd, nullptr, nullptr, &tv);
    if (!g_running) return APPROVAL_CANCELLED;
    /* Same monotonic deadline as the GUI/native paths: a late "y" is a timeout
     * and never opens a session (issue 21). */
    if (sel == 0 || steadyMs() - start >= APPROVAL_TIMEOUT_MS) {
        std::fprintf(stderr, "\n已超时，拒绝连接\n");
        return APPROVAL_TIMEOUT;
    }
    if (sel < 0) return APPROVAL_FAILED;
    std::string line;
    char c;
    for (;;) {
        const ssize_t n = read(0, &c, 1);
        if (n <= 0) return APPROVAL_DENY;      /* EOF: fail closed */
        if (c == '\n' || c == '\r') break;
        if (line.size() < 16) line.push_back(c);
    }
    if (steadyMs() - start >= APPROVAL_TIMEOUT_MS) {
        std::fprintf(stderr, "\n已超时，拒绝连接\n");
        return APPROVAL_TIMEOUT;
    }
    if (line == "y" || line == "Y" || line == "yes" || line == "YES")
        return APPROVAL_ALLOW;
    return APPROVAL_DENY;
#endif
}

/* Non-destructive liveness probe for a peer waiting on manual approval.
 * A zero-timeout select gates recv(MSG_PEEK), so this never blocks and never
 * consumes a byte. A closed socket, a hard error or any unsolicited byte (the
 * sender must stay silent until we answer) means the request is over. */
static bool peerGone(plat_sock_t s)
{
    if (!PLAT_VALID(s)) return false;
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(s, &rd);
    struct timeval zero = {0, 0};
#ifdef _WIN32
    const int sel = select(0, &rd, nullptr, nullptr, &zero);
#else
    const int sel = select((int)s + 1, &rd, nullptr, nullptr, &zero);
#endif
    if (sel < 0) {
#ifdef _WIN32
        const int err = WSAGetLastError();
        return err != WSAEWOULDBLOCK && err != WSAEINTR;
#else
        return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
#endif
    }
    if (sel == 0) return false;              /* no data: still connected */
    char c = 0;
    const int n = (int)recv(s, &c, 1, MSG_PEEK);
    if (n == 0) return true;                 /* orderly shutdown */
    if (n > 0) return true;                  /* unsolicited data: violation */
#ifdef _WIN32
    const int err = WSAGetLastError();
    return err != WSAEWOULDBLOCK && err != WSAETIMEDOUT && err != WSAEINTR;
#else
    return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
#endif
}

/* GUI path: queue a prompt for the app and wait for AUTH|id=N|allow/deny.
 * Requests from the same device merge into one prompt; only one merged request
 * is granted the session, the rest report "busy". `client` lets the waiter
 * notice that the sender hung up, so a cancelled request releases the approval
 * slot immediately instead of holding it for the full 30 s (issue 11). */
static ApprovalResult waitManualApproval(const std::string &ip,
                                         const std::string &device,
                                         plat_sock_t client,
                                         const char *purpose = "video")
{
    Approval *a = nullptr;
    bool announce = false;
    {
        std::lock_guard<std::mutex> lk(g_appr_mtx);
        for (auto &e : g_apprs)
            if (e->decision == 0 && e->ip == ip && e->device == device &&
                e->purpose == purpose) {
                a = e.get();
                a->waiters++;
                break;
            }
        if (!a) {
            /* One prompt at a time across 17081 and 17084: the GUI has a single
             * approval dialog and the native path a single MessageBox. A
             * second device must be answered "busy" instead of silently
             * replacing the request the user is looking at. Requests from the
             * same device still merge above. */
            for (auto &e : g_apprs)
                if (e->decision == 0) return APPROVAL_BUSY;
            auto up = std::make_unique<Approval>();
            up->id = g_next_appr_id++;
            up->ip = ip;
            up->device = device;
            up->purpose = purpose;
            up->deadline_ms = steadyMs() + APPROVAL_TIMEOUT_MS;
            a = up.get();
            g_apprs.push_back(std::move(up));
            announce = true;
        }
    }

    if (announce)
        emitRxStat("auth", "state=pending|id=" + std::to_string(a->id) +
                               "|dev=" + device + "|ip=" + ip +
                               "|mode=manual|req=" + purpose);

    int decision = 0;
    bool take = false;
    bool emitTimeout = false;
    bool emitCancelled = false;
    uint32_t doneId = 0;
    {
        std::unique_lock<std::mutex> lk(g_appr_mtx);
        for (;;) {
            if (a->decision != 0) break;
            if (!g_running) { a->decision = -3; break; }
            const int64_t left = a->deadline_ms - steadyMs();
            if (left <= 0) {
                a->decision = -2;
                emitTimeout = true;
                doneId = a->id;
                break;
            }
            /* The peer hung up while the user was deciding: close the prompt
             * now instead of after the 30 s deadline. The deadline check above
             * runs first, so "closed exactly at 30 s" is a timeout. */
            if (peerGone(client)) {
                a->decision = -4;
                emitCancelled = true;
                doneId = a->id;
                break;
            }
            g_appr_cv.wait_for(lk, std::chrono::milliseconds(
                                       std::min<int64_t>(left, 250)));
        }
        decision = a->decision;
        /* resolveApproval() checks the same deadline under this lock before
         * recording a decision, so a decision of 1 was accepted in time even
         * if this waiter is scheduled after the deadline. Re-checking here
         * would turn an accepted allow into a timeout after its done line
         * was already emitted; timeouts are decided either above or by
         * resolveApproval(), never both. */
        if (decision == 1 && !a->granted) {
            a->granted = true;
            take = true;
        }
        if (a->waiters > 0) a->waiters--;
        if (a->waiters <= 0 && a->decision != 0) {
            for (size_t i = 0; i < g_apprs.size(); i++)
                if (g_apprs[i].get() == a) {
                    g_apprs.erase(g_apprs.begin() + (long)i);
                    break;
                }
        }
    }
    if (emitTimeout)
        emitRxStat("auth", "state=done|id=" + std::to_string(doneId) +
                               "|result=timeout");
    else if (emitCancelled)
        emitRxStat("auth", "state=done|id=" + std::to_string(doneId) +
                               "|result=cancelled");

    switch (decision) {
    case 1:  return take ? APPROVAL_ALLOW : APPROVAL_DENY;
    case -1: return APPROVAL_DENY;
    case -2: return APPROVAL_TIMEOUT;
    case -3:
    case -4: return APPROVAL_CANCELLED;
    default: return APPROVAL_FAILED;
    }
}

/* Resolve a pending prompt from the GUI (stdin thread). The monotonic deadline
 * is checked under the same lock as the decision, so an "allow" that arrives
 * after 30 s is recorded as a timeout and never grants a session. Exactly one
 * terminal done line is emitted per id (the waiter stays silent when it sees
 * the -2 that this function just wrote). */
static void resolveApproval(uint32_t id, bool allow)
{
    bool found = false;
    bool late = false;
    {
        std::lock_guard<std::mutex> lk(g_appr_mtx);
        for (auto &e : g_apprs)
            if (e->id == id && e->decision == 0) {
                if (steadyMs() >= e->deadline_ms) {
                    e->decision = -2;
                    late = true;
                } else {
                    e->decision = allow ? 1 : -1;
                }
                found = true;
                break;
            }
    }
    if (found) {
        g_appr_cv.notify_all();
        emitRxStat("auth", "state=done|id=" + std::to_string(id) +
                               std::string("|result=") +
                               (late ? "timeout" : (allow ? "allow" : "deny")));
    }
    /* An unknown id (already timed out) is ignored: the prompt is gone and
     * nothing is granted. */
}

/* The app can withdraw every pending prompt when it exits. */
static void cancelAllApprovals()
{
    {
        std::lock_guard<std::mutex> lk(g_appr_mtx);
        for (auto &e : g_apprs)
            if (e->decision == 0) e->decision = -3;
    }
    g_appr_cv.notify_all();
}

/* ── 17084 (拼接) authorization hooks ─────────────────────────────────────── */
/* 拼接 must not be a way around 接收与安全: the input channel asks for the
 * same policy snapshot and reuses the same approval path (app popup in GUI
 * mode, native prompt when the receiver runs alone). There is deliberately no
 * second, weaker consent dialog — manual mode is the only prompt, and it is
 * the one the user configured. */
static bool kvmPolicyHook(MivaraAuthMode *mode, uint8_t salt[16],
                          uint8_t hash[32], uint32_t *iterations,
                          bool *record_ok, void *ctx)
{
    (void)ctx;
    const RxPolicy p = currentPolicy();
    *mode = p.mode;
    std::memcpy(salt, p.salt, sizeof(p.salt));
    std::memcpy(hash, p.hash, sizeof(p.hash));
    *iterations = p.iter;
    *record_ok = p.record_ok;
    return true;
}

static KvmApprovalResult kvmApproveHook(const char *ip, const char *device,
                                        intptr_t client, void *ctx)
{
    (void)ctx;
    const std::string peer_ip = ip ? ip : "";
    const std::string peer_dev =
        (device && *device) ? std::string(device) : peer_ip;
    const ApprovalResult ar =
        g_gui_mode ? waitManualApproval(peer_ip, peer_dev,
                                        (plat_sock_t)client, "stitch")
                   : nativeManualPrompt(peer_ip, peer_dev,
                                        (plat_sock_t)client, "stitch");
    /* Every verdict maps to its own value: kvm.cpp must only arm the deny
     * cooldown for an explicit human refusal (issue 11). */
    switch (ar) {
    case APPROVAL_ALLOW:     return KVM_APPROVAL_ALLOW;
    case APPROVAL_DENY:      return KVM_APPROVAL_DENY;
    case APPROVAL_TIMEOUT:   return KVM_APPROVAL_TIMEOUT;
    case APPROVAL_CANCELLED: return KVM_APPROVAL_CANCELLED;
    case APPROVAL_BUSY:      return KVM_APPROVAL_BUSY;
    default:                 return KVM_APPROVAL_FAILED;
    }
}

/* 17086 uses the same policy and serialized approval queue, but identifies the
 * request as file access so the consent text never disguises it as video/KVM. */
static FtApprovalResult ftApproveHook(const char *ip, const char *device,
                                      intptr_t client, void *ctx)
{
    (void)ctx;
    const std::string peer_ip = ip ? ip : "";
    const std::string peer_dev =
        (device && *device) ? std::string(device) : peer_ip;
    const ApprovalResult ar =
        g_gui_mode ? waitManualApproval(peer_ip, peer_dev,
                                        (plat_sock_t)client, "files")
                   : nativeManualPrompt(peer_ip, peer_dev,
                                        (plat_sock_t)client, "files");
    switch (ar) {
    case APPROVAL_ALLOW:     return FT_APPROVAL_ALLOW;
    case APPROVAL_DENY:      return FT_APPROVAL_DENY;
    case APPROVAL_TIMEOUT:   return FT_APPROVAL_TIMEOUT;
    case APPROVAL_CANCELLED: return FT_APPROVAL_CANCELLED;
    case APPROVAL_BUSY:      return FT_APPROVAL_BUSY;
    default:                 return FT_APPROVAL_FAILED;
    }
}

/* SSDP friendly name: this machine's hostname (fallback "Mivara"). */
static std::string localHostName()
{
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) != 0 || host[0] == '\0')
        return "Mivara";
    host[sizeof(host) - 1] = '\0';
    return std::string(host);
}

/* Convert a wire-order HsRequestV2 to host order (in place). */
static void hsReqFromWire(HsRequestV2 &r)
{
    r.magic        = ntohl(r.magic);
    r.version      = ntohl(r.version);
    r.width        = ntohl(r.width);
    r.height       = ntohl(r.height);
    r.fps          = ntohl(r.fps);
    r.mode         = ntohl(r.mode);
    r.codec        = ntohl(r.codec);
    r.codec_flags  = ntohl(r.codec_flags);
    r.bitrate_kbps = ntohl(r.bitrate_kbps);
    r.quality      = ntohl(r.quality);
    r.gop_frames   = ntohl(r.gop_frames);
    r.reserved     = ntohl(r.reserved);
}

/* A legacy (pre-v3) peer must NOT end as a silent black screen. This runs on
 * a handshake worker, where SDL must not be touched, so the report is a STAT
 * line + console message; the GUI turns it into a visible notification. */
static void showLegacyPeerError()
{
    const char *msg =
        "Handshake from legacy Mivara build \xe2\x80\x94 please update both ends";
    {
        std::lock_guard<std::mutex> lk(g_stat_mtx);
        std::cerr << COLOR_RED << msg << COLOR_RESET << "\n" << std::flush;
    }
    emitRxStat("error", "msg=legacy_peer");
}

/* ══════════════════════════════════════════════════════════════════════════
 * QUERY THIS RECEIVER'S DISPLAY SIZE
 *
 * The handshake workers answer the zero-dimension probe from dispCacheGet(),
 * so the cache must stay fresh while the receiver is idle. SDL caches
 * SDL_GetCurrentDisplayMode() until the video subsystem is re-initialised, so
 * a long-lived SDL cannot see a hot-plug or mode change — but re-initialising
 * SDL once per second churned the NVIDIA GLX driver and crashed it after
 * ~20 h idle on Jetson (SIGSEGV inside libnvidia-glcore). Linux therefore
 * reads XRandR and Windows reads the primary display's DEVMODE; both read
 * live state and initialise no driver. macOS keeps the SDL probe: the
 * per-monitor DPI hint is required there and no repeat-init crash has been
 * observed.
 * ══════════════════════════════════════════════════════════════════════════ */
#ifdef __linux__
/* Prefer the primary output's CRTC, matching SDL's display 0. Fall back to
 * the first connected output, then the first active CRTC, then the root
 * window size (pre-RandR X servers). Returns false when there is no X
 * display at all (headless launch). */
static bool x11DisplaySize(int &out_w, int &out_h)
{
    Display *dpy = XOpenDisplay(nullptr);
    if (!dpy) return false;

    bool ok = false;
    Window root = DefaultRootWindow(dpy);
    int event_base = 0, error_base = 0;
    int major = 0, minor = 0;
    XRRScreenResources *res = nullptr;
    if (XRRQueryExtension(dpy, &event_base, &error_base) &&
        XRRQueryVersion(dpy, &major, &minor)) {
        /* XRRGetScreenResourcesCurrent is RandR 1.3; the round-trip version
         * is the only option on a 1.2 server. */
        if (major > 1 || (major == 1 && minor >= 3))
            res = XRRGetScreenResourcesCurrent(dpy, root);
        else
            res = XRRGetScreenResources(dpy, root);
    }

    RRCrtc crtc = None;
    if (res) {
        if (major > 1 || (major == 1 && minor >= 3)) {
            RROutput primary = XRRGetOutputPrimary(dpy, root);
            if (primary != None) {
                XRROutputInfo *oi = XRRGetOutputInfo(dpy, res, primary);
                if (oi) {
                    if (oi->crtc != None) crtc = oi->crtc;
                    XRRFreeOutputInfo(oi);
                }
            }
        }
        for (int i = 0; crtc == None && i < res->noutput; i++) {
            XRROutputInfo *oi = XRRGetOutputInfo(dpy, res, res->outputs[i]);
            if (!oi) continue;
            if (oi->connection == RR_Connected && oi->crtc != None)
                crtc = oi->crtc;
            XRRFreeOutputInfo(oi);
        }
        for (int i = 0; crtc == None && i < res->ncrtc; i++) {
            XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, res->crtcs[i]);
            if (!ci) continue;
            if (ci->mode != None && ci->width > 0 && ci->height > 0)
                crtc = res->crtcs[i];
            XRRFreeCrtcInfo(ci);
        }
    }

    if (crtc != None) {
        XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, crtc);
        if (ci) {
            /* Mode dimensions are always unrotated; apply the CRTC rotation
             * so a portrait display reports its visible pixel size. */
            int w = (int)ci->width, h = (int)ci->height;
            for (int i = 0; i < res->nmode; i++) {
                if (res->modes[i].id == ci->mode) {
                    w = (int)res->modes[i].width;
                    h = (int)res->modes[i].height;
                    break;
                }
            }
            if (ci->rotation & (RR_Rotate_90 | RR_Rotate_270))
                std::swap(w, h);
            if (w > 0 && h > 0) {
                out_w = w;
                out_h = h;
                ok = true;
            }
            XRRFreeCrtcInfo(ci);
        }
    }

    if (!ok) {
        out_w = DisplayWidth(dpy, DefaultScreen(dpy));
        out_h = DisplayHeight(dpy, DefaultScreen(dpy));
        ok = out_w > 0 && out_h > 0;
    }

    if (res) XRRFreeScreenResources(res);
    XCloseDisplay(dpy);
    return ok;
}
#endif

#ifdef _WIN32
/* Find the primary monitor's GDI device name, matching SDL display 0 (SDL
 * adds the primary display first). GetMonitorInfo's rect is DPI-virtualised
 * for an unaware process, but MONITORINFOF_PRIMARY and szDevice are not. */
struct PrimaryDisplayName
{
    char device[CCHDEVICENAME] = {};
    bool found = false;
};

static BOOL CALLBACK primaryDisplayProc(HMONITOR hmon, HDC, LPRECT, LPARAM lp)
{
    auto *out = (PrimaryDisplayName *)lp;
    MONITORINFOEXA mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoA(hmon, (MONITORINFO *)&mi) &&
        (mi.dwFlags & MONITORINFOF_PRIMARY)) {
        std::memcpy(out->device, mi.szDevice, CCHDEVICENAME);
        out->found = true;
        return FALSE;
    }
    return TRUE;
}

/* GetProcAddress returns the generic FARPROC; memcpy into the typed pointer
 * avoids the -Wcast-function-type noise a direct cast triggers. */
template <typename Fn>
static Fn loadUser32Proc(const char *name)
{
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) return nullptr;
    FARPROC raw = GetProcAddress(user32, name);
    Fn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(raw), "function pointer size");
    std::memcpy(&fn, &raw, sizeof(fn));
    return fn;
}

/* Declare per-monitor v2 DPI awareness once at start-up. The old SDL probe
 * did this implicitly (SDL_Init applied SDL_HINT_WINDOWS_DPI_AWARENESS); the
 * native probe never initialises SDL, so do it explicitly. Besides the
 * session window, the 17081 approval MessageBox must not be OS-scaled at
 * non-100 % scaling. Resolved dynamically so old SDK headers are not a build
 * dependency (same pattern as kvm.cpp/drop.cpp). */
static void declareDpiAwareness()
{
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    typedef BOOL (WINAPI *SetCtxFn)(void *);
    auto set_ctx = loadUser32Proc<SetCtxFn>("SetProcessDpiAwarenessContext");
    /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == -4. A failed call means
     * a manifest or an Explorer compatibility override already fixed the
     * process awareness; leave it alone. */
    if (set_ctx && set_ctx((void *)(intptr_t)-4)) return;
    typedef BOOL (WINAPI *SetAwareFn)(void);
    auto set_aware = loadUser32Proc<SetAwareFn>("SetProcessDPIAware");
    if (set_aware) set_aware();
}

/* DEVMODE's dmPelsWidth/dmPelsHeight are the one pair of display dimensions
 * Windows does NOT DPI-virtualise (SDL relies on this too), so this probe
 * needs no DPI awareness. The session window and the approval prompt still
 * do; main() calls declareDpiAwareness() before any thread starts. */
static bool win32DisplaySize(int &out_w, int &out_h)
{
    PrimaryDisplayName primary;
    EnumDisplayMonitors(nullptr, nullptr, primaryDisplayProc,
                        (LPARAM)&primary);

    DEVMODEA dm = {};
    dm.dmSize = sizeof(dm);
    BOOL ok = FALSE;
    if (primary.found)
        ok = EnumDisplaySettingsExA(primary.device, ENUM_CURRENT_SETTINGS,
                                    &dm, 0);
    /* A session with no primary monitor (RDP/headless) still has a current
     * display; NULL means the current display device. */
    if (!ok)
        ok = EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &dm);
    if (!ok || dm.dmPelsWidth == 0 || dm.dmPelsHeight == 0) return false;

    int w = (int)dm.dmPelsWidth;
    int h = (int)dm.dmPelsHeight;
    /* Mode dimensions are always unrotated; apply the orientation so a
     * portrait display reports its visible pixel size, like XRandR above. */
    if (dm.dmDisplayOrientation == DMDO_90 ||
        dm.dmDisplayOrientation == DMDO_270)
        std::swap(w, h);
    out_w = w;
    out_h = h;
    return true;
}
#endif

static void queryMyDisplaySize()
{
#if defined(__linux__)
    int w = 0, h = 0;
    if (x11DisplaySize(w, h)) {
        MY_DISPLAY_WIDTH = w;
        MY_DISPLAY_HEIGHT = h;
        dispCacheSet(w, h);
    }
#elif defined(_WIN32)
    int w = 0, h = 0;
    if (win32DisplaySize(w, h)) {
        MY_DISPLAY_WIDTH = w;
        MY_DISPLAY_HEIGHT = h;
        dispCacheSet(w, h);
    }
#else
    /* macOS: ask SDL for physical pixels. SDL is initialised only for the
     * query and torn down again; the receiver has no DPI manifest there. */
    if (SDL_Init(SDL_INIT_VIDEO) < 0)
        return;
    SDL_DisplayMode dm = {};
    if (SDL_GetCurrentDisplayMode(0, &dm) != 0)
        SDL_GetDesktopDisplayMode(0, &dm);   /* fallback */
    if (dm.w > 0 && dm.h > 0)
    {
        MY_DISPLAY_WIDTH = dm.w;
        MY_DISPLAY_HEIGHT = dm.h;
        dispCacheSet(dm.w, dm.h);
    }
    SDL_Quit();
#endif
}

/* Thread-safe IPv4 text form. inet_ntoa() returns a per-process static buffer
 * on POSIX, which the SSDP thread and the handshake workers would share. */
static std::string ipv4Text(const struct in_addr &a)
{
    char buf[INET_ADDRSTRLEN] = {};
    if (!inet_ntop(AF_INET, &a, buf, sizeof(buf))) return std::string();
    return std::string(buf);
}

/* ══════════════════════════════════════════════════════════════════════════
 * SSDP ADVERTISEMENT THREAD
 * ══════════════════════════════════════════════════════════════════════════ */
static void ssdpAdvertisementThread()
{
    mivaraStatWrite("SSDP: starting on port " + std::to_string(SSDP_PORT));

    plat_sock_t rsock = socket(AF_INET, SOCK_DGRAM, 0);
    if (!PLAT_VALID(rsock))
    {
        mivaraStatErrWrite("SSDP: socket() failed");
        return;
    }

    int reuse = 1, sb = SOCK_BUF;
    setsockopt(rsock, SOL_SOCKET, SO_REUSEADDR, (char *)&reuse, sizeof(reuse));
    setsockopt(rsock, SOL_SOCKET, SO_RCVBUF, (char *)&sb, sizeof(sb));

    struct sockaddr_in baddr = {};
    baddr.sin_family = AF_INET;
    baddr.sin_addr.s_addr = INADDR_ANY;
    baddr.sin_port = htons(SSDP_PORT);
    if (bind(rsock, (struct sockaddr *)&baddr, sizeof(baddr)) < 0)
    {
        mivaraStatErrWrite("SSDP: bind failed on port " +
                           std::to_string(SSDP_PORT));
        PLAT_CLOSE(rsock);
        return;
    }

    /* Binding is enough to receive unicast and broadcast M-SEARCH packets.
       Multicast membership is best-effort: VPNs and some enterprise networks
       reject the join, but that must not disable discovery altogether. */
    struct ip_mreq mreq = {};
    mreq.imr_multiaddr.s_addr = inet_addr(SSDP_ADDR);
    mreq.imr_interface.s_addr = INADDR_ANY;
    if (setsockopt(rsock, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                   (char *)&mreq, sizeof(mreq)) < 0)
        mivaraStatErrWrite("SSDP: multicast join failed; broadcast discovery "
                           "remains available");
    mivaraStatWrite("SSDP: listening");

    /* M-SEARCH response thread */
    std::thread resp([rsock]()
                     {
        char buf[2048];
        struct sockaddr_in from = {};
        ACCEPT_LEN_T flen = sizeof(from);
        while (g_running) {
#ifdef _WIN32
            DWORD tv = 1000; /* SO_RCVTIMEO is DWORD ms on Windows */
            setsockopt(rsock, SOL_SOCKET, SO_RCVTIMEO, (char *)&tv, sizeof(tv));
#else
            struct timeval tv = {1, 0};
            setsockopt(rsock, SOL_SOCKET, SO_RCVTIMEO, (char *)&tv, sizeof(tv));
#endif
            int n = (int)recvfrom(rsock, buf, (int)sizeof(buf) - 1, 0,
                                  (struct sockaddr *)&from,
                                  (ACCEPT_LEN_T *)&flen);
            if (!g_running || n <= 0) continue;
            buf[n] = '\0';
            std::string req(buf);
            if (req.find("M-SEARCH")                == std::string::npos) continue;
            if (req.find("urn:screen-share:receiver") == std::string::npos) continue;
            /* Advertise the IP of the NIC facing the requester (multi-homed safe) */
            std::string lip = getLocalIPForPeer(ipv4Text(from.sin_addr));
            if (lip.empty()) lip = getLocalIPAddress();
            std::string resp_str =
                "HTTP/1.1 200 OK\r\n"
                "CACHE-CONTROL: max-age=30\r\n"
                "DATE: " + std::to_string((long long)time(nullptr)) + "\r\n"
                "LOCATION: http://" + lip + ":" +
                    std::to_string(TCP_STREAM_PORT) + "/\r\n"
                "SERVER: ScreenShare/1.0\r\n"
                "ST: urn:screen-share:receiver\r\n"
                "NAME: " + localHostName() + "\r\n"
                "USN: uuid:screen-share-" + lip + "\r\n\r\n";
            sendto(rsock, resp_str.c_str(), (int)resp_str.size(), 0,
                   (struct sockaddr *)&from, (ACCEPT_LEN_T)flen);
            mivaraStatWrite("SSDP: replied to " + ipv4Text(from.sin_addr) +
                            " (as " + lip + ")");
        } });

    /* NOTIFY thread */
    plat_sock_t nsock = socket(AF_INET, SOCK_DGRAM, 0);
    if (PLAT_VALID(nsock))
    {
        int bc = 1, ttl = 4;
        setsockopt(nsock, SOL_SOCKET, SO_BROADCAST, (char *)&bc, sizeof(bc));
        setsockopt(nsock, IPPROTO_IP, IP_MULTICAST_TTL, (char *)&ttl, sizeof(ttl));
        std::string lip = getLocalIPAddress();
        std::string notify =
            "NOTIFY * HTTP/1.1\r\n"
            "HOST: " +
            std::string(SSDP_ADDR) + ":" +
            std::to_string(SSDP_PORT) + "\r\n"
                                        "CACHE-CONTROL: max-age=30\r\n"
                                        "LOCATION: http://" +
            lip + ":" +
            std::to_string(TCP_STREAM_PORT) + "/\r\n"
                                              "NT: urn:screen-share:receiver\r\n"
                                              "NTS: ssdp:alive\r\n"
                                              "SERVER: ScreenShare/1.0\r\n"
                                              "NAME: " +
            localHostName() + "\r\n"
                              "USN: uuid:screen-share-" +
            lip + "\r\n\r\n";
        struct sockaddr_in dest = {};
        dest.sin_family = AF_INET;
        dest.sin_port = htons(SSDP_PORT);
        inet_pton(AF_INET, SSDP_ADDR, &dest.sin_addr);
        struct sockaddr_in bdest = {};
        bdest.sin_family = AF_INET;
        bdest.sin_port = htons(SSDP_PORT);
        bdest.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        int nc = 0;
        while (g_running)
        {
            sendto(nsock, notify.c_str(), (int)notify.size(), 0,
                   (struct sockaddr *)&dest, sizeof(dest));
            sendto(nsock, notify.c_str(), (int)notify.size(), 0,
                   (struct sockaddr *)&bdest, sizeof(bdest));
            mivaraStatWrite("SSDP: NOTIFY #" + std::to_string(++nc));
            for (int i = 0; i < 30 && g_running; i++)
                std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        PLAT_CLOSE(nsock);
    }

    resp.join();
    PLAT_CLOSE(rsock);
    mivaraStatWrite("SSDP: stopped");
}

/* ══════════════════════════════════════════════════════════════════════════
 * PORT SERVICE THREAD
 * ══════════════════════════════════════════════════════════════════════════ */
static void portServiceThread()
{
    ports_service_run(mivara_service_should_stop);
}

/* ══════════════════════════════════════════════════════════════════════════
 * CLIENT CONNECTION HANDLER  –  screen extender + mirror
 * ══════════════════════════════════════════════════════════════════════════ */
/* Read exactly len bytes, polling so shutdown and the handshake deadline are
 * honoured even while a peer is silent (e.g. its user is typing a password).
 * `got_out` reports partial progress and `timed_out` distinguishes a silent
 * source that hit the deadline from a bare connect/close probe. */
static int recvAllTimed(plat_sock_t s, void *buf, size_t len,
                        int64_t deadline_ms, size_t *got_out = nullptr,
                        bool *timed_out = nullptr)
{
    if (got_out) *got_out = 0;
    if (timed_out) *timed_out = false;
    char *p = (char *)buf;
    size_t got = 0;
#ifdef _WIN32
    DWORD to = 250;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (char *)&to, sizeof(to));
#else
    struct timeval tv = {0, 250000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    while (got < len) {
        if (!g_running) return -1;
        if (steadyMs() > deadline_ms) {
            if (timed_out) *timed_out = true;
            return -1;
        }
        const int n = (int)recv(s, p + got, (int)(len - got), 0);
        if (n > 0) {
            got += (size_t)n;
            if (got_out) *got_out = got;
            continue;
        }
        if (n == 0) return -1;                    /* peer closed */
#ifdef _WIN32
        const int err = WSAGetLastError();
        if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK || err == WSAEINTR)
            continue;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            continue;
#endif
        return -1;
    }
    return 0;
}

/* The device name is attacker-controlled: keep it printable and free of the
 * '|' that separates STAT fields (the GUI logs it verbatim). */
static std::string deviceNameFromWire(const HsRequestExtV3 &ext)
{
    std::string d;
    for (size_t i = 0; i < sizeof(ext.device); i++) {
        const unsigned char c = (unsigned char)ext.device[i];
        if (!c) break;
        d.push_back((c < 0x20 || c == 0x7f || c == '|') ? '?' : (char)c);
    }
    if (d.size() > 32) d.resize(32);
    return d;
}

/* Refusal path: HsResponseV2 only (the extension is sent on success).
 *
 * Invariant: every HsResponseV2 emitted BEFORE HsAuthStart must carry
 * TVHS_MAGIC + TVHS_VERSION. The sender classifies a first frame by magic and
 * version, so a current-version refusal is reported as its real status instead
 * of "old peer". Statuses used before the challenge: HS_ERR_DIMS (display-size
 * probe — a successful size answer, not an error), HS_ERR_VERSION,
 * HS_ERR_BUSY and HS_ERR_AUTH_CONFIG. Do not hand-build these responses. */
static int sendHsStatus(plat_sock_t s, uint32_t status, CodecId codec)
{
    HsResponseV2 r = {};
    int dw = 0, dh = 0;
    dispCacheGet(dw, dh);
    r.magic        = htonl(TVHS_MAGIC);
    r.version      = htonl(TVHS_VERSION);
    r.recv_width   = htonl((uint32_t)dw);
    r.recv_height  = htonl((uint32_t)dh);
    r.status       = htonl(status);
    r.codec        = htonl((uint32_t)codec);
    return send_all_p(s, &r, sizeof(r));
}

/* Hardware decoding is opt-in. D3D11VA downloads every decoded frame to
 * system memory; on a 1440p stream that costs about as much as a four-thread
 * software decode, without the portability. `MIVARA_DECODE=hw` enables it for
 * machines whose CPU is the bottleneck and whose GPU download is cheap.
 * `MIVARA_DECODE=sw` documents the default. */
static bool decodeWantHw()
{
    const char *env = std::getenv("MIVARA_DECODE");
    return env && std::strcmp(env, "hw") == 0;
}

/* ── 17081 handshake admission, total budget and abandon cooldown ───────────
 * Four fixed workers serve every 17081 handshake, and a password handshake may
 * legitimately wait for a typed password. Without admission, a single
 * unauthenticated source can hold all workers and queue slots with silent
 * connections. Each source has at most one active unfinished handshake and a
 * local cooldown after repeated protocol-stage abandons; every stage is also
 * capped by one whole-handshake budget (10 s request + 15 s identity +
 * 150 s proof, plus margin). A same-source connection arriving while an old
 * pre-approval handshake is still pending replaces that stale handshake:
 * queued probes and half-open proof waits must not block a normal retry. A
 * handshake waiting on a visible manual prompt or already authorized is
 * protected and the newcomer is answered HS_ERR_BUSY. The shared
 * password-failure throttle remains in auth.cpp so alternating
 * 17081/17084/17086 does not grant extra budgets. */
static const int RX_HS_SLOTS = 32;
static const int RX_HS_MAX_PENDING_PER_IP = 1;
static const size_t RX_HS_MAX_QUEUE = 16;
static const int RX_HS_FREE_ABANDONS = 2;
static const int64_t RX_HS_COOLDOWN_BASE_MS = 2000;
static const int64_t RX_HS_COOLDOWN_MAX_MS = 60000;
static const int64_t RX_HS_BUDGET_MS = 180000;

enum RxHsStage
{
    RX_HS_STAGE_QUEUED = 0,
    RX_HS_STAGE_RUNNING,
    RX_HS_STAGE_APPROVAL,
    RX_HS_STAGE_GRANTING
};

struct RxHsEntry
{
    std::string ip;
    int      pending = 0;
    uint64_t active_id = 0;       /* admission currently holding pending */
    plat_sock_t active_sock = PLAT_INVALID;
    RxHsStage stage = RX_HS_STAGE_QUEUED;
    int      strikes = 0;
    int64_t  until_ms = 0;        /* abuse-cooldown end (0 = none) */
    int64_t  last_ms = 0;         /* last admission, for eviction */
    int64_t  last_success_ms = 0; /* completed session; see rxHsRelease */
};

static std::mutex g_hs_mtx;
static RxHsEntry g_hs[RX_HS_SLOTS];
static unsigned g_hs_next = 0;
static uint64_t g_hs_active_seq = 0;

/* Caller holds g_hs_mtx. */
static RxHsEntry *rxHsFind(const std::string &ip)
{
    for (auto &e : g_hs)
        if (!e.ip.empty() && e.ip == ip) return &e;
    return nullptr;
}

/* Caller holds g_hs_mtx. Evicts the least recently used idle entry; an entry
 * with an unfinished handshake is never evicted. */
static RxHsEntry *rxHsSlot(const std::string &ip)
{
    for (auto &e : g_hs)
        if (!e.ip.empty() && e.ip == ip) return &e;
    for (auto &e : g_hs)
        if (e.ip.empty()) { e.ip = ip; return &e; }
    RxHsEntry *victim = nullptr;
    for (auto &e : g_hs) {
        if (e.pending > 0) continue;
        if (!victim || e.last_ms < victim->last_ms) victim = &e;
    }
    if (!victim) victim = &g_hs[g_hs_next++ % RX_HS_SLOTS];
    *victim = RxHsEntry{};
    victim->ip = ip;
    return victim;
}

/* Refuse a connection from the accept loop with an explicit HS_ERR_BUSY.
 * Drain what the peer already sent so a Windows close() does not become an RST
 * that discards the reply, and bound the write so a zero-window peer cannot
 * stall the dispatcher. */
static void rejectWithBusy(plat_sock_t s)
{
    char buf[512];
    for (int i = 0; i < 8; i++) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(s, &rd);
        struct timeval zero = {0, 0};
#ifdef _WIN32
        const int sel = select(0, &rd, nullptr, nullptr, &zero);
#else
        const int sel = select((int)s + 1, &rd, nullptr, nullptr, &zero);
#endif
        if (sel <= 0 || !FD_ISSET(s, &rd)) break;
        if (recv(s, buf, (int)sizeof(buf), 0) <= 0) break;
    }
#ifdef _WIN32
    DWORD to = 200;
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&to, sizeof(to));
#else
    struct timeval tv = {0, 200000};
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
    sendHsStatus(s, HS_ERR_BUSY, CODEC_RAW);
#ifdef _WIN32
    shutdown(s, SD_SEND);
#else
    shutdown(s, SHUT_WR);
#endif
}

/* Admit one handshake from `ip` on `sock`. Caller holds g_sess_mtx (needed to
 * inspect/remove queued connections). A stale pre-approval admission from the
 * same source is replaced: a queued old socket is returned in `*close_old` for
 * the caller to close after unlocking, while a worker-owned socket is shut
 * down here. Its worker then sees the active id changed, skips release/abuse
 * accounting, and closes the fd itself after this lock is dropped. Returns
 * false on cooldown, a protected approval/grant, or a full queue. */
static bool rxHsAdmit(const std::string &ip, plat_sock_t sock,
                      uint64_t *id_out, plat_sock_t *close_old)
{
    *id_out = 0;
    *close_old = PLAT_INVALID;
    std::lock_guard<std::mutex> lk(g_hs_mtx);
    RxHsEntry *e = rxHsSlot(ip);
    const int64_t now = steadyMs();
    if (e->until_ms) {
        if (now < e->until_ms) return false;
        e->until_ms = 0;
        e->strikes = 0;
    }

    const bool replacing = (e->pending >= RX_HS_MAX_PENDING_PER_IP);
    bool queued_old = false;
    if (replacing) {
        /* Never steal a request the user is deciding on or a grant in flight. */
        if (e->stage == RX_HS_STAGE_APPROVAL ||
            e->stage == RX_HS_STAGE_GRANTING)
            return false;
        if (e->active_id) {
            for (const auto &p : g_handshake_q)
                if (p.id == e->active_id) { queued_old = true; break; }
        }
    }
    const size_t qsize = g_handshake_q.size() - (queued_old ? 1 : 0);
    if (qsize >= RX_HS_MAX_QUEUE) return false;

    if (replacing) {
        if (queued_old) {
            for (size_t i = 0; i < g_handshake_q.size(); i++) {
                if (g_handshake_q[i].id == e->active_id) {
                    *close_old = g_handshake_q[i].sock;
                    g_handshake_q.erase(g_handshake_q.begin() + (long)i);
                    break;
                }
            }
        } else if (PLAT_VALID(e->active_sock)) {
            /* The owning worker closes this socket only after rxHsRelease()
             * takes g_hs_mtx, so shutting it down while holding the lock cannot
             * hit a closed or reused descriptor. */
#ifdef _WIN32
            shutdown(e->active_sock, SD_BOTH);
#else
            shutdown(e->active_sock, SHUT_RDWR);
#endif
        }
    }

    uint64_t id = ++g_hs_active_seq;
    if (!id) id = ++g_hs_active_seq;      /* never hand out id 0 */
    e->pending = 1;
    e->active_id = id;
    e->active_sock = sock;
    e->stage = RX_HS_STAGE_QUEUED;
    e->last_ms = now;
    *id_out = id;
    return true;
}

/* Release an admission. `abandoned` is only for a protocol-stage timeout,
 * partial frame or early hang-up before authorization; a refusal, a completed
 * proof or a local shutdown must not punish the source. A release whose id is
 * no longer active was superseded by a newer same-source admission and must
 * not touch that newer handshake or its cooldown. */
static void rxHsRelease(const std::string &ip, uint64_t id,
                        bool abandoned, bool success)
{
    std::lock_guard<std::mutex> lk(g_hs_mtx);
    RxHsEntry *e = rxHsFind(ip);
    if (!e || e->pending <= 0 || e->active_id != id) return;
    e->pending--;
    e->active_id = 0;
    e->active_sock = PLAT_INVALID;
    e->stage = RX_HS_STAGE_QUEUED;
    const int64_t now = steadyMs();
    if (success) {
        e->strikes = 0;
        e->until_ms = 0;
        e->last_success_ms = now;
        return;
    }
    if (!abandoned) return;
    /* A reconnect immediately after a completed session is more likely a
     * flaky link than handshake abuse. */
    if (e->last_success_ms && now - e->last_success_ms < 60000) return;
    e->strikes++;
    if (e->strikes > RX_HS_FREE_ABANDONS) {
        const int step = e->strikes - RX_HS_FREE_ABANDONS - 1;
        const int shift = step < 5 ? step : 5;
        int64_t cd = RX_HS_COOLDOWN_BASE_MS << shift;
        if (cd > RX_HS_COOLDOWN_MAX_MS) cd = RX_HS_COOLDOWN_MAX_MS;
        e->until_ms = now + cd;
    }
}

/* Caller must not hold g_hs_mtx. */
static bool rxHsSetStage(const std::string &ip, uint64_t id, RxHsStage stage)
{
    std::lock_guard<std::mutex> lk(g_hs_mtx);
    RxHsEntry *e = rxHsFind(ip);
    if (!e || e->pending <= 0 || e->active_id != id) return false;
    e->stage = stage;
    return true;
}

static bool rxHsIsActive(const std::string &ip, uint64_t id)
{
    std::lock_guard<std::mutex> lk(g_hs_mtx);
    RxHsEntry *e = rxHsFind(ip);
    return e && e->pending > 0 && e->active_id == id;
}

/* Releases the source's pending slot on every handshakeOne() exit path. The
 * admission id prevents a superseded worker from releasing a newer one. */
struct RxHsGuard
{
    RxHsGuard(const std::string &ip, uint64_t id) : ip(ip), id(id) {}
    RxHsGuard(const RxHsGuard &) = delete;
    RxHsGuard &operator=(const RxHsGuard &) = delete;
    ~RxHsGuard() { rxHsRelease(ip, id, abandoned, success); }

    bool activate() { return rxHsSetStage(ip, id, RX_HS_STAGE_RUNNING); }
    bool setStage(RxHsStage stage) { return rxHsSetStage(ip, id, stage); }
    bool superseded() const { return !rxHsIsActive(ip, id); }
    void markAbandoned() { abandoned = true; }
    void markSuccess() { success = true; }

    std::string ip;
    uint64_t id = 0;
    bool abandoned = false;
    bool success = false;
};

/* Deadline for one handshake stage, capped by the whole-handshake budget. */
static int64_t rxHsDeadline(int64_t start_ms, int64_t stage_ms)
{
    const int64_t stage = steadyMs() + stage_ms;
    const int64_t budget = start_ms + RX_HS_BUDGET_MS;
    return stage < budget ? stage : budget;
}

/* ══════════════════════════════════════════════════════════════════════════
 * HANDSHAKE WORKER  –  v3 authorization (runs off the main thread)
 * ══════════════════════════════════════════════════════════════════════════ */
static bool handshakeOne(plat_sock_t client, const std::string &client_ip,
                         RxHsGuard &adm)
{
    int sb = SOCK_BUF;
    setsockopt(client, SOL_SOCKET, SO_RCVBUF, (char *)&sb, sizeof(sb));

    const int64_t hs_start = steadyMs();

    /* ── 1. HsRequestV2 (48 B) ── */
    HsRequestV2 wire = {};
    size_t got = 0;
    bool timed_out = false;
    if (recvAllTimed(client, &wire, sizeof(wire),
                     rxHsDeadline(hs_start, 10000), &got, &timed_out) < 0) {
        /* A bare TCP connect/close (port probe) is not an abandoned
         * handshake; a partial frame, a silent source that hits the 10 s
         * deadline, or a read error from a connected peer is. */
        if (g_running && !adm.superseded() && (got > 0 || timed_out)) {
            mivaraAuthThrottleNoteAbuse(client_ip);
            adm.markAbandoned();
        }
        return false;
    }
    if (ntohl(wire.magic) != TVHS_MAGIC) {
        showLegacyPeerError();
        return false;
    }
    HsRequestV2 req = wire;       /* keep the wire bytes: the proof binds them */
    hsReqFromWire(req);

    /* ── 2. Display-size probe: no session, no authorization ──
     * It reveals only the display size and starts nothing. The answer carries
     * TVHS_VERSION, so only a same-version sender accepts it; it can never
     * reach the session path. */
    if (req.width == 0 && req.height == 0) {
        int dw = 0, dh = 0;
        dispCacheGet(dw, dh);
        /* Same status and dimensions as before, but built by the single helper
         * so the magic/version invariant cannot drift (issue 7). */
        if (sendHsStatus(client, HS_ERR_DIMS, CODEC_RAW) >= 0) {
            std::lock_guard<std::mutex> lk(g_stat_mtx);
            std::cout << "Display probe -> " << dw << "x" << dh << "\n";
        }
        return false;
    }

    /* A version-mismatched peer never reaches the authorization exchange. */
    if (req.version != TVHS_VERSION) {
        emitRxStat("error", "msg=version_mismatch");
        sendHsStatus(client, HS_ERR_VERSION, CODEC_RAW);
        return false;
    }

    const RxPolicy pol = currentPolicy();
    if (policyRefusesAll(pol)) {
        emitRxStat("error", "msg=auth_config");
        sendHsStatus(client, HS_ERR_AUTH_CONFIG, CODEC_RAW);
        return false;
    }

    /* A throttled source is refused BEFORE the challenge, so it cannot make
     * the receiver spend PBKDF2 work or learn the salt/iterations (issue 6).
     * The check is repeated after the identity frame as defence in depth. */
    if (pol.mode == MIVARA_AUTH_PASSWORD &&
        mivaraAuthThrottleRetryAfter(client_ip) > 0) {
        emitRxStat("error", "msg=auth_throttled");
        sendHsStatus(client, HS_ERR_AUTH, CODEC_RAW);
        return false;
    }

    /* ── 3. Cross-mode session slot (17081 video + 17084 stitch) ──
     * A cheap pre-check answers BUSY before the challenge. The slot itself is
     * claimed only after authorization succeeds — or just before a manual
     * prompt — so an unauthenticated peer cannot pin it for the whole
     * identity/proof budget and starve legitimate senders. The guard releases
     * the claim on every early return; it is handed to GrantedSession only on
     * success. */
    if (mivaraSessionOwner() != MIVARA_SESSION_NONE) {
        sendHsStatus(client, HS_ERR_BUSY, CODEC_RAW);
        return false;
    }
    SessionLeaseGuard lease_guard;

    /* ── 4. Challenge ──
     * The KDF parameters are only meaningful (and only disclosed) in password
     * mode; open/manual peers cannot use them. */
    HsAuthStart as = {};
    as.magic    = htonl(TVHA_MAGIC);
    as.version  = htonl(TVHA_VERSION);
    as.mode     = htonl((uint32_t)pol.mode);
    if (pol.mode == MIVARA_AUTH_PASSWORD) {
        as.kdf_iter = htonl(pol.iter);
        std::memcpy(as.salt, pol.salt, sizeof(as.salt));
    }
    if (!mivaraRandomBytes(as.nonce, sizeof(as.nonce))) {
        emitRxStat("error", "msg=auth_config");
        sendHsStatus(client, HS_ERR_AUTH_CONFIG, CODEC_RAW);
        return false;
    }
    if (send_all_p(client, &as, sizeof(as)) < 0) {
        if (g_running && !adm.superseded()) {
            mivaraAuthThrottleNoteAbuse(client_ip);
            adm.markAbandoned();
        }
        return false;
    }

    /* ── 5. Sender identity ── */
    HsRequestExtV3 ext = {};
    if (recvAllTimed(client, &ext, sizeof(ext),
                     rxHsDeadline(hs_start, 15000)) < 0) {
        /* A peer that opens a handshake and stalls is abuse; counting it here
         * (all modes) keeps repeated slot-grabbing from being free. */
        if (g_running && !adm.superseded()) {
            mivaraAuthThrottleNoteAbuse(client_ip);
            adm.markAbandoned();
        }
        return false;
    }
    if (ntohl(ext.magic) != TVHX_MAGIC || ntohl(ext.version) != TVHA_VERSION) {
        if (!adm.superseded()) {
            mivaraAuthThrottleNoteAbuse(client_ip);
            adm.markAbandoned();
        }
        sendHsStatus(client, HS_ERR_AUTH, CODEC_RAW);
        return false;
    }
    const std::string device = deviceNameFromWire(ext);

    /* ── 6. Policy enforcement ── */
    if (pol.mode == MIVARA_AUTH_PASSWORD) {
        /* Defence in depth: the pre-challenge check may have aged while the
         * sender was typing the password. */
        if (mivaraAuthThrottleRetryAfter(client_ip) > 0) {
            emitRxStat("error", "msg=auth_throttled");
            sendHsStatus(client, HS_ERR_AUTH, CODEC_RAW);
            return false;
        }
        HsAuthProof proof = {};
        /* The sender's password prompt allows 120 s; the stage deadline is
         * additionally capped by the whole-handshake budget. */
        if (recvAllTimed(client, &proof, sizeof(proof),
                         rxHsDeadline(hs_start, 150000)) < 0) {
            if (g_running && !adm.superseded()) {
                mivaraAuthThrottleNoteAbuse(client_ip);
                adm.markAbandoned();
            }
            return false;
        }
        if (ntohl(proof.magic) != TVHA_MAGIC ||
            ntohl(proof.version) != TVHA_VERSION) {
            if (!adm.superseded()) {
                mivaraAuthThrottleNoteAbuse(client_ip);
                adm.markAbandoned();
            }
            sendHsStatus(client, HS_ERR_AUTH, CODEC_RAW);
            return false;
        }
        uint8_t bound[sizeof(HsRequestV2) + sizeof(HsRequestExtV3)];
        std::memcpy(bound, &wire, sizeof(wire));
        std::memcpy(bound + sizeof(wire), &ext, sizeof(ext));
        uint8_t expect[32];
        /* auth.h derives a purpose-separated key internally; the stored record
         * is never used directly as the MAC key. */
        mivaraAuthProof(pol.hash, MIVARA_AUTH_PURPOSE_VIDEO, as.nonce, bound,
                        sizeof(bound), expect);
        const bool proof_ok = mivaraConstEq(expect, proof.proof, 32);
        mivaraSecureZero(expect, sizeof(expect));
        if (!proof_ok) {
            if (!adm.superseded()) {
                mivaraAuthThrottleNoteFailure(client_ip);
                emitRxStat("error", "msg=auth_failed");
                sendHsStatus(client, HS_ERR_AUTH, CODEC_RAW);
            }
            return false;
        }
        mivaraAuthThrottleNoteSuccess(client_ip);
    } else if (pol.mode == MIVARA_AUTH_MANUAL) {
        /* A source that keeps raising prompts (timeouts, hangups) is cooled
         * down before it can flash another dialog. */
        if (mivaraAuthThrottleRetryAfter(client_ip) > 0) {
            emitRxStat("error", "msg=auth_throttled");
            sendHsStatus(client, HS_ERR_DENIED, CODEC_RAW);
            return false;
        }
        /* Protect the request before claiming the slot: once the prompt can
         * become visible, a same-source newcomer is answered BUSY instead of
         * stealing the dialog. */
        if (!adm.setStage(RX_HS_STAGE_APPROVAL)) return false;
        /* Hold the slot across the prompt: a human decision must not be lost
         * when the other port finishes authorizing first. The 30 s dialog is
         * the only unauthenticated hold, and repeat offenders are throttled
         * above. */
        if (!lease_guard.acquire(MIVARA_SESSION_VIDEO, APPROVAL_TIMEOUT_MS + 15000)) {
            sendHsStatus(client, HS_ERR_BUSY, CODEC_RAW);
            return false;
        }
        const ApprovalResult ar =
            g_gui_mode ? waitManualApproval(client_ip, device, client)
                       : nativeManualPrompt(client_ip, device, client);
        if (ar != APPROVAL_ALLOW) {
            if (ar == APPROVAL_TIMEOUT) {
                mivaraAuthThrottleNoteAbuse(client_ip);
                adm.markAbandoned();
                emitRxStat("error", "msg=auth_timeout");
                sendHsStatus(client, HS_ERR_AUTH_TIMEOUT, CODEC_RAW);
            } else if (ar == APPROVAL_DENY) {
                mivaraAuthThrottleNoteFailure(client_ip);
                emitRxStat("error", "msg=auth_denied");
                sendHsStatus(client, HS_ERR_DENIED, CODEC_RAW);
            } else if (ar == APPROVAL_BUSY) {
                emitRxStat("error", "msg=peer_busy");
                sendHsStatus(client, HS_ERR_BUSY, CODEC_RAW);
            } else if (ar == APPROVAL_CANCELLED) {
                /* The peer hung up (or we are shutting down): do not write to
                 * a socket that is already gone (SIGPIPE on POSIX). */
                if (g_running) {
                    mivaraAuthThrottleNoteAbuse(client_ip);
                    adm.markAbandoned();
                }
                emitRxStat("error", "msg=auth_cancelled");
            } else {
                emitRxStat("error", "msg=auth_unavailable");
                if (!peerGone(client))
                    sendHsStatus(client, HS_ERR_AUTH, CODEC_RAW);
            }
            return false;
        }
    }

    /* Password/open have no human decision to protect: claim now, right before
     * the grant. Manual already claimed before its prompt. From here on the
     * source is authorized; a same-source newcomer must not replace it. */
    if (!adm.setStage(RX_HS_STAGE_GRANTING)) return false;
    if (!lease_guard.acquire(MIVARA_SESSION_VIDEO, 30000)) {
        sendHsStatus(client, HS_ERR_BUSY, CODEC_RAW);
        return false;
    }
    if (!mivaraSessionPromote(lease_guard.lease)) {
        sendHsStatus(client, HS_ERR_BUSY, CODEC_RAW);
        return false;
    }

    /* ── 7. Stream parameters + decoder (reject, never downgrade) ── */
    uint32_t hs_status = HS_OK;
    const int w = (int)req.width, h = (int)req.height, fps = (int)req.fps;
    if (w <= 0 || w > 7680 || h <= 0 || h > 4320 || fps <= 0 || fps > 240)
        hs_status = HS_ERR_DIMS;
    else if (!codecSupported(req.codec))
        hs_status = HS_ERR_CODEC;

    CodecId sess_codec = CODEC_RAW;
    std::unique_ptr<Decoder> decoder(new Decoder());
    if (hs_status == HS_OK) {
        sess_codec = (CodecId)req.codec;
        if (req.codec >= (uint32_t)CODEC_H264) {
            /* 4:4:4 has no D3D11VA representation; asking for hardware there
             * would only produce a black gap until the next IDR. */
            const bool want_hw = decodeWantHw() &&
                (req.codec_flags & CODEC_FLAG_CHROMA_444) == 0;
            const std::string derr = decoder->open(sess_codec, w, h, want_hw);
            if (!derr.empty()) {
                std::lock_guard<std::mutex> lk(g_stat_mtx);
                std::cerr << "Decoder open failed: " << derr << "\n";
                hs_status = HS_ERR_DECODER;
            } else {
                std::lock_guard<std::mutex> lk(g_stat_mtx);
                std::cout << "Decoder: " << decoder->implName() << "\n";
            }
        }
    }
    if (hs_status != HS_OK) {
        emitRxStat("error",
                   hs_status == HS_ERR_DIMS    ? "msg=dims_rejected"
                   : hs_status == HS_ERR_CODEC ? "msg=codec_rejected"
                                               : "msg=decoder_unavailable");
        sendHsStatus(client, hs_status, sess_codec);
        return false;
    }

    /* ── 8. Grant: install the token, then answer ──
     * The slot was claimed and promoted right after authorization (see 6b/7).
     * The token is installed BEFORE the first success byte is sent, so a
     * sender that dials 17083 immediately after copying it cannot race the
     * gate (issue 9). Any failure rolls the token back; the lease guard
     * releases the cross-mode slot. */
    uint8_t token[HS_TOKEN_BYTES] = {};
    if (!mivaraRandomBytes(token, sizeof(token))) {
        emitRxStat("error", "msg=auth_config");
        sendHsStatus(client, HS_ERR_AUTH_CONFIG, sess_codec);
        return false;
    }
    mivaraSessionTokenInstall(token);

    bool sent = (sendHsStatus(client, HS_OK, sess_codec) == 0);
    if (sent) {
        HsResponseExtV3 ok = {};
        ok.magic   = htonl(TVHR_MAGIC);
        ok.version = htonl(TVHA_VERSION);
        std::memcpy(ok.token, token, sizeof(ok.token));
        std::memcpy(ok.device_id, g_device_id, sizeof(ok.device_id));
        sent = (send_all_p(client, &ok, sizeof(ok)) == 0);
    }
    if (!sent) {
        mivaraSessionTokenClearIf(token);
        mivaraSecureZero(token, sizeof(token));
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(g_stat_mtx);
        std::cout << "Sender: " << w << "x" << h << " @ " << fps
                  << " FPS  mode="
                  << (req.mode == MODE_TRUE_EXTEND ? "extend" : "mirror")
                  << "  codec=" << codecToString(sess_codec)
                  << "  device=" << device << "  ip=" << client_ip << "\n";
    }

    GrantedSession s;
    s.sock    = client;
    s.ip      = client_ip;
    s.device  = device;
    s.req     = req;
    s.decoder = std::move(decoder);
    s.codec   = sess_codec;
    s.lease   = lease_guard.lease;
    std::memcpy(s.token, token, sizeof(s.token));

    {
        std::lock_guard<std::mutex> lk(g_sess_mtx);
        if (g_sess_q.size() >= 4 || !g_running) {
            mivaraSessionTokenClearIf(token);
            mivaraSecureZero(token, sizeof(token));
            return false;
        }
        g_sess_q.push_back(std::move(s));
        /* Ownership of the slot moved into the queued session. */
        lease_guard.dismiss();
    }
    mivaraSecureZero(token, sizeof(token));
    g_sess_cv.notify_all();
    adm.markSuccess();
    return true;
}

/* Fixed worker pool: handshakes may block on a human decision, but the
 * listener must keep accepting so a second sender immediately learns the
 * receiver is busy instead of waiting in the backlog. */
static void handshakeWorkerLoop()
{
    for (;;) {
        PendingHandshake pending;
        {
            std::unique_lock<std::mutex> lk(g_sess_mtx);
            g_sess_cv.wait(lk, [] {
                return !g_running || !g_handshake_q.empty();
            });
            if (g_handshake_q.empty()) {
                if (!g_running) return;
                continue;
            }
            pending = std::move(g_handshake_q.front());
            g_handshake_q.pop_front();
        }
        bool close_sock = true;
        {
            RxHsGuard adm(pending.ip, pending.id);
            if (adm.activate() &&
                handshakeOne(pending.sock, pending.ip, adm))
                close_sock = false;   /* ownership moved to GrantedSession */
        }
        /* Close only after RxHsGuard released (or was superseded), so the
         * accept loop can never shut down a reused descriptor. */
        if (close_sock)
            PLAT_CLOSE(pending.sock);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * SESSION  –  runs on the main thread (SDL requirement)
 * ══════════════════════════════════════════════════════════════════════════ */
static void setActiveClient(plat_sock_t s)
{
    std::lock_guard<std::mutex> lk(g_active_mtx);
    g_active_client = s;
    g_disconnect_req = false;
}

static void clearActiveClient()
{
    std::lock_guard<std::mutex> lk(g_active_mtx);
    g_active_client = PLAT_INVALID;
    g_disconnect_req = false;
}

/* Called from the stdin thread: unblock the session's recv(). Only shutdown()
 * is used (never close) so the main thread keeps sole ownership of the
 * handle and a reused descriptor can never be affected. */
static void requestSessionDisconnect()
{
    std::lock_guard<std::mutex> lk(g_active_mtx);
    g_disconnect_req = true;
    if (PLAT_VALID(g_active_client)) {
#ifdef _WIN32
        shutdown(g_active_client, SD_BOTH);
#else
        shutdown(g_active_client, SHUT_RDWR);
#endif
    }
}

/* Put the session window above whatever the receiver user was looking at
 * when the session opened — exactly once, never staying always-on-top.
 * SDL_RaiseWindow() is SetForegroundWindow() on Windows, which the
 * foreground lock refuses while the receiver runs in the background, and a
 * plain HWND_TOP can likewise leave the window behind the foreground app.
 * Briefly entering the topmost band works: dropping HWND_TOPMOST puts the
 * window at the top of the normal z-order, and later window switches reorder
 * it like any other window. */
static void raiseSessionWindowOnce(SDL_Window *win)
{
#ifdef _WIN32
    SDL_SysWMinfo wm;
    SDL_VERSION(&wm.version);
    if (SDL_GetWindowWMInfo(win, &wm) && wm.subsystem == SDL_SYSWM_WINDOWS)
    {
        SetWindowPos(wm.info.win.window, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        SetWindowPos(wm.info.win.window, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        return;
    }
#endif
    SDL_RaiseWindow(win);
}

static bool runSession(GrantedSession &sess)
{
    plat_sock_t client = sess.sock;
    const std::string client_ip = sess.ip;
    Decoder &decoder = *sess.decoder;
    CodecId sess_codec = sess.codec;

    int sb = SOCK_BUF;
    setsockopt(client, SOL_SOCKET, SO_RCVBUF, (char *)&sb, sizeof(sb));
    /* Backstop only: the sender retries a stalled send for up to 12 s before
     * dropping the session, so this must stay comfortably above that. A
     * shorter value turned a transient link stall into a disconnect. */
#ifdef _WIN32
    DWORD to = 30000;
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, (char *)&to, sizeof(to));
#else
    struct timeval tv = {30, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    SCREEN_WIDTH = (int)sess.req.width;
    SCREEN_HEIGHT = (int)sess.req.height;
    TARGET_FPS = (int)sess.req.fps;
    /* 拼接 is a separate KVM channel (port 17084, kvm.cpp) and never travels
     * on 17081; anything but the documented extend value is a mirror session. */
    DISPLAY_MODE = (sess.req.mode == MODE_TRUE_EXTEND) ? MODE_TRUE_EXTEND
                                                       : MODE_MIRROR;
    const char *modeStr =
        DISPLAY_MODE == MODE_TRUE_EXTEND ? "extend" : "mirror";

    /* ── SDL init ── */
    if (SDL_Init(SDL_INIT_VIDEO) < 0)
    {
        mivaraStatErrWrite(std::string("SDL_Init: ") + SDL_GetError());
        return false;
    }

    /*
     * Window strategy
     * ───────────────
     * Both modes default to borderless fullscreen on the receiver's own
     * display. SDL_WINDOW_FULLSCREEN_DESKTOP covers the entire display
     * without changing the video mode — cross-platform and safe — and F11
     * drops either mode back to a normal resizable window.
     *
     * EXTEND: the window looks like a real second monitor.
     * MIRROR: created windowed at a display-fitting size first, then made
     *   fullscreen, so F11 has a sensible window size to restore to.
     */
    SDL_Window *win = nullptr;
    SDL_Renderer *ren = nullptr;

    if (DISPLAY_MODE == MODE_TRUE_EXTEND)
    {
        /* Borderless fullscreen — looks like a real second monitor */
        win = SDL_CreateWindow(
            "Mivara Extended Display",
            SDL_WINDOWPOS_UNDEFINED_DISPLAY(0),
            SDL_WINDOWPOS_UNDEFINED_DISPLAY(0),
            MY_DISPLAY_WIDTH, MY_DISPLAY_HEIGHT,
            SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP);
    }
    else
    {
        /* Mirror: create at a fitted window size, then cover the display */
        int ww = SCREEN_WIDTH, wh = SCREEN_HEIGHT;
        const int MAX_W = MY_DISPLAY_WIDTH - 60;
        const int MAX_H = MY_DISPLAY_HEIGHT - 100;
        if (ww > MAX_W || wh > MAX_H)
        {
            float sc = std::min((float)MAX_W / (float)ww,
                                (float)MAX_H / (float)wh);
            ww = (int)(ww * sc);
            wh = (int)(wh * sc);
        }
        win = SDL_CreateWindow(
            "Mivara Mirror",
            SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
            ww, wh,
            SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE |
                SDL_WINDOW_FULLSCREEN_DESKTOP);
    }

    if (!win)
    {
        mivaraStatErrWrite(std::string("Window: ") + SDL_GetError());
        SDL_Quit();
        return false;
    }

    ren = SDL_CreateRenderer(win, -1,
                             SDL_RENDERER_ACCELERATED |
                                 SDL_RENDERER_PRESENTVSYNC);
    if (!ren)
    {
        mivaraStatErrWrite(std::string("Renderer: ") + SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        return false;
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");

    /* Note: no SDL_RenderSetLogicalSize(). The render loop below aspect-fits
     * the texture into the real output rectangle, so a stream whose aspect
     * ratio differs from this display gets black bars instead of being
     * stretched. */

    /* Streaming texture. Raw = RGB24 at the sender's resolution.
     * Coded streams create whichever layout the decoder emits (I420/NV12/
     * RGB24) on the first frame, and again on resize. */
    SDL_Texture *tex = nullptr;
    Uint32 tex_pixfmt = 0;
    int tex_w = 0, tex_h = 0;

    auto ensureTex = [&](Uint32 fmt, int w, int h) -> bool {
        if (tex && tex_pixfmt == fmt && tex_w == w && tex_h == h)
            return true;
        if (tex) { SDL_DestroyTexture(tex); tex = nullptr; }
        tex = SDL_CreateTexture(ren, fmt, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!tex) {
            mivaraStatErrWrite(std::string("Texture: ") + SDL_GetError());
            return false;
        }
        tex_pixfmt = fmt;
        tex_w = w;
        tex_h = h;
        return true;
    };

    if (sess_codec < CODEC_H264 &&
        !ensureTex(SDL_PIXELFORMAT_RGB24, SCREEN_WIDTH, SCREEN_HEIGHT))
    {
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        return false;
    }

    mivaraStatWrite("Display ready: " + std::to_string(SCREEN_WIDTH) + "x" +
                    std::to_string(SCREEN_HEIGHT) + " → " +
                    std::to_string(MY_DISPLAY_WIDTH) + "x" +
                    std::to_string(MY_DISPLAY_HEIGHT) + " (" + modeStr + ")");
    mivaraStatWrite("ESC or Q to disconnect");

    /* Draw an initial "connecting" background so the screen goes dark
       rather than showing desktop bleed-through while waiting for frames */
    SDL_SetRenderDrawColor(ren, 5, 5, 15, 255);
    SDL_RenderClear(ren);
    SDL_RenderPresent(ren);

    /* Extend opens a second desktop: make sure it is visible the moment the
     * session starts. One-shot only — later window switches reorder it like
     * any other window, and nothing is kept always-on-top. */
    if (DISPLAY_MODE == MODE_TRUE_EXTEND)
        raiseSessionWindowOnce(win);

    /* ── Receive and render frames ── */
    size_t full_frame = (size_t)SCREEN_WIDTH * SCREEN_HEIGHT * BYTES_PER_PIXEL;
    std::vector<uint8_t> frame;
    frame.reserve(full_frame);
    std::vector<uint8_t> rgb_scratch; /* FMT_OTHER → RGB24 conversion buffer */
    DecodedFrame dec;
    /* After CTRL_RESIZE the decoder is fresh: skip non-key frames (bounded
     * so a mis-flagged IDR can never stall the stream into a black screen). */
    int skip_until_key = 0;

    SDL_Event ev;
    bool streaming = true;
    int frames_rx = 0;
    int display_skips = 0;  /* bounded so a continuously busy socket cannot starve display */
    auto start_time = std::chrono::steady_clock::now();

    setActiveClient(client);
    const uint64_t clip_gen = clipSetPeer(client_ip);
    emitRxStat("start",
               std::string("codec=") + codecToString(sess_codec) +
                   "|mode=" + modeStr +
                   "|src=" + std::to_string(SCREEN_WIDTH) + "x" +
                   std::to_string(SCREEN_HEIGHT) +
                   "|dst=" + std::to_string(MY_DISPLAY_WIDTH) + "x" +
                   std::to_string(MY_DISPLAY_HEIGHT) +
                   "|dev=" + sess.device + "|ip=" + client_ip);

    while (streaming && g_running)
    {
        /* The GUI can end this session (RX|disconnect) while the receiver
         * keeps waiting for the next sender. */
        if (g_disconnect_req) {
            streaming = false;
            break;
        }

        /* Event pump */
        while (SDL_PollEvent(&ev))
        {
            if (ev.type == SDL_QUIT)
            {
                /* Closing the preview window ends the session, not the
                 * receive service: the receiver keeps listening. */
                streaming = false;
            }
            else if (ev.type == SDL_KEYDOWN)
            {
                SDL_Keycode k = ev.key.keysym.sym;
                if (k == SDLK_ESCAPE || k == SDLK_q)
                    streaming = false;
                /* F11: toggle fullscreen (both modes; mirror is fullscreen
                 * by default but can be dropped back to a window) */
                if (k == SDLK_F11)
                {
                    Uint32 flags = SDL_GetWindowFlags(win);
                    SDL_SetWindowFullscreen(
                        win,
                        (flags & SDL_WINDOW_FULLSCREEN_DESKTOP)
                            ? 0
                            : SDL_WINDOW_FULLSCREEN_DESKTOP);
                }
            }
        }
        if (!streaming)
            break;

        /* TCP may return a partial header; never parse uninitialised bytes. */
        uint32_t net_sz = 0;
        int n = 0;
        if (recv_all(client, &net_sz, sizeof(net_sz)) < 0)
        {
            mivaraStatWrite("Sender disconnected or sent an incomplete frame header");
            break;
        }
        uint32_t frame_sz = ntohl(net_sz);

        /* Control packet: CTRL_MARKER + u32 CtrlType + body (proto.h) */
        if (frame_sz == CTRL_MARKER)
        {
            uint32_t ctype = 0;
            if (recv_all(client, &ctype, 4) < 0)
            {
                streaming = false;
                break;
            }
            ctype = ntohl(ctype);

            if (ctype == CTRL_RESIZE || ctype == CTRL_RECONFIG)
            {
                HsRequestV2 rs = {};
                if (recv_all(client, &rs, sizeof(rs)) < 0)
                {
                    streaming = false;
                    break;
                }
                hsReqFromWire(rs);
                int nw = (int)rs.width, nh = (int)rs.height;
                if (nw <= 0 || nw > 7680 || nh <= 0 || nh > 4320)
                {
                    mivaraStatErrWrite("Bad resize header");
                    break;
                }
                /* CTRL_RECONFIG carries live param changes: codec and fps may
                 * differ from the handshake. Always re-open the decoder so a
                 * new SPS/profile (e.g. chroma 420→444) is accepted. */
                if (ctype == CTRL_RECONFIG && rs.codec <= (uint32_t)CODEC_AV1)
                    sess_codec = (CodecId)rs.codec;
                if (rs.fps > 0 && rs.fps <= 240)
                    TARGET_FPS = (int)rs.fps;
                SCREEN_WIDTH = nw;
                SCREEN_HEIGHT = nh;

                if (sess_codec >= CODEC_H264)
                {
                    const bool want_hw = decodeWantHw() &&
                        (rs.codec_flags & CODEC_FLAG_CHROMA_444) == 0;
                    std::string derr =
                        decoder.open(sess_codec, SCREEN_WIDTH, SCREEN_HEIGHT,
                                     want_hw);
                    if (!derr.empty())
                    {
                        mivaraStatErrWrite("Decoder rebuild failed: " + derr);
                        emitRxStat("error", "msg=decoder_rebuild_failed");
                        break;
                    }
                    mivaraStatWrite(std::string("Decoder: ") +
                                    decoder.implName());
                    skip_until_key = 30;
                }
                else
                {
                    skip_until_key = 0;
                }

                if (tex)
                {
                    SDL_DestroyTexture(tex);
                    tex = nullptr;
                }
                tex_pixfmt = 0;
                tex_w = tex_h = 0;
                full_frame = (size_t)SCREEN_WIDTH * SCREEN_HEIGHT * BYTES_PER_PIXEL;
                frame.clear();
                frame.reserve(full_frame);
                mivaraStatWrite(
                    std::string(ctype == CTRL_RECONFIG ? "Reconfigured: "
                                                       : "Resolution changed: ") +
                    std::to_string(SCREEN_WIDTH) + "x" +
                    std::to_string(SCREEN_HEIGHT) +
                    "  codec=" + codecToString(sess_codec));
                emitRxStat(ctype == CTRL_RECONFIG ? "reconfig" : "resize",
                           "src=" + std::to_string(SCREEN_WIDTH) +
                               "x" + std::to_string(SCREEN_HEIGHT));
                continue;
            }
            if (ctype == CTRL_EOS)
            {
                mivaraStatWrite("Sender ended the stream (EOS)");
                streaming = false;
                break;
            }
            if (ctype == CTRL_FORCE_IDR)
            {
                continue; /* encoder-side request – nothing to do here */
            }
            mivaraStatErrWrite("Unknown control type: " +
                               std::to_string(ctype));
            continue;
        }

        if (frame_sz == 0 || frame_sz > MAX_FRAME_BYTES)
        {
            mivaraStatErrWrite("Bad frame size: " +
                               std::to_string(frame_sz));
            break;
        }

        /* Frame data */
        frame.resize(frame_sz);
        size_t got = 0;
        while (got < frame_sz)
        {
            n = (int)recv(client, (char *)frame.data() + got,
                          (int)(frame_sz - got), 0);
            if (n <= 0)
            {
                streaming = false;
                break;
            }
            got += (size_t)n;
        }
        if (!streaming)
            break;

        if (sess_codec >= CODEC_H264)
        {
            /* Coded stream: one access unit per packet */
            std::string derr = decoder.decode(frame.data(), frame.size(), dec);
            if (!derr.empty())
            {
                mivaraStatErrWrite("Decode failed: " + derr);
                emitRxStat("error", "msg=decode_failed");
                break;
            }
            if (!dec.valid())
                continue; /* parser buffering – no frame for this AU yet */
            if (skip_until_key > 0 && !dec.keyframe)
            {
                skip_until_key--;
                continue;
            }
            skip_until_key = 0;

            /* Present can wait for vblank. If more bytes have already arrived,
             * decode the next AU too but do not spend texture-upload/present
             * time on this now-stale image. Never skip the decode itself:
             * later H.264/H.265/AV1 frames may reference it. The bound keeps a
             * continuously busy stream from starving presentation entirely. */
            if (display_skips < 4 && stream_input_pending(client))
            {
                ++display_skips;
                continue;
            }
            display_skips = 0;

            if (dec.fmt == DecodedFrame::FMT_I420)
            {
                if (!ensureTex(SDL_PIXELFORMAT_IYUV, dec.width, dec.height))
                    break;
                SDL_UpdateYUVTexture(tex, nullptr,
                                     dec.plane[0], dec.stride[0],
                                     dec.plane[1], dec.stride[1],
                                     dec.plane[2], dec.stride[2]);
            }
            else if (dec.fmt == DecodedFrame::FMT_NV12)
            {
                if (!ensureTex(SDL_PIXELFORMAT_NV12, dec.width, dec.height))
                    break;
                SDL_UpdateNVTexture(tex, nullptr,
                                    dec.plane[0], dec.stride[0],
                                    dec.plane[1], dec.stride[1]);
            }
            else
            {
                if (!ensureTex(SDL_PIXELFORMAT_RGB24, dec.width, dec.height))
                    break;
                rgb_scratch.resize((size_t)dec.width * dec.height * 3);
                std::string cerr_ =
                    frameToRGB24(dec, rgb_scratch.data(), dec.width * 3);
                if (!cerr_.empty())
                {
                    mivaraStatErrWrite("RGB convert failed: " + cerr_);
                    break;
                }
                SDL_UpdateTexture(tex, nullptr, rgb_scratch.data(),
                                  dec.width * 3);
            }
        }
        else
        {
            /* Raw frames have no reference dependencies, so a stale frame
             * can skip the texture upload/display when a newer one is
             * already waiting. Use the same bounded catch-up as coded streams. */
            if (display_skips < 4 && stream_input_pending(client))
            {
                ++display_skips;
                continue;
            }
            display_skips = 0;

            if (frame_sz != full_frame)
            {
                mivaraStatErrWrite("Raw frame length does not match the "
                                   "negotiated dimensions");
                emitRxStat("error", "msg=bad_raw_frame");
                break;
            }

            if (!ensureTex(SDL_PIXELFORMAT_RGB24, SCREEN_WIDTH, SCREEN_HEIGHT))
                break;
            SDL_UpdateTexture(tex, nullptr, frame.data(),
                              SCREEN_WIDTH * BYTES_PER_PIXEL);
        }

        /* Render: preserve the stream's aspect ratio. A full-output blit
         * stretches the picture whenever the sender's virtual-display mode
         * and this panel differ (e.g. a 16:9 mode on a 16:10 laptop), which
         * is exactly the reported "stretched extended screen". Fit the
         * stream inside the output and centre it; the black clear supplies
         * the bars. When the aspects match, this fills the screen as before.
         * Use the stream's logical size (SCREEN_*) rather than the texture
         * size so decoder row padding cannot skew the ratio. */
        int out_w = 0, out_h = 0;
        if (SDL_GetRendererOutputSize(ren, &out_w, &out_h) != 0 ||
            out_w <= 0 || out_h <= 0)
        {
            out_w = MY_DISPLAY_WIDTH;
            out_h = MY_DISPLAY_HEIGHT;
        }
        int src_w = SCREEN_WIDTH, src_h = SCREEN_HEIGHT;
        if (src_w <= 0 || src_h <= 0) { src_w = tex_w; src_h = tex_h; }

        SDL_Rect dst = { 0, 0, out_w, out_h };
        if (src_w > 0 && src_h > 0)
        {
            double sc = std::min((double)out_w / (double)src_w,
                                 (double)out_h / (double)src_h);
            int dw = (int)((double)src_w * sc + 0.5);
            int dh = (int)((double)src_h * sc + 0.5);
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            if (dw > out_w) dw = out_w;
            if (dh > out_h) dh = out_h;
            dst.x = (out_w - dw) / 2;
            dst.y = (out_h - dh) / 2;
            dst.w = dw;
            dst.h = dh;
        }

        SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
        SDL_RenderClear(ren);
        if (tex)
            SDL_RenderCopy(ren, tex, nullptr, &dst);

        SDL_RenderPresent(ren);
        frames_rx++;

        if (frames_rx % 100 == 0)
        {
            auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - start_time)
                            .count();
            if (secs > 0)
            {
                std::ostringstream os;
                os << "Frames: " << frames_rx
                   << "  FPS: " << std::fixed << std::setprecision(1)
                   << (float)frames_rx / (float)secs
                   << "  (" << modeStr << ")";
                mivaraStatWrite(os.str());
            }
        }
    }

    /* Summary */
    auto secs = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - start_time)
                    .count();
    {
        std::ostringstream os;
        os << "========================================\n"
           << "  RECEIVER SESSION\n"
           << "========================================\n"
           << "  Mode     : " << modeStr << "\n"
           << "  Src res  : " << SCREEN_WIDTH << "x" << SCREEN_HEIGHT << "\n"
           << "  My res   : " << MY_DISPLAY_WIDTH << "x" << MY_DISPLAY_HEIGHT << "\n"
           << "  Frames   : " << frames_rx << "\n"
           << "  Duration : " << secs << " s";
        if (secs > 0)
            os << "\n  Avg FPS  : " << frames_rx / secs;
        os << "\n========================================";
        mivaraStatWrite(os.str());
    }

    clipClearPeer(client_ip, clip_gen);
    clearActiveClient();
    emitRxStat("stop", "frames=" + std::to_string(frames_rx) +
                           "|t=" + std::to_string(secs) +
                           "|codec=" + codecToString(sess_codec) +
                           "|src=" + std::to_string(SCREEN_WIDTH) + "x" +
                           std::to_string(SCREEN_HEIGHT) +
                           "|dev=" + sess.device + "|ip=" + client_ip);

    if (tex)
        SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();

    return true;
}

/* ══════════════════════════════════════════════════════════════════════════
 * MAIN
 * ══════════════════════════════════════════════════════════════════════════ */
/* Token gate for the 17083 sidecar service. It runs in this process,
 * so a plain C callback is enough — no extra networking or shared file. */
extern "C" int rxTokenCheck(const uint8_t *token, uint32_t len)
{
    return len == HS_TOKEN_BYTES && mivaraSessionTokenCheck(token);
}

/* GUI protocol on stdin (the app owns the pipe). Kept in one place so a
 * malformed line can never fall through to another parser. */
static void receiverStdinLoop()
{
    std::string line;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("AUTH|", 0) == 0) {
            /* AUTH|id=N|allow  /  AUTH|id=N|deny */
            uint32_t id = 0;
            size_t p = 5;
            if (line.compare(p, 3, "id=") == 0) {
                p += 3;
                size_t bar = line.find('|', p);
                const std::string ids = line.substr(p, bar == std::string::npos
                                                           ? std::string::npos
                                                           : bar - p);
                char *end = nullptr;
                const unsigned long v = std::strtoul(ids.c_str(), &end, 10);
                if (!ids.empty() && end && *end == '\0' && v <= 0xFFFFFFFFul)
                    id = (uint32_t)v;
                if (bar != std::string::npos) {
                    const std::string act = line.substr(bar + 1);
                    if (act == "allow") resolveApproval(id, true);
                    else if (act == "deny") resolveApproval(id, false);
                }
            }
        } else if (line == "RX|disconnect") {
            requestSessionDisconnect();
        } else if (line == "RX|reload") {
            /* Settings were saved: reload 接收与安全 without dropping a
             * running session. */
            reloadPolicyFromConfig();
        } else if (line == "RX|quit" || line == "STOP|mivara") {
            /* STOP|mivara is the shared owner-stop line: the app uses it for
             * both children so a stop never depends on console control
             * events (Ctrl+C is not delivered to these child consoles).
             *
             * Return instead of looping back into getline: the app keeps this
             * pipe open until it has reaped us, and a detached thread blocked
             * in std::getline holds the stream lock through process exit, so
             * the CRT could not finish exiting until the app closed the pipe
             * (which it only does after its 8 s stop deadline). */
            cancelAllApprovals();
            requestSessionDisconnect();
            g_running = false;
            g_sess_cv.notify_all();
            return;
        } else if (line == "PING") {
            emitRxStat("pong", "");
        }
    }
    /* EOF: the GUI is gone. Never linger as an orphan with the ports open. */
    cancelAllApprovals();
    requestSessionDisconnect();
    g_running = false;
    g_sess_cv.notify_all();
}

static void dispatcherLoop(plat_sock_t srv)
{
    while (g_running) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(srv, &fds);
        struct timeval tv = {1, 0};
        const int act = select((int)srv + 1, &fds, nullptr, nullptr, &tv);
        if (act <= 0 || !g_running)
            continue;

        struct sockaddr_in cli = {};
        ACCEPT_LEN_T cli_len = sizeof(cli);
        plat_sock_t client = accept(srv, (struct sockaddr *)&cli,
                                    (ACCEPT_LEN_T *)&cli_len);
        if (!PLAT_VALID(client))
            continue;

        const std::string ip = ipv4Text(cli.sin_addr);
        bool queued = false;
        plat_sock_t close_old = PLAT_INVALID;
        {
            std::lock_guard<std::mutex> lk(g_sess_mtx);
            /* Bounded queue plus per-source pending admission: an
             * unauthenticated source cannot park several workers or queue
             * slots. A stale same-source handshake is replaced (see
             * rxHsAdmit), while a protected approval/grant or other refusal is
             * answered HS_ERR_BUSY instead of a silent close. */
            uint64_t adm_id = 0;
            if (rxHsAdmit(ip, client, &adm_id, &close_old)) {
                PendingHandshake pending;
                pending.sock = client;
                pending.ip = ip;
                pending.id = adm_id;
                g_handshake_q.push_back(std::move(pending));
                queued = true;
            }
        }
        if (PLAT_VALID(close_old))
            PLAT_CLOSE(close_old);
        if (!queued) {
            rejectWithBusy(client);
            PLAT_CLOSE(client);
            continue;
        }
        g_sess_cv.notify_all();
    }
    /* Every stop path (including POSIX SIGTERM, whose handler cannot safely
     * touch the active-session mutex) wakes a session blocked in recv() here
     * so the main thread can exit and clean up promptly. */
    requestSessionDisconnect();
}

/* ── sidecar service startup report (17083/17084/17085/17086/17088) ─────────────
 * Each service thread publishes its real listener state (ports.h / kvm.h /
 * drop.h / filexfer.h / clipboard.h). `state` 0 means it never finished
 * starting while we waited; report that as fail instead of pretending it is
 * available. */
static const char *svcStateKey(int state)
{
    if (state == 1) return "ok";
    if (state == 2) return "na";
    return "fail";      /* -1 failed, 0 still starting when we gave up */
}

static const char *svcStageKey(int state, int stage)
{
    if (state == 2) return "unsupported";
    switch (stage) {
    case 1: return "socket";
    case 2: return "winsock";
    case 3: return "bind";
    case 4: return "listen";
    default: return "none";
    }
}

static void emitServiceStatus(const char *svc, uint16_t port, int state,
                              int stage, int err)
{
    emitRxStat("svc", std::string("svc=") + svc + "|port=" +
                           std::to_string((int)port) + "|state=" +
                           svcStateKey(state) + "|stage=" +
                           svcStageKey(state, stage) + "|err=" +
                           std::to_string(err));
}

int main(int argc, char* argv[])
{
#ifdef _WIN32
    SetConsoleCtrlHandler(consoleHandler, TRUE);
    /* Enable ANSI colours + UTF-8 output so the banner renders correctly
       on legacy conhost consoles (fixes garbled text at startup). */
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD conMode = 0;
    if (hOut != INVALID_HANDLE_VALUE && GetConsoleMode(hOut, &conMode))
        SetConsoleMode(hOut, conMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    SetConsoleOutputCP(65001);
    /* The receiver has no dpiAware manifest. Without this the session window
     * and the 17081 approval prompt are created against a virtualised desktop
     * (a 1920x1080 panel reads as 1280x720 at 150 %), so the stream would be
     * upscaled. The display-size probe itself does not need awareness
     * (dmPels* are never virtualised). */
    declareDpiAwareness();
#else
    struct sigaction sa = {};
    sa.sa_handler = sigHandler;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    /* Darwin has no MSG_NOSIGNAL; a peer that disconnects mid-send must not
     * terminate a standalone receiver. */
    signal(SIGPIPE, SIG_IGN);
#endif

    int cli_accept_files = -1;
    int cli_file_send = -1;
    int cli_accept_file_transfer = -1;
    int cli_clipboard = -1;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--gui") == 0)
            g_gui_mode = true;
        else if (std::strcmp(argv[i], "--accept-files") == 0 &&
                 i + 1 < argc)
            cli_accept_files = (std::atoi(argv[++i]) != 0) ? 1 : 0;
        else if (std::strcmp(argv[i], "--file-drop") == 0 && i + 1 < argc)
            cli_file_send = (std::atoi(argv[++i]) != 0) ? 1 : 0;
        else if (std::strcmp(argv[i], "--accept-file-transfer") == 0 &&
                 i + 1 < argc)
            cli_accept_file_transfer = (std::atoi(argv[++i]) != 0) ? 1 : 0;
        else if (std::strcmp(argv[i], "--clipboard") == 0 && i + 1 < argc)
            cli_clipboard = (std::atoi(argv[++i]) != 0) ? 1 : 0;
    }

    queryMyDisplaySize();

    std::cout << "========================================\n"
              << "         Mivara RECEIVER v" MIVARA_VERSION "     \n"
              << "========================================\n"
              << "  Local IP   : " << getLocalIPAddress() << "\n"
              << "  My display : " << MY_DISPLAY_WIDTH
              << "x" << MY_DISPLAY_HEIGHT << "\n"
              << "  Stream TCP : " << TCP_STREAM_PORT << "\n"
              << "  Ports TCP  : " << PORTS_SERVICE_PORT << "\n"
              << "  Stitch TCP : " << KVM_PORT << "\n"
              << "  Files TCP  : " << FILEXFER_PORT << "\n"
              << "  Clip  TCP  : " << CLIPBOARD_PORT << "\n"
              << "  SSDP UDP   : " << SSDP_ADDR << ":" << SSDP_PORT << "\n"
              << "  Modes      : extend | mirror | stitch (TCP " << KVM_PORT << ")\n"
              << "========================================\n";

    /* Random per-install id (device.id next to config.ini) used by senders to
     * group connection history across IP changes. All-zero means unavailable. */
    {
        bool persisted = false;
        if (!deviceIdLoadOrCreate(g_device_id, &persisted)) {
            std::memset(g_device_id, 0, sizeof(g_device_id));
            std::cout << "  Device ID  : unavailable\n";
        } else if (!persisted) {
            std::cout << "  Device ID  : " << mivaraHexEncode(g_device_id, 16)
                      << " (not persisted: check config directory permissions)\n";
        } else {
            std::cout << "  Device ID  : " << mivaraHexEncode(g_device_id, 16)
                      << "\n";
        }
        std::memcpy(g_kvm_auth.device_id, g_device_id,
                    sizeof(g_kvm_auth.device_id));
    }

    /* Connection policy from config.ini (never argv: see auth.h). The
     * auth_config error is deferred until after ready (issue 8). */
    g_clip_auth.peer_allowed = clipPeerAllowedHook;
    g_kvm_auth.session_notify = clipSessionNotifyHook;
    applyPolicy(loadPolicyFromConfig(), false);
    if (cli_clipboard >= 0)
        g_clip_auth.enabled.store(cli_clipboard, std::memory_order_relaxed);
    if (cli_accept_files >= 0)
        g_kvm_auth.accept_files.store(cli_accept_files,
                                      std::memory_order_relaxed);
    if (cli_file_send >= 0)
        g_kvm_auth.file_send.store(cli_file_send, std::memory_order_relaxed);
    if (cli_accept_file_transfer >= 0)
        g_ft_auth.enabled.store(cli_accept_file_transfer,
                                std::memory_order_relaxed);
    dropSetStatSink(dropStatSink);
    ftSetStatSink(dropStatSink);

    if (!initSockets())
    {
        std::cerr << "Socket init failed\n";
        emitRxStat("error", "msg=socket_init_failed");
        return 1;
    }

    /* 17083 only serves a session that completed the 17081 handshake. */
    ports_service_set_token_check(rxTokenCheck);

    std::thread port_thread(portServiceThread);
    std::thread ssdp_thread(ssdpAdvertisementThread);
    /* 拼接 (stitch) input channel. It is independent of the video listener:
     * the receiver can be idle (no window) and still hand control to a peer.
     * The thread polls g_running, so it joins on every shutdown path below. */
    /* 17085 file-drop channel. It only serves a token installed by an active
     * 17084 session, so it can idle here for the whole process lifetime. Start
     * it first so a session that connects immediately sees it listening. */
    std::thread drop_thread(dropServiceRun, std::ref(g_running),
                            (uint16_t)DROP_PORT);
    std::thread ft_thread(ftServiceRun, std::ref(g_running), &g_ft_auth);
    std::thread kvm_thread(kvmServiceRun, std::ref(g_running), &g_kvm_auth);
    /* 17088 clipboard channel: dormant until a video/stitch session from the
     * peer address is live (admission is the session gate, not a password). */
    std::thread clip_thread(clipServiceRun, std::ref(g_running), &g_clip_auth);

    /* TCP stream server */
    plat_sock_t srv = socket(AF_INET, SOCK_STREAM, 0);
    if (!PLAT_VALID(srv))
    {
        mivaraStatErrWrite("Server socket failed");
        emitRxStat("error", "msg=socket_init_failed");
        g_running = false;
        g_sess_cv.notify_all();
        ssdp_thread.join();
        port_thread.join();
        kvm_thread.join();
        drop_thread.join();
        ft_thread.join();
        clip_thread.join();
        cleanupSockets();
        return 1;
    }

    int sb = SOCK_BUF;
    bool sock_opt_ok = true;
#ifdef _WIN32
    /* SO_EXCLUSIVEADDRUSE, not SO_REUSEADDR: on Windows the latter allows a
     * second bind on the same port (and would let another process shadow an
     * existing listener), so a real port conflict would look like success. */
    BOOL exclusive = TRUE;
    if (setsockopt(srv, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   (const char *)&exclusive, sizeof(exclusive)) != 0) {
        mivaraStatErrWrite("SO_EXCLUSIVEADDRUSE failed on " +
                           std::to_string(TCP_STREAM_PORT) + " (WSA error " +
                           std::to_string((long long)WSAGetLastError()) + ")");
        sock_opt_ok = false;
    }
#else
    /* POSIX SO_REUSEADDR only skips TIME_WAIT; it does not allow two live
     * listeners, so a real conflict still fails bind(). */
    int reuse = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, (char *)&reuse, sizeof(reuse));
#endif
    setsockopt(srv, SOL_SOCKET, SO_RCVBUF, (char *)&sb, sizeof(sb));

    struct sockaddr_in saddr = {};
    saddr.sin_family = AF_INET;
    saddr.sin_port = htons(TCP_STREAM_PORT);
    saddr.sin_addr.s_addr = INADDR_ANY;

    bool bound = sock_opt_ok &&
                 (bind(srv, (struct sockaddr *)&saddr, sizeof(saddr)) >= 0);
    if (bound) bound = (listen(srv, 8) >= 0);
    if (!bound)
    {
        if (sock_opt_ok)
            mivaraStatErrWrite("Bind/listen failed on " +
                               std::to_string(TCP_STREAM_PORT));
        emitRxStat("error", "msg=bind_failed");
        PLAT_CLOSE(srv);
        g_running = false;
        g_sess_cv.notify_all();
        ssdp_thread.join();
        port_thread.join();
        kvm_thread.join();
        drop_thread.join();
        ft_thread.join();
        clip_thread.join();
        cleanupSockets();
        return 1;
    }
    /* Report the real 17083/17084/17085/17086/17088 listener state before ready: a
     * missing sidecar must not be hidden behind a generic "waiting for
     * connection" (issue 13). The threads were started above; give them a
     * bounded time to settle instead of polling forever. */
    {
        ports_startup_status ports_st = {};
        KvmStartupStatus kvm_st = {};
        DropStartupStatus drop_st = {};
        FtStartupStatus ft_st = {};
        ClipStartupStatus clip_st = {};
        const int64_t svc_deadline = steadyMs() + 1500;
        for (;;) {
            ports_st = ports_service_status();
            kvm_st = kvmServiceStatus();
            drop_st = dropServiceStatus();
            ft_st = ftServiceStatus();
            clip_st = clipServiceStatus();
            const bool settled = ports_st.state != 0 &&
                                 kvm_st.state != 0 && drop_st.state != 0 &&
                                 ft_st.state != 0 && clip_st.state != 0;
            if (settled || steadyMs() >= svc_deadline)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        emitServiceStatus("ports", PORTS_SERVICE_PORT, ports_st.state,
                          ports_st.stage, ports_st.error_code);
        emitServiceStatus("kvm", KVM_PORT, kvm_st.state,
                          kvm_st.stage, kvm_st.error_code);
        emitServiceStatus("drop", DROP_PORT, drop_st.state,
                          drop_st.stage, drop_st.error_code);
        emitServiceStatus("files", FILEXFER_PORT, ft_st.state,
                          ft_st.stage, ft_st.error_code);
        emitServiceStatus("clip", CLIPBOARD_PORT, clip_st.state,
                          clip_st.stage, clip_st.error_code);
    }

    mivaraStatWrite("Waiting for sender on TCP " +
                    std::to_string(TCP_STREAM_PORT) + " ...");
    {
        const RxPolicy pol = currentPolicy();
        const bool bad_record =
            pol.mode == MIVARA_AUTH_PASSWORD && !pol.record_ok;
        emitRxStat("ready", std::string("port=") +
                                std::to_string(TCP_STREAM_PORT) +
                                "|policy=" + policyKey(pol) +
                                (bad_record ? "|record=bad|state=error" : ""));
        /* Keep the fatal error as the LAST line: a corrupt record leaves the
         * service listening but every password connection fails closed. */
        if (bad_record)
            emitRxStat("error", "msg=auth_config");
    }

    std::thread dispatcher(dispatcherLoop, srv);
    std::vector<std::thread> workers;
    for (int i = 0; i < RX_WORKERS; i++)
        workers.emplace_back(handshakeWorkerLoop);

    if (g_gui_mode)
        std::thread(receiverStdinLoop).detach();

    /* Session loop (main thread — SDL video must live here). A granted
     * session is handed over by a handshake worker through g_sess_q. */
    while (g_running) {
        GrantedSession sess;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(g_sess_mtx);
            g_sess_cv.wait_for(lk, std::chrono::milliseconds(250), [] {
                return !g_running || !g_sess_q.empty();
            });
            if (!g_sess_q.empty()) {
                sess = std::move(g_sess_q.front());
                g_sess_q.pop_front();
                have = true;
            }
        }
        if (!have) {
            /* Keep the display-size cache honest while the receiver is idle:
             * a monitor change or dock replug must not leave the sender
             * sizing its virtual display from a stale cache. The platform
             * query reads live state (XRandR on Linux, DEVMODE on Windows,
             * SDL on macOS); once per second is enough. */
            static int64_t last_disp = 0;
            const int64_t now = steadyMs();
            if (now - last_disp >= 1000) {
                queryMyDisplaySize();
                last_disp = now;
            }
            continue;
        }

        queryMyDisplaySize();       /* hot-plug / mode change between sessions */
        runSession(sess);
        PLAT_CLOSE(sess.sock);
        /* Clear only this session's token: an ending session must not wipe a
         * token that a newly granted session already installed. The slot is
         * released after the token so a fresh claim cannot interleave. */
        mivaraSessionTokenClearIf(sess.token);
        mivaraSessionRelease(sess.lease);
        /* The cache must reflect the mode after the session's SDL_Quit. */
        queryMyDisplaySize();
        emitRxStat("waiting", "policy=" + std::string(policyKey(currentPolicy())));
    }

    cancelAllApprovals();
    PLAT_CLOSE(srv);
    g_running = false; /* signal threads before joining */
    g_sess_cv.notify_all();
    dispatcher.join();
    for (auto &w : workers) w.join();
    {
        /* Sessions granted but never picked up by the main loop: close their
         * sockets and release the cross-mode slots before shutdown. */
        std::lock_guard<std::mutex> lk(g_sess_mtx);
        while (!g_sess_q.empty()) {
            GrantedSession &qs = g_sess_q.front();
            if (PLAT_VALID(qs.sock)) PLAT_CLOSE(qs.sock);
            mivaraSessionRelease(qs.lease);
            g_sess_q.pop_front();
        }
    }
    /* All handshake workers have joined, so no installation can race this. */
    clearSessionToken();
    ssdp_thread.join();
    port_thread.join();
    kvm_thread.join();
    drop_thread.join();
    ft_thread.join();
    clip_thread.join();
    cleanupSockets();

    mivaraStatWrite("Receiver shut down");
    return 0;
}
