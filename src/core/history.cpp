/**
 * HISTORY.CPP - Mivara connection history persistence
 *
 * history.ini sits next to config.ini (configDir()). Line format:
 *   ip|port|name|mode|last_used_unix|use_count|dev_id
 * Newest first, capped at 20 entries. '#' comments allowed. dev_id is the
 * receiver's persistent 32-hex device id; an older 6-column line loads with
 * an empty id and falls back to ip:port matching. In the file, `name` is
 * percent-encoded (`%`, `|`, CR/LF and other control bytes) so a peer-supplied
 * name can never add columns; the in-memory HistEntry::name stays literal.
 * Only 7-column rows escape the name; legacy 6-column rows wrote it raw.
 */
#include "history.h"
#include "config.h"

#include <algorithm>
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
#  include <direct.h>
#endif

namespace {

const size_t HIST_CAP = 20;

/* Recognised wire tokens for the mode column. Anything else falls back to
 * mirror so an old/hand-edited history.ini can never break a row. */
std::string normMode(const std::string &mode)
{
    if (mode == "extend" || mode == "stitch")
        return mode;
    return "mirror";
}

std::string historyPath()
{
#ifdef _WIN32
    return configDir() + "\\history.ini";
#else
    return configDir() + "/history.ini";
#endif
}

std::string trim(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos)
        return std::string();
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::vector<std::string> splitPipe(const std::string &s)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        size_t p = s.find('|', start);
        if (p == std::string::npos) {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, p - start));
        start = p + 1;
    }
    return out;
}

bool isRealName(const std::string &name, const std::string &ip)
{
    return !name.empty() && name != ip;
}

/* 32 hex chars (normalised to lowercase), anything else = no id. */
std::string normDevId(const std::string &s)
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

/* Percent-encode the bytes that would break the pipe-separated line format
 * or the line itself. Everything else (including UTF-8) passes through. */
void appendEscaped(std::string &out, const std::string &s)
{
    static const char *hex = "0123456789ABCDEF";
    for (unsigned char c : s) {
        if (c == '%' || c == '|' || c < 0x20 || c == 0x7f) {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0f]);
        } else {
            out.push_back((char)c);
        }
    }
}

int hexDigit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Inverse of appendEscaped. Invalid escapes are kept literally so hand-edited
 * files and legacy names remain usable. */
std::string unescapeField(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hexDigit(s[i + 1]);
            const int lo = hexDigit(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back((char)((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(s[i]);
    }
    return out;
}

/* Read one line of arbitrary length (bounded by a 4096-byte cap). Oversized
 * lines are discarded whole so a long name can never be split into a bogus
 * second row. */
bool readHistoryLine(FILE *f, std::string &out)
{
    const size_t kMaxLine = 4096;
    out.clear();
    int c = 0;
    bool got = false;
    bool oversize = false;
    while ((c = fgetc(f)) != EOF) {
        got = true;
        if (c == '\n')
            break;
        if (out.size() < kMaxLine)
            out.push_back((char)c);
        else
            oversize = true;
    }
    if (!got)
        return false;
    if (oversize)
        out.clear();
    return true;
}

void writeAll(const std::vector<HistEntry> &entries)
{
    if (!configEnsureDir()) {
        fprintf(stderr, "Warning: cannot create config directory for history.ini\n");
        return;
    }

    const std::string path = historyPath();
    const std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "Warning: cannot write %s\n", tmp.c_str());
        return;
    }
    bool ok = fputs("# ip|port|name|mode|last_used_unix|use_count|dev_id\n", f) != EOF;
    for (const auto &e : entries) {
        std::string name;
        appendEscaped(name, e.name);
        if (fprintf(f, "%s|%d|%s|%s|%lld|%d|%s\n", e.ip.c_str(), e.port,
                    name.c_str(), e.mode.c_str(),
                    (long long)e.last_used_unix, e.use_count,
                    e.dev_id.c_str()) < 0)
            ok = false;
    }
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        remove(tmp.c_str());
        return;
    }
#ifdef _WIN32
    /* MoveFileEx replaces in one step; remove()+rename() would leave the old
     * history.ini deleted when the rename fails. */
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        remove(tmp.c_str());
#else
    if (rename(tmp.c_str(), path.c_str()) != 0)
        remove(tmp.c_str());
#endif
}

} // namespace

std::vector<HistEntry> historyLoad()
{
    std::vector<HistEntry> out;
    FILE *f = fopen(historyPath().c_str(), "rb");
    if (!f)
        return out;
    std::string raw;
    while (out.size() < HIST_CAP && readHistoryLine(f, raw)) {
        const std::string s = trim(raw);
        if (s.empty() || s[0] == '#')
            continue;
        const std::vector<std::string> parts = splitPipe(s);
        /* Exactly the legacy 6 columns or the current 7 columns. Extra pipes
         * are rejected rather than mis-aligning mode/time/dev_id. */
        if (parts.size() != 6 && parts.size() != 7)
            continue;
        HistEntry e;
        e.ip = trim(parts[0]);
        if (e.ip.empty())
            continue;
        e.port = atoi(parts[1].c_str());
        if (e.port <= 0 || e.port > 65535)
            continue;
        /* 7-column rows begin with appendEscaped() output; legacy 6-column
         * rows stored the name literally, so decoding them would corrupt a
         * name containing a percent sequence. Keep the old trim for those. */
        if (parts.size() == 7)
            e.name = unescapeField(parts[2]);
        else
            e.name = trim(parts[2]);
        e.mode = normMode(trim(parts[3]));
        e.last_used_unix = atoll(parts[4].c_str());
        e.use_count = atoi(parts[5].c_str());
        if (e.use_count < 1)
            e.use_count = 1;
        if (parts.size() == 7) {
            const std::string rawId = trim(parts[6]);
            if (!rawId.empty()) {
                e.dev_id = normDevId(rawId);
                if (e.dev_id.empty())
                    continue;   /* malformed id column */
            }
        }
        out.push_back(e);
    }
    fclose(f);
    return out;
}

void historyUpsert(const std::string &ip, int port, const std::string &name,
                   const std::string &mode, const std::string &dev_id)
{
    if (ip.empty() || port <= 0 || port > 65535)
        return;
    std::vector<HistEntry> entries = historyLoad();

    HistEntry fresh;
    fresh.ip = ip;
    fresh.port = port;
    fresh.name = name;
    fresh.mode = normMode(mode);
    fresh.last_used_unix = (long long)time(nullptr);
    fresh.use_count = 1;
    fresh.dev_id = normDevId(dev_id);

    /* Same device when both sides carry an id and they match; an entry with no
     * id (legacy file / older peer) still matches by address so it can adopt
     * the id. Two different non-empty ids never merge, even at the same
     * address: DHCP may have handed it to another machine. */
    const auto matches = [&](const HistEntry &e) {
        if (!fresh.dev_id.empty() && !e.dev_id.empty())
            return e.dev_id == fresh.dev_id;
        return e.ip == ip && e.port == port;
    };
    const auto absorb = [&](const HistEntry &e) {
        fresh.use_count += e.use_count;
        if (fresh.dev_id.empty()) fresh.dev_id = e.dev_id;
        /* Keep a stored real name when the new one is only the IP fallback
         * (compare against each entry's own address: a dev_id merge usually
         * carries a different IP than the stored row). */
        if (!isRealName(fresh.name, fresh.ip) && isRealName(e.name, e.ip))
            fresh.name = e.name;
    };

    std::vector<HistEntry> next;
    next.reserve(entries.size() + 1);
    for (auto &e : entries) {
        if (matches(e)) {
            absorb(e);
            continue; /* skip the old copy; fresh goes to the front */
        }
        next.push_back(e);
    }
    next.insert(next.begin(), fresh);
    if (next.size() > HIST_CAP)
        next.resize(HIST_CAP);
    writeAll(next);
}

bool historyDelete(const std::string &ip, int port, const std::string &dev_id)
{
    const std::string id = normDevId(dev_id);
    std::vector<HistEntry> entries = historyLoad();
    std::vector<HistEntry> next;
    bool removed = false;
    for (auto &e : entries) {
        if (e.ip == ip && e.port == port && e.dev_id == id) {
            removed = true;
            continue;
        }
        next.push_back(e);
    }
    if (removed)
        writeAll(next);
    return removed;
}

void historyClear()
{
    writeAll(std::vector<HistEntry>());
}
