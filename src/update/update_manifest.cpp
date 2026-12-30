/**
 * UPDATE_MANIFEST.CPP – strict parser for the signed latest.json
 *
 * The signature is checked over the raw bytes before this parser runs, so the
 * input is authentic; the parser still enforces the schema and the URL policy
 * because a valid signature only says who wrote it. Unknown keys are ignored
 * for forward compatibility. Duplicate keys, trailing data, floats, control
 * characters and oversized values are rejected.
 */
#include "update_manifest.h"
#include "update.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace {

const size_t kMaxJsonSize = 64 * 1024;
const size_t kMaxString = 8 * 1024;
const size_t kMaxNotes = 4 * 1024;
const size_t kMaxUrl = 2048;
const size_t kMaxDepth = 8;
const size_t kMaxItems = 64;
const long long kMaxAssetSize = 512LL * 1024 * 1024;

std::string lowerAscii(std::string s)
{
    for (char &c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string stripV(const std::string &v)
{
    return (!v.empty() && (v[0] == 'v' || v[0] == 'V')) ? v.substr(1) : v;
}

bool validTagChars(const std::string &tag)
{
    if (tag.size() < 3 || tag.size() > 40) return false;
    for (char c : tag)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_'))
            return false;
    return true;
}

bool endsWithHost(const std::string &h, const std::string &suf)
{
    return h.size() > suf.size() &&
           h.compare(h.size() - suf.size(), suf.size(), suf) == 0;
}

bool hostAllowedName(const std::string &h)
{
    return updateGithubHostAllowed(h) || updateGiteeHostAllowed(h) ||
           updateSiteHostAllowed(h);
}

struct JVal {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    long long num = 0;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;
};

struct JParser {
    const std::string &s;
    size_t i = 0;
    bool ok = true;

    explicit JParser(const std::string &in) : s(in) {}

    void ws()
    {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' ||
                                s[i] == '\r' || s[i] == '\n'))
            i++;
    }

    bool eat(char c)
    {
        ws();
        if (i < s.size() && s[i] == c) { i++; return true; }
        return false;
    }

    bool parseHex4(unsigned &v)
    {
        if (i + 4 > s.size()) return false;
        v = 0;
        for (int k = 0; k < 4; k++) {
            char c = s[i++];
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else return false;
            v = (v << 4) | (unsigned)d;
        }
        return true;
    }

    static void appendUtf8(std::string &out, unsigned cp)
    {
        if (cp <= 0x7f) {
            out.push_back((char)cp);
        } else if (cp <= 0x7ff) {
            out.push_back((char)(0xc0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3f)));
        } else if (cp <= 0xffff) {
            out.push_back((char)(0xe0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back((char)(0x80 | (cp & 0x3f)));
        } else {
            out.push_back((char)(0xf0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3f)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back((char)(0x80 | (cp & 0x3f)));
        }
    }

    bool parseString(std::string &out)
    {
        if (!eat('"')) return false;
        out.clear();
        while (i < s.size()) {
            unsigned char c = (unsigned char)s[i++];
            if (c == '"') return true;
            if (c < 0x20) return false;
            if (c != '\\') {
                if (out.size() >= kMaxString) return false;
                out.push_back((char)c);
                continue;
            }
            if (i >= s.size()) return false;
            const char e = s[i++];
            switch (e) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                unsigned cp = 0;
                if (!parseHex4(cp)) return false;
                if (cp >= 0xd800 && cp <= 0xdbff) {
                    if (i + 2 > s.size() || s[i] != '\\' || s[i + 1] != 'u')
                        return false;
                    i += 2;
                    unsigned lo = 0;
                    if (!parseHex4(lo) || lo < 0xdc00 || lo > 0xdfff)
                        return false;
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                } else if (cp >= 0xdc00 && cp <= 0xdfff) {
                    return false;
                }
                if (out.size() + 4 > kMaxString) return false;
                appendUtf8(out, cp);
                break;
            }
            default:
                return false;
            }
            if (out.size() > kMaxString) return false;
        }
        return false;
    }

    bool parseNumber(JVal &v)
    {
        const size_t start = i;
        if (i < s.size() && s[i] == '-') i++;
        if (i + 1 < s.size() && s[i] == '0' &&
            s[i + 1] >= '0' && s[i + 1] <= '9')
            return false;   /* JSON forbids leading zeroes */
        const size_t digits = i;
        long long n = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            const int d = s[i] - '0';
            if (n > (9223372036854775807LL - d) / 10) return false;
            n = n * 10 + d;
            i++;
        }
        if (i == digits) return false;
        if (i < s.size() && (s[i] == '.' || s[i] == 'e' || s[i] == 'E' ||
                             s[i] == '+' || s[i] == '-'))
            return false;
        v.type = JVal::Num;
        v.num = (s[start] == '-') ? -n : n;
        return true;
    }

    bool literal(const char *word)
    {
        const size_t n = strlen(word);
        if (s.compare(i, n, word) != 0) return false;
        i += n;
        return true;
    }

    bool parseValue(JVal &v, int depth)
    {
        if (depth > (int)kMaxDepth) return false;
        ws();
        if (i >= s.size()) return false;
        const char c = s[i];
        if (c == '{') {
            i++;
            v.type = JVal::Obj;
            ws();
            if (eat('}')) return true;
            for (;;) {
                std::string key;
                if (!parseString(key)) return false;
                for (const auto &kv : v.obj)
                    if (kv.first == key) return false;   /* duplicate */
                if (v.obj.size() >= kMaxItems) return false;
                if (!eat(':')) return false;
                JVal child;
                if (!parseValue(child, depth + 1)) return false;
                v.obj.emplace_back(std::move(key), std::move(child));
                ws();
                if (eat('}')) return true;
                if (!eat(',')) return false;
            }
        }
        if (c == '[') {
            i++;
            v.type = JVal::Arr;
            ws();
            if (eat(']')) return true;
            for (;;) {
                if (v.arr.size() >= kMaxItems) return false;
                JVal child;
                if (!parseValue(child, depth + 1)) return false;
                v.arr.push_back(std::move(child));
                ws();
                if (eat(']')) return true;
                if (!eat(',')) return false;
            }
        }
        if (c == '"') {
            v.type = JVal::Str;
            return parseString(v.str);
        }
        if (c == 't') { v.type = JVal::Bool; v.b = true; return literal("true"); }
        if (c == 'f') { v.type = JVal::Bool; v.b = false; return literal("false"); }
        if (c == 'n') { v.type = JVal::Null; return literal("null"); }
        if (c == '-' || (c >= '0' && c <= '9')) return parseNumber(v);
        return false;
    }

    bool parseRoot(JVal &v)
    {
        if (!parseValue(v, 0)) return false;
        ws();
        return i == s.size();
    }
};

const JVal *get(const JVal &o, const char *key)
{
    if (o.type != JVal::Obj) return nullptr;
    for (const auto &kv : o.obj)
        if (kv.first == key) return &kv.second;
    return nullptr;
}

bool getString(const JVal &o, const char *key, std::string &out, bool required,
               std::string &why)
{
    const JVal *v = get(o, key);
    if (!v) {
        if (required) why = std::string("missing ") + key;
        return !required;
    }
    if (v->type != JVal::Str) { why = std::string("bad type ") + key; return false; }
    out = v->str;
    return true;
}

bool getNumber(const JVal &o, const char *key, long long &out, bool required,
               std::string &why)
{
    const JVal *v = get(o, key);
    if (!v) {
        if (required) why = std::string("missing ") + key;
        return !required;
    }
    if (v->type != JVal::Num) { why = std::string("bad type ") + key; return false; }
    out = v->num;
    return true;
}

bool urlOk(const std::string &url, std::string &why)
{
    if (url.size() > kMaxUrl) { why = "url too long"; return false; }
    for (unsigned char c : url)
        if (c <= 0x20 || c == 0x7f) { why = "url control char"; return false; }
    if (!updateUrlAllowed(url)) { why = "url host/scheme"; return false; }
    return true;
}

bool parsePlatforms(const JVal &root, UpdateManifest &out, std::string &why)
{
    const JVal *plats = get(root, "platforms");
    if (!plats || plats->type != JVal::Obj) {
        why = "missing platforms";
        return false;
    }
    if (plats->obj.empty() || plats->obj.size() > 16) {
        why = "platform count";
        return false;
    }
    for (const auto &kv : plats->obj) {
        const std::string &name = kv.first;
        if (name.empty() || name.size() > 32) { why = "platform name"; return false; }
        for (char c : name)
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_')) {
                why = "platform name chars";
                return false;
            }
        const JVal &pv = kv.second;
        if (pv.type != JVal::Obj) { why = "platform type"; return false; }

        UpdateManifestAsset a;
        const JVal *urls = get(pv, "urls");
        const JVal *url = get(pv, "url");
        if (urls) {
            if (urls->type != JVal::Arr || urls->arr.empty() || urls->arr.size() > 4) {
                why = "platform urls";
                return false;
            }
            for (const JVal &u : urls->arr) {
                if (u.type != JVal::Str) { why = "platform url type"; return false; }
                if (!urlOk(u.str, why)) return false;
                a.urls.push_back(u.str);
            }
        } else if (url) {
            if (url->type != JVal::Str) { why = "platform url type"; return false; }
            if (!urlOk(url->str, why)) return false;
            a.urls.push_back(url->str);
        } else {
            why = "missing platform url";
            return false;
        }

        if (!getString(pv, "sha256", a.sha256, true, why)) return false;
        if (a.sha256.size() != 64) { why = "sha256 length"; return false; }
        for (char c : a.sha256)
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                  (c >= 'A' && c <= 'F'))) {
                why = "sha256 chars";
                return false;
            }
        a.sha256 = lowerAscii(a.sha256);

        if (!getNumber(pv, "size", a.size, true, why)) return false;
        if (a.size <= 0 || a.size > kMaxAssetSize) { why = "size range"; return false; }

        out.platforms.emplace(name, std::move(a));
    }
    return true;
}

} // namespace

bool updateGithubHostAllowed(const std::string &h)
{
    return h == "github.com" || endsWithHost(h, ".githubusercontent.com");
}

/* Gitee serves raw repository files through raw.giteeusercontent.com after a
 * 302 from gitee.com; release attachments redirect inside the same
 * infrastructure, so the Gitee-controlled domains are the allow-list. */
bool updateGiteeHostAllowed(const std::string &h)
{
    return h == "gitee.com" || endsWithHost(h, ".gitee.com") ||
           endsWithHost(h, ".giteeusercontent.com");
}

bool updateSiteHostAllowed(const std::string &h)
{
    return h == "mivara.link" || h == "www.mivara.link";
}

bool updateUrlAllowed(const std::string &url, std::string *host)
{
    if (url.compare(0, 8, "https://") != 0) return false;
    const char *auth = url.c_str() + 8;
    size_t al = 0;
    while (auth[al] && auth[al] != '/' && auth[al] != '?' && auth[al] != '#' &&
           al < 255)
        al++;
    const std::string authority(auth, al);
    if (authority.empty() || authority.find('@') != std::string::npos)
        return false;
    const size_t colon = authority.rfind(':');
    std::string h = colon == std::string::npos ? authority
                                               : authority.substr(0, colon);
    if (colon != std::string::npos) {
        const std::string port = authority.substr(colon + 1);
        if (port.empty() || port.size() > 5 ||
            port.find_first_not_of("0123456789") != std::string::npos)
            return false;
        const long p = strtol(port.c_str(), nullptr, 10);
        if (p < 1 || p > 65535) return false;
    }
    h = lowerAscii(h);
    if (!hostAllowedName(h)) return false;
    if (host) *host = h;
    return true;
}

bool updateManifestParse(const std::string &json, UpdateManifest &out,
                         std::string &why)
{
    why.clear();
    out = UpdateManifest{};
    if (json.empty() || json.size() > kMaxJsonSize) {
        why = "manifest size";
        return false;
    }
    JVal root;
    JParser p(json);
    if (!p.parseRoot(root) || root.type != JVal::Obj) {
        why = "json syntax";
        return false;
    }

    long long schema = 0;
    if (!getNumber(root, "schema", schema, true, why)) return false;
    if (schema != 1) { why = "schema"; return false; }
    out.schema = 1;

    std::string version;
    if (!getString(root, "version", version, true, why)) return false;
    version = stripV(version);
    if (!updateVersionValid(version) || !validTagChars(version)) {
        why = "manifest version";
        return false;
    }
    out.version = version;

    std::string tag;
    if (!getString(root, "tag", tag, true, why)) return false;
    tag = stripV(tag);
    if (!validTagChars(tag) || tag != version) {
        why = "manifest tag";
        return false;
    }
    out.tag = "v" + version;

    if (!getString(root, "pub_date", out.pub_date, false, why)) return false;
    if (out.pub_date.size() > 64) { why = "pub_date"; return false; }

    if (!getString(root, "min_supported", out.min_supported, false, why))
        return false;
    if (!out.min_supported.empty()) {
        out.min_supported = stripV(out.min_supported);
        if (!updateVersionValid(out.min_supported) ||
            !validTagChars(out.min_supported)) {
            why = "min_supported";
            return false;
        }
        if (updateVersionGreater(out.min_supported, version)) {
            why = "min_supported > version";
            return false;
        }
    }

    if (!getString(root, "page", out.page, false, why)) return false;
    if (!out.page.empty()) {
        if (out.page.size() > kMaxUrl || !updateUrlAllowed(out.page)) {
            why = "page url";
            return false;
        }
    }

    if (!getString(root, "notes", out.notes, false, why)) return false;
    if (out.notes.size() > kMaxNotes) { why = "notes size"; return false; }

    if (!parsePlatforms(root, out, why)) return false;
    return true;
}

bool updateManifestAsset(const UpdateManifest &m, const std::string &platform,
                         UpdateManifestAsset &out)
{
    const auto it = m.platforms.find(platform);
    if (it == m.platforms.end()) return false;
    out = it->second;
    return true;
}
