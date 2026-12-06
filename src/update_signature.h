/**
 * UPDATE_SIGNATURE.H – Ed25519/minisign-style verification for latest.json
 *
 * The release manifest is signed offline with an Ed25519 key (TweetNaCl,
 * vendored). The signature file is a minisign-style text envelope:
 *
 *   untrusted comment: ...
 *   <base64: "Ed" | key id[8] | signature[64]>
 *
 * Additional lines (trusted comment / global signature) are ignored in this
 * first version; the primary signature over the raw manifest bytes is what
 * authenticates the metadata. "ED" (minisign's prehashed Ed25519ph variant)
 * is rejected with signature_unsupported; the release tool emits "Ed".
 */
#ifndef MIVARA_UPDATE_SIGNATURE_H
#define MIVARA_UPDATE_SIGNATURE_H

#include <string>

/* Verify 'sigFile' (the raw .minisig text, not a path) over the exact raw
 * bytes of 'message' using the pinned public key(s). On failure returns
 * false and sets *err to one of:
 *   signature_missing, signature_bad, signature_invalid, signature_key,
 *   signature_unsupported, signature_no_key.
 */
bool updateSignatureVerify(const std::string &message,
                           const std::string &sigFile, const char **err);

/* Same, but with an explicit base64 public-key blob ("Ed" + key id + pk,
 * 42 bytes). Used by the hidden CLI / unit tests; production code calls the
 * pinned-key wrapper above. */
bool updateSignatureVerifyWithKey(const std::string &message,
                                  const std::string &sigFile,
                                  const std::string &pubkeyB64,
                                  const char **err);

#endif
