/**
 * DROP.H – 拼接 (stitch) file-drop companion channel on TCP 17085.
 *
 * This is the v1 "copy into the folder under the release point" feature. It
 * is deliberately separate from the 16-byte KVM event stream on 17084:
 *
 *   17084  keyboard/mouse only, plus a one-shot capability bit and a 32-byte
 *         per-session token sent as fixed KvmEvent frames after KvmReply.
 *   17085  file transfer only. The controller connects with the token after
 *         the user releases a dragged selection; the target validates the
 *         token against the active stitch session, receives into a private
 *         staging directory, verifies SHA-256, and copies the top-level
 *         items into the Explorer/Desktop folder under the release point.
 *
 * Copy-only by design: no move, no delete, no overwrite. The source is opened
 * read-only and is never modified. A failed transfer never deletes or changes
 * the source. Per-top-level-item commit is not atomic: a partial commit
 * reports the per-item counts and may leave a failed item's partial data in
 * the destination (the status is then an error, not "done").
 *
 * Windows and Linux/X11 are supported. A Windows target resolves the release
 * point through the shell's OLE drop target; a Linux/X11 target offers the
 * staged items to the XDND-aware window under the release point and falls back
 * to a default receive directory when there is none. Both directions are
 * supported on Windows and Linux/X11: a reverse transfer is sent to the
 * controller's own listener (DROP_REVERSE_PORT) and resolved from that
 * controller's cursor. Other POSIX builds compile the listener, but stitch
 * itself is unsupported there, so no session token is installed and every
 * connection is refused.
 */
#ifndef MIVARA_DROP_H
#define MIVARA_DROP_H

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#ifndef DROP_PORT
#  define DROP_PORT            17085u
#endif
/* Reverse-direction (target → controller) listener. It must NOT share 17085:
 * a receiver.exe running on the same machine (the usual "always receiving"
 * setup) already owns 17085, so the controller's own listener could never bind
 * and every reverse transfer was refused with DROP_ERR_AUTH. The controller
 * advertises this port in KvmHello.reserved[1] bits 16..31. */
#ifndef DROP_REVERSE_PORT
#  define DROP_REVERSE_PORT    17087u
#endif
#define DROP_MAGIC             0x4D564431u   /* 'MVD1' */
#define DROP_VERSION           1u
#define DROP_TOKEN_BYTES       32
#define KVM_FEATURE_FILE_DROP  2u            /* KvmHello.reserved[1] bit */

/* v1 limits. The receiver enforces the same numbers; the sender checks them
 * before opening the socket so the user gets an immediate reason. */
#define DROP_MAX_ITEMS         1000u
#define DROP_MAX_TOTAL_BYTES   (2ull * 1024ull * 1024ull * 1024ull)
#define DROP_MAX_FILE_BYTES    (2ull * 1024ull * 1024ull * 1024ull)
#define DROP_MAX_PATH_BYTES    1024u
#define DROP_MAX_DEPTH         64u

/* Source-side real drag image captured from the OLE data object
 * ("DragImageBits"). The marshaled HGLOBAL is:
 *   u32 width, u32 height, i32 offset_x, i32 offset_y,
 *   <HBITMAP handle: 4 or 8 process-local bytes>, then width*height
 *   premultiplied BGRA pixels as the LAST w*h*4 bytes. Those rows keep the
 *   DIB's BOTTOM-UP order; stitchcap swaps whole rows to top-down before
 *   sending, and DropDragImage.px is top-down.
 * The HBITMAP handle is invalid after OLE marshals it, but the packed pixels
 * survive; the helper reconstructs the image from the tail and sends it over
 * the pipe. The controller downsizes anything above this cap. */
#define DROP_DRAG_IMAGE_MAX_PIXELS 36864u
struct DropDragImage {
    int w = 0, h = 0;
    int ox = 0, oy = 0;          /* cursor hotspot within the image */
    std::vector<uint8_t> px;     /* premultiplied BGRA, top-down */
    bool valid() const
    {
        return w > 0 && h > 0 && w <= 2048 && h <= 2048 &&
               (uint64_t)w * (uint64_t)h <= DROP_DRAG_IMAGE_MAX_PIXELS &&
               px.size() == (size_t)w * (size_t)h * 4;
    }
};

/* DropHello.flags bit 0: the transfer is a REVERSE drag copy (target →
 * controller). The receiving controller resolves the destination from its own
 * current cursor position (its desktop edge), ignoring hello.x/y. */
#define DROP_FLAG_REVERSE      1u

enum DropStatus : uint32_t {
    DROP_OK             = 0,
    DROP_ERR_VERSION    = 1,
    DROP_ERR_AUTH       = 2,
    DROP_ERR_BUSY       = 3,
    DROP_ERR_DISABLED   = 4,
    DROP_ERR_LIMIT      = 5,
    DROP_ERR_PATH       = 6,
    DROP_ERR_IO         = 7,
    DROP_ERR_CANCELLED  = 8,
    DROP_ERR_UNSUPPORTED = 9,
    DROP_ERR_NO_TARGET  = 10,
    DROP_ERR_DISK       = 11
};

/** Real 17085 listener state, same shape as KvmStartupStatus. state: 0 =
 *  starting, 1 = listening, -1 = failed, 2 = not supported. */
struct DropStartupStatus {
    int      state;
    int      stage;        /* 0 none, 1 socket, 3 bind, 4 listen */
    int      error_code;
    uint16_t port;
};
DropStartupStatus dropServiceStatus();
/** Reset the published startup result to "starting" before launching a new
 *  dropServiceRun thread, so a caller can wait for THIS attempt's bind result
 *  instead of reading the previous session's state. */
void dropServiceStatusReset();

/** Target (receiver): listen until *running clears. The token gate is
 *  installed by the 17084 session thread; without a gate every connection is
 *  refused (DROP_ERR_AUTH). `port` defaults to DROP_PORT; the stitch
 *  controller uses DROP_REVERSE_PORT for its own reverse listener so it never
 *  collides with a local receiver.exe that already owns 17085. */
void dropServiceRun(std::atomic<bool> &running,
                    uint16_t port = (uint16_t)DROP_PORT);

/** Target: install/clear the per-session token. `epoch` is the 17084 session
 *  lease epoch so an ending session cannot clear a newer one. */
bool dropGateInstall(const uint8_t token[DROP_TOKEN_BYTES], uint64_t epoch);
void dropGateClear(uint64_t epoch);
bool dropGateCheck(const uint8_t token[DROP_TOKEN_BYTES]);

/** Install the STAT sink (receiver/sender stdout). The sink is called from
 *  worker threads; implementations must serialise their own writes. */
void dropSetStatSink(void (*sink)(const char *line));

struct DropOptions {
    const char *peer_ip = nullptr;
    uint16_t    port = (uint16_t)DROP_PORT;
    int         x = 0;             /* release point, target screen pixels;
                                    * (0,0) = the remote cursor was never
                                    * moved, so Linux targets use the default
                                    * receive directory instead of XDND */
    int         y = 0;
    uint32_t    transfer_id = 0;
    uint32_t    flags = 0;         /* DROP_FLAG_REVERSE for target→controller */
    uint64_t    max_bytes = DROP_MAX_TOTAL_BYTES;
    uint32_t    max_items = DROP_MAX_ITEMS;
};

struct DropResult {
    uint32_t    status = DROP_ERR_IO;
    uint32_t    committed = 0;
    uint32_t    failed = 0;
    bool        fallback = false;  /* destination was the default recv dir */
    std::string message;
};

/** Controller: copy `paths` (absolute local files/directories, UTF-8) to the
 *  target at opt.x/opt.y. Blocks until the transfer and commit finish. */
DropResult dropSendFiles(const DropOptions &opt,
                         const std::vector<std::string> &paths,
                         const uint8_t token[DROP_TOKEN_BYTES],
                         const std::atomic<bool> &running,
                         void (*progress)(uint64_t sent, uint64_t total,
                                          void *ctx) = nullptr,
                         void *progress_ctx = nullptr);

/* ── source-side drag capture helper (controller only) ─────────────────────
 * A tiny asInvoker process hosts a 1-pixel OLE drop target on the shared
 * edge. It must run at Medium integrity, otherwise UIPI blocks Explorer's
 * (Medium) drop. The controller launches it with the shell token. It reports
 * the dragged CF_HDROP paths over a pair of one-way named pipes; it never copies anything
 * locally. */

/** Start the helper and wait (up to 3 s) for its READY + integrity level.
 *  Returns false when helper.exe is missing, cannot be launched at Medium, or
 *  does not answer; drag-to-send is then unavailable but the session works. */
bool dropHelperStart(int side, std::string &err);
void dropHelperStop();
/** True when the helper is connected and running at Medium or lower. */
bool dropHelperReady();
/** Take the most recently captured drag selection (UTF-8 paths). Clears it. */
bool dropHelperTakeFiles(std::vector<std::string> &out);
/** True while the helper still has an active OLE drag (FILES_END seen, no
 *  DragLeave yet; OLE Drop deliberately does not clear it, so the release
 *  handler can still read the paths). Lets the release handler ignore an
 *  Esc-cancelled drag. */
bool dropHelperDragLive();
/** True from the helper's DragEnter until the next left-button down (FILES_END
 *  or not). Distinguishes a file drag from an ordinary click at release. */
bool dropHelperDragSeen();
/** True after the helper announced a drag but before FILES_END/NODRAG: the
 *  path list is still being produced (slow CF_HDROP render). */
bool dropHelperDragPending();
/** Peek the captured selection without consuming it: item count, the first
 *  item's file name (UTF-8, basename) for the reverse drag ghost, and its full
 *  path for extracting the item's shell image. */
size_t dropHelperFileCount();
bool dropHelperFirstFileName(std::string &out);
bool dropHelperFirstFilePath(std::string &out);
/** Take the source Explorer drag image captured with the current gesture
 *  (premultiplied BGRA). Clears it. False when the source did not provide one
 *  or the blob was malformed/oversized. */
bool dropHelperTakeDragImage(DropDragImage &out);
/** True after the helper's OLE Drop fired for the CURRENT drag generation
 *  (DROPPED received, not yet discarded). Reverse direction: the target uses
 *  this to start the transfer to the controller. */
bool dropHelperDropped();
/** Drop a stale captured selection (called on a new local button-down). */
void dropHelperDiscard();
/** Move the helper's 1-pixel strip to another edge. */
void dropHelperSetSide(int side);
/** Target-side: let the Shell resolver/committer notice receiver shutdown
 *  between items (the shell copy call itself is not interruptible). */
void dropSetRunFlag(const std::atomic<bool> *running);

#endif /* MIVARA_DROP_H */
