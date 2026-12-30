/**
 * TWEETNACL_RANDOM.CPP – randombytes for the vendored TweetNaCl
 *
 * TweetNaCl references randombytes() from its keypair/sign paths. Mivara only
 * uses crypto_sign_open() at runtime, but the symbol must resolve; the
 * maintainer-only sign tool also uses crypto_sign_keypair(). Route it through
 * the existing CSPRNG in auth.cpp so both binaries share one audited source.
 */
#include "auth.h"

#include <cstdlib>

extern "C" void randombytes(unsigned char *p, unsigned long long n)
{
    if (n == 0) return;
    if (!mivaraRandomBytes(p, (size_t)n)) std::abort();
}
