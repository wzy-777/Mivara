/**
 * CLIPBOARD.H – clipboard sync over a dedicated TCP channel (17088).
 *
 * The channel rides on an active sender session: the sender connects to the
 * receiver right after the 17081 video handshake (mirror/extend) or while the
 * 17084 stitch controller runs, and the receiver only admits the peer address
 * that currently owns a live video/stitch session. That makes the clipboard
 * inherit the session's authorization, so it never asks for a second password
 * or a second manual approval. The connection is bidirectional: each side
 * watches its own clipboard and pushes changes as framed messages; a message
 * written locally is remembered so the next poll does not echo it back.
 *
 * Supported payloads (all plaintext on the wire, never persisted by Mivara):
 *   - text            UTF-8
 *   - images          Windows CF_DIB (a DIB without the 14-byte BMP file
 *                     header) or PNG; the peer writes CF_DIB / the registered
 *                     "PNG" format. POSIX uses image/bmp or image/png.
 *   - files           a list of regular files. This is an EAGER copy: the
 *                     sender reads the files and the receiver writes them into
 *                     its private temp folder, then puts those local paths on
 *                     its clipboard (CF_HDROP / text/uri-list) so a normal
 *                     paste works. Directories are skipped, and the list is
 *                     capped (see CLIPBOARD_MAX_*).
 *
 * The transport is a non-blocking event loop with bounded outbound buffering,
 * so a large file copy in both directions cannot deadlock on blocking sends.
 *
 * The switch is opt-in at the process level (`--clipboard 1`, the GUI's
 * 剪切板同步 switch) and can be flipped live over stdin (`CLIP|enabled=0|1` on
 * the sender, `RX|reload` on the receiver).
 */
#ifndef MIVARA_CLIPBOARD_H
#define MIVARA_CLIPBOARD_H

#include <atomic>
#include <cstdint>
#include <string>

/* Overridable only for local loopback diagnostics; production is 17088. */
#ifndef CLIPBOARD_PORT
#define CLIPBOARD_PORT 17088u
#endif
#define CLIPBOARD_MAGIC   0x4D564331u   /* 'MVC1' */
#define CLIPBOARD_VERSION 1u

/* Limits. A value above a cap is skipped (never truncated). The file list is
 * also capped in count and total size because it is copied eagerly. */
#define CLIPBOARD_MAX_TEXT_BYTES       (1024u * 1024u)
#define CLIPBOARD_MAX_IMAGE_BYTES      (32u * 1024u * 1024u)
#define CLIPBOARD_MAX_FILES            64u
#define CLIPBOARD_MAX_FILE_BYTES       (256ull * 1024ull * 1024ull)
#define CLIPBOARD_MAX_TOTAL_FILE_BYTES (256ull * 1024ull * 1024ull)
#define CLIPBOARD_FILE_CHUNK_BYTES     (64u * 1024u)

/* Wire status (ClipReply.status). */
enum ClipStatus : uint32_t {
    CLIP_OK          = 0,
    CLIP_ERR_VERSION = 1,
    CLIP_ERR_DENIED  = 2,   /* no live session from this source */
    CLIP_ERR_BUSY    = 3,   /* reserved; the service serves one client */
    CLIP_ERR_DISABLED = 4   /* the receiver's 剪切板同步 switch is off */
};

/* ── receiver service (runs inside bin/receiver) ─────────────────────────── */
struct ClipTargetAuth {
    /* True only while `ip` owns the active 17081 or 17084 session. The service
     * refuses every other source address, so the channel needs no password. */
    bool (*peer_allowed)(const char *ip, void *ctx) = nullptr;
    /* Mirrors config.ini `clipboard_sync`; read on every accept and every
     * tick, so RX|reload enables/disables the channel without a restart. */
    std::atomic<int> enabled{0};
    void *ctx = nullptr;
};

struct ClipStartupStatus {
    int state = 0;               /* 0 starting, 1 listening, -1 failed */
    int stage = 0;               /* 0 none, 1 socket, 2 winsock, 3 bind, 4 listen */
    int error_code = 0;
    uint16_t port = CLIPBOARD_PORT;
};

ClipStartupStatus clipServiceStatus();
void clipServiceRun(std::atomic<bool> &running, const ClipTargetAuth *auth);

/* ── app/sender client (runs inside bin/sender) ──────────────────────────── */
/**
 * One background thread that keeps a clipboard link to `ip:port` alive while
 * the external `running` flag is set. Connect failures are retried with a
 * capped backoff, so it can be started before a stitch session is authorized
 * or across a controller reconnect. `enabled` is polled every tick; turning it
 * off closes the link, turning it on reconnects.
 *
 * The destructor (or an explicit stop()) joins the thread. Call stop() before
 * the process tears down Winsock / calls cleanupSockets().
 */
class ClipClient
{
public:
    ClipClient() = default;
    ~ClipClient();
    ClipClient(const ClipClient &) = delete;
    ClipClient &operator=(const ClipClient &) = delete;

    void start(const std::string &ip, uint16_t port,
               const std::atomic<bool> &running,
               const std::atomic<int> &enabled);
    void stop();

    /* Opaque implementation state. Public only so the implementation's free
     * thread function can name it; no member of it is part of the API. */
    struct Impl;

private:
    Impl *impl_ = nullptr;
};

#endif /* MIVARA_CLIPBOARD_H */
