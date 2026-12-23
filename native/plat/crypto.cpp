// Portable side of plat/crypto.h, over Mbed TLS (Apple uses the inline CommonCrypto one). Owner: T10.
// AES and GHASH use the Armv8 instructions where the CPU has them (MBEDTLS_AESCE_C).
#include "plat/crypto.h"

#if !defined(__APPLE__) || defined(PLAT_CRYPTO_PORTABLE)
#include <mbedtls/aes.h>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

namespace plat::crypto {
namespace {
struct Sha1 {
    mbedtls_sha1_context c;
    Sha1() { mbedtls_sha1_init(&c); mbedtls_sha1_starts(&c); }
    ~Sha1() { mbedtls_sha1_free(&c); }
    void update(const void* d, size_t n) { if (n) mbedtls_sha1_update(&c, (const uint8_t*)d, n); }
    void final(uint8_t* out) { mbedtls_sha1_finish(&c, out); }
};

struct Aes {
    mbedtls_aes_context c;
    Aes() {
        // Mbed TLS builds its AES tables on the first key setup, without a lock: do that once up front.
        static std::once_flag once;
        std::call_once(once, [] {
            const uint8_t zero[16] = {};
            mbedtls_aes_context t;
            mbedtls_aes_init(&t);
            mbedtls_aes_setkey_enc(&t, zero, 128);
            mbedtls_aes_free(&t);
        });
        mbedtls_aes_init(&c);
    }
    ~Aes() { mbedtls_aes_free(&c); }
    bool setkey(bool encrypt, const void* key, size_t n) {
        if (n != 16 && n != 24 && n != 32) return false;
        const uint8_t* k = (const uint8_t*)key;
        return (encrypt ? mbedtls_aes_setkey_enc(&c, k, (unsigned)n * 8) : mbedtls_aes_setkey_dec(&c, k, (unsigned)n * 8)) == 0;
    }
    bool block(const uint8_t in[16], uint8_t out[16]) { return mbedtls_aes_crypt_ecb(&c, MBEDTLS_AES_ENCRYPT, in, out) == 0; }
};

// CommonCrypto's GCM with an empty IV (kern/seed.cpp's keychain rows) starts from an all-zero J0: the data is
// encrypted with counters 1, 2, ... and the tag is E(K, 0) ^ GHASH(aad, ciphertext). Mbed TLS refuses an empty IV,
// so encrypt with AES-CTR and take GHASH from a GCM decryption pass under a zero 96-bit IV (J0 = 0^95 1).
bool gcm_empty_iv(const void* key, size_t keylen, const void* aad, size_t aadlen, const void* in, void* out,
                  size_t n, uint8_t tag[16]) {
    Aes aes;
    if (!aes.setkey(true, key, keylen)) return false;
    const uint8_t zero[16] = {}, iv[12] = {};
    uint8_t ctr[16] = {}, j0[16] = {}, stream[16], h[16], mask[16], t[16];
    ctr[15] = j0[15] = 1;
    size_t off = 0;
    if (n && mbedtls_aes_crypt_ctr(&aes.c, n, &off, ctr, stream, (const uint8_t*)in, (uint8_t*)out)) return false;
    if (!aes.block(zero, h) || !aes.block(j0, mask)) return false;
    std::vector<uint8_t> scratch(n ? n : 1);
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    bool ok = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, (const uint8_t*)key, (unsigned)keylen * 8) == 0 &&
              mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_DECRYPT, n, iv, sizeof iv, (const uint8_t*)aad, aadlen,
                                        (const uint8_t*)out, scratch.data(), 16, t) == 0;
    mbedtls_gcm_free(&g);
    if (ok) for (int i = 0; i < 16; i++) tag[i] = t[i] ^ mask[i] ^ h[i];
    mbedtls_platform_zeroize(scratch.data(), scratch.size());
    return ok;
}
} // namespace

void sha1(const void* data, size_t n, uint8_t out[kSha1Len]) { Sha1 s; s.update(data, n); s.final(out); }

void sha256(const void* data, size_t n, uint8_t out[kSha256Len]) { Sha256 s; s.update(data, n); s.final(out); }

// The context is plain data (nothing allocated, nothing to free), so it lives in the caller's storage.
static_assert(sizeof(mbedtls_sha256_context) <= sizeof(Sha256::state) && alignof(mbedtls_sha256_context) <= 8);
Sha256::Sha256() {
    auto* c = new (state) mbedtls_sha256_context;
    mbedtls_sha256_init(c);
    mbedtls_sha256_starts(c, 0);
}
void Sha256::update(const void* d, size_t n) { if (n) mbedtls_sha256_update((mbedtls_sha256_context*)state, (const uint8_t*)d, n); }
void Sha256::final(uint8_t out[kSha256Len]) { mbedtls_sha256_finish((mbedtls_sha256_context*)state, out); }

// By hand over SHA-1: mbedtls_md_hmac allocates, and the disk image reader calls this once per block.
void hmac_sha1(const void* key, size_t klen, const void* data, size_t n, uint8_t out[kSha1Len]) {
    uint8_t k[64] = {}, pad[64], inner[kSha1Len];
    if (klen > sizeof k) sha1(key, klen, k);
    else if (klen) memcpy(k, key, klen);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x36;
    Sha1 in;
    in.update(pad, sizeof pad);
    in.update(data, n);
    in.final(inner);
    for (int i = 0; i < 64; i++) pad[i] = k[i] ^ 0x5c;
    Sha1 o;
    o.update(pad, sizeof pad);
    o.update(inner, sizeof inner);
    o.final(out);
}

bool aes_cbc(bool encrypt, const void* key, size_t keylen, const void* iv, const void* in, void* out, size_t n) {
    Aes aes;
    if (n % kAesBlock || !aes.setkey(encrypt, key, keylen)) return false;
    uint8_t chain[16] = {};   // Mbed TLS updates the IV in place
    if (iv) memcpy(chain, iv, sizeof chain);
    return !n || mbedtls_aes_crypt_cbc(&aes.c, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, n, chain,
                                       (const uint8_t*)in, (uint8_t*)out) == 0;
}

bool aes_gcm_encrypt(const void* key, size_t keylen, const void* iv, size_t ivlen, const void* aad, size_t aadlen,
                     const void* in, void* out, size_t n, uint8_t tag[16]) {
    if (keylen != 16 && keylen != 24 && keylen != 32) return false;
    if (!ivlen) return gcm_empty_iv(key, keylen, aad, aadlen, in, out, n, tag);
    mbedtls_gcm_context g;
    mbedtls_gcm_init(&g);
    bool ok = mbedtls_gcm_setkey(&g, MBEDTLS_CIPHER_ID_AES, (const uint8_t*)key, (unsigned)keylen * 8) == 0 &&
              mbedtls_gcm_crypt_and_tag(&g, MBEDTLS_GCM_ENCRYPT, n, (const uint8_t*)iv, ivlen, (const uint8_t*)aad, aadlen,
                                        (const uint8_t*)in, (uint8_t*)out, 16, tag) == 0;
    mbedtls_gcm_free(&g);
    return ok;
}
}
#endif
