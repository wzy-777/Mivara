/**
 * HISTORY.H - Mivara connection history (history.ini next to config.ini)
 *
 * Lines: ip|port|name|mode|last_used_unix|use_count|dev_id
 * (newest first, cap 20). dev_id is the receiver's persistent 32-hex random
 * device id (empty for entries written before it existed or peers without
 * one); entries are grouped by it so an IP change does not create a new row.
 * On disk name is percent-encoded for `%`, `|` and control bytes; HistEntry
 * values in memory/API stay the literal original strings.
 */
#ifndef MIVARA_HISTORY_H
#define MIVARA_HISTORY_H

#include <string>
#include <vector>

struct HistEntry
{
    std::string ip;
    int port = 17081;
    std::string name;              /* friendly name; empty → display falls back to ip */
    std::string mode;              /* "mirror" | "extend" | "stitch" */
    long long last_used_unix = 0;
    int use_count = 1;
    std::string dev_id;            /* 32-hex receiver device id; empty = none */
};

/** Load entries (empty vector when the file is missing). */
std::vector<HistEntry> historyLoad();

/** Insert or refresh an entry (bump count, refresh time/mode/name, move to
 *  front, cap 20). Matching is by receiver device id when both sides have one
 *  (updating the stored ip/port to the newest), else by ip:port; an existing
 *  ip:port entry without an id adopts the new id. name is kept unless the new
 *  one is a real name or the stored one was an IP fallback. */
void historyUpsert(const std::string &ip, int port, const std::string &name,
                   const std::string &mode, const std::string &dev_id = "");

/** Remove the entry with this exact ip:port:dev_id key. Returns true if
 *  something was removed. */
bool historyDelete(const std::string &ip, int port,
                   const std::string &dev_id = "");

/** Drop all entries. */
void historyClear();

#endif
