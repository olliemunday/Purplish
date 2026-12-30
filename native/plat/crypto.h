// Hashes and ciphers. Implemented by T10 (plat/crypto.cpp, over Mbed TLS); inline CommonCrypto on
// Apple, unless PLAT_CRYPTO_PORTABLE is defined (to test the portable code against it).
// Thread safe; a Sha256 object belongs to one thread. false = bad key / length or a failed library call.
#pragma once
#include <cstddef>
#include <cstdint>

namespace plat::crypto {
constexpr size_t kSha1Len = 20, kSha256Len = 32, kAesBlock = 16;
void sha1(const void* data, size_t n, uint8_t out[kSha1Len]);
void sha256(const void* data, size_t n, uint8_t out[kSha256Len]);
struct Sha256 {   // incremental; opaque storage, so users need no library header
    Sha256();
    void update(const void* data, size_t n);
    void final(uint8_t out[kSha256Len]);
    alignas(8) unsigned char state[128];
};
void hmac_sha1(const void* key, size_t klen, const void* data, size_t n, uint8_t out[kSha1Len]);
// AES-CBC without padding: n a multiple of 16; keylen 16/24/32; iv 16 bytes or null (zero);
// in == out allowed.
bool aes_cbc(bool encrypt, const void* key, size_t keylen, const void* iv, const void* in, void* out, size_t n);
// ivlen 0 (iv null) MUST work and match CommonCrypto: kern/seed.cpp passes it for keychain rows, and
// mbedtls_gcm_* rejects a zero-length IV, so the portable side has to handle that case itself.
bool aes_gcm_encrypt(const void* key, size_t keylen, const void* iv, size_t ivlen, const void* aad, size_t aadlen,
                     const void* in, void* out, size_t n, uint8_t tag[16]);
}
#if defined(__APPLE__) && !defined(PLAT_CRYPTO_PORTABLE)
#include "darwin/crypto_inline.h"   // relative: ipsw/ also builds without native/ on the include path
#endif
