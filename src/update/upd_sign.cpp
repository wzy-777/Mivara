/**
 * UPD_SIGN.CPP – maintainer-only Ed25519 signing tool for latest.json
 *
 * Never linked into the GUI. Built by `make sign-tool`:
 *
 *   bin/upd_sign keygen <secret-key-file> [src/update/update_pubkey.h]
 *   bin/upd_sign pubkey <secret-key-file>
 *   bin/upd_sign sign   <secret-key-file> <latest.json> <latest.json.minisig>
 *
 * The secret key file is 64 bytes of TweetNaCl secret key as 128 hex chars,
 * created 0600. Keep it offline (default ~/.config/mivara/update-signing.key);
 * never commit it. The public key header contains only the 42-byte public
 * blob, base64-encoded, and is safe to commit.
 *
 * The signature file is the minisign primary-signature envelope:
 *   untrusted comment: Mivara update signature v1
 *   base64("Ed" | key id[8] | Ed25519 signature[64])
 */
#include "auth.h"
#include "update_signature.h"

extern "C" {
#include "tweetnacl.h"
}

#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#ifndef _WIN32
#  include <cerrno>
#  include <cstdlib>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#else
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace {

const size_t kMaxMessage = 64 * 1024;

const char kB64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string b64Encode(const unsigned char *p, size_t n)
{
    std::string out;
    out.reserve((n + 2) / 3 * 4);
    for (size_t i = 0; i < n; i += 3) {
        const unsigned v = (unsigned)p[i] << 16 |
                           (i + 1 < n ? (unsigned)p[i + 1] << 8 : 0) |
                           (i + 2 < n ? (unsigned)p[i + 2] : 0);
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back(i + 1 < n ? kB64[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < n ? kB64[v & 63] : '=');
    }
    return out;
}

int hexVal(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string hexEncode(const unsigned char *p, size_t n)
{
    static const char *hx = "0123456789abcdef";
    std::string out;
    out.reserve(n * 2);
    for (size_t i = 0; i < n; i++) {
        out.push_back(hx[p[i] >> 4]);
        out.push_back(hx[p[i] & 15]);
    }
    return out;
}

bool hexDecode(const std::string &s, unsigned char *out, size_t n)
{
    if (s.size() != n * 2) return false;
    for (size_t i = 0; i < n; i++) {
        const int a = hexVal(s[i * 2]);
        const int b = hexVal(s[i * 2 + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (unsigned char)((a << 4) | b);
    }
    return true;
}

bool readFile(const std::string &path, std::string &out, size_t max)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f),
               std::istreambuf_iterator<char>());
    return (bool)f && out.size() <= max;
}

#if !defined(_WIN32)
static bool writeFdAll(int fd, const std::string &data)
{
    const char *p = data.data();
    size_t left = data.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        p += n;
        left -= (size_t)n;
    }
    return true;
}

static mode_t usualCreateMode()
{
    const mode_t mask = ::umask(0);
    ::umask(mask);
    return (mode_t)(0666 & ~mask);
}
#else
static std::wstring widenPath(const std::string &s)
{
    if (s.empty()) return std::wstring();
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    int n = MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) {
        cp = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return std::wstring();
    std::wstring out((size_t)n, L'\0');
    if (MultiByteToWideChar(cp, flags, s.data(), (int)s.size(), &out[0], n) <= 0)
        return std::wstring();
    return out;
}

static bool writeHandleAll(HANDLE h, const std::string &data)
{
    const char *p = data.data();
    size_t left = data.size();
    while (left > 0) {
        const DWORD want = (DWORD)(left > 0x10000 ? 0x10000 : left);
        DWORD wrote = 0;
        if (!WriteFile(h, p, want, &wrote, nullptr) || wrote == 0)
            return false;
        p += wrote;
        left -= wrote;
    }
    return true;
}

/* Restrictive DACL granting only the current user full control. Used for the
 * exclusive secret-key creation so inherited/umask permissions never expose
 * the key. */
static bool ownerOnlySecurity(SECURITY_ATTRIBUTES &sa,
                              std::vector<unsigned char> &acl,
                              std::vector<unsigned char> &sd)
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok))
        return false;
    DWORD need = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &need);
    if (need == 0) {
        CloseHandle(tok);
        return false;
    }
    std::vector<unsigned char> tbuf(need);
    const BOOL got =
        GetTokenInformation(tok, TokenUser, tbuf.data(), need, &need);
    CloseHandle(tok);
    if (!got) return false;
    const TOKEN_USER *tu = reinterpret_cast<const TOKEN_USER *>(tbuf.data());
    const DWORD sidLen = GetLengthSid(tu->User.Sid);
    const DWORD aclSize = (DWORD)(sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) -
                                  sizeof(DWORD) + sidLen);
    acl.assign(aclSize, 0);
    if (!InitializeAcl(reinterpret_cast<PACL>(acl.data()), aclSize,
                       ACL_REVISION))
        return false;
    if (!AddAccessAllowedAce(reinterpret_cast<PACL>(acl.data()), ACL_REVISION,
                             FILE_ALL_ACCESS, tu->User.Sid))
        return false;
    sd.assign(sizeof(SECURITY_DESCRIPTOR), 0);
    PSECURITY_DESCRIPTOR psd =
        reinterpret_cast<PSECURITY_DESCRIPTOR>(sd.data());
    if (!InitializeSecurityDescriptor(psd, SECURITY_DESCRIPTOR_REVISION))
        return false;
    if (!SetSecurityDescriptorDacl(psd, TRUE,
                                   reinterpret_cast<PACL>(acl.data()), FALSE))
        return false;
    sa.nLength = sizeof(SECURITY_ATTRIBUTES);
    sa.lpSecurityDescriptor = psd;
    sa.bInheritHandle = FALSE;
    return true;
}
#endif

bool writeFile(const std::string &path, const std::string &data, bool exclusive)
{
#if defined(_WIN32)
    const std::wstring wpath = widenPath(path);
    if (wpath.empty()) return false;
    if (exclusive) {
        SECURITY_ATTRIBUTES sa;
        std::vector<unsigned char> acl, sd;
        if (!ownerOnlySecurity(sa, acl, sd)) return false;
        HANDLE h = CreateFileW(
            wpath.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        bool ok = writeHandleAll(h, data);
        if (!CloseHandle(h)) ok = false;
        if (!ok) {
            DeleteFileW(wpath.c_str());
            return false;
        }
        return true;
    }
    // Non-secret outputs replace the destination atomically via a temp file.
    HANDLE h = INVALID_HANDLE_VALUE;
    std::wstring tmp;
    for (unsigned attempt = 0; attempt < 32; attempt++) {
        tmp = wpath + L".tmp." +
              std::to_wstring((unsigned long)GetCurrentProcessId()) + L"." +
              std::to_wstring(attempt);
        h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) break;
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = writeHandleAll(h, data);
    if (!CloseHandle(h)) ok = false;
    if (!ok || !MoveFileExW(tmp.c_str(), wpath.c_str(),
                            MOVEFILE_REPLACE_EXISTING |
                                MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
#else
    if (exclusive) {
        // Atomic exclusive creation with 0600 from the start: no probe/create
        // race, no symlink following, and no window where the key is readable.
        int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        const int fd = ::open(path.c_str(), flags, 0600);
        if (fd < 0) return false;
        bool ok = writeFdAll(fd, data);
        if (::close(fd) != 0) ok = false;
        if (!ok) {
            ::unlink(path.c_str());
            return false;
        }
        return true;
    }
    // Non-secret outputs replace the destination atomically via a same-dir
    // temp file; rename replaces a symlink itself instead of following it.
    std::string tmpl = path + ".tmp.XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const int fd = ::mkstemp(buf.data());
    if (fd < 0) return false;
    const std::string tmpPath(buf.data());
    bool ok = writeFdAll(fd, data);
    if (ok && ::fchmod(fd, usualCreateMode()) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok || ::rename(tmpPath.c_str(), path.c_str()) != 0) {
        ::unlink(tmpPath.c_str());
        return false;
    }
    return true;
#endif
}

bool readSecret(const std::string &path, unsigned char sk[64])
{
    std::string hex;
    if (!readFile(path, hex, 256)) return false;
    while (!hex.empty() && (hex.back() == '\n' || hex.back() == '\r' ||
                            hex.back() == ' '))
        hex.pop_back();
    return hexDecode(hex, sk, 64);
}

std::string publicBlob(const unsigned char sk[64])
{
    unsigned char hash[64];
    crypto_hash(hash, sk + 32, 32);
    unsigned char blob[42];
    blob[0] = 'E';
    blob[1] = 'd';
    memcpy(blob + 2, hash, 8);
    memcpy(blob + 10, sk + 32, 32);
    return b64Encode(blob, sizeof(blob));
}

std::string headerFor(const std::string &pubB64)
{
    std::string s;
    s += "/**\n";
    s += " * UPDATE_PUBKEY.H – pinned Ed25519 public key(s) for the signed update manifest\n";
    s += " *\n";
    s += " * GENERATED by scripts/release/update-keygen.sh / bin/upd_sign keygen.\n";
    s += " * Only public keys belong here. The secret key is never committed; the\n";
    s += " * release tool reads it from MIVARA_UPDATE_KEY (default\n";
    s += " * ~/.config/mivara/update-signing.key).\n";
    s += " *\n";
    s += " * Each entry is base64 of: \"Ed\" + 8-byte key id + 32-byte public key.\n";
    s += " * Multiple keys support rotation: keep the previous key here while the new\n";
    s += " * one rolls out, and sign the transition release with the old key.\n";
    s += " *\n";
    s += " * An empty list fails closed with signature_no_key.\n";
    s += " */\n";
    s += "#ifndef MIVARA_UPDATE_PUBKEY_H\n";
    s += "#define MIVARA_UPDATE_PUBKEY_H\n\n";
    s += "static const char *const kUpdatePubKeys[] = {\n";
    s += "    \"" + pubB64 + "\",\n";
    s += "};\n";
    s += "static const int kUpdatePubKeyCount =\n";
    s += "    (int)(sizeof(kUpdatePubKeys) / sizeof(kUpdatePubKeys[0]));\n\n";
    s += "#endif\n";
    return s;
}

int usage()
{
    std::fprintf(stderr,
                 "usage:\n"
                 "  upd_sign keygen <secret-key-file> [src/update/update_pubkey.h]\n"
                 "  upd_sign pubkey <secret-key-file>\n"
                 "  upd_sign sign   <secret-key-file> <message> <signature>\n"
                 "  upd_sign verify <message> <signature>   (pinned public key)\n");
    return 2;
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 3) return usage();

    if (strcmp(argv[1], "keygen") == 0) {
        if (argc < 3 || argc > 4) return usage();
        unsigned char pk[32], sk[64];
        crypto_sign_keypair(pk, sk);
        const std::string hex = hexEncode(sk, 64) + "\n";
        if (!writeFile(argv[2], hex, true)) {
            std::fprintf(stderr, "refusing to overwrite %s\n", argv[2]);
            return 1;
        }
        const std::string pub = publicBlob(sk);
        unsigned char hash[64];
        crypto_hash(hash, pk, 32);
        std::printf("key_id=%s\npubkey=%s\n", hexEncode(hash, 8).c_str(),
                    pub.c_str());
        if (argc == 4 && !writeFile(argv[3], headerFor(pub), false)) {
            std::fprintf(stderr, "cannot write %s\n", argv[3]);
            return 1;
        }
        return 0;
    }

    if (strcmp(argv[1], "verify") == 0) {
        if (argc != 4) return usage();
        std::string msg, sig;
        if (!readFile(argv[2], msg, kMaxMessage) ||
            !readFile(argv[3], sig, 4096)) {
            std::fprintf(stderr, "cannot read %s / %s\n", argv[2], argv[3]);
            return 1;
        }
        const char *err = nullptr;
        const bool ok = updateSignatureVerify(msg, sig, &err);
        std::printf("verify=%d err=%s\n", (int)ok, err ? err : "-");
        return ok ? 0 : 1;
    }

    if (strcmp(argv[1], "pubkey") == 0) {
        unsigned char sk[64];
        if (!readSecret(argv[2], sk)) {
            std::fprintf(stderr, "cannot read secret key %s\n", argv[2]);
            return 1;
        }
        std::printf("%s\n", publicBlob(sk).c_str());
        return 0;
    }

    if (strcmp(argv[1], "sign") == 0) {
        if (argc != 5) return usage();
        unsigned char sk[64];
        if (!readSecret(argv[2], sk)) {
            std::fprintf(stderr, "cannot read secret key %s\n", argv[2]);
            return 1;
        }
        std::string msg;
        if (!readFile(argv[3], msg, kMaxMessage)) {
            std::fprintf(stderr, "cannot read %s (or it exceeds %zu bytes)\n",
                         argv[3], kMaxMessage);
            return 1;
        }
        std::vector<unsigned char> sm(64 + msg.size());
        unsigned long long smlen = 0;
        crypto_sign(sm.data(), &smlen, (const unsigned char *)msg.data(),
                    msg.size(), sk);
        if (smlen != 64 + msg.size()) {
            std::fprintf(stderr, "signing failed\n");
            return 1;
        }
        /* Self-check before writing: the release script must never publish a
         * signature it cannot verify with its own public key. */
        /* crypto_sign_open() writes n bytes (64 + message) into 'm'. */
        std::vector<unsigned char> check(64 + msg.size());
        unsigned long long mlen = 0;
        if (crypto_sign_open(check.data(), &mlen, sm.data(), smlen, sk + 32) != 0 ||
            mlen != msg.size()) {
            std::fprintf(stderr, "self-verification failed\n");
            return 1;
        }

        unsigned char hash[64];
        crypto_hash(hash, sk + 32, 32);
        unsigned char blob[74];
        blob[0] = 'E';
        blob[1] = 'd';
        memcpy(blob + 2, hash, 8);
        memcpy(blob + 10, sm.data(), 64);
        const std::string sig =
            "untrusted comment: Mivara update signature v1\n" +
            b64Encode(blob, sizeof(blob)) + "\n";
        if (!writeFile(argv[4], sig, false)) {
            std::fprintf(stderr, "cannot write %s\n", argv[4]);
            return 1;
        }
        return 0;
    }

    return usage();
}
