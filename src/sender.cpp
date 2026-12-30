/**
 * SENDER.CPP - SCREEN CAPTURE, STREAMING, AND VIRTUAL DISPLAY EXTENSION
 *
 * Cross-platform: Windows (GDI), Linux (X11), macOS (CoreGraphics).
 *
 * Screen Extender Mode
 * --------------------
 * The sender manages a virtual display (indirect display driver, e.g.
 * VirtualDrivers/Virtual-Display-Driver "MttVDD"). In extend mode the
 * virtual monitor is ATTACHED to the desktop for the duration of the
 * session, positioned right of the existing screens, and its content is
 * captured and streamed. The result is a REAL second desktop: windows
 * and the mouse can be moved across the boundary. When the session ends
 * (or Ctrl+C) the virtual display is detached again.
 *
 * In mirror mode the primary screen is streamed as-is.
 *
 * Handshake: protocol v2, see proto.h.
 *   sender → receiver : HsRequestV2  (48 bytes, magic 'TVHS', version 2)
 *   receiver → sender : HsResponseV2 (36 bytes, status = HsStatus)
 * Stream frames: u32 pkt_size + payload (RAW / one coded AU).
 * Control: u32 CTRL_MARKER + u32 CtrlType + body (CTRL_RESIZE = HsRequestV2).
 *
 * In extend_right mode the sender also registers a virtual desktop offset
 * so that OS-level pointer warp (optional, per platform) can move the
 * mouse to the receiver screen edge naturally.
 *
 * Platform notes
 * --------------
 * Windows : GDI capture; Winsock2.
 * Linux   : X11 capture; POSIX sockets. Wayland: set WAYLAND_DISPLAY="".
 * macOS   : CoreGraphics capture; POSIX sockets.
 *           Link: -framework CoreGraphics -framework CoreFoundation
 *
 * Build deps: X11 (Linux), pthreads  (no SDL – console program)
 */

#include <iostream>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <deque>
#include <vector>
#include <atomic>
#include <iomanip>
#include <fstream>
#include <cstdint>
#include <algorithm>
#include <sstream>
#include "auth.h"
#include "clipboard.h"
#include "discover.h"
#include "drop.h"
#include "kvm.h"
#include "ports.h"
#include "vdd.h"
#include "proto.h"
#include "statout.h"
#include "codec.h"
#include "version.h"
#ifdef _WIN32
#include "capture_dda.h"
#endif

/* ── Platform headers ───────────────────────────────────────────────────── */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0601   /* QueryDisplayConfig / SetDisplayConfig */
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#  include <mstcpip.h>
#  pragma comment(lib, "ws2_32.lib")
#elif defined(__APPLE__)
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <arpa/inet.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
#  include <poll.h>
#  include <CoreGraphics/CoreGraphics.h>
#else  /* Linux */
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <arpa/inet.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
#  include <poll.h>
#  include <X11/Xlib.h>
#  include <X11/Xutil.h>
#endif

/* ── Display mode (values go over the wire – keep in sync with receiver) ── */
#define MODE_MIRROR        0u
#define MODE_TRUE_EXTEND   1u
/* Local only: 拼接 is a KVM input channel (kvm.h), never a HsRequestV2 mode.
 * It must never be written into DISPLAY_MODE / sent on 17081. */
#define MODE_STITCH        2u

/* ── Constants ──────────────────────────────────────────────────────────── */
#define BYTES_PER_PIXEL       3
#define CONNECTION_TIMEOUT_MS 10000//5000

/* A single SO_SNDTIMEO expiry is a stalled link, not a dead peer. Retrying
 * until the socket has made no progress for this long rides out a Wi-Fi
 * roam / channel scan / congestion burst; a real disconnect still surfaces
 * via a hard socket error (or the receiver closing). */
#define SEND_STALL_LIMIT_MS 12000
/* Socket waits (connect select / recv slices / stdin reader) poll in short
 * slices so STOP and SIGINT are noticed promptly on every platform. */
#define SOCKET_POLL_SLICE_MS 200
/* The stdin reader only sleeps; a shorter slice keeps interactive input and
 * shutdown joins responsive without busy-waiting. */
#define STDIN_POLL_SLICE_MS   50
#define STATS_INTERVAL_SEC    5
#define MAX_FRAME_SKIP        3
#define MAX_FRAME_BYTES       (7680u * 4320u * 3u)

/* 1 MB, not 4: a larger send window only lets the kernel queue seconds of
 * stale frames ahead of the newest one when the link hiccups. At 1080p-1440p
 * bitrates 1 MB still covers a several-hundred-ms RTT times bandwidth product
 * many times over, and the pacing loop supplies the backpressure instead. */
static const int SOCK_BUF = 1 * 1024 * 1024;

/* ── ANSI colours (Windows CMD does not support VT100 by default) ────────── */
#ifdef _WIN32
#  define COL_RESET   ""
#  define COL_RED     ""
#  define COL_GREEN   ""
#  define COL_YELLOW  ""
#  define COL_CYAN    ""
#  define COL_MAGENTA ""
#  define COL_BOLD    ""
#else
#  define COL_RESET   "\033[0m"
#  define COL_RED     "\033[31m"
#  define COL_GREEN   "\033[32m"
#  define COL_YELLOW  "\033[33m"
#  define COL_CYAN    "\033[36m"
#  define COL_MAGENTA "\033[35m"
#  define COL_BOLD    "\033[1m"
#endif

/* ── Globals ─────────────────────────────────────────────────────────────── */
static int SCREEN_WIDTH  = 1920;
static int SCREEN_HEIGHT = 1080;
static int TARGET_FPS    = 120;
static uint32_t DISPLAY_MODE = MODE_MIRROR;      /* default: mirror */

/* Receiver display dimensions (filled after handshake response) */
static int RECV_WIDTH  = 1920;
static int RECV_HEIGHT = 1080;

/* Codec / stream configuration (CLI, see plan §7). Defaults match config.ini. */
static CodecId    g_codec       = CODEC_H264;
static bool       g_want_hw     = true;
static int        g_bitrate_kbps = 0;    /* 0 = quality/CRF mode */
static int        g_quality     = 23;
static int        g_scale_pct   = 100;   /* coded size = capture * pct / 100 */
static int        g_chroma_444  = 0;
static std::string g_enc_impl   = "none"; /* Encoder::implName() once open */
static bool       g_enc_hw      = false;

/* Runtime reconfigure: GUI writes SETP|k=v|… lines to our stdin (default
 * hidden spawn mode). Pending lines are queued and applied in order at the
 * loop top, so back-to-back incremental patches sent while the session is
 * busy cannot overwrite one another. */
static std::mutex              g_setp_mtx;
static std::deque<std::string> g_pending_setp;

static std::atomic<bool> g_running{true};
/* 剪切板同步 switch. Seeded from --clipboard and updated live by a
 * CLIP|enabled=N stdin line, so the GUI can flip it mid-session. */
static std::atomic<int> g_clip_enabled{0};

/* ── v3 authorization ──────────────────────────────────────────────────────
 * The password arrives on stdin (never on the command line) and is only kept
 * in memory for the duration of one handshake. The derived key is not stored:
 * the sender recomputes PBKDF2 from the receiver's salt and the typed
 * password, then answers the nonce with an HMAC proof. */
static std::mutex              g_auth_mtx;
static std::condition_variable g_auth_cv;
static std::string             g_auth_password;
static bool                    g_auth_password_ready = false;
static bool                    g_auth_cancelled = false;
static std::atomic<bool>       g_auth_awaiting{false};

/* Session token issued by the receiver; 17083 requires it. */
static uint8_t g_session_token[HS_TOKEN_BYTES] = {};

/* Hex of the receiver's persistent random device id (empty when it sent none
 * or an older peer without one). The GUI puts it in its STAT|event=start line
 * so connection history groups the same receiver across IP changes. */
static std::string g_peer_dev_id;

/* This machine's display name, sent in HsRequestExtV3. */
static std::string g_device_name;

static int64_t steadyMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
        .count();
}

/* Wait for AUTH|password=… from the GUI (or a terminal line). Bounded so a
 * forgotten prompt cannot pin the process forever. */
static bool takePassword(std::string &pw)
{
    std::unique_lock<std::mutex> lk(g_auth_mtx);
    g_auth_awaiting = true;
    /* A cancel sent for an earlier prompt (or after it already finished) must
     * not abort this one before the user can type. */
    g_auth_cancelled = false;
    const int64_t deadline = steadyMs() + 120000;
    bool ok = false;
    while (!g_auth_password_ready && !g_auth_cancelled) {
        if (!g_running || steadyMs() > deadline) break;
        g_auth_cv.wait_for(lk, std::chrono::milliseconds(250));
    }
    if (g_auth_password_ready) {
        pw.swap(g_auth_password);
        g_auth_password_ready = false;
        ok = true;
    }
    /* The static hand-off buffer must not keep a plaintext password, whether
     * it was just retired by the swap or arrived after the wait gave up. */
    if (!g_auth_password.empty()) {
        mivaraSecureZero(&g_auth_password[0], g_auth_password.size());
        g_auth_password.clear();
    }
    g_auth_awaiting = false;
    return ok;
}

#ifdef _WIN32
/* True-Extend mode: capture a specific monitor instead of the primary.
 * g_cap_device empty  -> legacy primary-screen capture (GetDC(nullptr))
 * g_cap_device set    -> capture that monitor via CreateDC (e.g. a virtual
 *                        display provided by an indirect display driver).  */
static std::string g_cap_device;
static POINT       g_cap_origin = {0, 0};   /* monitor origin in virtual desktop */
#endif

/* Port inspection */
static ports_sock_t g_ports_sock = PORTS_INVALID_SOCK;

/* ══════════════════════════════════════════════════════════════════════════
 * SCREEN DIMENSIONS
 * ══════════════════════════════════════════════════════════════════════════ */
static void getScreenDimensions(int &w, int &h)
{
#ifdef _WIN32
    w = GetSystemMetrics(SM_CXSCREEN);
    h = GetSystemMetrics(SM_CYSCREEN);
    std::cout << "Display: " << w << "x" << h << " (GDI)\n";

#elif defined(__APPLE__)
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(kCGDirectMainDisplay);
    if (mode) {
        w = (int)CGDisplayModeGetWidth(mode);
        h = (int)CGDisplayModeGetHeight(mode);
        CGDisplayModeRelease(mode);
        std::cout << "Display: " << w << "x" << h << " (CoreGraphics)\n";
    } else {
        w = 1920; h = 1080;
        std::cerr << COL_YELLOW
                  << "CoreGraphics query failed; using 1920x1080\n"
                  << COL_RESET;
    }

#else   /* Linux / X11 */
    Display *dpy = XOpenDisplay(nullptr);
    if (dpy) {
        int sn = DefaultScreen(dpy);
        w = DisplayWidth(dpy, sn);
        h = DisplayHeight(dpy, sn);
        XCloseDisplay(dpy);
        std::cout << "Display: " << w << "x" << h << " (X11)\n";
    } else {
        w = 1920; h = 1080;
        std::cerr << COL_YELLOW
                  << "X11 open failed; defaulting to 1920x1080\n"
                  << COL_RESET;
    }
#endif
}

/* ══════════════════════════════════════════════════════════════════════════
 * NETWORK SOCKET
 * ══════════════════════════════════════════════════════════════════════════ */
class NetworkSocket
{
#ifdef _WIN32
    SOCKET _s = INVALID_SOCKET;
    bool valid()    const { return _s != INVALID_SOCKET; }
    void raw_close()      { closesocket(_s); _s = INVALID_SOCKET; }
#else
    int _s = -1;
    bool valid()    const { return _s >= 0; }
    void raw_close()      { ::close(_s); _s = -1; }
#endif
    bool _quiet = false;    /* one-shot probes: no error chatter */
    bool _nonblock = false; /* streaming: exact send counts, safe to retry */
    /* Overall receive timeout (ms); <= 0 means wait indefinitely. The socket
     * itself uses short SO_RCVTIMEO slices so a stop request is noticed. */
    int _recv_timeout_ms = 5000;

    void applyRecvTimeout() {
        if (!valid()) return;
        int slice = (_recv_timeout_ms > 0 && _recv_timeout_ms < SOCKET_POLL_SLICE_MS)
                        ? _recv_timeout_ms
                        : SOCKET_POLL_SLICE_MS;
        if (slice < 1) slice = 1;
#ifdef _WIN32
        DWORD t = (DWORD)slice;
        setsockopt(_s, SOL_SOCKET, SO_RCVTIMEO, (char *)&t, sizeof(t));
#else
        struct timeval tv = { slice / 1000, (slice % 1000) * 1000 };
        setsockopt(_s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
    }

    std::chrono::steady_clock::time_point recvDeadline() const {
        return _recv_timeout_ms > 0
                   ? std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(_recv_timeout_ms)
                   : std::chrono::steady_clock::time_point::max();
    }

    static bool recvExpired(std::chrono::steady_clock::time_point deadline) {
        return deadline != std::chrono::steady_clock::time_point::max() &&
               std::chrono::steady_clock::now() >= deadline;
    }

public:
    ~NetworkSocket() { close(); }

    void close() { if (valid()) raw_close(); }

    /* Switch the data socket to non-blocking for streaming. A blocking
     * Winsock send that hits SO_SNDTIMEO may already have copied a prefix
     * into the send buffer while reporting no byte count, so retrying it
     * would duplicate that prefix and desynchronise the frame stream. In
     * non-blocking mode a full buffer reports WSAEWOULDBLOCK with nothing
     * accepted, which makes retrying safe. */
    bool setNonBlocking() {
        if (!valid()) return false;
#ifdef _WIN32
        u_long one = 1;
        if (ioctlsocket(_s, FIONBIO, &one) != 0) return false;
#else
        int fl = fcntl(_s, F_GETFL, 0);
        if (fl < 0 || fcntl(_s, F_SETFL, fl | O_NONBLOCK) < 0) return false;
#endif
        _nonblock = true;
        return true;
    }

    bool create() {
        close();
        _s = socket(AF_INET, SOCK_STREAM, 0);
#ifdef _WIN32
        return _s != INVALID_SOCKET;
#else
        return _s >= 0;
#endif
    }

    bool connect(const std::string &ip, int port,
                 int timeout_ms = CONNECTION_TIMEOUT_MS, bool quiet = false)
    {
        _quiet = quiet;
        if (port < 1 || port > 65535 || timeout_ms < 0) return false;
        if (!create()) return false;
#ifndef _WIN32
        if (_s >= FD_SETSIZE) { close(); return false; }
#endif
        struct sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
            if (!quiet)
                mivaraStatErrWrite(std::string(COL_RED) + "Invalid IP: " + ip +
                                   COL_RESET);
            close();
            return false;
        }
#ifdef _WIN32
        u_long nb = 1;
        if (ioctlsocket(_s, FIONBIO, &nb) != 0) { close(); return false; }
#else
        int fl = fcntl(_s, F_GETFL, 0);
        if (fl < 0 || fcntl(_s, F_SETFL, fl | O_NONBLOCK) < 0) {
            close();
            return false;
        }
#endif
        const int rc = ::connect(_s, (struct sockaddr *)&addr, sizeof(addr));
        bool ok = rc == 0;
        bool pending = false;
        if (rc != 0) {
#ifdef _WIN32
            const int err = WSAGetLastError();
            pending = err == WSAEWOULDBLOCK || err == WSAEINPROGRESS;
#else
            pending = errno == EINPROGRESS;
#endif
        }
        if (pending) {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(timeout_ms);
            bool resolved = false;
            while (!resolved) {
                if (!g_running) break;
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) break;
                const long long left_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - now).count();
                if (left_ms <= 0) break;
                const int slice_ms = left_ms > SOCKET_POLL_SLICE_MS
                                         ? SOCKET_POLL_SLICE_MS
                                         : (int)left_ms;
                fd_set wr, ex;
                FD_ZERO(&wr);
                FD_ZERO(&ex);
                FD_SET(_s, &wr);
                FD_SET(_s, &ex);
                timeval tv = {slice_ms / 1000, (slice_ms % 1000) * 1000};
                const int sel = select((int)_s + 1, nullptr, &wr, &ex, &tv);
                if (sel < 0) {
#ifdef _WIN32
                    const int e = WSAGetLastError();
                    if (e == WSAEINTR) continue;
#else
                    if (errno == EINTR) continue;
#endif
                    break;
                }
                if (sel == 0) continue;   /* short slice: re-check g_running */
                if (FD_ISSET(_s, &wr)) {
                    int err = 0;
                    socklen_t len = sizeof(err);
                    ok = getsockopt(_s, SOL_SOCKET, SO_ERROR,
                                    (char *)&err, &len) == 0 && err == 0;
                    resolved = true;
                } else if (FD_ISSET(_s, &ex)) {
                    ok = false;
                    resolved = true;
                }
            }
        }
#ifdef _WIN32
        { u_long bl = 0; ioctlsocket(_s, FIONBIO, &bl); }
#else
        fcntl(_s, F_SETFL, fl);
#endif
        if (!ok) {
            if (!quiet)
                mivaraStatErrWrite(std::string(COL_RED) +
                                   "Timeout or connection error: " + ip + ":" +
                                   std::to_string(port) + COL_RESET);
            close();
            return false;
        }

        int nd = 1, sb = SOCK_BUF;
        setsockopt(_s, IPPROTO_TCP, TCP_NODELAY, (char *)&nd, sizeof(nd));
        setsockopt(_s, SOL_SOCKET,  SO_SNDBUF,   (char *)&sb, sizeof(sb));

        /* Handshake I/O timeouts: a half-dead peer must not block send/recv
         * forever. Sends use a 2 s socket timeout; receives are polled in
         * short slices by recvAll/recvAllEx (5 s handshake default) so a stop
         * request wakes them promptly. The streaming path switches to
         * non-blocking after the handshake and enforces its own no-progress
         * budget (sendAll), so these only bound the pre-stream exchange. */
#ifdef _WIN32
        DWORD tmo = 2000;
        setsockopt(_s, SOL_SOCKET, SO_SNDTIMEO, (char *)&tmo, sizeof(tmo));
#else
        struct timeval tmo = { 2, 0 };
        setsockopt(_s, SOL_SOCKET, SO_SNDTIMEO, (char *)&tmo, sizeof(tmo));
#endif
        _recv_timeout_ms = 5000;
        applyRecvTimeout();
        if (!quiet)
            mivaraStatWrite(std::string(COL_GREEN) + "Connected to " + ip +
                            ":" + std::to_string(port) + COL_RESET);
        return true;
    }

    /* Change the overall recv timeout for requests/handshakes (milliseconds).
     * The socket option stays at short slices; recvAll/recvAllEx enforce ms. */
    void setRecvTimeout(int ms) {
        _recv_timeout_ms = ms < 0 ? 0 : ms;
        applyRecvTimeout();
    }

    bool sendAll(const void *data, size_t size) {
        const char *p = (const char *)data;
        size_t sent = 0;
        auto last_progress = std::chrono::steady_clock::now();
        while (sent < size && g_running) {
            int n = (int)send(_s, p + sent, (int)(size - sent), 0);
            if (n > 0) {
                sent += (size_t)n;
                last_progress = std::chrono::steady_clock::now();
                continue;
            }
            if (n == 0) return false;
#ifdef _WIN32
            const int err = WSAGetLastError();
            const bool blocked = err == WSAEWOULDBLOCK;
#else
            const int err = errno;
            const bool blocked = err == EAGAIN || err == EWOULDBLOCK;
#endif
            /* Only a non-blocking "would block" is retryable: no byte was
             * accepted. A blocking socket that timed out may have queued an
             * unreported prefix, so continuing would duplicate it. */
            if (!_nonblock || !blocked) {
                if (!_quiet)
#ifdef _WIN32
                    mivaraStatErrWrite(std::string(COL_RED) + "Send error: " +
                                       std::to_string(err) + COL_RESET);
#else
                    mivaraStatErrWrite(std::string(COL_RED) + "Send error: " +
                                       strerror(err) + COL_RESET);
#endif
                return false;
            }
            if (std::chrono::steady_clock::now() - last_progress >=
                std::chrono::milliseconds(SEND_STALL_LIMIT_MS)) {
                if (!_quiet)
                    mivaraStatErrWrite(
                        std::string(COL_RED) + "Send stalled for " +
                        std::to_string(SEND_STALL_LIMIT_MS / 1000) + " s" +
                        COL_RESET);
                return false;
            }
            /* Wait for writability in short slices, so a stop request is
             * noticed promptly and the stall deadline stays monotonic. */
            fd_set wr;
            FD_ZERO(&wr);
            FD_SET(_s, &wr);
            timeval tv = {0, 200000};
#ifdef _WIN32
            const int sel = select(0, nullptr, &wr, nullptr, &tv);
#else
            const int sel = select(_s + 1, nullptr, &wr, nullptr, &tv);
#endif
            if (sel < 0) {
                if (!_quiet)
                    mivaraStatErrWrite(std::string(COL_RED) +
                                       "Send wait failed" + COL_RESET);
                return false;
            }
        }
        return sent == size;
    }

    bool recvAll(void *data, size_t size) {
        char *p = (char *)data;
        size_t got = 0;
        while (got < size) {
            if (!g_running) return false;
            const auto deadline = recvDeadline();
            for (;;) {
                int n = (int)recv(_s, p + got, (int)(size - got), 0);
                if (n > 0) { got += (size_t)n; break; }
                if (n == 0) return false;
#ifdef _WIN32
                const int err = WSAGetLastError();
                if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) {
                    if (recvExpired(deadline) || !g_running) return false;
                    continue;
                }
#else
                const int err = errno;
                if (err == EINTR || err == EAGAIN || err == EWOULDBLOCK) {
                    if (!g_running || recvExpired(deadline)) return false;
                    continue;
                }
#endif
                return false;
            }
        }
        return true;
    }

    /* Like recvAll, but tells an idle timeout apart from a dead transport.
     * Returns 1 on a full read, 0 when the peer sent nothing before the
     * timeout expired, -1 when the connection closed or failed (including a
     * timeout in the middle of the chunk). Used for the first handshake frame
     * so "no response" and "connection dropped" stay distinguishable.
     * Timeouts are enforced over short recv slices so a stop request aborts
     * the wait immediately. */
    int recvAllEx(void *data, size_t size) {
        char *p = (char *)data;
        size_t got = 0;
        while (got < size) {
            if (!g_running) return -1;
            const auto deadline = recvDeadline();
            for (;;) {
                int n = (int)recv(_s, p + got, (int)(size - got), 0);
                if (n > 0) { got += (size_t)n; break; }
                if (n == 0) return -1;
#ifdef _WIN32
                const int err = WSAGetLastError();
                if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK) {
                    if (recvExpired(deadline)) return got == 0 ? 0 : -1;
                    if (!g_running) return -1;
                    continue;
                }
#else
                const int err = errno;
                if (err == EINTR) {
                    if (!g_running) return -1;
                    if (recvExpired(deadline)) return got == 0 ? 0 : -1;
                    continue;
                }
                if (err == EAGAIN || err == EWOULDBLOCK) {
                    if (recvExpired(deadline)) return got == 0 ? 0 : -1;
                    if (!g_running) return -1;
                    continue;
                }
#endif
                return -1;
            }
        }
        return 1;
    }
};

/* ══════════════════════════════════════════════════════════════════════════
 * SCREEN CAPTURE  –  Windows exposes BGR24 so coded streams can let swscale
 * perform the only colour conversion. RAW uses packed RGB24.
 * ══════════════════════════════════════════════════════════════════════════ */
struct CapturedFrame {
    std::vector<uint8_t> rgb;       /* reused RGB storage / non-Windows pixels */
    const uint8_t *pixels = nullptr;
    int stride = 0;
    bool bgr24 = false;             /* packed 3-byte BGR               */
    bool bgra = false;              /* packed 4-byte BGRA (DDA direct)  */
};

static const uint8_t *captureFrameRGB(CapturedFrame &f)
{
    if (!f.pixels) return nullptr;
    if (!f.bgr24) return f.pixels;
    const size_t width = (size_t)SCREEN_WIDTH;
    const size_t height = (size_t)SCREEN_HEIGHT;
    const size_t need = width * height * 3;
    /* DDA packs BGR24 into f.rgb itself, so the conversion must tolerate
     * src == dst; reading each pixel's bytes before writing any of them
     * keeps the blue channel intact in that case. */
    const bool in_place = (f.pixels == f.rgb.data());
    f.rgb.resize(need);
    for (size_t y = 0; y < height; y++) {
        uint8_t *dst = f.rgb.data() + y * width * 3;
        const uint8_t *src = in_place ? dst : f.pixels + y * (size_t)f.stride;
        for (size_t x = 0; x < width; x++) {
            const uint8_t b = src[x * 3];
            const uint8_t g = src[x * 3 + 1];
            const uint8_t r = src[x * 3 + 2];
            dst[x * 3]     = r;
            dst[x * 3 + 1] = g;
            dst[x * 3 + 2] = b;
        }
    }
    f.pixels = f.rgb.data();
    f.stride = (int)(width * 3);
    f.bgr24 = false;
    return f.pixels;
}

/* DXGI frames are BGRA; pack them to the BGR24 layout the encoder already
 * accepts. This keeps the proven swscale path (its BGRA kernel produces
 * measurably different colours) and costs ~1 ms at 1440p. */
static void captureBgrFromBgra(CapturedFrame &f, const uint8_t *bgra, int stride)
{
    const size_t width = (size_t)SCREEN_WIDTH;
    const size_t height = (size_t)SCREEN_HEIGHT;
    f.rgb.resize(width * height * 3);
    for (size_t y = 0; y < height; y++) {
        const uint8_t *src = bgra + y * (size_t)stride;
        uint8_t *dst = f.rgb.data() + y * width * 3;
        size_t x = 0;
        /* Four pixels per step: 32-bit loads and 12-byte stores give the
         * compiler something it can vectorise, instead of a byte-wise triple
         * per pixel. */
        for (; x + 4 <= width; x += 4) {
            uint32_t p0, p1, p2, p3;
            std::memcpy(&p0, src + x * 4,      4);
            std::memcpy(&p1, src + x * 4 + 4,  4);
            std::memcpy(&p2, src + x * 4 + 8,  4);
            std::memcpy(&p3, src + x * 4 + 12, 4);
            uint8_t *o = dst + x * 3;
            o[0]  = (uint8_t)p0;       o[1]  = (uint8_t)(p0 >> 8);
            o[2]  = (uint8_t)(p0 >> 16); o[3] = (uint8_t)p1;
            o[4]  = (uint8_t)(p1 >> 8); o[5]  = (uint8_t)(p1 >> 16);
            o[6]  = (uint8_t)p2;       o[7]  = (uint8_t)(p2 >> 8);
            o[8]  = (uint8_t)(p2 >> 16); o[9] = (uint8_t)p3;
            o[10] = (uint8_t)(p3 >> 8); o[11] = (uint8_t)(p3 >> 16);
        }
        for (; x < width; x++) {
            dst[x * 3]     = src[x * 4];
            dst[x * 3 + 1] = src[x * 4 + 1];
            dst[x * 3 + 2] = src[x * 4 + 2];
        }
    }
    f.pixels = f.rgb.data();
    f.stride = (int)(width * 3);
    f.bgr24 = true;
}

#ifdef _WIN32
struct WinCaptureContext {
    HDC sdc = nullptr;
    HDC mdc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    int w = 0, h = 0;
    size_t stride = 0;
    int cursor_w = 0, cursor_h = 0;
    std::vector<uint8_t> dib;

    ~WinCaptureContext() { reset(); }

    void reset()
    {
        if (mdc && old && old != HGDI_ERROR) SelectObject(mdc, old);
        if (bmp) DeleteObject(bmp);
        if (mdc) DeleteDC(mdc);
        if (sdc) ReleaseDC(nullptr, sdc);
        sdc = nullptr;
        mdc = nullptr;
        bmp = nullptr;
        old = nullptr;
        w = h = 0;
        stride = 0;
        dib.clear();
    }

    bool ensure(int nw, int nh)
    {
        if (nw == w && nh == h && sdc && mdc && bmp) return true;
        reset();
        w = nw;
        h = nh;
        stride = ((size_t)w * 3 + 3) & ~(size_t)3;
        dib.resize(stride * (size_t)h);
        sdc = GetDC(nullptr);
        if (!sdc) { reset(); return false; }
        mdc = CreateCompatibleDC(sdc);
        if (!mdc) { reset(); return false; }
        bmp = CreateCompatibleBitmap(sdc, w, h);
        if (!bmp) { reset(); return false; }
        old = SelectObject(mdc, bmp);
        if (!old || old == HGDI_ERROR) { reset(); return false; }
        cursor_w = GetSystemMetrics(SM_CXCURSOR);
        cursor_h = GetSystemMetrics(SM_CYCURSOR);
        return true;
    }
};

static bool captureScreen(CapturedFrame &f)
{
    f.pixels = nullptr;
    f.stride = 0;
    f.bgr24 = false;
    f.bgra  = false;
    static WinCaptureContext ctx;
    if (!ctx.ensure(SCREEN_WIDTH, SCREEN_HEIGHT)) return false;

    /* Reuse the HDC, bitmap and readback buffer for this capture generation.
     * GetDIBits overwrites every DIB byte, so per-frame zero-fill is redundant. */
    if (!BitBlt(ctx.mdc, 0, 0, ctx.w, ctx.h, ctx.sdc,
                g_cap_origin.x, g_cap_origin.y, SRCCOPY | CAPTUREBLT)) {
        ctx.reset();
        return false;
    }

    CURSORINFO ci = {};
    ci.cbSize = sizeof(ci);
    const bool haveCur = GetCursorInfo(&ci) != FALSE;
    if (haveCur && (ci.flags & CURSOR_SHOWING)) {
        const int cx = ci.ptScreenPos.x - g_cap_origin.x;
        const int cy = ci.ptScreenPos.y - g_cap_origin.y;
        if (cx >= 0 && cy >= 0 && cx < ctx.w && cy < ctx.h) {
            ICONINFO ii = {};
            if (GetIconInfo(ci.hCursor, &ii)) {
                DrawIconEx(ctx.mdc, cx - ii.xHotspot, cy - ii.yHotspot,
                           ci.hCursor, ctx.cursor_w, ctx.cursor_h,
                           0, NULL, DI_NORMAL);
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
            }
        }
    }

    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = ctx.w;
    bi.bmiHeader.biHeight = -ctx.h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 24;
    bi.bmiHeader.biCompression = BI_RGB;
    const UINT rows = GetDIBits(ctx.mdc, ctx.bmp, 0, (UINT)ctx.h, ctx.dib.data(),
                                &bi, DIB_RGB_COLORS);
    if (rows != (UINT)ctx.h) {
        ctx.reset();
        return false;
    }
    f.pixels = ctx.dib.data();
    f.stride = (int)ctx.stride;
    f.bgr24 = true;
    return true;
}

#elif defined(__APPLE__)
static bool captureScreen(CapturedFrame &f)
{
    f.pixels = nullptr;
    f.stride = 0;
    f.bgr24 = false;
    CGImageRef img = CGDisplayCreateImage(kCGDirectMainDisplay);
    if (!img) return false;
    const size_t width = CGImageGetWidth(img);
    const size_t height = CGImageGetHeight(img);
    const size_t bpr = CGImageGetBytesPerRow(img);
    const size_t bits = CGImageGetBitsPerPixel(img);
    bool valid = width == (size_t)SCREEN_WIDTH && height == (size_t)SCREEN_HEIGHT &&
                 bits >= 24 && bits % 8 == 0 && height > 0 &&
                 bpr >= width * (bits / 8) && bpr <= SIZE_MAX / height;
    CGDataProviderRef dp = valid ? CGImageGetDataProvider(img) : nullptr;
    CFDataRef raw = dp ? CGDataProviderCopyData(dp) : nullptr;
    if (!raw || (size_t)CFDataGetLength(raw) < bpr * height) {
        if (raw) CFRelease(raw);
        CGImageRelease(img);
        return false;
    }
    const uint8_t *src = CFDataGetBytePtr(raw);
    if (!src) { CFRelease(raw); CGImageRelease(img); return false; }
    f.rgb.resize(width * height * 3);
    const size_t bpp = bits / 8;
    for (size_t y = 0; y < height; y++) {
        for (size_t x = 0; x < width; x++) {
            const size_t si = y * bpr + x * bpp;
            const size_t di = (y * width + x) * 3;
            f.rgb[di] = src[si + 2];
            f.rgb[di + 1] = src[si + 1];
            f.rgb[di + 2] = src[si];
        }
    }
    CFRelease(raw);
    CGImageRelease(img);
    f.pixels = f.rgb.data();
    f.stride = (int)(width * 3);
    return true;
}

#else   /* Linux / X11 */
static bool captureScreen(CapturedFrame &f)
{
    f.pixels = nullptr;
    f.stride = 0;
    f.bgr24 = false;
    f.bgra  = false;
    Display *dpy = XOpenDisplay(nullptr);
    if (!dpy) return false;
    Window root = RootWindow(dpy, DefaultScreen(dpy));
    XImage *xi  = XGetImage(dpy, root, 0, 0,
                             SCREEN_WIDTH, SCREEN_HEIGHT, AllPlanes, ZPixmap);
    if (!xi) { XCloseDisplay(dpy); return false; }
    f.rgb.resize((size_t)SCREEN_WIDTH * SCREEN_HEIGHT * BYTES_PER_PIXEL);
    for (int y = 0; y < SCREEN_HEIGHT; y++) {
        for (int x = 0; x < SCREEN_WIDTH; x++) {
            unsigned long p = XGetPixel(xi, x, y);
            size_t i = ((size_t)y * SCREEN_WIDTH + x) * 3;
            f.rgb[i+0] = (uint8_t)((p >> 16) & 0xFF); /* R */
            f.rgb[i+1] = (uint8_t)((p >>  8) & 0xFF); /* G */
            f.rgb[i+2] = (uint8_t)( p        & 0xFF); /* B */
        }
    }
    XDestroyImage(xi);
    XCloseDisplay(dpy);
    f.pixels = f.rgb.data();
    f.stride = SCREEN_WIDTH * BYTES_PER_PIXEL;
    return true;
}
#endif

#ifdef _WIN32
/* Capture backend selection. DXGI Desktop Duplication removes the GDI
 * screen-readback wait (one to two refresh intervals); GDI remains the
 * automatic fallback and the MIVARA_CAPTURE=gdi escape hatch. */
static bool captureDdaAllowed()
{
    static int cached = -1;
    if (cached < 0) {
        const char *v = std::getenv("MIVARA_CAPTURE");
        cached = !(v && (std::strcmp(v, "gdi") == 0 ||
                         std::strcmp(v, "0") == 0));
    }
    return cached != 0;
}

static bool startDdaCapture(std::string &why)
{
    if (!captureDdaAllowed()) {
        why = "disabled by MIVARA_CAPTURE";
        return false;
    }
    const char *dev = g_cap_device.empty() ? nullptr : g_cap_device.c_str();
    if (!ddaOpen(dev, &why)) return false;
    if (ddaWidth() != SCREEN_WIDTH || ddaHeight() != SCREEN_HEIGHT) {
        why = "output " + std::to_string(ddaWidth()) + "x" +
              std::to_string(ddaHeight()) + " != capture " +
              std::to_string(SCREEN_WIDTH) + "x" +
              std::to_string(SCREEN_HEIGHT);
        ddaClose();
        return false;
    }
    return true;
}
#endif

/* ══════════════════════════════════════════════════════════════════════════
 * VIRTUAL DISPLAY MANAGEMENT (Windows)
 *
 * Lifecycle lives in vdd.cpp / vdd.h so the GUI can force-detach the
 * virtual monitor if the sender ever has to be hard-killed:
 *   - vddStartup()     : activate + place + size, adopt ownership
 *   - vddShutdown()    : detach on EVERY exit path (normal end, send
 *                        failure, Ctrl+C, console close, atexit)
 *   - vddForceDetach() : unconditional detach (GUI safety net)
 *
 * The virtual display is only attached to the desktop while an extend
 * streaming session is running.
 * ══════════════════════════════════════════════════════════════════════════ */
#ifdef _WIN32

/* Strict whole-token "WxH" parser (e.g. 2560x1600). */
static bool parseWxH(const std::string &s, int &w, int &h)
{
    const size_t x = s.find_first_of("xX");
    if (x == std::string::npos || x == 0 || x + 1 >= s.size())
        return false;
    auto whole = [](const std::string &t, int &v) {
        if (t.empty()) return false;
        long long n = 0;
        for (char c : t) {
            if (c < '0' || c > '9') return false;
            n = n * 10 + (c - '0');
            if (n > 100000) return false;
        }
        v = (int)n;
        return true;
    };
    int pw = 0, ph = 0;
    if (!whole(s.substr(0, x), pw) || !whole(s.substr(x + 1), ph))
        return false;
    /* The encoder requires even dimensions; reject odd sizes up front so the
     * VDD never gets a mode the capture path cannot stream. */
    if (pw < 320 || pw > 7680 || ph < 240 || ph > 4320 ||
        (pw & 1) || (ph & 1))
        return false;
    w = pw;
    h = ph;
    return true;
}

/* Ask the user which resolution the virtual display should use.
 * Modes mirror the driver's vdd_settings.xml. When the receiver's display
 * size is known, "match the receiver" is the default (0). */
static void selectExtendResolution(int &w, int &h,
                                   int recv_w = 0, int recv_h = 0)
{
    struct Mode { int w, h; const char *label; };
    static const Mode modes[] = {
        {1920, 1080, "1920x1080  (FHD)"},
        {2560, 1440, "2560x1440  (QHD)"},
        {3840, 2160, "3840x2160  (4K)"},
        {1366,  768, "1366x768"},
        { 800,  600, "800x600"},
    };
    const int nModes = (int)(sizeof(modes) / sizeof(modes[0]));
    const bool haveRecv = recv_w > 0 && recv_h > 0;

    std::cout << "\n"
              << COL_CYAN << COL_BOLD
              << "  Virtual display resolution:\n" << COL_RESET;
    if (haveRecv)
        std::cout << "  " << COL_GREEN << "0" << COL_RESET
                  << "  Match receiver (" << recv_w << "x" << recv_h << ")\n";
    for (int i = 0; i < nModes; i++)
        std::cout << "  " << (!haveRecv && i == 0 ? COL_GREEN : COL_YELLOW)
                  << (i + 1) << COL_RESET << "  " << modes[i].label << "\n";
    std::cout << "  (resolution can also be changed later in Windows "
                 "display settings – the stream adapts automatically)\n";
    std::cout << COL_BOLD << "  Choice [" << (haveRecv ? "0" : "1")
              << "]: " << COL_RESET;

    std::string line;
    std::getline(std::cin, line);
    int pick = haveRecv ? 0 : 1;
    if (!line.empty()) {
        try { pick = std::stoi(line); }
        catch (...) { pick = -1; }
    }
    if (haveRecv && pick == 0) {
        w = recv_w;
        h = recv_h;
    } else if (pick >= 1 && pick <= nModes) {
        w = modes[pick - 1].w;
        h = modes[pick - 1].h;
    } else {
        std::cout << COL_YELLOW << "  Using default "
                  << (haveRecv ? "receiver size" : "1920x1080") << "\n"
                  << COL_RESET;
        if (haveRecv) { w = recv_w; h = recv_h; }
        else          { w = modes[0].w; h = modes[0].h; }
    }
    std::cout << COL_GREEN << "  Resolution: " << w << "x" << h << "\n"
              << COL_RESET;
}
#endif /* _WIN32 */

/* ══════════════════════════════════════════════════════════════════════════
 * DISPLAY MODE SELECTION
 * ══════════════════════════════════════════════════════════════════════════ */
static uint32_t selectDisplayMode()
{
    std::cout << "\n"
              << COL_CYAN << COL_BOLD
              << "  Select display mode:\n" << COL_RESET
              << "  " << COL_CYAN << "1" << COL_RESET
                      << "  Mirror        (duplicate this screen)\n"
#ifdef _WIN32
              << "  " << COL_GREEN << "2" << COL_RESET
                      << "  Extend        (real 2nd desktop – virtual display is\n"
                      << "                   attached automatically for the session)\n"
#endif
#ifdef _WIN32
              << "  " << COL_CYAN << "3" << COL_RESET
                      << "  Stitch        (software KVM – one keyboard/mouse for\n"
                      << "                   both PCs; no video is streamed)\n"
#endif
              << COL_BOLD << "  Choice [1]: " << COL_RESET;

    std::string line;
    std::getline(std::cin, line);

#ifdef _WIN32
    if (line == "2") return MODE_TRUE_EXTEND;
    if (line == "3") return MODE_STITCH;
#endif
    return MODE_MIRROR;             /* default */
}

/* ══════════════════════════════════════════════════════════════════════════
 * STATS
 * ══════════════════════════════════════════════════════════════════════════ */
static void showStats(int frames, double elapsed, size_t bytes)
{
    if (elapsed < 1.0) elapsed = 1.0;
    float fps  = (float)(frames / elapsed);
    float mbps = (float)(bytes / (1024.0 * 1024.0) / elapsed);
    const char *modeStr =
        DISPLAY_MODE == MODE_TRUE_EXTEND ? "extend" : "mirror";

    std::ostringstream os;
    os << COL_CYAN
       << "Frames: " << frames
       << "  FPS: "  << std::fixed << std::setprecision(1) << fps
                     << "/" << TARGET_FPS
       << "  BW: "   << std::setprecision(2) << mbps << " MB/s"
       << "  Src: "  << SCREEN_WIDTH  << "x" << SCREEN_HEIGHT
       << "  Dst: "  << RECV_WIDTH    << "x" << RECV_HEIGHT
       << "  Mode: " << modeStr
       << COL_RESET;
    mivaraStatWrite(os.str());
}

/* ══════════════════════════════════════════════════════════════════════════
 * MACHINE-READABLE STATS  –  one line per STATS_INTERVAL_SEC (GUI contract)
 *   STAT|t=..|frames=..|fps=..|kbps=..|codec=..|hw=..|mode=..|src=WxH|dst=WxH|quality=..
 * plus STAT|event=start|..  /  STAT|event=stop|..  /  STAT|event=error|msg=..
 * Values never contain '|'.
 * ══════════════════════════════════════════════════════════════════════════ */
static const char *statCodecName()
{
    if (g_codec == CODEC_RAW) return "raw";
    return g_enc_impl.c_str();
}

static const char *statModeName()
{
    return DISPLAY_MODE == MODE_TRUE_EXTEND ? "extend" : "mirror";
}

static void emitStatLine(long tsec, long frames, double fps, long kbps,
                         const char *event = nullptr)
{
    std::ostringstream os;
    os << "STAT|";
    if (event) os << "event=" << event << "|";
    os << "t=" << tsec
       << "|frames=" << frames
       << "|fps=" << std::fixed << std::setprecision(1) << fps
       << std::defaultfloat
       << "|kbps=" << kbps
       << "|codec=" << statCodecName()
       << "|hw=" << (g_enc_hw ? 1 : 0)
       << "|mode=" << statModeName()
       << "|src=" << SCREEN_WIDTH << "x" << SCREEN_HEIGHT
       << "|dst=" << RECV_WIDTH << "x" << RECV_HEIGHT
       << "|quality=" << g_quality;
    mivaraStatWrite(os.str());
}

static void emitStatStart()
{
    std::ostringstream os;
    os << "STAT|event=start"
       << "|codec=" << statCodecName()
       << "|hw=" << (g_enc_hw ? 1 : 0)
       << "|mode=" << statModeName()
       << "|src=" << SCREEN_WIDTH << "x" << SCREEN_HEIGHT
       << "|dst=" << RECV_WIDTH << "x" << RECV_HEIGHT
       << "|quality=" << g_quality;
    if (!g_peer_dev_id.empty()) os << "|dev_id=" << g_peer_dev_id;
    mivaraStatWrite(os.str());
}

static void emitStatStop(long tsec, long frames)
{
    mivaraStatWrite("STAT|event=stop|t=" + std::to_string(tsec) +
                    "|frames=" + std::to_string(frames) +
                    "|codec=" + statCodecName());
}

static void emitStatError(const char *token)
{
    mivaraStatWrite(std::string("STAT|event=error|msg=") + token);
}

/* ── runtime reconfigure via stdin (SETP|k=v|… line protocol) ────────────── */
struct SetpPatch {
    bool has_codec = false;  CodecId codec = CODEC_H264;
    bool has_hw = false;     bool hw = true;
    bool has_bitrate = false; int bitrate = 0;
    bool has_quality = false; int quality = 23;
    bool has_fps = false;    int fps = 60;
    bool has_scale = false;  int scale = 100;
    bool has_chroma = false; int chroma444 = 0;
    std::string err;         /* non-empty = reject the whole patch */
};

/* Strict integer parse: the WHOLE token must be decimal digits, so "1000abc",
 * "" and "12x" are rejected instead of being silently truncated by atoi. */
static bool parseIntStrict(const std::string &v, int &out)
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

static bool parseSetpLine(const std::string &line, SetpPatch &p)
{
    /* SETP|k=v|k=v|… — values carry no '|' (same grammar as STAT|). */
    size_t pos = 5;
    while (pos < line.size()) {
        size_t bar = line.find('|', pos);
        std::string tok = (bar == std::string::npos) ? line.substr(pos)
                                                     : line.substr(pos, bar - pos);
        pos = (bar == std::string::npos) ? line.size() : bar + 1;
        size_t eq = tok.find('=');
        if (eq == std::string::npos) continue;
        std::string k = tok.substr(0, eq), v = tok.substr(eq + 1);
        if (k == "codec") {
            CodecId c = codecFromString(v);
            /* "auto" maps to h264; reject anything unknown */
            if (v != "auto" && v != "h264" && v != "h265" && v != "av1" &&
                v != "raw") {
                p.err = "bad_value_codec"; return false;
            }
            p.has_codec = true; p.codec = c;
        } else if (k == "hw") {
            if (v != "0" && v != "1") { p.err = "bad_value_hw"; return false; }
            p.has_hw = true; p.hw = (v == "1");
        } else if (k == "bitrate") {
            int n = 0;
            if (!parseIntStrict(v, n) || n < 0 || n > 100000) {
                p.err = "bad_value_bitrate"; return false;
            }
            p.has_bitrate = true; p.bitrate = n;
        } else if (k == "quality") {
            int n = 0;
            if (!parseIntStrict(v, n) || n < 0 || n > 51) {
                p.err = "bad_value_quality"; return false;
            }
            p.has_quality = true; p.quality = n;
        } else if (k == "fps") {
            int n = 0;
            if (!parseIntStrict(v, n) || n < 1 || n > 240) {
                p.err = "bad_value_fps"; return false;
            }
            p.has_fps = true; p.fps = n;
        } else if (k == "scale") {
            int n = 0;
            if (!parseIntStrict(v, n) || n < 25 || n > 100) {
                p.err = "bad_value_scale"; return false;
            }
            p.has_scale = true; p.scale = n;
        } else if (k == "chroma") {
            if (v != "420" && v != "444") { p.err = "bad_value_chroma"; return false; }
            p.has_chroma = true; p.chroma444 = (v == "444") ? 1 : 0;
        }
        /* unknown keys ignored (forward compatible) */
    }
    return true;
}

/* State shared by the stdin reader thread and its lifecycle helpers. The
 * thread object is heap-allocated so an abnormal exit() that skips the guard
 * cannot run ~thread() on a still-joinable thread (which would terminate). */
static std::atomic<bool> g_stdin_stop{false};
static std::thread      *g_stdin_thread = nullptr;
#ifdef _WIN32
/* Set only while the reader is inside a synchronous ReadFile. If the reader
 * is parked on a character device / slow redirected file instead of polling,
 * stopStdinReader() cancels that call through CancelSynchronousIo().
 * The thread id is captured by the reader itself because under MinGW's posix
 * thread model std::thread::native_handle() is a pthread_t, not a HANDLE. */
static std::atomic<bool>  g_stdin_blocking_read{false};
static std::atomic<DWORD> g_stdin_reader_tid{0};
#endif

/* Handle one stdin line. Returns false when the line requests a stop
 * (STOP|mivara), so the reader can exit promptly. */
static bool handleStdinLine(std::string &line)
{
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("AUTH|", 0) == 0) {
        /* AUTH|password=… from the GUI. The value is taken verbatim (it
         * may contain '=' or spaces); the app validates the rule. */
        std::string body = line.substr(5);
        if (body.rfind("password=", 0) == 0) {
            {
                std::lock_guard<std::mutex> lk(g_auth_mtx);
                std::string next = body.substr(9);
                g_auth_password.swap(next);   /* retired value stays in next */
                mivaraSecureZero(&next[0], next.size());
                g_auth_password_ready = true;
                g_auth_cancelled = false;
                g_auth_cv.notify_all();
            }
            /* Only the hand-off buffer keeps the secret now. */
            mivaraSecureZero(&body[0], body.size());
            mivaraSecureZero(&line[0], line.size());
        } else if (body == "cancel") {
            std::lock_guard<std::mutex> lk(g_auth_mtx);
            g_auth_cancelled = true;
            g_auth_cv.notify_all();
        }
        return true;
    }
    if (line.rfind("SETP|", 0) == 0) {
        std::lock_guard<std::mutex> lk(g_setp_mtx);
        g_pending_setp.push_back(line);         /* queued, applied in order */
    } else if (line.rfind("STITCH|", 0) == 0) {
        /* STITCH|side=left — live direction switch while a 拼接 session
         * runs. kvmSetControllerSide() is thread-safe and a no-op when no
         * controller is active, so no mutex is needed here. */
        if (line.compare(7, 5, "side=") == 0) {
            const int side = kvmSideFromKey(line.c_str() + 12);
            if (side >= 0) kvmSetControllerSide(side);
        }
    } else if (line.rfind("CLIP|", 0) == 0) {
        /* Live 剪切板同步 switch: CLIP|enabled=0|1. */
        if (line.compare(5, 8, "enabled=") == 0) {
            const char v = line.size() > 13 ? line[13] : '\0';
            if (v == '0' || v == '1')
                g_clip_enabled.store(v == '1' ? 1 : 0,
                                     std::memory_order_relaxed);
        }
    } else if (line == "PING") {
        mivaraStatWrite("STAT|event=pong");
    } else if (line == "STOP|mivara") {
        /* GUI 停止 / 退出. Console control events are not delivered to a
         * child console on current Windows (the app's report), so the owner
         * asks over this pipe instead: stop the loop and let the normal
         * cleanup (stats flush, VDD teardown) run. The token is longer than
         * the 8-character password rule, so it can never be mistaken for a
         * password typed at the interactive prompt. */
        mivaraStatWrite("Stop requested by GUI");
        g_running = false;
        return false;
    } else if (g_auth_awaiting.load() && !line.empty()) {
        /* Interactive (no GUI): the line typed at the prompt is the
         * password. */
        {
            std::lock_guard<std::mutex> lk(g_auth_mtx);
            std::string next = line;
            g_auth_password.swap(next);
            mivaraSecureZero(&next[0], next.size());
            g_auth_password_ready = true;
            g_auth_cancelled = false;
            g_auth_cv.notify_all();
        }
        mivaraSecureZero(&line[0], line.size());
    }
    return true;
}

#ifdef _WIN32
/* True when a console ReadFile would return immediately: with
 * ENABLE_LINE_INPUT a ReadFile waits for Enter unless a CR/LF record is
 * already queued; in raw mode key-up / arrow records alone can also leave it
 * waiting, so require a key-down carrying a character. */
static bool consoleReadReady(HANDLE hIn, bool lineInput)
{
    DWORD count = 0;
    if (!GetNumberOfConsoleInputEvents(hIn, &count) || count == 0)
        return false;
    std::vector<INPUT_RECORD> records((size_t)count);
    DWORD got = 0;
    if (!PeekConsoleInputW(hIn, records.data(), count, &got))
        return true;                    /* let ReadFile report the error */
    for (DWORD i = 0; i < got; ++i) {
        if (records[i].EventType != KEY_EVENT) continue;
        const KEY_EVENT_RECORD &k = records[i].Event.KeyEvent;
        if (!k.bKeyDown) continue;
        const wchar_t ch = k.uChar.UnicodeChar;
        if (lineInput) {
            if (ch == L'\r' || ch == L'\n') return true;
        } else if (ch != 0) {
            return true;
        }
    }
    return false;
}
#endif

/* Dedicated stdin reader. Spawned by the GUI, stdin is a pipe carrying SETP /
 * AUTH / STITCH / CLIP / PING / STOP lines; run by hand it is the console.
 * Reads go through short, interruptible waits instead of a blocking
 * std::getline so stopStdinReader() can wake the thread on every exit path: a
 * detached thread stuck in getline holds the C++ stream lock and prevents the
 * Windows CRT from finishing process exit while the pipe is still open. */
static void stdinReaderLoop()
{
#ifdef _WIN32
    g_stdin_reader_tid.store(GetCurrentThreadId(), std::memory_order_release);
#endif
    const size_t kMaxLine = 64 * 1024;
    std::string pending;
    bool saw_cr = false;
    auto feed = [&](const char *data, size_t n) -> bool {
        for (size_t i = 0; i < n; ++i) {
            const char c = data[i];
            /* Accept LF, CRLF and a bare CR (raw-mode console Enter). */
            if (c == '\r' || c == '\n') {
                if (c == '\n' && saw_cr) {
                    saw_cr = false;
                    continue;               /* second half of CRLF */
                }
                saw_cr = (c == '\r');
                const bool keepGoing = handleStdinLine(pending);
                pending.clear();
                if (!keepGoing) return false;
            } else {
                saw_cr = false;
                if (pending.size() < kMaxLine) pending.push_back(c);
            }
        }
        return true;
    };
    auto flushPending = [&]() {
        if (!g_stdin_stop.load() && !pending.empty())
            handleStdinLine(pending);
    };

    /* Interactive prompts before this thread started may have left bytes in
     * std::cin's buffer. Drain only what is already buffered (never block). */
    while (!g_stdin_stop.load() && std::cin.rdbuf()->in_avail() > 0) {
        const int c = std::cin.get();
        if (c == EOF) break;
        const char ch = (char)c;
        if (!feed(&ch, 1)) return;
    }

#ifdef _WIN32
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (hIn == nullptr || hIn == INVALID_HANDLE_VALUE) {
        flushPending();
        return;
    }
    const DWORD ftype = GetFileType(hIn);
    char buf[4096];
    /* Potentially blocking synchronous ReadFile paths go through this
     * wrapper: the flag lets stopStdinReader() cancel a read that is parked
     * (character device / stalled redirect) without touching other thread
     * activity. The pipe branch reads only peeked bytes and stays direct. */
    auto readBlocking = [&](DWORD want, DWORD &got) -> BOOL {
        g_stdin_blocking_read.store(true, std::memory_order_release);
        const BOOL ok = ReadFile(hIn, buf, want, &got, nullptr);
        g_stdin_blocking_read.store(false, std::memory_order_release);
        return ok;
    };
    if (ftype == FILE_TYPE_DISK) {
        /* Redirected regular file: reads return promptly (EOF at end). */
        DWORD n = 0;
        while (!g_stdin_stop.load() &&
               readBlocking((DWORD)sizeof(buf), n) && n > 0) {
            if (!feed(buf, (size_t)n)) return;
        }
    } else if (ftype == FILE_TYPE_CHAR) {
        DWORD cmode = 0;
        const bool isConsole = GetConsoleMode(hIn, &cmode) != 0;
        const bool lineInput = isConsole && (cmode & ENABLE_LINE_INPUT);
        while (!g_stdin_stop.load()) {
            if (isConsole && !consoleReadReady(hIn, lineInput)) {
                /* Poll in slices rather than blocking ReadFile: with
                 * ENABLE_LINE_INPUT a read waits for Enter and could not be
                 * interrupted by a stop request. A non-console character
                 * device (a CONIN$ whose mode could not be queried, serial
                 * port, …) skips the poll; stopStdinReader() cancels its
                 * ReadFile through CancelSynchronousIo(). */
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(STDIN_POLL_SLICE_MS));
                continue;
            }
            DWORD n = 0;
            if (!readBlocking((DWORD)sizeof(buf), n) || n == 0)
                break;
            if (!feed(buf, (size_t)n)) return;
        }
    } else if (ftype == FILE_TYPE_PIPE) {
        /* Anonymous pipe (GUI stdin). WaitForSingleObject is useless here:
         * on a pipe read handle it signals even when no bytes are available,
         * and a synchronous ReadFile on the empty pipe ignores g_stdin_stop
         * and hangs the join on every non-STOP exit. PeekNamedPipe reports
         * only bytes already buffered, so read exactly those; on an empty
         * pipe sleep one short slice and re-check the stop flag. */
        while (!g_stdin_stop.load()) {
            DWORD avail = 0;
            if (!PeekNamedPipe(hIn, nullptr, 0, nullptr, &avail, nullptr)) {
                /* ERROR_BROKEN_PIPE: the write end closed with no bytes
                 * left. Any other failure also leaves nothing safe to read. */
                break;
            }
            if (avail == 0) {
                std::this_thread::sleep_for(
                    std::chrono::milliseconds(STDIN_POLL_SLICE_MS));
                continue;
            }
            DWORD want = (DWORD)sizeof(buf);
            if (avail < want) want = avail;
            DWORD n = 0;
            if (!ReadFile(hIn, buf, want, &n, nullptr) || n == 0) break;
            if (!feed(buf, (size_t)n)) return;
        }
    } else {
        /* Unknown device/handle: best-effort read, cancellable on stop. */
        DWORD n = 0;
        while (!g_stdin_stop.load() &&
               readBlocking((DWORD)sizeof(buf), n) && n > 0) {
            if (!feed(buf, (size_t)n)) return;
        }
    }
#else
    char buf[4096];
    while (!g_stdin_stop.load()) {
        struct pollfd pfd;
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int pr = poll(&pfd, 1, SOCKET_POLL_SLICE_MS);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLERR | POLLNVAL)) break;
        if (!(pfd.revents & (POLLIN | POLLHUP))) continue;
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n > 0) {
            if (!feed(buf, (size_t)n)) return;
        } else if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        } else {
            break;                                  /* EOF */
        }
    }
#endif
    flushPending();
}

static void startStdinReader()
{
    if (g_stdin_thread) return;
    g_stdin_stop.store(false);
#ifdef _WIN32
    g_stdin_reader_tid.store(0, std::memory_order_relaxed);
#endif
    g_stdin_thread = new std::thread(stdinReaderLoop);
}

/* Wake and reap the stdin thread. Safe to call when it never started or has
 * already exited; called from main's RAII guard on every return path. */
static void stopStdinReader()
{
    g_stdin_stop.store(true);
    if (g_stdin_thread) {
#ifdef _WIN32
        /* Polling readers leave within one short slice. If the reader is
         * parked in a synchronous ReadFile (non-console character device or
         * a slow redirected file), cancel that call; retry while the thread
         * is alive so a cancel racing with ReadFile entry cannot leave it
         * blocked and hang the join. A zero tid means the reader has not
         * started yet and will observe g_stdin_stop before any read. */
        const DWORD tid = g_stdin_reader_tid.load(std::memory_order_acquire);
        HANDLE th = tid ? OpenThread(SYNCHRONIZE | THREAD_TERMINATE, FALSE, tid)
                        : nullptr;
        if (th) {
            for (;;) {
                const DWORD w = WaitForSingleObject(th, STDIN_POLL_SLICE_MS);
                if (w != WAIT_TIMEOUT) break;
                if (g_stdin_blocking_read.load(std::memory_order_acquire))
                    (void)CancelSynchronousIo(th);
            }
            CloseHandle(th);
        }
#endif
        if (g_stdin_thread->joinable()) g_stdin_thread->join();
        delete g_stdin_thread;
        g_stdin_thread = nullptr;
    }
}

/* Take the next pending SETP line, if any. */
static bool takePendingSetp(std::string &out)
{
    std::lock_guard<std::mutex> lk(g_setp_mtx);
    if (g_pending_setp.empty()) return false;
    out.swap(g_pending_setp.front());
    g_pending_setp.pop_front();
    return true;
}

/* ── protocol v2 helpers ─────────────────────────────────────────────────── */
static bool isCodedCodec() { return g_codec >= CODEC_H264; }

static HsRequestV2 makeHsRequest(int w, int h)
{
    HsRequestV2 r = {};
    r.magic        = htonl(TVHS_MAGIC);
    r.version      = htonl(TVHS_VERSION);
    r.width        = htonl((uint32_t)w);
    r.height       = htonl((uint32_t)h);
    r.fps          = htonl((uint32_t)TARGET_FPS);
    r.mode         = htonl(DISPLAY_MODE);
    r.codec        = htonl((uint32_t)g_codec);
    r.codec_flags  = htonl((g_want_hw ? CODEC_FLAG_WANT_HW : 0u) |
                           (g_chroma_444 ? CODEC_FLAG_CHROMA_444 : 0u));
    r.bitrate_kbps = htonl((uint32_t)(g_bitrate_kbps > 0 ? g_bitrate_kbps : 0));
    r.quality      = htonl((uint32_t)g_quality);
    r.gop_frames   = 0;                 /* 0 = default 2*fps */
    r.reserved     = 0;
    return r;
}

#ifdef _WIN32
/* Ask the receiver for its current display size before the virtual display
 * is created. Sends a protocol-v2 handshake with width=height=0: the
 * receiver answers HsResponseV2 with recv_width/recv_height and HS_ERR_DIMS,
 * then closes before SDL_Init, so no window is created and no decoder is
 * opened. A quiet failure is fine – callers keep the default mode and the
 * receiver letterboxes any residual aspect mismatch. */
static bool probeReceiverDisplay(const std::string &ip, int port,
                                 int &w, int &h)
{
    NetworkSocket probe;
    bool connected = false;
    /* Same transient-timeout tolerance as the GUI preflight: a sleeping
     * Wi-Fi peer can miss the first SYN, and a false negative here silently
     * drops the virtual display back to the default 1920x1080. */
    for (int attempt = 0; attempt < 3 && g_running; ++attempt) {
        if (probe.connect(ip, port, 2500, /*quiet=*/true)) {
            connected = true;
            break;
        }
    }
    if (!connected)
        return false;
    probe.setRecvTimeout(2000);

    HsRequestV2 req = makeHsRequest(0, 0);
    if (!probe.sendAll(&req, sizeof(req)))
        return false;

    HsResponseV2 res = {};
    if (!probe.recvAll(&res, sizeof(res)))
        return false;
    if (ntohl(res.magic) != TVHS_MAGIC ||
        ntohl(res.version) != TVHS_VERSION ||
        ntohl(res.status) != HS_ERR_DIMS)
        return false;

    int rw = (int)ntohl(res.recv_width);
    int rh = (int)ntohl(res.recv_height);
    rw &= ~1;                       /* even dimensions for the encoder */
    rh &= ~1;
    if (rw < 320 || rw > 7680 || rh < 240 || rh > 4320)
        return false;
    w = rw;
    h = rh;
    return true;
}
#endif /* _WIN32 */

/* Coded (stream) size for a given capture size, honoring --scale.
 * Coded dims are even; src stays the capture size so the encoder's
 * swscale pass performs the downscale. */
static void codedDims(int src_w, int src_h, int &cw, int &ch)
{
    cw = src_w;
    ch = src_h;
    if (g_scale_pct < 100) {
        cw = (src_w * g_scale_pct) / 100;
        ch = (src_h * g_scale_pct) / 100;
    }
    cw &= ~1;
    ch &= ~1;
    if (cw < 2) cw = 2;
    if (ch < 2) ch = 2;
}

static const char *hsStatusMsg(uint32_t st)
{
    switch (st) {
    case HS_OK:          return "OK";
    case HS_ERR_VERSION: return "protocol version mismatch — please update both Mivara ends";
    case HS_ERR_CODEC:   return "receiver rejected the codec";
    case HS_ERR_DIMS:    return "receiver rejected the stream dimensions";
    case HS_ERR_DECODER: return "receiver has no decoder for this codec";
    case HS_ERR_LEGACY:  return "peer is a legacy Mivara build — please update both Mivara ends";
    case HS_ERR_BUSY:    return "对方忙：接收端已有连接";
    case HS_ERR_AUTH:    return "连接密码错误";
    case HS_ERR_AUTH_TIMEOUT: return "对方未在 30 秒内处理授权请求";
    case HS_ERR_DENIED:  return "对方拒绝了本次连接";
    case HS_ERR_AUTH_CONFIG: return "接收端授权配置异常";
    default:             return "unknown handshake error";
    }
}

static const char *hsStatusToken(uint32_t st)
{
    switch (st) {
    case HS_ERR_VERSION: return "version_mismatch";
    case HS_ERR_CODEC:   return "codec_rejected";
    case HS_ERR_DIMS:    return "dims_rejected";
    case HS_ERR_DECODER: return "decoder_unavailable";
    case HS_ERR_LEGACY:  return "legacy_peer";
    case HS_ERR_BUSY:    return "peer_busy";
    case HS_ERR_AUTH:    return "bad_password";
    case HS_ERR_AUTH_TIMEOUT: return "auth_timeout";
    case HS_ERR_DENIED:  return "auth_denied";
    case HS_ERR_AUTH_CONFIG: return "auth_config";
    default:             return "handshake_rejected";
    }
}

/* This machine's name for the receiver's approval dialog. */
static std::string localDeviceName()
{
    char host[256] = {0};
    if (gethostname(host, sizeof(host) - 1) != 0 || host[0] == '\0')
        return "Mivara";
    host[sizeof(host) - 1] = '\0';
    std::string s(host);
    if (s.size() > 31) s.resize(31);
    return s;
}

static void emitAuthStat(const char *state, const std::string &extra = std::string())
{
    std::string line = std::string("STAT|event=auth|state=") + state;
    if (!extra.empty()) line += "|" + extra;
    mivaraStatWrite(line);
}

/* File-drop worker threads emit STAT lines; they share the process-wide
 * stdout lock so no STAT record is ever spliced with another writer's. */
static void dropStatSink(const char *line)
{
    mivaraStatWrite(std::string("STAT|") + line);
}

/* 拼接 (17084) authorization hooks: the same password prompt and progress
 * lines as the 17081 handshake, so the GUI shows one password modal and one
 * wait state no matter which channel is being authorized. */
static bool kvmPasswordHook(std::string *out, void *ctx)
{
    (void)ctx;
    return takePassword(*out);
}

static void kvmReportHook(const char *state, const char *extra, void *ctx)
{
    (void)ctx;
    emitAuthStat(state, extra ? std::string(extra) : std::string());
}

/* Result of the v3 authorization exchange (see proto.h). */
struct HsOutcome {
    uint32_t status     = HS_ERR_LEGACY;
    bool     no_response = false;  /* peer sent nothing / not a handshake */
    bool     transport   = false;  /* connection died mid-exchange        */
    bool     legacy      = false;  /* peer answered with another version  */
    bool     protocol_error = false; /* same-version peer broke the protocol */
    bool     cancelled   = false;  /* user dismissed the password prompt  */
    uint32_t peer_version = 0;     /* HsResponseV2.version as received    */
    int      recv_w = 0, recv_h = 0;
    bool     have_token = false;
    uint8_t  token[HS_TOKEN_BYTES] = {};
    uint8_t  device_id[16] = {};    /* receiver's persistent id; 0 = none */
};

/* v3 handshake: request → challenge → identity (+ proof) → response → token.
 * A receiver that refuses before the challenge answers with the bare
 * HsResponseV2, so its `version` decides what happened: the current version
 * is a same-version refusal (BUSY, corrupt auth config, ...) whose status must
 * be reported verbatim; any other version is a peer running an incompatible
 * protocol (`legacy`, update hint). A timeout with no bytes is `no_response`,
 * a transport that dies mid-frame is `transport`. The socket's recv timeout
 * must be set by the caller. */
static HsOutcome handshakeV3(NetworkSocket &conn, const HsRequestV2 &hs_out)
{
    HsOutcome out;

    if (!conn.sendAll(&hs_out, sizeof(hs_out))) {
        out.transport = true;
        return out;
    }

    uint32_t magic = 0;
    const int first = conn.recvAllEx(&magic, sizeof(magic));
    if (first != 1) {
        if (first == 0) out.no_response = true;  /* idle timeout: mute peer */
        else            out.transport = true;    /* closed / truncated frame */
        return out;
    }
    magic = ntohl(magic);

    if (magic == TVHS_MAGIC) {          /* refusal or reply before a challenge */
        HsResponseV2 res = {};
        res.magic = htonl(magic);
        if (!conn.recvAll((uint8_t *)&res + sizeof(magic),
                          sizeof(res) - sizeof(magic))) {
            out.transport = true;
            return out;
        }
        const uint32_t peer_version = ntohl(res.version);
        out.peer_version = peer_version;
        out.recv_w = (int)ntohl(res.recv_width);
        out.recv_h = (int)ntohl(res.recv_height);
        out.status = ntohl(res.status);
        if (peer_version == TVHS_VERSION) {
            /* Same protocol: the receiver refused before the challenge
             * (BUSY, AUTH_CONFIG, ...). Keep its status so the caller can
             * show the real reason instead of a bogus update hint. HS_OK
             * here would mean "authorized without any challenge", which is
             * a protocol violation – fail closed before reading a token. */
            if (out.status == HS_OK) out.protocol_error = true;
            return out;
        }
        out.legacy = true;              /* peer speaks another version */
        out.status = HS_ERR_VERSION;
        return out;
    }
    if (magic != TVHA_MAGIC) {          /* not a Mivara handshake at all */
        out.no_response = true;
        return out;
    }

    HsAuthStart as = {};
    as.magic = htonl(magic);
    if (!conn.recvAll((uint8_t *)&as + sizeof(magic),
                      sizeof(as) - sizeof(magic))) {
        out.transport = true;
        return out;
    }
    /* The challenge carries its own protocol generation. A mismatch (e.g. a
     * build using the old proof formula) is a version problem, not a bad
     * password: fail before sending an identity frame no one can verify. */
    if (ntohl(as.version) != TVHA_VERSION) {
        out.status = HS_ERR_VERSION;
        out.legacy = true;
        return out;
    }
    const uint32_t mode = ntohl(as.mode);

    /* Our identity, shown by the receiver in its approval dialog. */
    HsRequestExtV3 ext = {};
    ext.magic   = htonl(TVHX_MAGIC);
    ext.version = htonl(TVHA_VERSION);
    std::snprintf(ext.device, sizeof(ext.device), "%s", g_device_name.c_str());
    if (!conn.sendAll(&ext, sizeof(ext))) {
        out.transport = true;
        return out;
    }

    if (mode == AUTH_MODE_PASSWORD) {
        const uint32_t iter = ntohl(as.kdf_iter);
        if (iter < HS_KDF_ITER_MIN || iter > HS_KDF_ITER_MAX) {
            out.status = HS_ERR_AUTH_CONFIG;
            return out;
        }
        emitAuthStat("need_password");
        std::string pw;
        if (!takePassword(pw)) {
            out.cancelled = true;
            return out;
        }
        uint8_t key[32];
        mivaraPasswordKey(pw, as.salt, sizeof(as.salt), iter, key);
        mivaraSecureZero(&pw[0], pw.size());
        pw.clear();

        /* The proof binds the exact wire bytes of both requests, so it can
         * neither be replayed (fresh nonce) nor reused for other parameters. */
        uint8_t bound[sizeof(HsRequestV2) + sizeof(HsRequestExtV3)];
        std::memcpy(bound, &hs_out, sizeof(hs_out));
        std::memcpy(bound + sizeof(hs_out), &ext, sizeof(ext));
        HsAuthProof proof = {};
        proof.magic   = htonl(TVHA_MAGIC);
        proof.version = htonl(TVHA_VERSION);
        mivaraAuthProof(key, MIVARA_AUTH_PURPOSE_VIDEO, as.nonce, bound,
                        sizeof(bound), proof.proof);
        mivaraSecureZero(key, sizeof(key));

        emitAuthStat("authenticating");
        if (!conn.sendAll(&proof, sizeof(proof))) {
            out.transport = true;
            return out;
        }
    } else if (mode == AUTH_MODE_MANUAL) {
        /* The receiver user gets up to 30 s to answer the dialog. */
        emitAuthStat("waiting", "timeout=30");
    }
    /* AUTH_MODE_OPEN has no sender-side round trip. */

    conn.setRecvTimeout(mode == AUTH_MODE_MANUAL ? 60000 : 30000);

    HsResponseV2 res = {};
    if (!conn.recvAll(&res, sizeof(res))) {
        out.transport = true;
        return out;
    }
    out.status = ntohl(res.status);
    out.recv_w = (int)ntohl(res.recv_width);
    out.recv_h = (int)ntohl(res.recv_height);
    if (ntohl(res.magic) != TVHS_MAGIC) {
        out.protocol_error = true;      /* not a Mivara handshake response */
        return out;
    }
    const uint32_t peer_version = ntohl(res.version);
    if (peer_version != TVHS_VERSION) {
        out.legacy = true;
        out.peer_version = peer_version;
        out.status = HS_ERR_VERSION;
        return out;
    }
    if (out.status != HS_OK) return out;

    HsResponseExtV3 grant = {};
    if (!conn.recvAll(&grant, sizeof(grant)) ||
        ntohl(grant.magic) != TVHR_MAGIC ||
        ntohl(grant.version) != TVHA_VERSION) {
        out.transport = true;
        return out;
    }
    std::memcpy(out.token, grant.token, sizeof(out.token));
    std::memcpy(out.device_id, grant.device_id, sizeof(out.device_id));
    out.have_token = true;
    return out;
}

/* ══════════════════════════════════════════════════════════════════════════
 * PORTS INTERACTIVE MENU  –  inspect/manage receiver's ports
 * ══════════════════════════════════════════════════════════════════════════ */
static void print_port_entries(const PortEntry *entries, uint32_t count)
{
    if (count == 0) {
        std::cout << COL_YELLOW << "  (no entries)\n" << COL_RESET;
        return;
    }
    std::cout << COL_CYAN << COL_BOLD
              << std::left
              << std::setw(4)  << "Pro"
              << std::setw(22) << "Local Address"
              << std::setw(22) << "Remote Address"
              << std::setw(14) << "State"
              << std::setw(8)  << "PID"
              << "Process\n"
              << std::string(80, '-') << "\n"
              << COL_RESET;
    for (uint32_t i = 0; i < count; i++) {
        std::cout << ports_entry_to_string(entries[i]) << "\n";
    }
    std::cout << COL_GREEN << "  Total: " << count << " entries\n" << COL_RESET;
}

static void ports_interactive_menu()
{
    if (!PORTS_SOCK_VALID(g_ports_sock)) {
        std::cout << COL_RED << "Port service not connected.\n" << COL_RESET;
        return;
    }

    while (true) {
        std::cout << "\n" << COL_CYAN << COL_BOLD
                  << "╔════════════════════════════════╗\n"
                  << "║   RECEIVER PORT INSPECTOR      ║\n"
                  << "╠════════════════════════════════╣\n"
                  << "║  1. List all TCP ports         ║\n"
                  << "║  2. List all UDP ports         ║\n"
                  << "║  3. List ALL ports             ║\n"
                  << "║  4. Query specific port        ║\n"
                  << "║  5. Kill process on port       ║\n"
                  << "║  0. Back to stream             ║\n"
                  << "╚════════════════════════════════╝\n"
                  << COL_RESET
                  << COL_BOLD << "Choice: " << COL_RESET;

        std::string line;
        std::getline(std::cin, line);
        if (line.empty()) continue;
        int choice = -1;
        try { choice = std::stoi(line); } catch (...) {}

        if (choice == 0) break;

        PortEntry *entries = nullptr;
        uint32_t   count  = 0;

        switch (choice) {
        case 1:
            std::cout << COL_CYAN << "\n── TCP Ports ──\n" << COL_RESET;
            ports_remote_list_tcp(g_ports_sock, &entries, &count);
            print_port_entries(entries, count);
            ports_free_entries(entries);
            break;

        case 2:
            std::cout << COL_CYAN << "\n── UDP Ports ──\n" << COL_RESET;
            ports_remote_list_udp(g_ports_sock, &entries, &count);
            print_port_entries(entries, count);
            ports_free_entries(entries);
            break;

        case 3:
            std::cout << COL_CYAN << "\n── All Ports ──\n" << COL_RESET;
            ports_remote_list_all(g_ports_sock, &entries, &count);
            print_port_entries(entries, count);
            ports_free_entries(entries);
            break;

        case 4: {
            std::cout << COL_BOLD << "Enter port number: " << COL_RESET;
            std::string p; std::getline(std::cin, p);
            int pn = -1;
            try { pn = std::stoi(p); } catch (...) {}
            if (pn < 1 || pn > 65535) {
                std::cout << COL_RED << "Invalid port\n" << COL_RESET;
                break;
            }
            int r = ports_remote_get_port(g_ports_sock, (uint16_t)pn, &entries, &count);
            if (r < 0) {
                std::cout << COL_RED << "Query failed\n" << COL_RESET;
            } else {
                std::cout << COL_CYAN << "\n── Port " << pn << " ──\n" << COL_RESET;
                print_port_entries(entries, count);
                ports_free_entries(entries);
            }
            break;
        }

        case 5: {
            std::cout << COL_BOLD << "Enter port number to kill: " << COL_RESET;
            std::string p; std::getline(std::cin, p);
            int pn = -1;
            try { pn = std::stoi(p); } catch (...) {}
            if (pn < 1 || pn > 65535) {
                std::cout << COL_RED << "Invalid port\n" << COL_RESET;
                break;
            }
            std::cout << COL_YELLOW
                      << "⚠  Kill process on port " << pn
                      << " on the RECEIVER? [y/N]: " << COL_RESET;
            std::string confirm; std::getline(std::cin, confirm);
            if (confirm == "y" || confirm == "Y") {
                int r = ports_remote_kill_port(g_ports_sock, (uint16_t)pn);
                if (r == 0)
                    std::cout << COL_GREEN << "Kill signal sent\n" << COL_RESET;
                else
                    std::cout << COL_RED << "Kill failed or no process found\n" << COL_RESET;
            } else {
                std::cout << "Cancelled\n";
            }
            break;
        }

        default:
            std::cout << COL_RED << "Invalid choice\n" << COL_RESET;
        }
    }
}

/* ══════════════════════════════════════════════════════════════════════════
 * MAIN
 * ══════════════════════════════════════════════════════════════════════════ */
/* Graceful Ctrl+C: stop the streaming loop so cleanup (incl. virtual
 * display teardown) runs instead of being killed mid-flight. */
#ifdef _WIN32
static BOOL WINAPI consoleCtrlHandler(DWORD type)
{
    /* Console window close / logoff / shutdown: the process is terminated
     * right after this handler returns – the streaming loop will never
     * see g_running go false. Detach the virtual display HERE or it stays
     * attached to the desktop forever. */
    if (type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT ||
        type == CTRL_SHUTDOWN_EVENT) {
        vddShutdown();
        g_running = false;
        return TRUE;
    }
    g_running = false;
    return TRUE;
}
#else
static void consoleCtrlHandler(int)
{
    g_running = false;
}
#endif

/* Value-taking CLI options (see the parser in main). The early --mode prescan
 * uses this to skip option values so a literal "--mode" or "stitch" used as
 * another option's value is not mistaken for a mode selection. */
static bool optionTakesValue(const char *arg)
{
    static const char *const kValueOptions[] = {
        "--mode", "--stitch-side", "--file-drop", "--accept-files",
        "--clipboard", "--extend-res", "--vdd-add-modes", "--peer-dev-id",
        "--codec", "--hw", "--bitrate", "--quality", "--fps", "--scale",
        "--chroma",
    };
    for (const char *opt : kValueOptions)
        if (std::strcmp(arg, opt) == 0) return true;
    return false;
}

int main(int argc, char* argv[])
{
    /* Interactive prompts on non-console stdin (pipes/files) must not read
     * ahead: the stdin reader below switches to raw reads and has to see every
     * unread byte. Consoles are line-oriented already, so leave their stdio
     * buffering alone. */
#ifdef _WIN32
    {
        HANDLE hInProbe = GetStdHandle(STD_INPUT_HANDLE);
        DWORD inMode = 0;
        if (hInProbe == nullptr || hInProbe == INVALID_HANDLE_VALUE ||
            !GetConsoleMode(hInProbe, &inMode))
            (void)setvbuf(stdin, nullptr, _IONBF, 0);
    }
#else
    if (!isatty(STDIN_FILENO))
        (void)setvbuf(stdin, nullptr, _IONBF, 0);
    /* A peer reset during probing/handshake must not kill us via SIGPIPE. */
    signal(SIGPIPE, SIG_IGN);
#endif
    /* Reap the stdin reader on every return path, including failed connects
     * and rejected handshakes. */
    struct StdinReaderGuard {
        ~StdinReaderGuard() { stopStdinReader(); }
    } stdin_guard;
    (void)stdin_guard;
#ifdef _WIN32
    /* Enable ANSI colours + UTF-8 output on legacy conhost consoles */
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD conMode = 0;
    if (hOut != INVALID_HANDLE_VALUE && GetConsoleMode(hOut, &conMode))
        SetConsoleMode(hOut, conMode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    SetConsoleOutputCP(65001);
#endif
    /* Pre-scan --mode before touching capture state: stitch never encodes a
     * frame, so the Source WxH banner (and GetSystemMetrics) is meaningless
     * there. Mirror the parser's last-wins rule and skip option values. */
    bool arg_stitch = false;
    for (int i = 1; i < argc; ++i) {
        if (!optionTakesValue(argv[i])) continue;
        if (i + 1 < argc) {
            if (std::strcmp(argv[i], "--mode") == 0)
                arg_stitch = (std::strcmp(argv[i + 1], "stitch") == 0);
            ++i;                        /* consume its value */
        }
    }
    if (!arg_stitch)
        getScreenDimensions(SCREEN_WIDTH, SCREEN_HEIGHT);

    std::cout << COL_CYAN << COL_BOLD
              << "========================================\n"
                 "  Mivara SENDER v" MIVARA_VERSION "\n"
                 "========================================\n" << COL_RESET;
    if (arg_stitch)
        std::cout << "  Mode: 拼接 (software KVM – keyboard/mouse only)\n";
    else
        std::cout << "  Source: " << SCREEN_WIDTH << "x" << SCREEN_HEIGHT
                  << "  @ " << TARGET_FPS << " FPS\n";
    std::cout << COL_CYAN << "========================================\n"
              << COL_RESET;

    if (!initSockets()) {
        std::cerr << COL_RED << "Socket init failed\n" << COL_RESET;
        return 1;
    }
#ifdef _WIN32
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);
    /* Belt and braces: if anything calls exit() on an error path that
     * skipped the explicit vddShutdown(), the virtual display is still
     * detached. vddShutdown() is idempotent. */
    atexit(vddShutdown);
#else
    signal(SIGINT, consoleCtrlHandler);
    signal(SIGTERM, consoleCtrlHandler);
#endif

    /* Discover receivers (or use direct IP from command line).
     * CLI: sender [ip] [port] [--mode mirror|extend|stitch]
     *          [--codec auto|h264|h265|av1|raw] [--hw 0|1]
     *          [--bitrate <kbps>] [--quality <0-51>] [--fps <n>]
     *          [--scale <pct>] [--chroma 420|444]
     *          [--extend-res auto|WxH] [--vdd-add-modes 0|1]
     *          [--peer-dev-id <32hex>]
     *          [--stitch-side left|right|top|bottom]
     *   --mode is non-interactive (GUI/automation): skips the prompts.
     *   --stitch-side names the edge the peer sits on (default right); the
     *   GUI asks the user and can switch it mid-session over stdin.
     *   --peer-dev-id is the receiver's persistent device id when already
     *   known (history/tray/retry), used to pick its remembered extend
     *   placement before the handshake; empty falls back to ip:port.
     *   Extend auto-probes the receiver and matches its display size; when
     *   that size is missing from the driver's settings file, --vdd-add-modes 1
     *   appends it (the GUI always sets it unless config.ini has
     *   vdd_mode_write=never; the CLI stays opt-in).
     *   stitch is a software-KVM channel (kvm.h): it never captures or
     *   encodes anything and exits before the display-mode/VDD code below. */
    std::string cli_mode;                       /* empty = ask interactively */
    bool cli_mode_seen = false;                 /* --mode was given (may be "") */
    std::string cli_ip;
    std::string cli_codec = "h264";
    std::string cli_extend_res = "auto";
    std::string cli_peer_dev_id;                /* receiver id when known */
    int cli_add_modes = -1;                     /* -1 = not specified */
    int cli_stitch_side = KVM_SIDE_RIGHT;       /* where the peer sits */
    int cli_file_drop = 0;                      /* 1 = edge drag sends files */
    int cli_accept_files = 0;                   /* 1 = accept reverse drops */
    int cli_clipboard = 0;                      /* 1 = sync the text clipboard */
    int cli_port = 17081;
    bool cli_port_seen = false;
    auto argFail = [&](const std::string &msg) -> int {
        std::cerr << COL_RED << msg << "\n" << COL_RESET;
        cleanupSockets();
        return 1;
    };
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *val = nullptr;
        auto takeValue = [&]() -> bool {
            if (i + 1 >= argc) {
                std::cerr << COL_RED << "Missing value for " << arg
                          << "\n" << COL_RESET;
                cleanupSockets();
                return false;
            }
            val = argv[++i];
            return true;
        };
        auto takeInt = [&](int &out) -> bool {
            if (!takeValue()) return false;
            if (!parseIntStrict(val, out)) {
                std::cerr << COL_RED << "Invalid value for " << arg << ": "
                          << val << "\n" << COL_RESET;
                cleanupSockets();
                return false;
            }
            return true;
        };
        if (std::strcmp(arg, "--mode") == 0) {
            if (!takeValue()) return 1;
            cli_mode = val;
            cli_mode_seen = true;
        } else if (std::strcmp(arg, "--stitch-side") == 0) {
            if (!takeValue()) return 1;
            cli_stitch_side = kvmSideFromKey(val);
            if (cli_stitch_side < 0) {
                return argFail(std::string("Unknown --stitch-side: ") + val +
                               "  (expected left | right | top | bottom)");
            }
        } else if (std::strcmp(arg, "--file-drop") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            cli_file_drop = (n != 0) ? 1 : 0;
        } else if (std::strcmp(arg, "--accept-files") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            cli_accept_files = (n != 0) ? 1 : 0;
        } else if (std::strcmp(arg, "--clipboard") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            cli_clipboard = (n != 0) ? 1 : 0;
        } else if (std::strcmp(arg, "--extend-res") == 0) {
            if (!takeValue()) return 1;
            cli_extend_res = val;
        } else if (std::strcmp(arg, "--vdd-add-modes") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            cli_add_modes = (n != 0) ? 1 : 0;
        } else if (std::strcmp(arg, "--peer-dev-id") == 0) {
            if (!takeValue()) return 1;
            cli_peer_dev_id = val;
        } else if (std::strcmp(arg, "--codec") == 0) {
            if (!takeValue()) return 1;
            cli_codec = val;
        } else if (std::strcmp(arg, "--hw") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            g_want_hw = (n != 0);
        } else if (std::strcmp(arg, "--bitrate") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            if (n < 0 || n > 100000) {
                return argFail(std::string("Invalid --bitrate: ") + val +
                               "  (expected 0..100000 kbps)");
            }
            g_bitrate_kbps = n;
        } else if (std::strcmp(arg, "--quality") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            g_quality = n;
            if (g_quality < 0)  g_quality = 0;
            if (g_quality > 51) g_quality = 51;
        } else if (std::strcmp(arg, "--fps") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            TARGET_FPS = n;
            if (TARGET_FPS < 1)   TARGET_FPS = 1;
            if (TARGET_FPS > 240) TARGET_FPS = 240;
        } else if (std::strcmp(arg, "--scale") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            g_scale_pct = n;
            if (g_scale_pct < 25)   g_scale_pct = 25;
            if (g_scale_pct > 100)  g_scale_pct = 100;
        } else if (std::strcmp(arg, "--chroma") == 0) {
            int n = 0;
            if (!takeInt(n)) return 1;
            g_chroma_444 = (n == 444) ? 1 : 0;
        } else if (arg[0] == '-' && arg[1] != '\0') {
            return argFail(std::string("Unknown option: ") + arg);
        } else if (cli_ip.empty()) {
            cli_ip = arg;
        } else if (!cli_port_seen) {
            int n = 0;
            if (!parseIntStrict(arg, n)) {
                return argFail(std::string("Invalid port: ") + arg);
            }
            if (n < 1 || n > 65535)
                return argFail(std::string("Port out of range: ") + arg);
            cli_port = n;
            cli_port_seen = true;
        } else {
            return argFail(std::string("Unexpected argument: ") + arg);
        }
    }
    /* --codec is a closed set: an unknown or removed value (notably "rle")
     * must not silently fall through to raw. */
    if (cli_codec != "auto" && cli_codec != "h264" && cli_codec != "h265" &&
        cli_codec != "hevc" && cli_codec != "av1" && cli_codec != "raw") {
        std::cerr << COL_RED << "Unknown codec: " << cli_codec
                  << "\n" << COL_RESET;
        cleanupSockets();
        return 1;
    }
    g_codec = codecFromString(cli_codec);   /* "auto" → CODEC_H264 */
    g_clip_enabled.store(cli_clipboard, std::memory_order_relaxed);

    /* Resolve the mode before probing: stitch dials the KVM port (17084),
     * mirror/extend dial the video port (17081). --mode skips the prompt.
     * Track whether --mode was supplied explicitly rather than testing for an
     * empty string: `--mode ""` must fail validation, not prompt. */
    const bool mode_interactive = !cli_mode_seen;
    if (mode_interactive) {
        const uint32_t picked = selectDisplayMode();
        cli_mode = (picked == MODE_TRUE_EXTEND) ? "extend"
                 : (picked == MODE_STITCH)      ? "stitch"
                                                : "mirror";
    } else if (cli_mode != "mirror" && cli_mode != "extend" &&
               cli_mode != "stitch") {
        return argFail("Unknown --mode: " + cli_mode +
                       "  (expected mirror | extend | stitch)");
    }

    std::vector<DiscoveredDevice> receivers;
    if (!cli_ip.empty()) {
        /* Direct connection: sender <ip> [port]
         * Stitch talks to KVM_PORT, not the video port – probing 17081 would
         * report success on a receiver whose 17084 listener failed to bind. */
        const int probe_port = (cli_mode == "stitch") ? KVM_PORT : cli_port;
        std::cout << COL_CYAN << "Direct connection mode: "
                  << cli_ip << ":" << probe_port << "\n" << COL_RESET;
        const TcpProbeStatus pst = probeTcpConnectionWithRetry(cli_ip, probe_port);
        if (pst == TcpProbeStatus::Connected) {
            receivers.emplace_back(cli_ip, probe_port);
        } else {
            std::cerr << COL_RED << "Cannot connect to "
                      << cli_ip << ":" << probe_port;
            if (pst == TcpProbeStatus::Refused)
                std::cerr << " (connection refused - receiver not running?)";
            else if (pst == TcpProbeStatus::Timeout)
                std::cerr << " (timed out - check Wi-Fi signal/power saving)";
            else if (pst == TcpProbeStatus::Unreachable)
                std::cerr << " (network unreachable)";
            std::cerr << "\n" << COL_RESET;
            cleanupSockets(); return 1;
        }
    } else {
        std::cout << COL_CYAN << "Discovering receivers...\n" << COL_RESET;
        receivers = discoverReceivers(5);
    }
    if (receivers.empty()) {
        std::cerr << COL_RED
                  << "No receivers found!\n"
                     "  Check firewall: UDP 11900, TCP 17081, TCP 17084\n"
                  << COL_RESET;
        cleanupSockets(); return 1;
    }
    std::cout << listDevices(receivers);

    /* Select receiver */
    size_t choice = 0;
    if (receivers.size() > 1) {
        std::cout << COL_BOLD << "Select receiver (0-"
                  << receivers.size() - 1 << "): " << COL_RESET;
        std::string sel_line;
        std::getline(std::cin, sel_line);
        try {
            choice = (size_t)std::stoul(sel_line);
        } catch (...) {
            choice = receivers.size();  /* force invalid */
        }
        if (choice >= receivers.size()) {
            std::cerr << COL_RED << "Invalid selection\n" << COL_RESET;
            cleanupSockets(); return 1;
        }
    }

    const auto &sel = receivers[choice];
    std::cout << COL_GREEN << "Selected: " << sel.toString()
              << COL_RESET << "\n";

    /* 拼接 (stitch / software KVM) is not a display mode: the peer keeps its
     * own desktop and only the keyboard/mouse travel. Run the input channel
     * and leave before any capture, codec, VDD or 17081/17083 traffic. */
    if (cli_mode == "stitch") {
        std::cout << COL_GREEN
                  << "Mode: Stitch (KVM input only – no video stream)\n"
                  << COL_RESET;
        /* The GUI switches sides with STITCH|side=… lines on stdin. Stitch
         * returns before the streaming path starts its own reader. */
        startStdinReader();
        dropSetStatSink(dropStatSink);
        KvmClientAuth kvm_auth = {};
        kvm_auth.password = kvmPasswordHook;
        kvm_auth.report = kvmReportHook;
        kvm_auth.file_drop = cli_file_drop;
        kvm_auth.accept_files = cli_accept_files;
        /* Clipboard sync rides on the stitch session: the receiver admits this
         * channel only from the live controller address, and the client keeps
         * retrying across the controller's own reconnect/backoff. */
        ClipClient clip;
        clip.start(sel.ip_address, (uint16_t)CLIPBOARD_PORT, g_running,
                   g_clip_enabled);
        if (g_clip_enabled.load())
            mivaraStatWrite("Clipboard sync: TCP " +
                            std::to_string(CLIPBOARD_PORT));
        /* Lost sessions reconnect automatically (1..30 s backoff); the stdin
         * reader above keeps STOP|mivara and STITCH|side= live throughout. */
        const int rc = kvmRunControllerResilient(sel.ip_address.c_str(),
                                                 KVM_PORT, cli_stitch_side,
                                                 g_running, &kvm_auth);
        clip.stop();
        cleanupSockets();
        return rc == 0 ? 0 : 1;
    }

    /* cli_mode was resolved above (argv or prompt); stitch already returned. */
    DISPLAY_MODE = (cli_mode == "extend") ? MODE_TRUE_EXTEND : MODE_MIRROR;
    const char *modeLabel =
        DISPLAY_MODE == MODE_TRUE_EXTEND ? "Extend" : "Mirror";
    std::cout << COL_GREEN << "Mode: " << modeLabel << COL_RESET << "\n";

#ifdef _WIN32
    /* Extend mode: bring up the virtual display (attach + position +
     * aim the capture at it). Must happen before the handshake so the
     * correct dimensions are announced to the receiver. */
    if (DISPLAY_MODE == MODE_TRUE_EXTEND) {
        int vdd_w = 1920, vdd_h = 1080;      /* fallback resolution */
        bool manual = false;

        if (cli_extend_res != "auto") {
            manual = parseWxH(cli_extend_res, vdd_w, vdd_h);
            if (manual) {
                std::cout << COL_CYAN << "Extend resolution (manual): "
                          << vdd_w << "x" << vdd_h << "\n" << COL_RESET;
            } else {
                std::cout << COL_YELLOW << "Ignoring invalid --extend-res '"
                          << cli_extend_res << "' (want auto or WxH)\n"
                          << COL_RESET;
            }
        }

        if (!manual) {
            /* Ask the receiver for its current display size BEFORE creating
             * the virtual display: matching it 1:1 is what eliminates the
             * stretched picture. The probe starts no session on the
             * receiver (no window, no decoder). */
            int recv_w = 0, recv_h = 0;
            if (probeReceiverDisplay(sel.ip_address, sel.tcp_port,
                                     recv_w, recv_h)) {
                std::cout << COL_GREEN << "Receiver display: "
                          << recv_w << "x" << recv_h << COL_RESET << "\n";
                if (mode_interactive)
                    selectExtendResolution(vdd_w, vdd_h, recv_w, recv_h);
                else {
                    vdd_w = recv_w;
                    vdd_h = recv_h;
                }
            } else if (mode_interactive) {
                selectExtendResolution(vdd_w, vdd_h);
            }
        }

        /* Make sure the driver's mode list contains the target size. The GUI
         * enables writes unless vdd_mode_write=never; the CLI stays opt-in.
         * Without write permission the closest advertised mode is used and
         * the receiver letterboxes the difference. */
        const bool allowWrite = (cli_add_modes == 1);
        std::string mode_err;
        const VddModeResult mode_res =
            vddEnsureMode(vdd_w, vdd_h, allowWrite, mode_err);
        const bool reload = (mode_res == VDD_MODE_ADDED);
        if (mode_res == VDD_MODE_ABSENT && !mode_err.empty())
            std::cout << COL_YELLOW << "VDD: " << mode_err << "\n"
                      << COL_RESET;

        /* Per-receiver placement: resolve with the known device id (if the
         * GUI got one from history/tray/retry) or the target address. */
        vddSetPeer(cli_peer_dev_id, sel.ip_address, sel.tcp_port);
        VddInfo vdd;
        if (!vddStartup(vdd_w, vdd_h, vdd, reload)) {
            emitStatError("vdd_startup_failed");
            cleanupSockets(); return 1;
        }
        if (vdd.w != vdd_w || vdd.h != vdd_h)
            std::cout << COL_YELLOW << "Virtual display: requested "
                      << vdd_w << "x" << vdd_h << ", using "
                      << vdd.w << "x" << vdd.h
                      << " (receiver will letterbox)\n" << COL_RESET;
        g_cap_device   = vdd.device;
        g_cap_origin.x = vdd.x;
        g_cap_origin.y = vdd.y;
        SCREEN_WIDTH   = vdd.w;
        SCREEN_HEIGHT  = vdd.h;
    }
#endif

    /* The authorization exchange may ask the GUI for a password over stdin,
     * so the reader has to be live before the handshake. Every interactive
     * prompt above is finished, so it cannot swallow their input. */
    startStdinReader();

    /* Connect stream socket */
    NetworkSocket conn;
    if (!conn.connect(sel.ip_address, sel.tcp_port)) {
        emitStatError("connect_failed");
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }

    /* ── Handshake v3 (proto.h): request → auth challenge → response + token ── */
    g_device_name = localDeviceName();
    HsRequestV2 hs_out = makeHsRequest(SCREEN_WIDTH, SCREEN_HEIGHT);
    conn.setRecvTimeout(30000);
    const HsOutcome hs = handshakeV3(conn, hs_out);
    if (hs.cancelled) {
        /* The user dismissed the password prompt: not an error worth a popup. */
        mivaraStatWrite(std::string(COL_YELLOW) + "Authorization cancelled" +
                        COL_RESET);
        emitAuthStat("cancelled");
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }
    if (hs.no_response) {
        /* Nothing came back before the timeout, or the first bytes were not a
         * Mivara handshake at all. Distinct from "old version" and "peer
         * dropped the connection". */
        mivaraStatErrWrite(std::string(COL_RED) +
                           "接收端无响应（接收服务未启动、被防火墙拦截或网络不可达）" +
                           COL_RESET);
        emitStatError("no_response");
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }
    if (hs.protocol_error) {
        mivaraStatErrWrite(std::string(COL_RED) +
                           "接收端握手应答异常（协议不兼容）" + COL_RESET);
        emitStatError("protocol_error");
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }
    if (hs.transport) {
        mivaraStatErrWrite(std::string(COL_RED) +
                           "Connection lost during authorization" + COL_RESET);
        emitStatError("auth_failed");
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }
    if (hs.legacy) {
        /* Only a genuinely different protocol version lands here; a
         * same-version refusal keeps its own status and is handled below. */
        if (hs.peer_version > TVHS_VERSION) {
            mivaraStatErrWrite(
                std::string(COL_RED) +
                "Handshake refused – the receiver speaks a newer protocol (v" +
                std::to_string(hs.peer_version) +
                "); please update this sender" + COL_RESET);
            emitStatError("version_mismatch");
        } else {
            std::string msg =
                std::string(COL_RED) +
                "Handshake refused – the peer speaks an older protocol";
            if (hs.peer_version > 0)
                msg += " (v" + std::to_string(hs.peer_version) + ")";
            msg += "; please update both Mivara ends";
            msg += COL_RESET;
            mivaraStatErrWrite(msg);
            emitStatError("version_mismatch");
        }
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }
    if (hs.status != HS_OK) {
        mivaraStatErrWrite(std::string(COL_RED) + "Handshake rejected: " +
                           hsStatusMsg(hs.status) + COL_RESET);
        emitStatError(hsStatusToken(hs.status));
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }
    if (!hs.have_token) {
        /* A v3 grant always carries the token; without it the sidecar
         * services could not be reached, so treat it as a broken peer. */
        emitStatError("auth_config");
#ifdef _WIN32
        vddShutdown();
#endif
        cleanupSockets(); return 1;
    }
    std::memcpy(g_session_token, hs.token, sizeof(g_session_token));
    {
        static const uint8_t zero[16] = {};
        g_peer_dev_id = (std::memcmp(hs.device_id, zero, sizeof(zero)) != 0)
                            ? mivaraHexEncode(hs.device_id, 16)
                            : std::string();
    }
#ifdef _WIN32
    /* The VDD was placed before the handshake; attach the id learned here so
     * teardown saves under it (and keeps a record first matched by address). */
    if (DISPLAY_MODE == MODE_TRUE_EXTEND)
        vddPeerResolved(g_peer_dev_id);
#endif
    emitAuthStat("granted");

    RECV_WIDTH  = hs.recv_w;
    RECV_HEIGHT = hs.recv_h;

    /* Sidecar services belong to the session that was just authorized: dial
     * them only now, and only with its token. 17083 backs the 'p' port
     * inspector. */
    mivaraStatWrite(std::string(COL_MAGENTA) + "Port inspector: " +
                    sel.ip_address + ":" + std::to_string(PORTS_SERVICE_PORT) +
                    " ..." + COL_RESET);
    g_ports_sock = ports_remote_connect(sel.ip_address.c_str(), g_session_token);
    if (PORTS_SOCK_VALID(g_ports_sock)) {
        mivaraStatWrite(std::string(COL_GREEN) +
                        "Port inspector active  (press 'p' during stream)" +
                        COL_RESET);
    } else {
        mivaraStatWrite(std::string(COL_YELLOW) +
                        "Port inspector unavailable" + COL_RESET);
    }

    mivaraStatWrite(
        std::string(COL_GREEN) +
        "Extended desktop active:\n"
        "  Sender:   " + std::to_string(SCREEN_WIDTH) + "x" +
        std::to_string(SCREEN_HEIGHT) + "\n"
        "  Receiver: " + std::to_string(RECV_WIDTH) + "x" +
        std::to_string(RECV_HEIGHT) + "\n"
        "  Layout:   " + modeLabel + "\n"
        "  Total:    " + std::to_string(SCREEN_WIDTH) + "x" +
        std::to_string(SCREEN_HEIGHT) +
        (DISPLAY_MODE == MODE_TRUE_EXTEND
             ? " (real desktop space – move windows & mouse across)"
             : " (mirror)") +
        COL_RESET);

    /* ── Encoder for coded streams (raw passes through untouched) ── */
    Encoder encoder;
    EncoderConfig enc_cfg;
    if (isCodedCodec()) {
        enc_cfg.codec       = g_codec;
        codedDims(SCREEN_WIDTH, SCREEN_HEIGHT, enc_cfg.width, enc_cfg.height);
        enc_cfg.src_width   = SCREEN_WIDTH;
        enc_cfg.src_height  = SCREEN_HEIGHT;
        enc_cfg.fps         = TARGET_FPS;
        enc_cfg.bitrate_kbps = g_bitrate_kbps;
        enc_cfg.quality     = g_quality;
        enc_cfg.want_hw     = g_want_hw;
        enc_cfg.gop_frames  = 0;
        enc_cfg.chroma_444  = g_chroma_444;

        std::string enc_err = encoder.open(enc_cfg);
        if (!enc_err.empty()) {
            mivaraStatErrWrite(std::string(COL_RED) +
                               "Encoder open failed: " + enc_err + COL_RESET);
            emitStatError("encoder_open_failed");
            if (PORTS_SOCK_VALID(g_ports_sock)) ports_remote_disconnect(g_ports_sock);
#ifdef _WIN32
            vddShutdown();
#endif
            cleanupSockets(); return 1;
        }
        g_enc_impl = encoder.implName();
        g_enc_hw   = encoder.isHw();
        mivaraStatWrite(std::string(COL_GREEN) + "Using encoder: " +
                        g_enc_impl + (g_enc_hw ? " (hw)" : " (sw)") +
                        " quality=" + std::to_string(g_quality) +
                        " gop=" + std::to_string(encoder.gopFrames()) +
                        COL_RESET);
    } else {
        mivaraStatWrite(std::string(COL_GREEN) + "Using raw transport" +
                        COL_RESET);
    }

    /* From here on the socket is non-blocking: the streaming loop only sends,
     * and exact byte counts are what make a stalled-link retry safe. */
    if (!conn.setNonBlocking()) {
        mivaraStatErrWrite(std::string(COL_RED) +
                           "Cannot switch the stream socket to non-blocking" +
                           COL_RESET);
        emitStatError("socket_nonblocking_failed");
        cleanupSockets();
        return 1;
    }

    mivaraStatWrite(std::string(COL_GREEN) +
                    "Streaming – Ctrl+C to stop" + COL_RESET);
    emitStatStart();
    /* The stdin reader already runs (started before the handshake). */
    /* Clipboard sync is admitted by the receiver only from this session's
     * address, so it starts only after the handshake above succeeded. */
    ClipClient clip;
    clip.start(sel.ip_address, (uint16_t)CLIPBOARD_PORT, g_running,
               g_clip_enabled);
    if (g_clip_enabled.load())
        mivaraStatWrite("Clipboard sync: TCP " +
                        std::to_string(CLIPBOARD_PORT) + COL_RESET);

    /* ── Streaming loop ── */
    auto       frame_dur   = std::chrono::microseconds(1000000 / TARGET_FPS);
    auto       last_stats  = std::chrono::steady_clock::now();
    auto       sess_start  = last_stats;
    int        frames_sent = 0;
    size_t     total_bytes = 0;
    size_t     stat_bytes  = 0;   /* payload since the last stats interval */
    int        stat_frames = 0;
    int        fbehind     = 0;
    int        capture_misses = 0;   /* consecutive empty captures */
    std::chrono::steady_clock::time_point capture_fail_since{};
    std::vector<uint8_t> au;
    CapturedFrame captured;
    unsigned long loop_ticks = 0;   /* geometry poll: every 32 iterations */

    /* Periodic stats are emitted from the idle path too: with duplication an
     * unchanged desktop sends no frames, and the GUI must not show counters
     * frozen from the moment the desktop went quiet. */
    auto emitPeriodicStats = [&]() {
        auto now  = std::chrono::steady_clock::now();
        const double interval_s =
            std::chrono::duration<double>(now - last_stats).count();
        if (interval_s < STATS_INTERVAL_SEC) return;
        const double secs = interval_s > 0 ? interval_s : 1.0;
        /* Console summary uses the interval counters, not session totals. */
        showStats(stat_frames, secs, stat_bytes);
        const double ifps = (double)stat_frames / secs;
        /* kbps is kbit/s, matching the SETP applied line and the GUI. */
        const long ikbps =
            (long)((double)stat_bytes * 8.0 / secs / 1000.0 + 0.5);
        long tsec = (long)std::chrono::duration_cast<std::chrono::seconds>(
                        now - sess_start).count();
        emitStatLine(tsec, frames_sent, ifps, ikbps);
        last_stats  = now;
        stat_bytes  = 0;
        stat_frames = 0;
    };

#ifdef _WIN32
    /* Low-latency capture. A desktop-duplication failure (output not
     * duplicable, unsupported format, another duplicator) leaves the proven
     * GDI path in place; MIVARA_CAPTURE=gdi forces GDI for A/B tests. */
    bool use_dda = false;
    /* Keep trying after a failure: the VDD may appear late and a transient
     * ACCESS_LOST must not cost the session. Backoff caps at 60 s. */
    bool dda_ever = true;
    {
        std::string why;
        if (startDdaCapture(why)) {
            use_dda = true;
            mivaraStatWrite(std::string(COL_GREEN) +
                            "[capture] DXGI Desktop Duplication " +
                            std::to_string(ddaWidth()) + "x" +
                            std::to_string(ddaHeight()) + " active" +
                            COL_RESET);
        } else {
            /* MIVARA_CAPTURE=gdi must not be retried; a real failure is. */
            dda_ever = captureDdaAllowed();
            mivaraStatWrite(std::string(COL_YELLOW) +
                            "[capture] Desktop Duplication unavailable (" + why +
                            ") – GDI capture" + COL_RESET);
        }
    }
    /* Frame pacing: a frame may be sent once per frame_dur. The ddaWait()
     * call itself is the wait, so no sleep granularity is involved. */
    auto next_tick = std::chrono::steady_clock::now();
    auto last_tx   = next_tick;
    /* Retry schedule after an ACCESS_LOST fallback (UAC secure desktop, mode
     * change, driver reset). A transient loss must not cost the session. */
    auto next_dda_retry = std::chrono::steady_clock::time_point{};
    auto dda_retry_delay = std::chrono::seconds(2);
#endif

    while (g_running) {
        ++loop_ticks;
        auto t0 = std::chrono::steady_clock::now();

        /* ── Runtime reconfigure (SETP from the GUI) ── */
        {
            std::string setp;
            if (takePendingSetp(setp)) {
                SetpPatch p;
                if (!parseSetpLine(setp, p)) {
                    emitStatError(p.err.c_str());
                } else {
                    const bool codec_changed = p.has_codec && p.codec != g_codec;
                    /* Receiver-side impact: codec / scale (geometry) / chroma
                     * (profile) require a decoder reset; fps/bitrate/quality/
                     * hw are sender-local. */
                    const bool need_notify =
                        codec_changed || p.has_scale || p.has_chroma;
                    const bool need_rebuild =
                        codec_changed ||
                        (p.has_hw && p.hw != g_want_hw) ||
                        (p.has_bitrate && p.bitrate != g_bitrate_kbps) ||
                        (p.has_quality && p.quality != g_quality) ||
                        (p.has_scale && p.scale != g_scale_pct) ||
                        (p.has_chroma && p.chroma444 != g_chroma_444) ||
                        (isCodedCodec() && p.has_fps && p.fps != TARGET_FPS);

                    if (p.has_codec)  g_codec = p.codec;
                    if (p.has_hw)     g_want_hw = p.hw;
                    if (p.has_bitrate) g_bitrate_kbps = p.bitrate;
                    if (p.has_quality) g_quality = p.quality;
                    if (p.has_scale)  g_scale_pct = p.scale;
                    if (p.has_chroma) g_chroma_444 = p.chroma444;
                    if (p.has_fps) {
                        TARGET_FPS = p.fps;
                        frame_dur = std::chrono::microseconds(1000000 / TARGET_FPS);
                    }

                    /* Mirror the VDD-resize pattern: rebuild first so the
                     * next AU is an IDR of the new config, then notify. */
                    if (isCodedCodec() && need_rebuild) {
                        enc_cfg.codec = g_codec;
                        codedDims(SCREEN_WIDTH, SCREEN_HEIGHT,
                                  enc_cfg.width, enc_cfg.height);
                        enc_cfg.src_width   = SCREEN_WIDTH;
                        enc_cfg.src_height  = SCREEN_HEIGHT;
                        enc_cfg.fps         = TARGET_FPS;
                        enc_cfg.bitrate_kbps = g_bitrate_kbps;
                        enc_cfg.quality     = g_quality;
                        enc_cfg.want_hw     = g_want_hw;
                        enc_cfg.gop_frames  = 0;
                        enc_cfg.chroma_444  = g_chroma_444;
                        std::string enc_err = encoder.open(enc_cfg);
                        if (!enc_err.empty()) {
                            mivaraStatErrWrite(std::string(COL_RED) +
                                               "Encoder rebuild failed: " +
                                               enc_err + COL_RESET);
                            emitStatError("encoder_rebuild_failed");
                            break;
                        }
                        g_enc_impl = encoder.implName();
                        g_enc_hw   = encoder.isHw();
                        encoder.forceKeyframe();
                    } else if (codec_changed && !isCodedCodec()) {
                        encoder.close();   /* left coded mode behind */
                    }

                    /* Tell the receiver BEFORE the next bitstream bytes so it
                     * re-inits its decoder in time. */
                    if (need_notify) {
                        HsRequestV2 rs = makeHsRequest(SCREEN_WIDTH, SCREEN_HEIGHT);
                        uint32_t marker = htonl(CTRL_MARKER);
                        uint32_t ctype  = htonl(CTRL_RECONFIG);
                        if (!conn.sendAll(&marker, 4) ||
                            !conn.sendAll(&ctype, 4) ||
                            !conn.sendAll(&rs, sizeof(rs))) {
                            mivaraStatErrWrite(std::string(COL_RED) +
                                               "Reconfig notify failed" +
                                               COL_RESET);
                            emitStatError("reconfig_notify_failed");
                            break;
                        }
                    }
                    std::string msg =
                        std::string(COL_GREEN) + "Reconfigured: codec=" +
                        codecToString(g_codec) +
                        " quality=" + std::to_string(g_quality) +
                        " bitrate=" + std::to_string(g_bitrate_kbps) +
                        " fps=" + std::to_string(TARGET_FPS) +
                        " scale=" + std::to_string(g_scale_pct) +
                        " chroma=" + (g_chroma_444 ? "444" : "420") +
                        COL_RESET;
                    mivaraStatWrite(msg);
                    double elapsed = std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - sess_start).count();
                    long kbps_now = elapsed > 0
                                        ? (long)(total_bytes * 8.0 / elapsed / 1000.0)
                                        : 0;
                    emitStatLine((long)elapsed, frames_sent,
                                 elapsed > 0 ? frames_sent / elapsed : 0.0,
                                 kbps_now, "applied");
#ifdef _WIN32
                    /* FPS may have changed: re-base the rate deadline. */
                    next_tick = std::chrono::steady_clock::now();
#endif
                    continue;   /* skip this frame */
                }
            }
        }

#ifdef _WIN32
        /* Live resolution change: if the user resized the virtual display
         * in Windows display settings mid-stream, follow it. Tell the
         * receiver via CTRL_MARKER + CTRL_RESIZE + a fresh HsRequestV2.
         * Poll on loop ticks, not sent frames: with duplication an idle
         * desktop sends nothing, so a frame counter would never advance. */
        if (DISPLAY_MODE == MODE_TRUE_EXTEND && (loop_ticks & 31) == 0) {
            int nx = 0, ny = 0, nw = 0, nh = 0;
            if (!vddFindMonitorRect(g_cap_device, nx, ny, nw, nh)) {
                mivaraStatErrWrite(std::string(COL_RED) +
                                   "Virtual display is gone – ending session" +
                                   COL_RESET);
                emitStatError("vdd_lost");
                break;
            }
            if (nw != SCREEN_WIDTH || nh != SCREEN_HEIGHT ||
                nx != g_cap_origin.x || ny != g_cap_origin.y)
            {
                SCREEN_WIDTH   = nw;
                SCREEN_HEIGHT  = nh;
                g_cap_origin.x = nx;
                g_cap_origin.y = ny;

                /* Rebuild the encoder at the new size first so the AU that
                 * follows the control packet is an IDR of the new geometry. */
                if (isCodedCodec()) {
                    codedDims(SCREEN_WIDTH, SCREEN_HEIGHT,
                              enc_cfg.width, enc_cfg.height);
                    enc_cfg.src_width  = SCREEN_WIDTH;
                    enc_cfg.src_height = SCREEN_HEIGHT;
                    std::string enc_err = encoder.open(enc_cfg);
                    if (!enc_err.empty()) {
                        mivaraStatErrWrite(std::string(COL_RED) +
                                           "Encoder rebuild failed: " +
                                           enc_err + COL_RESET);
                        emitStatError("encoder_rebuild_failed");
                        break;
                    }
                    g_enc_impl = encoder.implName();
                    g_enc_hw   = encoder.isHw();
                    encoder.forceKeyframe();
                }

                HsRequestV2 rs = makeHsRequest(SCREEN_WIDTH, SCREEN_HEIGHT);
                uint32_t marker = htonl(CTRL_MARKER);
                uint32_t ctype  = htonl(CTRL_RESIZE);
                if (!conn.sendAll(&marker, 4) ||
                    !conn.sendAll(&ctype, 4) ||
                    !conn.sendAll(&rs, sizeof(rs))) {
                    mivaraStatErrWrite(std::string(COL_RED) +
                                       "Resize notify failed" + COL_RESET);
                    emitStatError("resize_notify_failed");
                    break;
                }
                mivaraStatWrite(std::string(COL_GREEN) +
                                "Resolution changed → " +
                                std::to_string(SCREEN_WIDTH) + "x" +
                                std::to_string(SCREEN_HEIGHT) + COL_RESET);
                if (dda_ever) {
                    /* The duplicated output changed mode; re-open it for the
                     * new size instead of dropping to GDI for the session.
                     * A failed attempt is retried by the backoff below. */
                    ddaClose();
                    std::string why;
                    if (startDdaCapture(why)) {
                        use_dda = true;
                        next_tick = std::chrono::steady_clock::now();
                        next_dda_retry = std::chrono::steady_clock::time_point{};
                    } else {
                        use_dda = false;
                        next_dda_retry = std::chrono::steady_clock::now() +
                                         std::chrono::seconds(5);
                        mivaraStatWrite(std::string(COL_YELLOW) +
                                        "[capture] Desktop Duplication reopen "
                                        "failed (" + why + ") – GDI capture" +
                                        COL_RESET);
                    }
                }
                continue;   /* skip this partial frame */
            }
        }
#endif

#ifdef _WIN32
        /* After ACCESS_LOST or a failed resize reopen, retry duplication with
         * a backoff; a transient UAC / mode switch must not leave the whole
         * session on the slow GDI path. */
        if (!use_dda && dda_ever &&
            std::chrono::steady_clock::now() >= next_dda_retry) {
            std::string why;
            if (startDdaCapture(why)) {
                use_dda = true;
                next_tick = std::chrono::steady_clock::now();
                next_dda_retry = std::chrono::steady_clock::time_point{};
                dda_retry_delay = std::chrono::seconds(2);
                mivaraStatWrite(std::string(COL_GREEN) +
                                "[capture] Desktop Duplication reopened " +
                                std::to_string(ddaWidth()) + "x" +
                                std::to_string(ddaHeight()) + COL_RESET);
            } else {
                next_dda_retry = std::chrono::steady_clock::now() +
                                 dda_retry_delay;
                dda_retry_delay = std::min(dda_retry_delay * 2,
                                           std::chrono::seconds(60));
            }
        }
#endif

        captured.pixels = nullptr;
        captured.bgr24 = false;
        captured.bgra  = false;
        bool have_frame = false;
#ifdef _WIN32
        if (use_dda) {
            /* Wait for new desktop content or a cursor move, but never send
             * faster than frame_dur: intermediate frames are overwritten in
             * the module buffer and only the newest one is encoded. */
            for (;;) {
                const auto now = std::chrono::steady_clock::now();
                if (have_frame && now >= next_tick) break;
                int wait_ms = 0;
                if (now < next_tick) {
                    wait_ms = (int)std::chrono::duration_cast<
                                  std::chrono::milliseconds>(next_tick - now)
                                  .count();
                }
                const int r = ddaWait(wait_ms);
                if (r < 0) {
                    /* A frame drained earlier in this tick is unusable:
                     * ddaClose() invalidates the module buffer. */
                    have_frame = false;
                    ddaClose();
                    use_dda = false;
                    next_dda_retry = now + std::chrono::seconds(2);
                    dda_retry_delay = std::chrono::seconds(2);
                    mivaraStatWrite(std::string(COL_YELLOW) +
                                    "[capture] Desktop Duplication lost – "
                                    "GDI capture" + COL_RESET);
                    break;
                }
                if (r == 0) break;      /* timeout: nothing changed */
                have_frame = true;
            }
            if (have_frame && ddaPixels()) {
                if (isCodedCodec() && encoder.outputsNV12()) {
                    /* Hardware encoders take NV12, and swscale's BGRA->NV12
                     * kernel is byte-identical to its BGR24 kernel, so the
                     * duplicated surface can skip the ~1.8 ms/frame pack.
                     * A YUV420P software encoder must still get BGR24: its
                     * BGRA kernel differs by up to 29 levels. */
                    captured.pixels = ddaPixels();
                    captured.stride = ddaStride();
                    captured.bgra   = true;
                } else {
                    captureBgrFromBgra(captured, ddaPixels(), ddaStride());
                }
            } else if (have_frame) {
                /* Defensive: a frame without pixels is never encodable. */
                have_frame = false;
                ddaClose();
                use_dda = false;
                next_dda_retry = std::chrono::steady_clock::now() +
                                 std::chrono::seconds(2);
                dda_retry_delay = std::chrono::seconds(2);
                mivaraStatWrite(std::string(COL_YELLOW) +
                                "[capture] Desktop Duplication returned no "
                                "pixels – GDI capture" + COL_RESET);
            } else if (use_dda) {
                /* Static desktop and a still cursor: nothing to encode. A
                 * tiny control packet keeps the receiver's 30 s read timeout
                 * from expiring (the receiver ignores it). 500 ms rather than
                 * seconds: the receiver pumps its SDL events only between
                 * reads, so a longer gap makes ESC/close feel stuck. */
                const auto now = std::chrono::steady_clock::now();
                if (now - last_tx >= std::chrono::milliseconds(500)) {
                    uint32_t marker = htonl(CTRL_MARKER);
                    uint32_t ctype  = htonl(CTRL_FORCE_IDR);
                    if (!conn.sendAll(&marker, 4) ||
                        !conn.sendAll(&ctype, 4)) {
                        emitStatError("send_failed");
                        break;
                    }
                    last_tx = now;
                }
                emitPeriodicStats();
                next_tick += frame_dur;
                if (next_tick < now) next_tick = now;
                continue;
            }
        }
#endif
        if (!have_frame && !captureScreen(captured)) {
            /* A display-mode switch, a UAC / secure-desktop transition or a
             * driver hiccup can make a capture fail for a moment. Retry for
             * up to ~3 s of wall-clock time, not a frame count: a slow capture
             * otherwise stretches the failure budget far past the receiver's
             * read timeout. */
            const auto now = std::chrono::steady_clock::now();
            if (!capture_fail_since.time_since_epoch().count())
                capture_fail_since = now;
            if (g_running &&
                now - capture_fail_since < std::chrono::seconds(3)) {
                if (capture_misses++ == 0)
                    mivaraStatErrWrite(std::string(COL_YELLOW) +
                                       "Capture failed – retrying" + COL_RESET);
                std::this_thread::sleep_for(frame_dur);
                continue;
            }
            emitStatError("capture_failed_or_display_changed");
            break;
        }
        capture_misses = 0;
        capture_fail_since = std::chrono::steady_clock::time_point{};

        bool sent_any = false;
        if (isCodedCodec()) {
            /* Coded: one access unit per frame, framed like any DATA packet */
            std::string enc_err = captured.bgra
                ? encoder.encodeBGRA(captured.pixels, captured.stride, au)
                : captured.bgr24
                    ? encoder.encodeBGR24(captured.pixels, captured.stride, au)
                    : encoder.encode(captured.pixels, au);
            if (!enc_err.empty()) {
                mivaraStatErrWrite(std::string(COL_RED) +
                                   "Encode failed: " + enc_err + COL_RESET);
                emitStatError("encode_failed");
                break;
            }
            if (!au.empty()) {           /* empty = no packet this frame */
                uint32_t net_sz = htonl((uint32_t)au.size());
                if (!conn.sendAll(&net_sz, 4) ||
                    !conn.sendAll(au.data(), au.size())) {
                    mivaraStatErrWrite(std::string(COL_RED) +
                                       "Frame send failed" + COL_RESET);
                    emitStatError("send_failed");
                    break;
                }
                frames_sent++;
                total_bytes += 4 + au.size();
                stat_bytes  += 4 + au.size();
                stat_frames++;
                sent_any = true;
            }
        } else {
            /* RAW transport: packed RGB24, one full frame per packet. */
            const uint8_t *send_ptr  = captureFrameRGB(captured);
            uint32_t       send_size = (uint32_t)SCREEN_WIDTH * SCREEN_HEIGHT *
                                       BYTES_PER_PIXEL;

            uint32_t net_sz = htonl(send_size);
            if (!conn.sendAll(&net_sz, 4) ||
                !conn.sendAll(send_ptr, send_size)) {
                mivaraStatErrWrite(std::string(COL_RED) +
                                   "Frame send failed" + COL_RESET);
                emitStatError("send_failed");
                break;
            }

            frames_sent++;
            total_bytes += 4 + send_size;
            stat_bytes  += 4 + send_size;
            stat_frames++;
            sent_any = true;
        }

#ifdef _WIN32
        if (use_dda && sent_any) last_tx = std::chrono::steady_clock::now();
#else
        (void)sent_any;
#endif

        emitPeriodicStats();

        /* Adaptive timing */
        auto elapsed = std::chrono::steady_clock::now() - t0;
#ifdef _WIN32
        if (use_dda) {
            /* ddaWait() is the wait; only advance the rate deadline. When the
             * frame took longer than frame_dur, do not try to catch up. */
            next_tick += frame_dur;
            const auto done = std::chrono::steady_clock::now();
            if (next_tick < done) next_tick = done;
        } else
#endif
        if (elapsed > frame_dur) {
            if (++fbehind > MAX_FRAME_SKIP) { fbehind = 0; continue; }
        } else {
            fbehind = 0;
            std::this_thread::sleep_for(frame_dur - elapsed);
        }
    }

#ifdef _WIN32
    ddaClose();
#endif

    /* Final stats */
    auto total_s = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - sess_start).count();
    float total_mb = (float)total_bytes / (1024.0f * 1024.0f);

    {
        std::ostringstream os;
        os << COL_CYAN << COL_BOLD
           << "\n========================================\n"
              "  SESSION STATISTICS\n"
              "========================================\n" << COL_RESET
           << "  Mode       : " << modeLabel << "\n"
           << "  Source res : " << SCREEN_WIDTH  << "x" << SCREEN_HEIGHT << "\n"
           << "  Recv res   : " << RECV_WIDTH    << "x" << RECV_HEIGHT   << "\n"
           << "  Frames     : " << frames_sent << "\n"
           << "  Duration   : " << total_s << " s\n";
        if (total_s > 0)
            os << "  Avg FPS    : " << frames_sent / total_s << "\n"
               << "  Data       : " << std::fixed << std::setprecision(2)
                                    << total_mb << " MB\n"
               << "  Avg BW     : " << total_mb / (float)total_s
                                    << " MB/s\n";
        os << COL_CYAN << "========================================\n"
           << COL_RESET;
        mivaraStatWrite(os.str());
    }

    emitStatStop((long)total_s, frames_sent);

    /* Release the stream socket BEFORE the virtual-display teardown: the
     * receiver leaves the session the moment it sees EOF, while vddShutdown()
     * (detach + device disable) can take seconds in extend mode. Otherwise
     * the peer kept showing the last frame for the whole teardown. */
    conn.close();
    clip.stop();                 /* before cleanupSockets() tears down Winsock */

    if (PORTS_SOCK_VALID(g_ports_sock)) ports_remote_disconnect(g_ports_sock);
#ifdef _WIN32
    vddShutdown();   /* detach the virtual display if we attached it */
#endif
    cleanupSockets();
    return 0;
}
