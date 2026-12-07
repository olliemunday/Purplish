// encrcdsa (v2) and cdsaencr (v1, iPhone OS 1.x) block decryptor, IMG3 / 8900+IMG2 payload, hex helper.
#include "ipsw.h"
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#include <cstring>

namespace ipsw {

namespace {
uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }
void setErr(std::string* e, const std::string& m) { if (e) *e = m; }

struct EncDev : BlockDev {
    DevPtr src;
    uint8_t aes[16], hmac[20];
    uint32_t bsize = 512;
    uint64_t dsize = 0, doff = 0;
    uint64_t size() const override { return dsize; }
    bool block(uint64_t n, uint8_t* out) {   // decrypt one block into out (bsize bytes)
        std::vector<uint8_t> ct(bsize);
        uint64_t o = n * bsize;
        size_t len = (size_t)std::min<uint64_t>(bsize, dsize - o);
        if (len != bsize) { memset(ct.data(), 0, bsize); }
        if (!src->read(doff + o, ct.data(), len)) return false;
        uint8_t be[4] = {(uint8_t)(n >> 24), (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n};
        uint8_t mac[20];
        CCHmac(kCCHmacAlgSHA1, hmac, 20, be, 4, mac);
        size_t moved = 0;
        return CCCrypt(kCCDecrypt, kCCAlgorithmAES, 0, aes, 16, mac, ct.data(), bsize, out, bsize, &moved) == kCCSuccess;
    }
    bool read(uint64_t off, void* buf, size_t len) override {
        if (off + len > dsize) return false;
        uint8_t* p = (uint8_t*)buf;
        std::vector<uint8_t> tmp(bsize);
        while (len) {
            uint64_t n = off / bsize;
            size_t in = (size_t)(off % bsize), take = std::min<size_t>(len, bsize - in);
            if (in == 0 && take == bsize) { if (!block(n, p)) return false; }
            else { if (!block(n, tmp.data())) return false; memcpy(p, tmp.data() + in, take); }
            p += take; off += take; len -= take;
        }
        return true;
    }
};
}

// v1 ("cdsaencr", iPhone OS 1.x): no header at the start; an 8-byte signature ends the file. The ciphertext starts
// at 0 in 4096-byte chunks, each decrypted like v2 (AES-128-CBC, IV = HMAC-SHA1(hmac key, chunk number)[0:16]).
// The trailer (key blobs, unused: the key is given) sits in the file's last chunk, past the data.
static bool is_cdsaencr(BlockDev& src) {
    uint8_t t[8];
    return src.size() >= 4096 + 8 && src.read(src.size() - 8, t, 8) && memcmp(t, "cdsaencr", 8) == 0;
}

bool is_encrcdsa(BlockDev& src) {
    uint8_t h[8];
    return (src.read(0, h, 8) && memcmp(h, "encrcdsa", 8) == 0) || is_cdsaencr(src);
}

DevPtr open_encrcdsa(DevPtr src, const uint8_t key36[36], std::string* err) {
    if (is_cdsaencr(*src)) {
        auto d = std::make_shared<EncDev>();
        d->src = src;
        d->bsize = 4096;
        d->doff = 0;
        // Whole chunks only (the trailer shares the last, partial chunk). The decrypted image is padded to 4096, so
        // the UDIF koly (read at size - 512) may sit before the end of the last chunk: find it and cut the size there.
        d->dsize = (src->size() - 8) / 4096 * 4096;
        memcpy(d->aes, key36, 16);
        memcpy(d->hmac, key36 + 16, 20);
        if (d->dsize >= 4096) {
            uint8_t last[4096];
            uint64_t n = d->dsize / 4096 - 1;
            if (d->block(n, last))
                for (int o = 4096 - 512; o >= 0; o -= 512)
                    if (memcmp(last + o, "koly", 4) == 0) { d->dsize = n * 4096 + o + 512; break; }
        }
        return d;
    }
    uint8_t h[0x48];
    if (!src->read(0, h, sizeof h) || memcmp(h, "encrcdsa", 8) != 0) { setErr(err, "not encrcdsa"); return nullptr; }
    uint32_t ver = be32(h + 8);
    if (ver != 2) { setErr(err, "unsupported encrcdsa version"); return nullptr; }
    auto d = std::make_shared<EncDev>();
    d->src = src;
    d->bsize = be32(h + 0x34);
    d->dsize = be64(h + 0x38);
    d->doff = be64(h + 0x40);
    if (d->bsize == 0 || d->bsize > (1u << 20) || d->doff + d->dsize > src->size()) { setErr(err, "bad encrcdsa header"); return nullptr; }
    memcpy(d->aes, key36, 16);
    memcpy(d->hmac, key36 + 16, 20);
    return d;
}

// IMG4 payload (A7+, iOS 7): DER SEQUENCE { IA5String "IM4P", IA5String type, IA5String version, OCTET STRING data,
// [OCTET STRING kbag] }. The data is AES-CBC encrypted (whole blocks) when a key is given.
bool im4p_payload(const std::vector<uint8_t>& img, const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv,
                  std::vector<uint8_t>* out, std::string* err) {
    size_t p = 0;
    auto hdr = [&](uint8_t want, size_t& len) {   // tag + DER length at p; leaves p at the contents
        if (p + 2 > img.size() || img[p] != want) return false;
        p++;
        uint8_t l = img[p++];
        if (l < 0x80) { len = l; }
        else {
            int n = l & 0x7f;
            if (n < 1 || n > 4 || p + n > img.size()) return false;
            len = 0;
            for (int i = 0; i < n; i++) len = (len << 8) | img[p++];
        }
        return p + len <= img.size();
    };
    size_t len = 0;
    if (!hdr(0x30, len)) { setErr(err, "not IMG4 (no DER sequence)"); return false; }
    if (!hdr(0x16, len) || len != 4 || memcmp(&img[p], "IM4P", 4) != 0) { setErr(err, "not an IM4P"); return false; }
    p += len;
    for (int i = 0; i < 2; i++) { if (!hdr(0x16, len)) { setErr(err, "bad IM4P header"); return false; } p += len; }   // type, version
    if (!hdr(0x04, len)) { setErr(err, "no IM4P payload"); return false; }
    const uint8_t* d = &img[p];
    if (key.empty()) { out->assign(d, d + len); return true; }
    if (iv.size() != 16 || (key.size() != 16 && key.size() != 24 && key.size() != 32)) { setErr(err, "bad IM4P key/iv size"); return false; }
    size_t n = len & ~(size_t)15;
    out->assign(n, 0);
    size_t moved = 0;
    if (CCCrypt(kCCDecrypt, kCCAlgorithmAES, 0, key.data(), key.size(), iv.data(), d, n, out->data(), n, &moved) != kCCSuccess) {
        setErr(err, "IM4P decrypt failed"); return false;
    }
    out->insert(out->end(), d + n, d + len);
    return true;
}

bool img3_payload(const std::vector<uint8_t>& img, const std::vector<uint8_t>& key, const std::vector<uint8_t>& iv,
                  std::vector<uint8_t>* out, std::string* err) {
    // Little-endian tags: "Img3" is stored as bytes "3gmI", tags likewise reversed.
    if (img.size() < 20 || memcmp(img.data(), "3gmI", 4) != 0) { setErr(err, "not IMG3"); return false; }
    auto le32 = [&](size_t o) { return (uint32_t)img[o] | (img[o + 1] << 8) | (img[o + 2] << 16) | ((uint32_t)img[o + 3] << 24); };
    size_t full = std::min<size_t>(le32(4), img.size());
    for (size_t p = 20; p + 12 <= full;) {
        uint32_t total = le32(p + 4), dlen = le32(p + 8);
        if (total < 12 || p + total > img.size()) break;
        if (memcmp(&img[p], "ATAD", 4) == 0) {
            if (p + 12 + dlen > img.size()) break;
            const uint8_t* d = &img[p + 12];
            if (key.empty()) { out->assign(d, d + dlen); return true; }
            if (iv.size() != 16 || (key.size() != 16 && key.size() != 24 && key.size() != 32)) { setErr(err, "bad IMG3 key/iv size"); return false; }
            size_t n = dlen & ~(size_t)15;   // only whole blocks are encrypted; a partial tail is stored plain
            out->assign(n, 0);
            size_t moved = 0;
            if (CCCrypt(kCCDecrypt, kCCAlgorithmAES, 0, key.data(), key.size(), iv.data(), d, n, out->data(), n, &moved) != kCCSuccess) {
                setErr(err, "IMG3 decrypt failed"); return false;
            }
            out->insert(out->end(), d + n, d + dlen);
            return true;
        }
        p += total;
    }
    setErr(err, "no DATA tag in IMG3");
    return false;
}

// 8900 container (iPhone OS 1.x / S5L8900 boot files): 0x800-byte header "8900" "1.0" format, payload at 0x800
// (sizeOfData at 0x0c). Format 3 = AES-128-CBC with the S5L8900 "0x837" key and a zero IV; 4 = plain.
// Inside: IMG2 ("2gmI"), 0x400-byte header, dataLen at 0x14, data at 0x400.
bool img2_payload(const std::vector<uint8_t>& file, std::vector<uint8_t>* out, std::string* err) {
    auto le32 = [](const uint8_t* p) { return (uint32_t)p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); };
    std::vector<uint8_t> img2;
    if (file.size() >= 0x800 && memcmp(file.data(), "8900", 4) == 0) {
        uint8_t fmt = file[7];
        uint32_t n = le32(&file[0x0c]);
        if (0x800ull + n > file.size()) { setErr(err, "bad 8900 size"); return false; }
        const uint8_t* d = &file[0x800];
        if (fmt == 3) {
            static const uint8_t k837[16] = {0x18, 0x84, 0x58, 0xA6, 0xD1, 0x50, 0x34, 0xDF,
                                             0xE3, 0x86, 0xF2, 0x3B, 0x61, 0xD4, 0x37, 0x74};
            uint8_t iv[16] = {};
            size_t whole = n & ~(size_t)15;
            img2.assign(whole, 0);
            size_t moved = 0;
            if (CCCrypt(kCCDecrypt, kCCAlgorithmAES, 0, k837, 16, iv, d, whole, img2.data(), whole, &moved) != kCCSuccess) {
                setErr(err, "8900 decrypt failed"); return false;
            }
            img2.insert(img2.end(), d + whole, d + n);
        } else if (fmt == 4) {
            img2.assign(d, d + n);
        } else { setErr(err, "unsupported 8900 format " + std::to_string(fmt)); return false; }
    } else {
        img2 = file;
    }
    if (img2.size() < 0x400 || memcmp(img2.data(), "2gmI", 4) != 0) { setErr(err, "not IMG2 (wrong 8900 key?)"); return false; }
    uint32_t dlen = le32(&img2[0x14]);
    if (0x400ull + dlen > img2.size()) { setErr(err, "bad IMG2 size"); return false; }
    out->assign(img2.begin() + 0x400, img2.begin() + 0x400 + dlen);
    return true;
}

bool parse_hex(const std::string& s, std::vector<uint8_t>* out) {
    out->clear();
    auto h = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    if (s.size() % 2) return false;
    for (size_t i = 0; i < s.size(); i += 2) {
        int a = h(s[i]), b = h(s[i + 1]);
        if (a < 0 || b < 0) return false;
        out->push_back((uint8_t)(a * 16 + b));
    }
    return true;
}

} // namespace ipsw
