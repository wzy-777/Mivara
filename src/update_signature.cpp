/**
 * UPDATE_SIGNATURE.CPP – Ed25519 verification for the signed update manifest
 *
 * The pinned public key(s) live in update_pubkey.h (public material only; the
 * secret key stays offline). The signature envelope is minisign's primary
 * signature blob: two algorithm bytes ("Ed"), an 8-byte key id and a 64-byte
 * Ed25519 signature, base64-encoded on its own line. "ED" is minisign's
 * prehashed Ed25519ph variant and is rejected: the release tool signs the raw
 * manifest bytes with plain Ed25519 ("Ed"), which TweetNaCl verifies.
 */
#include "update_signature.h"
#include "update_pubkey.h"

extern "C" {
#include "tweetnacl.h"
}

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

struct ParsedSignature {
    unsigned char key_id[8] = {0};
    unsigned char sig[64] = {0};
};

struct ParsedKey {
    unsigned char key_id[8] = {0};
    unsigned char key[32] = {0};
};

int b64Value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

bool b64Decode(const std::string &in, std::string &out)
{
    if (in.empty() || in.size() % 4 != 0 || in.size() > 4096) return false;
    size_t pad = 0;
    if (in[in.size() - 1] == '=') pad++;
    if (in[in.size() - 2] == '=') pad++;
    if (pad > 2) return false;
    out.clear();
    out.reserve(in.size() / 4 * 3);
    for (size_t i = 0; i < in.size(); i += 4) {
        int v[4] = {0, 0, 0, 0};
        for (int j = 0; j < 4; j++) {
            const char c = in[i + j];
            if (c == '=') {
                if (i + 4 != in.size() || (size_t)j < 4 - pad) return false;
                continue;
            }
            v[j] = b64Value(c);
            if (v[j] < 0) return false;
        }
        out.push_back((char)((v[0] << 2) | (v[1] >> 4)));
        if (in[i + 2] != '=')
            out.push_back((char)(((v[1] & 0x0f) << 4) | (v[2] >> 2)));
        if (in[i + 3] != '=')
            out.push_back((char)(((v[2] & 0x03) << 6) | v[3]));
    }
    return true;
}

/* Accept the primary signature line from either our two-line envelope or a
 * full minisign file. Comment/trusted-comment lines fail base64 and are
 * skipped; the first 74-byte blob is the primary signature. */
bool parseSignature(const std::string &text, ParsedSignature &out,
                    const char **err)
{
    size_t pos = 0;
    bool saw_unsupported = false;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                                 line.back() == '\t'))
            line.pop_back();
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.erase(line.begin());
        if (line.empty()) continue;
        std::string raw;
        if (!b64Decode(line, raw) || raw.size() != 74) continue;
        if (raw[0] == 'E' && raw[1] == 'D') { saw_unsupported = true; continue; }
        if (raw[0] != 'E' || raw[1] != 'd') continue;
        memcpy(out.key_id, raw.data() + 2, 8);
        memcpy(out.sig, raw.data() + 10, 64);
        return true;
    }
    *err = saw_unsupported ? "signature_unsupported" : "signature_bad";
    return false;
}

bool parsePublicKey(const std::string &b64, ParsedKey &out)
{
    std::string raw;
    if (!b64Decode(b64, raw) || raw.size() != 42) return false;
    if (raw[0] != 'E' || raw[1] != 'd') return false;
    memcpy(out.key_id, raw.data() + 2, 8);
    memcpy(out.key, raw.data() + 10, 32);
    return true;
}

bool verifyWithKey(const ParsedSignature &s, const ParsedKey &k,
                   const std::string &message)
{
    std::vector<unsigned char> sm(64 + message.size());
    memcpy(sm.data(), s.sig, 64);
    if (!message.empty())
        memcpy(sm.data() + 64, message.data(), message.size());
    std::vector<unsigned char> out(message.size() + 64);
    unsigned long long mlen = 0;
    if (crypto_sign_open(out.data(), &mlen, sm.data(), sm.size(), k.key) != 0)
        return false;
    return mlen == (unsigned long long)message.size();
}

bool verifyAnyKey(const ParsedSignature &s, const std::string &message,
                  const char **err)
{
    bool configured = false;
    for (int i = 0; i < kUpdatePubKeyCount; i++) {
        const char *b64 = kUpdatePubKeys[i];
        if (!b64 || !*b64) continue;
        configured = true;
        ParsedKey k;
        if (!parsePublicKey(b64, k)) continue;
        if (memcmp(k.key_id, s.key_id, 8) != 0) continue;
        if (!verifyWithKey(s, k, message)) {
            *err = "signature_invalid";
            return false;
        }
        return true;
    }
    *err = configured ? "signature_key" : "signature_no_key";
    return false;
}

} // namespace

bool updateSignatureVerify(const std::string &message,
                           const std::string &sigFile, const char **err)
{
    if (sigFile.empty()) { *err = "signature_missing"; return false; }
    ParsedSignature s;
    if (!parseSignature(sigFile, s, err)) return false;
    return verifyAnyKey(s, message, err);
}

bool updateSignatureVerifyWithKey(const std::string &message,
                                  const std::string &sigFile,
                                  const std::string &pubkeyB64,
                                  const char **err)
{
    if (sigFile.empty()) { *err = "signature_missing"; return false; }
    ParsedSignature s;
    if (!parseSignature(sigFile, s, err)) return false;
    ParsedKey k;
    if (!parsePublicKey(pubkeyB64, k)) { *err = "signature_key"; return false; }
    if (memcmp(k.key_id, s.key_id, 8) != 0) { *err = "signature_key"; return false; }
    if (!verifyWithKey(s, k, message)) { *err = "signature_invalid"; return false; }
    return true;
}
