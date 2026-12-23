// Apple side of plat/crypto.h: CommonCrypto. Included only from there.
#pragma once
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonDigest.h>
#include <CommonCrypto/CommonHMAC.h>
#include <new>

// Exported by libcommonCrypto, not in the public SDK headers (as kern/seed.cpp declares it).
extern "C" CCCryptorStatus CCCryptorGCM(CCOperation op, CCAlgorithm alg, const void* key, size_t keyLength,
                                        const void* iv, size_t ivLen, const void* aData, size_t aDataLen,
                                        const void* dataIn, size_t dataInLength, void* dataOut, void* tag,
                                        size_t* tagLength);

namespace plat::crypto {
static_assert(sizeof(CC_SHA256_CTX) <= sizeof(Sha256::state));
inline void sha1(const void* d, size_t n, uint8_t out[kSha1Len]) { CC_SHA1(d, (CC_LONG)n, out); }
inline void sha256(const void* d, size_t n, uint8_t out[kSha256Len]) { CC_SHA256(d, (CC_LONG)n, out); }
inline Sha256::Sha256() { CC_SHA256_Init(new (state) CC_SHA256_CTX); }
inline void Sha256::update(const void* d, size_t n) { CC_SHA256_Update((CC_SHA256_CTX*)state, d, (CC_LONG)n); }
inline void Sha256::final(uint8_t out[kSha256Len]) { CC_SHA256_Final(out, (CC_SHA256_CTX*)state); }
inline void hmac_sha1(const void* k, size_t kn, const void* d, size_t n, uint8_t out[kSha1Len]) {
    CCHmac(kCCHmacAlgSHA1, k, kn, d, n, out);
}
inline bool aes_cbc(bool enc, const void* key, size_t kn, const void* iv, const void* in, void* out, size_t n) {
    size_t moved = 0;
    return !(n % kAesBlock) && CCCrypt(enc ? kCCEncrypt : kCCDecrypt, kCCAlgorithmAES, 0, key, kn, iv, in, n, out, n, &moved) == kCCSuccess;
}
inline bool aes_gcm_encrypt(const void* key, size_t kn, const void* iv, size_t ivn, const void* aad, size_t aadn,
                            const void* in, void* out, size_t n, uint8_t tag[16]) {
    size_t tn = 16;
    return CCCryptorGCM(kCCEncrypt, kCCAlgorithmAES, key, kn, iv, ivn, aad, aadn, in, n, out, tag, &tn) == kCCSuccess;
}
}
