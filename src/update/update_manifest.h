/**
 * UPDATE_MANIFEST.H – signed update manifest (latest.json) parsing
 *
 * Schema 1 (all strings UTF-8; the whole file is limited to 64 KiB):
 *
 *   {
 *     "schema": 1,
 *     "version": "0.13.0",              // bare version
 *     "tag": "v0.13.0",                 // stripV(tag) must equal version
 *     "pub_date": "2026-12-06T12:00:00Z",
 *     "min_supported": "0.11.0",        // optional
 *     "page": "https://github.com/...", // optional release page
 *     "notes": "...",                   // optional, <= 4 KiB
 *     "platforms": {
 *       "windows-x86_64": {
 *         "urls": ["https://github.com/...", "https://mivara.link/downloads/..."],
 *         "sha256": "…64 hex…",
 *         "size": 73400320
 *       },
 *       ...
 *     }
 *   }
 *
 * A single "url" string is also accepted instead of "urls". Every URL must be
 * HTTPS on github.com / *.githubusercontent.com / gitee.com / *.gitee.com /
 * *.giteeusercontent.com / mivara.link / www.mivara.link (see
 * updateUrlAllowed). The manifest itself is authenticated by
 * update_signature.h before parsing; the parser still validates every field
 * because a signature only proves who signed it, not that it is well formed.
 */
#ifndef MIVARA_UPDATE_MANIFEST_H
#define MIVARA_UPDATE_MANIFEST_H

#include <map>
#include <string>
#include <vector>

struct UpdateManifestAsset {
    std::vector<std::string> urls;
    std::string sha256;
    long long size = 0;
};

struct UpdateManifest {
    int schema = 0;
    std::string version;        /* bare X.Y.Z */
    std::string tag;            /* vX.Y.Z */
    std::string pub_date;
    std::string min_supported;  /* bare, empty = no minimum */
    std::string page;           /* optional release page */
    std::string notes;          /* optional, capped */
    std::map<std::string, UpdateManifestAsset> platforms;
};

/* Parse + validate. On failure returns false and fills 'why' with a short
 * diagnostic; the caller reports the public token "manifest_bad". */
bool updateManifestParse(const std::string &json, UpdateManifest &out,
                         std::string &why);

/* Select one platform entry. Returns false when the key is absent. */
bool updateManifestAsset(const UpdateManifest &m, const std::string &platform,
                         UpdateManifestAsset &out);

/* Host allow-lists, shared with the WinHTTP layer. */
bool updateGithubHostAllowed(const std::string &host);
bool updateGiteeHostAllowed(const std::string &host);
bool updateSiteHostAllowed(const std::string &host);

/* Shared URL policy: HTTPS only, no userinfo, host on the GitHub, Gitee or
 * official-site allow-lists above. 'host' receives the lowercased host
 * (optional). */
bool updateUrlAllowed(const std::string &url, std::string *host = nullptr);

#endif
