/**
 * CLIPBOARD.CPP – see clipboard.h for the channel's design and security model.
 *
 * Wire layout (all u32/u64 network byte order):
 *   client → service : ClipHello  (12 B: magic 'MVC1', version, reserved)
 *   service → client : ClipReply  (12 B: magic, version, status)
 *   both ways        : ClipFrame  (8 B: type, length) + payload
 *     TEXT             UTF-8 text
 *     IMAGE_BMP        CF_DIB bytes (no 14-byte BMP file header)
 *     IMAGE_PNG        PNG bytes
 *     FILE_LIST        u32 count, then per file: u32 name_len, name, u64 size
 *     FILE_DATA        u32 index, then up to CLIPBOARD_FILE_CHUNK_BYTES
 *     FILE_END         u32 index, sha256[32]
 *     FILE_ABORT       sender → receiver: abandon the list being sent
 *     FILE_REJECT      receiver → sender: this list cannot be accepted
 *
 * The transport is a non-blocking event loop with a bounded outbound buffer
 * (file chunks) and an incremental parser, so large transfers in both
 * directions interleave instead of blocking each other.
 */
#include "clipboard.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "auth.h"
#include "statout.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
using clip_sock_t = SOCKET;
using clip_socklen_t = int;
static const clip_sock_t kClipInvalid = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <unistd.h>
using clip_sock_t = int;
using clip_socklen_t = socklen_t;
static const clip_sock_t kClipInvalid = -1;
#endif

namespace {

namespace fs = std::filesystem;

/* ── wire ──────────────────────────────────────────────────────────────── */
enum FrameType : uint32_t {
    kFrameText       = 1,
    kFrameImageBmp   = 2,
    kFrameImagePng   = 3,
    kFrameFileList   = 4,
    kFrameFileData   = 5,
    kFrameFileEnd    = 6,
    kFrameFileAbort  = 7,   /* sender → receiver */
    kFrameFileReject = 8    /* receiver → sender */
};

#pragma pack(push, 1)
struct ClipHello {
    uint32_t magic;
    uint32_t version;
    uint32_t reserved;
};
struct ClipReply {
    uint32_t magic;
    uint32_t version;
    uint32_t status;
};
struct ClipFrame {
    uint32_t type;
    uint32_t len;
};
#pragma pack(pop)
static_assert(sizeof(ClipHello) == 12, "ClipHello must be 12 bytes");
static_assert(sizeof(ClipReply) == 12, "ClipReply must be 12 bytes");
static_assert(sizeof(ClipFrame) == 8, "ClipFrame must be 8 bytes");

constexpr size_t kMaxFrameBytes = CLIPBOARD_MAX_IMAGE_BYTES;
constexpr size_t kOutFileChunkCap = 1024u * 1024u;   /* queued file bytes */

/* ── time / basic hashing ──────────────────────────────────────────────── */
int64_t nowMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
        .count();
}

void sleepMs(int ms)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void sleepWhile(const std::atomic<bool> &keep,
                const std::atomic<bool> *running, int ms)
{
    for (int waited = 0; waited < ms; waited += 50) {
        if (!keep.load() || (running && !running->load())) return;
        sleepMs(50);
    }
}

/* FNV-1a 64: change detection only, never security. */
uint64_t sigBytes(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    for (size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}
constexpr uint64_t kSigSeed = 1469598103934665603ULL;

/* ── platform clipboard model ──────────────────────────────────────────── */
enum class ClipKind : uint8_t {
    None = 0,
    Text = 1,
    ImageBmp = 2,   /* CF_DIB bytes */
    ImagePng = 3,
    Files = 4
};

struct ClipFileEntry {
    std::string path;   /* local absolute path; sender side only */
    std::string name;   /* UTF-8 basename on the wire */
    uint64_t size = 0;
    int64_t mtime = 0;
};

struct LocalClip {
    ClipKind kind = ClipKind::None;
    std::string text;
    std::string image;                /* DIB or PNG bytes */
    std::vector<ClipFileEntry> files;
};

uint64_t clipSignature(const LocalClip &c)
{
    uint64_t h = sigBytes(kSigSeed, &c.kind, 1);
    if (c.kind == ClipKind::Text)
        h = sigBytes(h, c.text.data(), c.text.size());
    else if (c.kind == ClipKind::ImageBmp || c.kind == ClipKind::ImagePng)
        h = sigBytes(h, c.image.data(), c.image.size());
    else if (c.kind == ClipKind::Files) {
        for (const ClipFileEntry &f : c.files) {
            h = sigBytes(h, f.name.data(), f.name.size());
            h = sigBytes(h, &f.size, sizeof(f.size));
            h = sigBytes(h, &f.mtime, sizeof(f.mtime));
        }
    }
    return h;
}

/* Serialize every clipboard access in this process (see the guide). */
std::mutex g_clip_mtx;

/* ── file helpers ──────────────────────────────────────────────────────── */
/* Strict UTF-8 validation (same rules as filexfer.cpp). u8path throws on
 * invalid UTF-8 in libstdc++ on Windows, and an exception escaping the
 * clipboard thread would terminate the process. */
bool validUtf8(const std::string &s)
{
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t c = (uint8_t)s[i++];
        if (c < 0x80) continue;
        unsigned need = 0;
        uint32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) { need = 1; cp = c & 0x1F; }
        else if (c >= 0xE0 && c <= 0xEF) { need = 2; cp = c & 0x0F; }
        else if (c >= 0xF0 && c <= 0xF4) { need = 3; cp = c & 0x07; }
        else return false;
        if (i + need > s.size()) return false;
        for (unsigned j = 0; j < need; ++j) {
            const uint8_t d = (uint8_t)s[i++];
            if ((d & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (d & 0x3F);
        }
        if ((need == 2 && cp < 0x800) || (need == 3 && cp < 0x10000) ||
            (cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF)
            return false;
    }
    return true;
}

bool validWireName(const std::string &name)
{
    /* 1024 bytes is the same bound the file-transfer channel uses; it keeps
     * every locally valid name representable (a Windows 255-UTF-16-unit
     * component is at most 765 UTF-8 bytes). */
    if (name.empty() || name.size() > 1024 || !validUtf8(name)) return false;
    if (name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c == '/' || c == '\\' || c == 0 || c < 0x20) return false;
    }
    return true;
}

#ifdef _WIN32
/* Fold a UTF-8 name through UTF-16 with the invariant Unicode case table so
 * BMP non-ASCII case variants collide the same way NTFS treats them. NTFS
 * folds per UTF-16 code unit, so surrogate code units (supplementary-plane
 * characters) are left untouched: LCMapStringEx on the whole string would
 * fold, e.g., Deseret pairs that NTFS keeps distinct. */
std::string foldWindowsName(const std::string &name)
{
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, name.data(),
                                         (int)name.size(), nullptr, 0);
    if (wlen <= 0) return name;
    std::wstring w((size_t)wlen, L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, name.data(), (int)name.size(), &w[0],
                            wlen) != wlen)
        return name;

    std::wstring folded;
    folded.reserve(w.size());
    size_t pos = 0;
    while (pos < w.size()) {
        const wchar_t c = w[pos];
        if (c >= 0xD800 && c <= 0xDFFF) {   /* surrogate: copy verbatim */
            folded.push_back(c);
            ++pos;
            continue;
        }
        size_t end = pos + 1;
        while (end < w.size() &&
               !(w[end] >= 0xD800 && w[end] <= 0xDFFF))
            ++end;
        const int seglen = (int)(end - pos);
        const int flen = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
                                       w.data() + pos, seglen, nullptr, 0,
                                       nullptr, nullptr, 0);
        bool mapped_ok = false;
        if (flen > 0) {
            std::wstring mapped((size_t)flen, L'\0');
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE,
                              w.data() + pos, seglen, &mapped[0], flen,
                              nullptr, nullptr, 0) == flen) {
                folded.append(mapped);
                mapped_ok = true;
            }
        }
        if (!mapped_ok) folded.append(w, pos, end - pos);
        pos = end;
    }
    w.swap(folded);

    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return name;
    std::string k((size_t)n, '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &k[0], n,
                            nullptr, nullptr) != n)
        return name;
    return k;
}
#endif

/* Windows filenames collide case-insensitively; the wire dedupe key must
 * match the filesystem's collision rules or two entries would overwrite. */
std::string nameKey(const std::string &name)
{
#ifdef _WIN32
    return foldWindowsName(name);
#else
    return name;
#endif
}

bool validLocalName(const std::string &name)
{
    if (!validWireName(name)) return false;
#ifdef _WIN32
    if (name.find_first_of("<>:\"|?*") != std::string::npos) return false;
    if (name.back() == ' ' || name.back() == '.') return false;
    std::string stem = name.substr(0, name.find('.'));
    for (char &c : stem) c = (char)tolower((unsigned char)c);
    static const char *kReserved[] = {"con", "prn", "aux", "nul",
                                      "com1", "com2", "com3", "com4", "com5",
                                      "com6", "com7", "com8", "com9",
                                      "lpt1", "lpt2", "lpt3", "lpt4", "lpt5",
                                      "lpt6", "lpt7", "lpt8", "lpt9"};
    for (const char *r : kReserved)
        if (stem == r) return false;
#endif
    return true;
}

bool fileInfoUtf8(const std::string &path, ClipFileEntry &out,
                  std::string &name)
{
    std::error_code ec;
    const fs::path p = fs::u8path(path);
    if (!fs::is_regular_file(p, ec) || ec) return false;
    const uint64_t size = fs::file_size(p, ec);
    if (ec) return false;
    const int64_t mtime = (int64_t)fs::last_write_time(p, ec)
                              .time_since_epoch().count();
    if (ec) return false;
    name = p.filename().u8string();
    out.path = path;
    out.name = name;
    out.size = size;
    out.mtime = mtime;
    return true;
}

/* Collect regular files (basenames, unique) within the caps. */
bool collectFiles(const std::vector<std::string> &paths,
                  std::vector<ClipFileEntry> &out)
{
    out.clear();
    std::set<std::string> seen;
    uint64_t total = 0;
    for (const std::string &path : paths) {
        if (out.size() >= CLIPBOARD_MAX_FILES) return false;
        ClipFileEntry e;
        std::string name;
        if (!fileInfoUtf8(path, e, name)) continue;     /* dirs, gone */
        if (!validWireName(name)) continue;
        if (e.size > CLIPBOARD_MAX_FILE_BYTES) return false;
        if (!seen.insert(nameKey(name)).second) continue;   /* duplicate */
        total += e.size;
        if (total > CLIPBOARD_MAX_TOTAL_FILE_BYTES) return false;
        out.push_back(std::move(e));
    }
    return !out.empty();
}

std::string clipboardBaseDir()
{
#ifdef _WIN32
    wchar_t buf[MAX_PATH] = {};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0,
                                buf)) ||
        !buf[0]) {
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf,
                                                MAX_PATH);
        if (n == 0 || n >= MAX_PATH) wcscpy(buf, L".");
    }
    return (fs::path(buf) / L"Mivara" / L"Clipboard").u8string();
#else
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && *xdg)
        return (fs::u8path(xdg) / "mivara" / "clipboard").u8string();
    const char *home = getenv("HOME");
    if (home && *home)
        return (fs::u8path(home) / ".cache" / "mivara" / "clipboard").u8string();
    return "/tmp/mivara-clipboard";
#endif
}

uint32_t processId()
{
#ifdef _WIN32
    return (uint32_t)GetCurrentProcessId();
#else
    return (uint32_t)getpid();
#endif
}

/* Keep the newest few receive folders; older ones are no longer referenced by
 * a clipboard that can still paste them. */
void pruneRecvDirs(const fs::path &base)
{
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> dirs;
    for (fs::directory_iterator it(base, ec), end; !ec && it != end;
         it.increment(ec)) {
        std::error_code e2;
        if (!it->is_directory(e2) || e2) continue;
        const std::string name = it->path().filename().u8string();
        if (name.rfind("recv-", 0) != 0) continue;
        const auto t = it->last_write_time(e2);
        if (e2) continue;
        dirs.emplace_back(t, it->path());
    }
    std::sort(dirs.begin(), dirs.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    constexpr size_t kKeep = 7;
    while (dirs.size() > kKeep) {
        fs::remove_all(dirs.front().second, ec);
        dirs.erase(dirs.begin());
    }
}

std::string makeRecvDir()
{
    static std::once_flag prune_once;
    std::error_code ec;
    const fs::path base = fs::u8path(clipboardBaseDir());
    std::call_once(prune_once, [&] { pruneRecvDirs(base); });
    fs::create_directories(base, ec);
    static std::atomic<unsigned> counter{0};
    for (int i = 0; i < 50; ++i) {
        const std::string name =
            "recv-" + std::to_string(processId()) + "-" +
            std::to_string(++counter);
        const fs::path d = base / fs::u8path(name);
        std::error_code e;
        if (fs::create_directory(d, e) && !e) return d.u8string();
    }
    return std::string();
}

/* ── BMP file ↔ CF_DIB ─────────────────────────────────────────────────── */
/* Portable BMP headers (the Windows BITMAPINFOHEADER has the same layout). */
#pragma pack(push, 1)
struct BmpFileHeader {
    uint16_t bfType;
    uint32_t bfSize;
    uint16_t bfReserved1;
    uint16_t bfReserved2;
    uint32_t bfOffBits;
};
struct BmpInfoHeader {
    uint32_t biSize;
    int32_t  biWidth;
    int32_t  biHeight;
    uint16_t biPlanes;
    uint16_t biBitCount;
    uint32_t biCompression;
    uint32_t biSizeImage;
    int32_t  biXPelsPerMeter;
    int32_t  biYPelsPerMeter;
    uint32_t biClrUsed;
    uint32_t biClrImportant;
};
#pragma pack(pop)
static_assert(sizeof(BmpFileHeader) == 14, "BMP file header is 14 bytes");
static_assert(sizeof(BmpInfoHeader) == 40, "BMP info header is 40 bytes");
constexpr uint32_t kBmpRgb = 0;
constexpr uint32_t kBmpBitfields = 3;

/* size of the DIB starting at `p`, with `avail` bytes available; 0 when the
 * header is unsupported or the declared size does not fit. */
size_t dibLength(const uint8_t *p, size_t avail)
{
    if (avail < 40) return 0;
    BmpInfoHeader bi;
    std::memcpy(&bi, p, sizeof(bi));
    if (bi.biSize < 40 || bi.biSize > avail) return 0;
    if (bi.biPlanes != 1 || bi.biWidth <= 0 || bi.biHeight == 0) return 0;
    if (bi.biWidth > 16384 || bi.biHeight < -16384 || bi.biHeight > 16384)
        return 0;
    if (bi.biBitCount != 24 && bi.biBitCount != 32) return 0;
    if (bi.biCompression != kBmpRgb && bi.biCompression != kBmpBitfields)
        return 0;
    size_t extra = 0;
    if (bi.biCompression == kBmpBitfields && bi.biSize == 40) extra = 12;
    /* Always derive the pixel size instead of trusting biSizeImage: a wrong
     * or truncated field would otherwise let a short DIB through. */
    const uint64_t stride =
        ((uint64_t)bi.biWidth * bi.biBitCount + 31) / 32 * 4;
    const size_t image =
        (size_t)(stride * (uint64_t)(bi.biHeight < 0 ? -bi.biHeight
                                                     : bi.biHeight));
    const uint64_t total = (uint64_t)bi.biSize + extra + image;
    if (total > avail || total > CLIPBOARD_MAX_IMAGE_BYTES) return 0;
    return (size_t)total;
}

#ifndef _WIN32
/* Windows stores CF_DIB directly; POSIX clipboards carry BMP files, so the
 * 14-byte file header is only relevant to the external-tool backend. */
bool bmpFileToDib(const std::string &bmp, std::string &dib)
{
    if (bmp.size() < 14 + 40) return false;
    BmpFileHeader bf;
    std::memcpy(&bf, bmp.data(), sizeof(bf));
    if (bf.bfType != 0x4D42) return false;
    const size_t avail = bmp.size() - 14;
    const size_t len = dibLength((const uint8_t *)bmp.data() + 14, avail);
    if (!len) return false;
    dib.assign(bmp, 14, len);
    return true;
}

bool dibToBmpFile(const std::string &dib, std::string &bmp)
{
    const size_t len = dibLength((const uint8_t *)dib.data(), dib.size());
    if (!len) return false;
    BmpInfoHeader bi;
    std::memcpy(&bi, dib.data(), sizeof(bi));
    const uint32_t extra =
        (bi.biCompression == kBmpBitfields && bi.biSize == 40) ? 12 : 0;
    BmpFileHeader bf = {};
    bf.bfType = 0x4D42;
    bf.bfOffBits = 14 + bi.biSize + extra;
    bf.bfSize = (uint32_t)(14 + len);
    bmp.resize(14 + len);
    std::memcpy(&bmp[0], &bf, sizeof(bf));
    std::memcpy(&bmp[14], dib.data(), len);
    return true;
}
#endif

/* ── Windows clipboard backend ─────────────────────────────────────────── */
#ifdef _WIN32

std::string wideToUtf8(const std::wstring &w)
{
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                      nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n,
                            nullptr, nullptr);
    return s;
}

bool openClipboardRetry()
{
    for (int i = 0; i < 10; ++i) {
        if (OpenClipboard(nullptr)) return true;
        Sleep(8);
    }
    return false;
}

/* Set one or more formats, retrying the whole Open/Empty/Set sequence. A
 * normal clipboard user (Explorer, a clipboard manager) can open/close the
 * clipboard between our Open and Set; Windows then reports
 * ERROR_CLIPBOARD_NOT_OPEN even though OpenClipboard returned TRUE. `fn`
 * transfers ownership of its handle and returns true on success; on failure
 * the handle must remain owned by the caller for the next attempt. */
template <typename SetFn>
bool setClipboardWithRetry(SetFn fn)
{
    for (int i = 0; i < 12; ++i) {
        if (!OpenClipboard(nullptr)) { Sleep(8); continue; }
        const bool ok = EmptyClipboard() && fn();
        CloseClipboard();
        if (ok) return true;
        Sleep(8);
    }
    return false;
}

bool readTextLocked(LocalClip &out)
{
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return false;
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) return false;
    const wchar_t *p = static_cast<const wchar_t *>(GlobalLock(h));
    if (!p) return false;
    const int n = (int)wcslen(p);
    bool ok = false;
    if (n > 0) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, p, n, nullptr, 0,
                                             nullptr, nullptr);
        if (need > 0 && (size_t)need <= CLIPBOARD_MAX_TEXT_BYTES) {
            out.text.resize((size_t)need);
            if (WideCharToMultiByte(CP_UTF8, 0, p, n, &out.text[0], need,
                                    nullptr, nullptr) == need)
                ok = true;
            else
                out.text.clear();
        }
    }
    GlobalUnlock(h);
    if (!ok) return false;   /* empty or over the cap: skip, never send 0 len */
    out.kind = ClipKind::Text;
    return true;
}

bool readImageLocked(LocalClip &out)
{
    if (IsClipboardFormatAvailable(CF_DIB)) {
        HANDLE h = GetClipboardData(CF_DIB);
        if (h) {
            const uint8_t *p =
                static_cast<const uint8_t *>(GlobalLock(h));
            if (p) {
                const size_t len = dibLength(p, (size_t)GlobalSize(h));
                if (len) {
                    out.image.assign((const char *)p, len);
                    out.kind = ClipKind::ImageBmp;
                }
                GlobalUnlock(h);
                if (out.kind != ClipKind::None) return true;
            }
        }
    }
    /* Apps disagree on the name of the PNG clipboard format. */
    static const wchar_t *kPngNames[] = {L"PNG", L"image/png"};
    for (const wchar_t *fmt_name : kPngNames) {
        const UINT png_fmt = RegisterClipboardFormatW(fmt_name);
        if (!png_fmt || !IsClipboardFormatAvailable(png_fmt)) continue;
        HANDLE h = GetClipboardData(png_fmt);
        if (!h) continue;
        const uint8_t *p = static_cast<const uint8_t *>(GlobalLock(h));
        if (!p) continue;
        const size_t len = (size_t)GlobalSize(h);
        if (len > 0 && len <= CLIPBOARD_MAX_IMAGE_BYTES) {
            out.image.assign((const char *)p, len);
            out.kind = ClipKind::ImagePng;
        }
        GlobalUnlock(h);
        if (out.kind != ClipKind::None) return true;
    }
    return false;
}

/* Collect the CF_HDROP paths while the clipboard is open; do NOT stat them
 * here — a slow (e.g. network) path would keep the OS clipboard locked. */
bool readFilePathsLocked(std::vector<std::string> &paths)
{
    if (!IsClipboardFormatAvailable(CF_HDROP)) return false;
    HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
    if (!drop) return false;
    const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    for (UINT i = 0; i < count && paths.size() < CLIPBOARD_MAX_FILES; ++i) {
        const UINT len = DragQueryFileW(drop, i, nullptr, 0);
        if (len == 0 || len > 32767) continue;
        std::wstring w((size_t)len + 1, L'\0');
        if (DragQueryFileW(drop, i, &w[0], len + 1) == 0) continue;
        paths.push_back(wideToUtf8(std::wstring(w.c_str())));
    }
    return !paths.empty();
}

/* Returns true when the clipboard was read (kind may still be None). */
bool readLocalClip(LocalClip &out)
{
    std::vector<std::string> paths;
    {
        std::lock_guard<std::mutex> lk(g_clip_mtx);
        out = LocalClip{};
        if (!openClipboardRetry()) return false;
        if (!readFilePathsLocked(paths)) {
            if (!readImageLocked(out)) readTextLocked(out);
        }
        CloseClipboard();
    }
    if (!paths.empty()) {
        if (!collectFiles(paths, out.files)) return false;
        out.kind = ClipKind::Files;
        return true;
    }
    return out.kind != ClipKind::None;
}

bool writeLocalText(const std::string &utf8)
{
    if (utf8.empty() || utf8.size() > CLIPBOARD_MAX_TEXT_BYTES) return false;
    std::lock_guard<std::mutex> lk(g_clip_mtx);
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                         (int)utf8.size(), nullptr, 0);
    if (wlen <= 0) return false;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE,
                            ((size_t)wlen + 1) * sizeof(wchar_t));
    if (!h) return false;
    wchar_t *p = static_cast<wchar_t *>(GlobalLock(h));
    if (!p) { GlobalFree(h); return false; }
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), p, wlen);
    p[wlen] = L'\0';
    GlobalUnlock(h);

    const bool ok = setClipboardWithRetry([&] {
        if (!SetClipboardData(CF_UNICODETEXT, h)) return false;
        h = nullptr;
        return true;
    });
    if (h) GlobalFree(h);
    return ok;
}

bool writeLocalImage(ClipKind kind, const std::string &bytes)
{
    if ((kind != ClipKind::ImageBmp && kind != ClipKind::ImagePng) ||
        bytes.empty() || bytes.size() > CLIPBOARD_MAX_IMAGE_BYTES)
        return false;
    if (kind == ClipKind::ImageBmp &&
        dibLength((const uint8_t *)bytes.data(), bytes.size()) == 0)
        return false;

    std::lock_guard<std::mutex> lk(g_clip_mtx);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!h) return false;
    void *p = GlobalLock(h);
    if (!p) { GlobalFree(h); return false; }
    std::memcpy(p, bytes.data(), bytes.size());
    GlobalUnlock(h);

    const UINT png_fmt =
        (kind == ClipKind::ImagePng) ? RegisterClipboardFormatW(L"PNG") : 0;
    const bool ok = setClipboardWithRetry([&] {
        const UINT fmt = (kind == ClipKind::ImageBmp) ? CF_DIB : png_fmt;
        if (!fmt || !SetClipboardData(fmt, h)) return false;
        h = nullptr;
        return true;
    });
    if (h) GlobalFree(h);
    return ok;
}

bool writeLocalFiles(const std::vector<std::string> &paths)
{
    if (paths.empty() || paths.size() > CLIPBOARD_MAX_FILES) return false;
    std::wstring list;
    for (const std::string &path : paths) {
        std::error_code ec;
        if (!fs::is_regular_file(fs::u8path(path), ec) || ec) return false;
        list += fs::u8path(path).wstring();
        list.push_back(L'\0');
    }
    list.push_back(L'\0');

    const size_t bytes = sizeof(DROPFILES) + list.size() * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!h) return false;
    uint8_t *p = static_cast<uint8_t *>(GlobalLock(h));
    if (!p) { GlobalFree(h); return false; }
    DROPFILES df = {};
    df.pFiles = sizeof(DROPFILES);
    df.fWide = TRUE;
    std::memcpy(p, &df, sizeof(df));
    std::memcpy(p + sizeof(df), list.data(), list.size() * sizeof(wchar_t));
    GlobalUnlock(h);

    std::lock_guard<std::mutex> lk(g_clip_mtx);
    const bool ok = setClipboardWithRetry([&] {
        if (!SetClipboardData(CF_HDROP, h)) return false;
        h = nullptr;
        return true;
    });
    if (h) GlobalFree(h);
    return ok;
}

uint64_t localClipboardSequence()
{
    return (uint64_t)GetClipboardSequenceNumber();
}

#else /* POSIX backend: shell out to the platform's clipboard helper */

enum class PosixTool { None, Pb, Wl, Xclip, Xsel };

#if !defined(__APPLE__)
bool commandExists(const char *name)
{
    std::string cmd = std::string("command -v ") + name + " >/dev/null 2>&1";
    FILE *f = popen(cmd.c_str(), "r");
    if (!f) return false;
    const int st = pclose(f);
    return st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}
#endif

PosixTool resolveTool()
{
    static std::mutex once_mtx;
    static bool resolved = false;
    static PosixTool tool = PosixTool::None;
    std::lock_guard<std::mutex> lk(once_mtx);
    if (resolved) return tool;
    resolved = true;
#if defined(__APPLE__)
    tool = PosixTool::Pb;
#else
    const char *wl = getenv("WAYLAND_DISPLAY");
    if (wl && *wl && commandExists("wl-copy") && commandExists("wl-paste"))
        tool = PosixTool::Wl;
    else if (commandExists("xclip"))
        tool = PosixTool::Xclip;
    else if (commandExists("xsel"))
        tool = PosixTool::Xsel;
#endif
    /* Without a backend every clipboard read and write below silently fails.
     * Say so once (resolveTool is cached for the process lifetime) instead of
     * leaving an idle 17088 link that looks healthy. */
    if (tool == PosixTool::None)
        mivaraStatWrite("[clip] no clipboard tool found; install xclip (or "
                        "wl-clipboard on Wayland) and restart Mivara to "
                        "enable clipboard sync");
    return tool;
}

/* Close every descriptor above stdio in a forked child. xclip/xsel/wl-copy
 * daemonise to keep owning the X/Wayland selection; popen() let that daemon
 * inherit the receiver's listening sockets (and the GUI log pipes), so ports
 * 17081/17083–17086/17088 stayed bound after Mivara exited and the next receiver
 * failed to start with EADDRINUSE. */
static void closeInheritedFds()
{
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, 3U, ~0U, 0U) == 0) return;
#endif
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 3) maxfd = 1024;
    if (maxfd > 65536) maxfd = 65536;
    for (long fd = 3; fd < maxfd; ++fd) close((int)fd);
}

/* Run a fixed command (never user-interpolated). `input` = write mode.
 * Fork/exec instead of popen so the helper (and any daemon it forks) sees
 * only the pipe and /dev/null on fds 0–2 and inherits no Mivara sockets. */
int runTool(const char *cmd, const std::string *input, std::string &out,
            size_t max_bytes)
{
    int pfd[2] = {-1, -1};
    if (pipe(pfd) != 0) return -1;
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    const pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        const int devnull = open("/dev/null", O_RDWR);
        if (input) {
            dup2(pfd[0], STDIN_FILENO);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
            }
        } else {
            if (devnull >= 0) dup2(devnull, STDIN_FILENO);
            dup2(pfd[1], STDOUT_FILENO);
            if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        }
        if (devnull > 2) close(devnull);
        closeInheritedFds();
        execl("/bin/sh", "sh", "-c", cmd, (char *)nullptr);
        _exit(127);
    }
    const int io_fd = input ? pfd[1] : pfd[0];
    close(input ? pfd[0] : pfd[1]);
    FILE *f = fdopen(io_fd, input ? "w" : "r");
    if (!f) {
        close(io_fd);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        return -1;
    }
    bool ok = true;
    if (input) {
        if (!input->empty() &&
            fwrite(input->data(), 1, input->size(), f) != input->size())
            ok = false;
    } else {
        char buf[8192];
        bool too_big = false;
        for (;;) {
            const size_t n = fread(buf, 1, sizeof(buf), f);
            if (n == 0) break;
            if (too_big) continue;
            if (out.size() + n > max_bytes) {
                too_big = true;
                out.clear();
                continue;
            }
            out.append(buf, n);
        }
    }
    const int close_rc = fclose(f);
    int st = 0;
    pid_t waited = -1;
    do {
        waited = waitpid(pid, &st, 0);
    } while (waited < 0 && errno == EINTR);
    if (!ok || close_rc != 0 || waited != pid) return -1;
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    return -1;
}

bool listTargets(std::string &out)
{
    out.clear();
    switch (resolveTool()) {
    case PosixTool::Wl:
        return runTool("wl-paste --list-types 2>/dev/null", nullptr, out,
                       65536) == 0;
    case PosixTool::Xclip:
        return runTool("xclip -o -selection clipboard -t TARGETS 2>/dev/null",
                       nullptr, out, 65536) == 0;
    default:
        return false;
    }
}

std::string percentDecode(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int a = hex(s[i + 1]), b = hex(s[i + 2]);
            if (a >= 0 && b >= 0) {
                out.push_back((char)((a << 4) | b));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

std::string uriEncodePath(const std::string &path)
{
    static const char hex[] = "0123456789ABCDEF";
    std::string out = "file://";
    if (path.empty() || path[0] != '/') out.push_back('/');
    for (unsigned char c : path) {
        const bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                          c == '_' || c == '~' || c == '/';
        if (keep) {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

bool parseUriList(const std::string &text, std::vector<std::string> &paths)
{
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find_first_of("\r\n", pos);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(pos, e - pos);
        pos = e + 1;
        if (line.empty() || line[0] == '#') continue;
        if (line == "copy" || line == "cut") continue;   /* gnome-copied-files */
        if (line.rfind("file://", 0) != 0) continue;
        std::string rest = line.substr(7);
        if (!rest.empty() && rest[0] != '/') {
            /* file://host/path — only the local host is meaningful. */
            const size_t slash = rest.find('/');
            if (slash == std::string::npos) continue;
            const std::string host = rest.substr(0, slash);
            if (host != "localhost") continue;
            rest.erase(0, slash);
        }
        if (rest.empty() || rest[0] != '/') continue;
        paths.push_back(percentDecode(rest));
        if (paths.size() > CLIPBOARD_MAX_FILES) break;
    }
    return !paths.empty();
}

/* Returns true when the clipboard was read (kind may still be None). */
bool readLocalClip(LocalClip &out)
{
    std::lock_guard<std::mutex> lk(g_clip_mtx);
    out = LocalClip{};
    const PosixTool tool = resolveTool();
    if (tool == PosixTool::None) return false;

    if (tool == PosixTool::Wl || tool == PosixTool::Xclip) {
        std::string targets;
        if (listTargets(targets)) {
            const auto has = [&](const char *t) {
                return targets.find(t) != std::string::npos;
            };
            const auto readTyped = [&](const char *mime, std::string &res,
                                       size_t max) -> int {
                std::string cmd;
                if (tool == PosixTool::Wl)
                    cmd = std::string("wl-paste --type ") + mime +
                          " --no-newline 2>/dev/null";
                else
                    cmd = std::string("xclip -selection clipboard -t ") +
                          mime + " -o 2>/dev/null";
                res.clear();
                return runTool(cmd.c_str(), nullptr, res, max);
            };

            if (has("image/bmp")) {
                std::string bmp;
                const int rc = readTyped("image/bmp", bmp,
                                         CLIPBOARD_MAX_IMAGE_BYTES + 65536);
                if (rc == 0 && bmpFileToDib(bmp, out.image)) {
                    out.kind = ClipKind::ImageBmp;
                    return true;
                }
            }
            if (has("image/png")) {
                std::string png;
                const int rc =
                    readTyped("image/png", png, CLIPBOARD_MAX_IMAGE_BYTES);
                if (rc == 0 && !png.empty()) {
                    out.image.swap(png);
                    out.kind = ClipKind::ImagePng;
                    return true;
                }
            }
            std::string uris;
            int rc = -1;
            if (has("x-special/gnome-copied-files"))
                rc = readTyped("x-special/gnome-copied-files", uris,
                               1024 * 1024);
            if (rc != 0 && has("text/uri-list"))
                rc = readTyped("text/uri-list", uris, 1024 * 1024);
            if (rc == 0) {
                std::vector<std::string> paths;
                if (parseUriList(uris, paths) &&
                    collectFiles(paths, out.files)) {
                    out.kind = ClipKind::Files;
                    return true;
                }
            }
        }
    }

    /* Wayland/Xclip text; xsel and macOS (Pb) go straight here. */
    std::string text;
    int rc = -1;
    switch (tool) {
    case PosixTool::Pb:
        rc = runTool("pbpaste", nullptr, text, CLIPBOARD_MAX_TEXT_BYTES);
        break;
    case PosixTool::Wl:
        rc = runTool("wl-paste --no-newline 2>/dev/null", nullptr, text,
                     CLIPBOARD_MAX_TEXT_BYTES);
        break;
    case PosixTool::Xclip:
        rc = runTool("xclip -o -selection clipboard 2>/dev/null", nullptr,
                     text, CLIPBOARD_MAX_TEXT_BYTES);
        break;
    case PosixTool::Xsel:
        rc = runTool("xsel --clipboard --output 2>/dev/null", nullptr, text,
                     CLIPBOARD_MAX_TEXT_BYTES);
        break;
    default:
        break;
    }
    if (rc != 0 || text.empty() || text.size() > CLIPBOARD_MAX_TEXT_BYTES)
        return false;
    out.text.swap(text);
    out.kind = ClipKind::Text;
    return true;
}

bool writeLocalText(const std::string &utf8)
{
    if (utf8.empty() || utf8.size() > CLIPBOARD_MAX_TEXT_BYTES) return false;
    std::lock_guard<std::mutex> lk(g_clip_mtx);
    std::string sink;
    switch (resolveTool()) {
    case PosixTool::Pb:
        return runTool("pbcopy", &utf8, sink, 0) == 0;
    case PosixTool::Wl:
        return runTool("wl-copy 2>/dev/null", &utf8, sink, 0) == 0;
    case PosixTool::Xclip:
        return runTool("xclip -selection clipboard -i 2>/dev/null", &utf8,
                       sink, 0) == 0;
    case PosixTool::Xsel:
        return runTool("xsel --clipboard --input 2>/dev/null", &utf8, sink,
                       0) == 0;
    default:
        return false;
    }
}

bool writeLocalImage(ClipKind kind, const std::string &bytes)
{
    if ((kind != ClipKind::ImageBmp && kind != ClipKind::ImagePng) ||
        bytes.empty() || bytes.size() > CLIPBOARD_MAX_IMAGE_BYTES)
        return false;
    std::string payload;
    const char *mime = nullptr;
    if (kind == ClipKind::ImageBmp) {
        if (!dibToBmpFile(bytes, payload)) return false;
        mime = "image/bmp";
    } else {
        payload = bytes;
        mime = "image/png";
    }
    std::lock_guard<std::mutex> lk(g_clip_mtx);
    std::string sink;
    switch (resolveTool()) {
    case PosixTool::Wl: {
        const std::string cmd =
            std::string("wl-copy --type ") + mime + " 2>/dev/null";
        return runTool(cmd.c_str(), &payload, sink, 0) == 0;
    }
    case PosixTool::Xclip: {
        const std::string cmd = std::string("xclip -selection clipboard -t ") +
                                mime + " -i 2>/dev/null";
        return runTool(cmd.c_str(), &payload, sink, 0) == 0;
    }
    default:
        return false;
    }
}

bool writeLocalFiles(const std::vector<std::string> &paths)
{
    if (paths.empty() || paths.size() > CLIPBOARD_MAX_FILES) return false;
    std::string uris;
    for (const std::string &path : paths) {
        std::error_code ec;
        if (!fs::is_regular_file(fs::u8path(path), ec) || ec) return false;
        uris += uriEncodePath(path);
        uris += "\r\n";
    }
    std::lock_guard<std::mutex> lk(g_clip_mtx);
    std::string sink;
    switch (resolveTool()) {
    case PosixTool::Wl:
        return runTool("wl-copy --type text/uri-list 2>/dev/null", &uris,
                       sink, 0) == 0;
    case PosixTool::Xclip:
        return runTool("xclip -selection clipboard -t text/uri-list -i "
                       "2>/dev/null", &uris, sink, 0) == 0;
    default:
        return false;
    }
}

uint64_t localClipboardSequence()
{
    return 0;   /* POSIX polling reads the selection every tick */
}

#endif /* _WIN32 */

/* ── socket helpers ────────────────────────────────────────────────────── */
int lastSockError()
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

bool sockWouldBlock(int e)
{
#ifdef _WIN32
    return e == WSAEWOULDBLOCK;
#else
    return e == EAGAIN || e == EWOULDBLOCK;
#endif
}

bool sockInterrupted(int e)
{
#ifdef _WIN32
    return e == WSAEINTR;
#else
    return e == EINTR;
#endif
}

void closeSock(clip_sock_t s)
{
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

void setSockTimeouts(clip_sock_t s, int recv_ms, int send_ms)
{
#ifdef _WIN32
    DWORD r = (DWORD)recv_ms, w = (DWORD)send_ms;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&r, sizeof(r));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&w, sizeof(w));
#else
    struct timeval r = {recv_ms / 1000, (recv_ms % 1000) * 1000};
    struct timeval w = {send_ms / 1000, (send_ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof(r));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &w, sizeof(w));
#endif
}

bool setNonBlocking(clip_sock_t s)
{
#ifdef _WIN32
    u_long nb = 1;
    return ioctlsocket(s, FIONBIO, &nb) == 0;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags < 0) return false;
    return fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

int selectReadable(clip_sock_t s, int timeout_ms)
{
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(s, &fds);
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
#ifdef _WIN32
    return select(0, &fds, nullptr, nullptr, &tv);
#else
    return select(s + 1, &fds, nullptr, nullptr, &tv);
#endif
}

/* >0 ready (writable, or failed on Windows), 0 timeout, <0 error.
 * Winsock reports a failed non-blocking connect in exceptfds, not writefds. */
int selectWritable(clip_sock_t s, int timeout_ms)
{
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(s, &fds);
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
#ifdef _WIN32
    fd_set excepts;
    FD_ZERO(&excepts);
    FD_SET(s, &excepts);
    return select(0, nullptr, &fds, &excepts, &tv);
#else
    return select(s + 1, nullptr, &fds, nullptr, &tv);
#endif
}

bool sendExact(clip_sock_t s, const void *buf, size_t len,
               const std::atomic<bool> &keep)
{
    const char *p = static_cast<const char *>(buf);
    size_t sent = 0;
    setSockTimeouts(s, 5000, 10000);
    while (sent < len) {
        if (!keep.load()) return false;
        const int n = (int)send(s, p + sent, (int)(len - sent), 0);
        if (n > 0) { sent += (size_t)n; continue; }
        if (n == 0) return false;
        const int e = lastSockError();
        if (sockInterrupted(e)) continue;
        return false;
    }
    return true;
}

bool recvExact(clip_sock_t s, void *buf, size_t len,
               const std::atomic<bool> &keep)
{
    char *p = static_cast<char *>(buf);
    size_t got = 0;
    setSockTimeouts(s, 5000, 5000);
    while (got < len) {
        if (!keep.load()) return false;
        const int n = (int)recv(s, p + got, (int)(len - got), 0);
        if (n > 0) { got += (size_t)n; continue; }
        if (n == 0) return false;
        const int e = lastSockError();
        if (sockInterrupted(e)) continue;
        return false;
    }
    return true;
}

/* Blocking connect with a deadline; the socket is left blocking. */
clip_sock_t connectTo(const char *ip, uint16_t port,
                      const std::atomic<bool> &keep, int timeout_ms)
{
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) return kClipInvalid;

    clip_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kClipInvalid) return kClipInvalid;

#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
    int rc = connect(s, (sockaddr *)&addr, sizeof(addr));
    if (rc != 0) {
        const int e = lastSockError();
        if (e != WSAEWOULDBLOCK) { closeSock(s); return kClipInvalid; }
        const int64_t deadline = nowMs() + timeout_ms;
        bool connected = false;
        while (nowMs() < deadline && keep.load()) {
            const int w = selectWritable(s, 100);
            if (w > 0) { connected = true; break; }
            if (w < 0 && !sockInterrupted(lastSockError())) {
                closeSock(s);
                return kClipInvalid;
            }
        }
        if (!connected) {
            closeSock(s);
            return kClipInvalid;
        }
        int err = 0, elen = sizeof(err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &elen) != 0 ||
            err != 0) {
            closeSock(s);
            return kClipInvalid;
        }
    }
    nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
#else
    const int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);
    const int rc = connect(s, (sockaddr *)&addr, sizeof(addr));
    if (rc != 0) {
        const int e = errno;
        if (e != EINPROGRESS) { closeSock(s); return kClipInvalid; }
        const int64_t deadline = nowMs() + timeout_ms;
        for (;;) {
            if (!keep.load() || nowMs() >= deadline) {
                closeSock(s);
                return kClipInvalid;
            }
            const int w = selectWritable(s, 100);
            if (w > 0) break;
            if (w < 0 && errno != EINTR) { closeSock(s); return kClipInvalid; }
        }
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &elen) != 0 || err != 0) {
            closeSock(s);
            return kClipInvalid;
        }
    }
    fcntl(s, F_SETFL, flags);
#endif
    return s;
}

std::string ipv4Text(const sockaddr_in &a)
{
    char buf[INET_ADDRSTRLEN] = {};
    if (!inet_ntop(AF_INET, (void *)&a.sin_addr, buf, sizeof(buf)))
        return std::string();
    return std::string(buf);
}

/* ── peer session ──────────────────────────────────────────────────────── */
struct PeerGate {
    const std::atomic<int> *enabled = nullptr;
    bool (*allowed)(void *ctx) = nullptr;   /* null = always allowed */
    void *ctx = nullptr;
};

bool gateOpen(const PeerGate &g)
{
    if (g.enabled && g.enabled->load(std::memory_order_relaxed) == 0)
        return false;
    return !g.allowed || g.allowed(g.ctx);
}

struct InFile {
    std::string name;
    uint64_t size = 0;
    uint64_t written = 0;
    std::ofstream os;
    MivaraSha256Ctx sha = {};
};

struct IncomingFiles {
    bool active = false;
    std::string dir;
    std::vector<InFile> files;
    uint32_t index = 0;
    bool failed = false;

    void reset()
    {
        for (InFile &f : files) {
            if (f.os.is_open()) f.os.close();
        }
        files.clear();
        dir.clear();
        index = 0;
        active = false;
        failed = false;
    }
};

struct OutgoingFiles {
    bool active = false;
    std::vector<ClipFileEntry> files;
    uint32_t index = 0;
    uint64_t offset = 0;
    uint64_t sig = 0;
    std::ifstream is;
    MivaraSha256Ctx sha = {};
};

struct Session {
    clip_sock_t sock = kClipInvalid;
    const std::atomic<bool> *keep = nullptr;
    PeerGate gate;

    std::vector<uint8_t> in;
    size_t inoff = 0;
    std::vector<uint8_t> out;
    size_t outoff = 0;

    uint64_t last_sig = 0;
    bool have_sig = false;
    uint64_t last_seq = 0;
    bool have_seq = false;
    bool suppress_files_once = false;
    int64_t next_poll = 0;

    IncomingFiles inc;
    OutgoingFiles outg;
};

void appendU32(std::string &s, uint32_t v)
{
    const uint32_t n = htonl(v);
    s.append((const char *)&n, sizeof(n));
}

void appendU64(std::string &s, uint64_t v)
{
    uint8_t b[8];
    for (int i = 0; i < 8; ++i) b[i] = (uint8_t)(v >> (56 - i * 8));
    s.append((const char *)b, sizeof(b));
}

bool takeU32(const uint8_t *&p, size_t &n, uint32_t &v)
{
    if (n < 4) return false;
    uint32_t w;
    std::memcpy(&w, p, 4);
    v = ntohl(w);
    p += 4;
    n -= 4;
    return true;
}

bool takeU64(const uint8_t *&p, size_t &n, uint64_t &v)
{
    if (n < 8) return false;
    uint32_t hi, lo;
    std::memcpy(&hi, p, 4);
    std::memcpy(&lo, p + 4, 4);
    v = ((uint64_t)ntohl(hi) << 32) | ntohl(lo);
    p += 8;
    n -= 8;
    return true;
}

bool queueFrame(Session &ss, uint32_t type, const void *payload, size_t len)
{
    if (len > kMaxFrameBytes) return false;
    if (ss.outoff > 0 &&
        (ss.outoff > 1024 * 1024 || ss.outoff == ss.out.size())) {
        ss.out.erase(ss.out.begin(), ss.out.begin() + (ptrdiff_t)ss.outoff);
        ss.outoff = 0;
    }
    const size_t need = 8 + len;
    const size_t at = ss.out.size();
    ss.out.resize(at + need);
    uint8_t *p = ss.out.data() + at;
    const uint32_t t = htonl(type), l = htonl((uint32_t)len);
    std::memcpy(p, &t, 4);
    std::memcpy(p + 4, &l, 4);
    if (len) std::memcpy(p + 8, payload, len);
    return true;
}

bool flushOut(Session &ss)
{
    while (ss.outoff < ss.out.size()) {
        const int n = (int)send(ss.sock, (const char *)ss.out.data() + ss.outoff,
                                (int)(ss.out.size() - ss.outoff), 0);
        if (n > 0) { ss.outoff += (size_t)n; continue; }
        if (n == 0) return false;
        const int e = lastSockError();
        if (sockInterrupted(e)) continue;
        if (sockWouldBlock(e)) return true;
        return false;
    }
    ss.out.clear();
    ss.outoff = 0;
    return true;
}

bool readIn(Session &ss)
{
    char buf[65536];
    for (int i = 0; i < 16; ++i) {
        const int n = (int)recv(ss.sock, buf, sizeof(buf), 0);
        if (n > 0) {
            ss.in.insert(ss.in.end(), buf, buf + n);
            continue;
        }
        if (n == 0) return false;
        const int e = lastSockError();
        if (sockInterrupted(e)) continue;
        if (sockWouldBlock(e)) return true;
        return false;
    }
    return true;
}

void abortIncoming(Session &ss, bool remove = true)
{
    const bool had_dir = ss.inc.active && remove && !ss.inc.dir.empty();
    const std::string dir = had_dir ? ss.inc.dir : std::string();
    /* Close open ofstreams first: Windows refuses to delete open files that
     * were not opened with FILE_SHARE_DELETE, which would strand the folder. */
    ss.inc.reset();
    if (!had_dir) return;
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::error_code ec;
        fs::remove_all(fs::u8path(dir), ec);
        if (!ec) return;
        if (attempt == 0) sleepMs(20);   /* AV/indexer may briefly hold a handle */
    }
}

void cancelOutgoing(Session &ss)
{
    if (ss.outg.is.is_open()) ss.outg.is.close();
    ss.outg = OutgoingFiles{};
}

bool openIncomingFile(Session &ss)
{
    if (ss.inc.index >= ss.inc.files.size()) return false;
    InFile &f = ss.inc.files[ss.inc.index];
    try {
        const fs::path p = fs::u8path(ss.inc.dir) / fs::u8path(f.name);
        f.os.open(p, std::ios::binary | std::ios::trunc);
    } catch (const fs::filesystem_error &) {
        return false;   /* defence in depth; names are validated upstream */
    }
    if (!f.os.is_open()) return false;
    f.written = 0;
    mivaraSha256Init(&f.sha);
    return true;
}

/* Finish the received list: verify every file, publish it, update the echo
 * signature. Returns false when the list had to be discarded. */
bool finishIncoming(Session &ss)
{
    bool ok = !ss.inc.failed;
    std::vector<std::string> paths;
    for (InFile &f : ss.inc.files) {
        if (f.os.is_open()) f.os.close();
        if (!ok) continue;
        std::error_code ec;
        fs::path p;
        try {
            p = fs::u8path(ss.inc.dir) / fs::u8path(f.name);
        } catch (const fs::filesystem_error &) {
            ok = false;
            continue;
        }
        if (f.written != f.size || fs::file_size(p, ec) != f.size || ec)
            ok = false;
        else
            paths.push_back(p.u8string());
    }
    if (ok && !writeLocalFiles(paths)) ok = false;
    if (!ok) {
        abortIncoming(ss, true);
        queueFrame(ss, kFrameFileReject, nullptr, 0);
        return false;
    }

    /* The local paths/mtimes differ from the remote manifest, so derive the
     * echo signature from what is actually on the clipboard now. */
    LocalClip echo;
    if (readLocalClip(echo) && echo.kind == ClipKind::Files)
        ss.last_sig = clipSignature(echo);
    else
        ss.suppress_files_once = true;
    ss.have_sig = true;

    ss.inc.reset();          /* keep the finished folder */
    return true;
}

bool handleFileList(Session &ss, const uint8_t *p, size_t n)
{
    abortIncoming(ss, true);
    uint32_t count = 0;
    if (!takeU32(p, n, count) || count == 0 || count > CLIPBOARD_MAX_FILES)
        return false;

    std::vector<std::pair<std::string, uint64_t>> entries;
    std::set<std::string> seen;
    uint64_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t name_len = 0;
        if (!takeU32(p, n, name_len) || name_len == 0 || name_len > 1024 ||
            name_len > n)
            return false;
        std::string name((const char *)p, name_len);
        p += name_len;
        n -= name_len;
        uint64_t size = 0;
        if (!takeU64(p, n, size)) return false;
        if (!validWireName(name) || !validLocalName(name)) return false;
        if (!seen.insert(nameKey(name)).second) return false;
        if (size > CLIPBOARD_MAX_FILE_BYTES) return false;
        total += size;
        if (total > CLIPBOARD_MAX_TOTAL_FILE_BYTES) return false;
        entries.emplace_back(std::move(name), size);
    }

    ss.inc.dir = makeRecvDir();
    if (ss.inc.dir.empty()) return false;
    for (auto &e : entries) {
        InFile f;
        f.name = std::move(e.first);
        f.size = e.second;
        ss.inc.files.push_back(std::move(f));
    }
    ss.inc.index = 0;
    ss.inc.active = true;
    if (!openIncomingFile(ss)) {
        abortIncoming(ss, true);
        return false;
    }
    return true;
}

void handleFileData(Session &ss, const uint8_t *p, size_t n)
{
    uint32_t index = 0;
    if (!takeU32(p, n, index) || !ss.inc.active || ss.inc.failed) return;
    if (index != ss.inc.index || n == 0) {
        ss.inc.failed = true;
        return;
    }
    InFile &f = ss.inc.files[ss.inc.index];
    if (f.written + n > f.size) {
        ss.inc.failed = true;
        return;
    }
    f.os.write((const char *)p, (std::streamsize)n);
    if (!f.os) { ss.inc.failed = true; return; }
    mivaraSha256Update(&f.sha, p, n);
    f.written += n;
}

void handleFileEnd(Session &ss, const uint8_t *p, size_t n)
{
    uint32_t index = 0;
    if (!takeU32(p, n, index) || n != 32 || !ss.inc.active) return;
    if (index != ss.inc.index || ss.inc.failed) {
        abortIncoming(ss, true);
        queueFrame(ss, kFrameFileReject, nullptr, 0);
        return;
    }
    InFile &f = ss.inc.files[ss.inc.index];
    if (f.os.is_open()) f.os.close();
    uint8_t hash[32];
    mivaraSha256Final(&f.sha, hash);
    if (f.written != f.size || !mivaraConstEq(hash, p, 32)) {
        abortIncoming(ss, true);
        queueFrame(ss, kFrameFileReject, nullptr, 0);
        return;
    }
    ++ss.inc.index;
    if (ss.inc.index >= ss.inc.files.size()) {
        finishIncoming(ss);
        return;
    }
    if (!openIncomingFile(ss)) {
        abortIncoming(ss, true);
        queueFrame(ss, kFrameFileReject, nullptr, 0);
    }
}

void startOutgoing(Session &ss, const LocalClip &lc, uint64_t sig)
{
    cancelOutgoing(ss);
    if (lc.files.empty()) return;
    std::string list;
    appendU32(list, (uint32_t)lc.files.size());
    for (const ClipFileEntry &f : lc.files) {
        appendU32(list, (uint32_t)f.name.size());
        list.append(f.name);
        appendU64(list, f.size);
    }
    if (!queueFrame(ss, kFrameFileList, list.data(), list.size())) return;
    ss.outg.files = lc.files;
    ss.outg.active = true;
    ss.outg.index = 0;
    ss.outg.offset = 0;
    ss.outg.sig = sig;

    const fs::path p = fs::u8path(ss.outg.files[0].path);
    ss.outg.is.open(p, std::ios::binary);
    if (!ss.outg.is.is_open()) {
        queueFrame(ss, kFrameFileAbort, nullptr, 0);
        cancelOutgoing(ss);
        return;
    }
    mivaraSha256Init(&ss.outg.sha);
}

void pumpOutgoing(Session &ss)
{
    if (!ss.outg.active) return;
    while (ss.outg.active &&
           ss.out.size() - ss.outoff < kOutFileChunkCap) {
        const ClipFileEntry &e = ss.outg.files[ss.outg.index];
        if (!ss.outg.is.is_open()) {
            const fs::path p = fs::u8path(e.path);
            ss.outg.is.open(p, std::ios::binary);
            if (!ss.outg.is.is_open()) {
                queueFrame(ss, kFrameFileAbort, nullptr, 0);
                cancelOutgoing(ss);
                return;
            }
            mivaraSha256Init(&ss.outg.sha);
        }

        const uint64_t left = e.size - ss.outg.offset;
        if (left > 0) {
            const size_t want = (size_t)std::min<uint64_t>(
                left, CLIPBOARD_FILE_CHUNK_BYTES);
            std::string chunk(want, '\0');
            ss.outg.is.read(&chunk[0], (std::streamsize)want);
            const size_t got = (size_t)ss.outg.is.gcount();
            if (got == 0) {
                queueFrame(ss, kFrameFileAbort, nullptr, 0);
                cancelOutgoing(ss);
                return;
            }
            chunk.resize(got);
            mivaraSha256Update(&ss.outg.sha, chunk.data(), got);
            std::string payload;
            payload.reserve(4 + got);
            appendU32(payload, ss.outg.index);
            payload.append(chunk);
            if (!queueFrame(ss, kFrameFileData, payload.data(),
                            payload.size())) {
                cancelOutgoing(ss);
                return;
            }
            ss.outg.offset += got;
            if (ss.outg.offset > e.size) {
                queueFrame(ss, kFrameFileAbort, nullptr, 0);
                cancelOutgoing(ss);
                return;
            }
            continue;
        }

        /* At the declared size: the file must not have grown. */
        char extra = 0;
        ss.outg.is.read(&extra, 1);
        if (ss.outg.is.gcount() > 0) {
            queueFrame(ss, kFrameFileAbort, nullptr, 0);
            cancelOutgoing(ss);
            return;
        }
        uint8_t hash[32];
        mivaraSha256Final(&ss.outg.sha, hash);
        std::string end;
        appendU32(end, ss.outg.index);
        end.append((const char *)hash, 32);
        if (!queueFrame(ss, kFrameFileEnd, end.data(), end.size())) {
            cancelOutgoing(ss);
            return;
        }
        ss.outg.is.close();
        ++ss.outg.index;
        ss.outg.offset = 0;
        if (ss.outg.index >= ss.outg.files.size()) {
            ss.outg.active = false;
            return;
        }
        const fs::path p = fs::u8path(ss.outg.files[ss.outg.index].path);
        ss.outg.is.open(p, std::ios::binary);
        if (!ss.outg.is.is_open()) {
            queueFrame(ss, kFrameFileAbort, nullptr, 0);
            cancelOutgoing(ss);
            return;
        }
        mivaraSha256Init(&ss.outg.sha);
    }
}

bool handleFrame(Session &ss, uint32_t type, const uint8_t *p, size_t n)
{
    switch (type) {
    case kFrameText: {
        if (n == 0 || n > CLIPBOARD_MAX_TEXT_BYTES) return false;
        LocalClip lc;
        lc.kind = ClipKind::Text;
        lc.text.assign((const char *)p, n);
        if (clipSignature(lc) != ss.last_sig) {
            writeLocalText(lc.text);
            ss.last_sig = clipSignature(lc);
            ss.have_sig = true;
        }
        return true;
    }
    case kFrameImageBmp:
    case kFrameImagePng: {
        if (n == 0 || n > CLIPBOARD_MAX_IMAGE_BYTES) return false;
        LocalClip lc;
        lc.kind = (type == kFrameImageBmp) ? ClipKind::ImageBmp
                                           : ClipKind::ImagePng;
        lc.image.assign((const char *)p, n);
        const uint64_t sig = clipSignature(lc);
        if (sig != ss.last_sig) {
            writeLocalImage(lc.kind, lc.image);
            ss.last_sig = sig;
            ss.have_sig = true;
        }
        return true;
    }
    case kFrameFileList: {
        if (!handleFileList(ss, p, n)) {
            queueFrame(ss, kFrameFileReject, nullptr, 0);
            return true;
        }
        return true;
    }
    case kFrameFileData:
        handleFileData(ss, p, n);
        return true;
    case kFrameFileEnd:
        handleFileEnd(ss, p, n);
        return true;
    case kFrameFileAbort:
        abortIncoming(ss, true);
        return true;
    case kFrameFileReject:
        cancelOutgoing(ss);
        return true;
    default:
        return true;   /* forward compatible: ignore unknown frames */
    }
}

bool parseIn(Session &ss)
{
    while (ss.in.size() - ss.inoff >= 8) {
        uint32_t type, len;
        std::memcpy(&type, ss.in.data() + ss.inoff, 4);
        std::memcpy(&len, ss.in.data() + ss.inoff + 4, 4);
        type = ntohl(type);
        len = ntohl(len);
        if (len > kMaxFrameBytes) return false;
        if (ss.in.size() - ss.inoff - 8 < len) break;
        if (!handleFrame(ss, type, ss.in.data() + ss.inoff + 8, len))
            return false;
        ss.inoff += 8 + len;
    }
    if (ss.inoff > 0 &&
        (ss.inoff > 1024 * 1024 || ss.inoff == ss.in.size())) {
        ss.in.erase(ss.in.begin(), ss.in.begin() + (ptrdiff_t)ss.inoff);
        ss.inoff = 0;
    }
    return true;
}

void pollLocal(Session &ss)
{
    const uint64_t seq = localClipboardSequence();
    bool read = true;
    if (seq != 0) {
        if (ss.have_seq && seq == ss.last_seq) read = false;
        ss.last_seq = seq;
        ss.have_seq = true;
    }
    if (!read) return;

    LocalClip lc;
    if (!readLocalClip(lc) || lc.kind == ClipKind::None) return;

    const uint64_t sig = clipSignature(lc);
    if (!ss.have_sig) {
        ss.have_sig = true;
        ss.last_sig = sig;
        return;
    }
    if (sig == ss.last_sig) {
        ss.suppress_files_once = false;
        return;
    }
    if (ss.suppress_files_once &&
        lc.kind == ClipKind::Files) {
        ss.suppress_files_once = false;
        ss.last_sig = sig;
        return;
    }
    ss.suppress_files_once = false;

    if (lc.kind == ClipKind::Files) {
        if (ss.outg.active || ss.inc.active) return;   /* retry next poll */
        startOutgoing(ss, lc, sig);
        ss.last_sig = sig;
        ss.have_sig = true;
        return;
    }
    if (lc.kind == ClipKind::Text) {
        /* A zero-length TEXT frame is a protocol error on the peer; skip it
         * (only remember the signature so the next change still sends). */
        if (lc.text.empty() || lc.text.size() > CLIPBOARD_MAX_TEXT_BYTES) {
            ss.last_sig = sig;
            ss.have_sig = true;
            return;
        }
        if (queueFrame(ss, kFrameText, lc.text.data(), lc.text.size())) {
            ss.last_sig = sig;
            ss.have_sig = true;
        }
    } else {
        const uint32_t t = (lc.kind == ClipKind::ImageBmp) ? kFrameImageBmp
                                                          : kFrameImagePng;
        if (queueFrame(ss, t, lc.image.data(), lc.image.size())) {
            ss.last_sig = sig;
            ss.have_sig = true;
        }
    }
}

void runPeer(clip_sock_t s, const std::atomic<bool> &keep,
             const PeerGate &gate)
{
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    if (!setNonBlocking(s)) return;

    Session ss;
    ss.sock = s;
    ss.keep = &keep;
    ss.gate = gate;
    ss.next_poll = nowMs() + 200;

    while (keep.load() && gateOpen(gate)) {
        if (!flushOut(ss)) break;
        const int wait = (ss.out.size() > ss.outoff) ? 10 : 80;
        const int act = selectReadable(s, wait);
        if (act > 0) {
            if (!readIn(ss)) break;
            if (!parseIn(ss)) break;
        } else if (act < 0) {
            break;
        }
        pumpOutgoing(ss);

        const int64_t now = nowMs();
        if (now >= ss.next_poll) {
            ss.next_poll = now + 350;
            pollLocal(ss);
        }
    }

    abortIncoming(ss, true);
    cancelOutgoing(ss);
}

/* ── service status ────────────────────────────────────────────────────── */
std::atomic<int> g_svc_state{0};
std::atomic<int> g_svc_stage{0};
std::atomic<int> g_svc_err{0};

clip_sock_t listenSocket(int &stage, int &err)
{
    stage = 1;
    clip_sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == kClipInvalid) {
        err = lastSockError();
        return kClipInvalid;
    }
#ifdef _WIN32
    /* Windows SO_REUSEADDR lets another local process bind the same port and
     * shadow or hijack the service; require exclusive ownership. */
    BOOL exclusive = TRUE;
    if (setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                   (const char *)&exclusive, sizeof(exclusive)) != 0) {
        err = lastSockError();
        closeSock(s);
        return kClipInvalid;
    }
#else
    const int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
#endif

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)CLIPBOARD_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;
    stage = 3;
    if (bind(s, (sockaddr *)&addr, sizeof(addr)) != 0) {
        err = lastSockError();
        closeSock(s);
        return kClipInvalid;
    }
    stage = 4;
    if (listen(s, 4) != 0) {
        err = lastSockError();
        closeSock(s);
        return kClipInvalid;
    }
    return s;
}

struct ServiceGateCtx {
    const ClipTargetAuth *auth = nullptr;
    std::string ip;
};

bool serviceAllowed(void *ctx)
{
    ServiceGateCtx *g = static_cast<ServiceGateCtx *>(ctx);
    if (!g->auth || !g->auth->peer_allowed) return false;
    return g->auth->peer_allowed(g->ip.c_str(), g->auth->ctx);
}

} // namespace

ClipStartupStatus clipServiceStatus()
{
    ClipStartupStatus st;
    st.state = g_svc_state.load();
    st.stage = g_svc_stage.load();
    st.error_code = g_svc_err.load();
    st.port = (uint16_t)CLIPBOARD_PORT;
    return st;
}

void clipServiceRun(std::atomic<bool> &running, const ClipTargetAuth *auth)
{
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    int stage = 0, err = 0;
    g_svc_stage.store(0);
    const clip_sock_t srv = listenSocket(stage, err);
    if (srv == kClipInvalid) {
        g_svc_stage.store(stage);
        g_svc_err.store(err);
        g_svc_state.store(-1);
        return;
    }
    g_svc_stage.store(4);
    g_svc_state.store(1);

    while (running.load()) {
        const int act = selectReadable(srv, 250);
        if (act <= 0) continue;

        sockaddr_in cli = {};
        clip_socklen_t cli_len = (clip_socklen_t)sizeof(cli);
        clip_sock_t c = accept(srv, (sockaddr *)&cli, &cli_len);
        if (c == kClipInvalid) continue;
        setSockTimeouts(c, 4000, 10000);

        const std::string ip = ipv4Text(cli);
        ClipHello hello = {};
        const bool read_ok = recvExact(c, &hello, sizeof(hello), running);

        uint32_t status = CLIP_ERR_DENIED;
        if (!read_ok || ntohl(hello.magic) != CLIPBOARD_MAGIC ||
            ntohl(hello.version) != CLIPBOARD_VERSION) {
            status = CLIP_ERR_VERSION;
        } else if (!auth ||
                   auth->enabled.load(std::memory_order_relaxed) == 0) {
            status = CLIP_ERR_DISABLED;
        } else if (auth->peer_allowed &&
                   auth->peer_allowed(ip.c_str(), auth->ctx)) {
            status = CLIP_OK;
        }

        ClipReply reply = {};
        reply.magic = htonl(CLIPBOARD_MAGIC);
        reply.version = htonl(CLIPBOARD_VERSION);
        reply.status = htonl(status);
        const bool replied = sendExact(c, &reply, sizeof(reply), running);

        if (replied && status == CLIP_OK) {
            mivaraStatWrite("[clip] peer " + ip + " connected");
            ServiceGateCtx gctx;
            gctx.auth = auth;
            gctx.ip = ip;
            PeerGate gate;
            gate.enabled = &auth->enabled;
            gate.allowed = serviceAllowed;
            gate.ctx = &gctx;
            runPeer(c, running, gate);
            mivaraStatWrite("[clip] peer " + ip + " disconnected");
        }
        closeSock(c);
    }
    closeSock(srv);
    g_svc_state.store(-1);
}

/* ── client ────────────────────────────────────────────────────────────── */
struct ClipClient::Impl {
    std::string ip;
    uint16_t port = (uint16_t)CLIPBOARD_PORT;
    const std::atomic<bool> *running = nullptr;
    const std::atomic<int> *enabled = nullptr;
    std::atomic<bool> keep{true};
    std::mutex mtx;
    clip_sock_t sock = kClipInvalid;
    std::thread thread;
};

namespace {

void clientLoop(ClipClient::Impl *im)
{
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    int backoff = 500;
    while (im->keep.load() && im->running->load()) {
        if (im->enabled->load(std::memory_order_relaxed) == 0) {
            sleepWhile(im->keep, im->running, 200);
            backoff = 500;
            continue;
        }

        clip_sock_t s = connectTo(im->ip.c_str(), im->port, im->keep, 1500);
        if (s == kClipInvalid) {
            sleepWhile(im->keep, im->running, backoff);
            backoff = std::min(backoff * 2, 5000);
            continue;
        }
        setSockTimeouts(s, 5000, 10000);
        {
            std::lock_guard<std::mutex> lk(im->mtx);
            im->sock = s;
        }

        ClipHello hello = {};
        hello.magic = htonl(CLIPBOARD_MAGIC);
        hello.version = htonl(CLIPBOARD_VERSION);
        ClipReply reply = {};
        bool ok = sendExact(s, &hello, sizeof(hello), im->keep);
        if (ok) ok = recvExact(s, &reply, sizeof(reply), im->keep);
        const uint32_t status = ok ? ntohl(reply.status) : 0xFFFFFFFFu;

        if (ok && ntohl(reply.magic) == CLIPBOARD_MAGIC &&
            ntohl(reply.version) == CLIPBOARD_VERSION && status == CLIP_OK) {
            backoff = 500;
            mivaraStatWrite("[clip] connected to " + im->ip + ":" +
                            std::to_string(im->port));
            PeerGate gate;
            gate.enabled = im->enabled;
            gate.allowed = nullptr;
            gate.ctx = nullptr;
            runPeer(s, im->keep, gate);
            mivaraStatWrite("[clip] clipboard link closed");
        }

        {
            std::lock_guard<std::mutex> lk(im->mtx);
            if (im->sock == s) im->sock = kClipInvalid;
        }
        closeSock(s);

        if (im->keep.load() && im->running->load()) {
            sleepWhile(im->keep, im->running, backoff);
            backoff = std::min(backoff * 2, 5000);
        }
    }
}

} // namespace

ClipClient::~ClipClient()
{
    stop();
}

void ClipClient::start(const std::string &ip, uint16_t port,
                       const std::atomic<bool> &running,
                       const std::atomic<int> &enabled)
{
    stop();
    Impl *im = new Impl();
    im->ip = ip;
    im->port = port;
    im->running = &running;
    im->enabled = &enabled;
    impl_ = im;
    im->thread = std::thread(clientLoop, im);
}

void ClipClient::stop()
{
    Impl *im = impl_;
    if (!im) return;
    impl_ = nullptr;
    im->keep.store(false);
    {
        std::lock_guard<std::mutex> lk(im->mtx);
        if (im->sock != kClipInvalid) {
#ifdef _WIN32
            shutdown(im->sock, SD_BOTH);
#else
            shutdown(im->sock, SHUT_RDWR);
#endif
        }
    }
    if (im->thread.joinable()) im->thread.join();
    delete im;
}
