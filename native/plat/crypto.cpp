// T03 stub for the portable side of plat/crypto.h (inline CommonCrypto on Apple). Owner: T10.
#include "plat/crypto.h"

#if !defined(__APPLE__) || defined(PLAT_CRYPTO_PORTABLE)
#include "plat/linux/stub.h"

namespace plat::crypto {
void sha1(const void*, size_t, uint8_t*) { PLAT_STUB_ABORT("T10"); }
void sha256(const void*, size_t, uint8_t*) { PLAT_STUB_ABORT("T10"); }
Sha256::Sha256() : state{} {}
void Sha256::update(const void*, size_t) { PLAT_STUB_ABORT("T10"); }
void Sha256::final(uint8_t*) { PLAT_STUB_ABORT("T10"); }
void hmac_sha1(const void*, size_t, const void*, size_t, uint8_t*) { PLAT_STUB_ABORT("T10"); }
bool aes_cbc(bool, const void*, size_t, const void*, const void*, void*, size_t) { PLAT_STUB_ABORT("T10"); }
bool aes_gcm_encrypt(const void*, size_t, const void*, size_t, const void*, size_t, const void*, void*, size_t, uint8_t*) { PLAT_STUB_ABORT("T10"); }
}
#endif
