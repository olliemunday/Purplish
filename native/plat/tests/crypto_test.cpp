// plat/crypto.h on Mac (CommonCrypto) and Linux (Mbed TLS): published vectors, then generated inputs whose results
// are hashed per function and compared with the digests the Mac printed. `crypto_test bench` prints MB/s.
#include "plat/crypto.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace c = plat::crypto;
using Bytes = std::vector<uint8_t>;

static int g_checks, g_fail;
static void check(bool ok, const char* what, long long n = -1) {
    g_checks++;
    if (!ok) { if (g_fail++ < 20) printf("FAIL %s %lld\n", what, n); }
}
static Bytes H(const char* s) {
    Bytes b;
    auto v = [](char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; };
    for (; s[0] && s[1]; s += 2) b.push_back((uint8_t)(v(s[0]) << 4 | v(s[1])));
    return b;
}
static Bytes S(const std::string& s) { return Bytes(s.begin(), s.end()); }
static std::string hex(const uint8_t* p, size_t n) {
    std::string s;
    for (size_t i = 0; i < n; i++) { s += "0123456789abcdef"[p[i] >> 4]; s += "0123456789abcdef"[p[i] & 15]; }
    return s;
}

static Bytes sha1(const Bytes& d) { Bytes o(20); c::sha1(d.data(), d.size(), o.data()); return o; }
static Bytes sha256(const Bytes& d) { Bytes o(32); c::sha256(d.data(), d.size(), o.data()); return o; }
static Bytes hmac(const Bytes& k, const Bytes& d) { Bytes o(20); c::hmac_sha1(k.data(), k.size(), d.data(), d.size(), o.data()); return o; }

static void vectors() {
    const Bytes abc = S("abc"), two = S("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq");
    check(sha1({}) == H("da39a3ee5e6b4b0d3255bfef95601890afd80709"), "sha1 empty");
    check(sha1(abc) == H("a9993e364706816aba3e25717850c26c9cd0d89d"), "sha1 abc");
    check(sha1(two) == H("84983e441c3bd26ebaae4aa1f95129e5e54670f1"), "sha1 448");
    check(sha256({}) == H("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "sha256 empty");
    check(sha256(abc) == H("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "sha256 abc");
    check(sha256(two) == H("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"), "sha256 448");
    c::Sha256 m;   // a million 'a', 1000 at a time
    const Bytes a1000(1000, 'a');
    for (int i = 0; i < 1000; i++) m.update(a1000.data(), a1000.size());
    Bytes out(32);
    m.final(out.data());
    check(out == H("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"), "sha256 million");

    // RFC 2202 (HMAC-SHA1).
    check(hmac(Bytes(20, 0x0b), S("Hi There")) == H("b617318655057264e28bc0b6fb378c8ef146be00"), "hmac 1");
    check(hmac(S("Jefe"), S("what do ya want for nothing?")) == H("effcdf6ae5eb2fa2d27416d5f184df9c259a7c79"), "hmac 2");
    check(hmac(Bytes(20, 0xaa), Bytes(50, 0xdd)) == H("125d7342b9ac11cd91a39af48aa17b4f63f175d3"), "hmac 3");
    check(hmac(H("0102030405060708090a0b0c0d0e0f10111213141516171819"), Bytes(50, 0xcd)) == H("4c9007f4026250c6bc8414f9bf50c86c2d7235da"), "hmac 4");
    check(hmac(Bytes(80, 0xaa), S("Test Using Larger Than Block-Size Key - Hash Key First")) == H("aa4ae5e15272d00e95705637ce8a3b55ed402112"), "hmac 6");
    check(hmac(Bytes(80, 0xaa), S("Test Using Larger Than Block-Size Key and Larger Than One Block-Size Data")) == H("e8e99d0f45237d786d6bbaa7965c7808bbff1a91"), "hmac 7");

    // NIST SP 800-38A F.2 (CBC).
    const Bytes iv = H("000102030405060708090a0b0c0d0e0f");
    const Bytes pt = H("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710");
    const char* cbc[3][2] = {
        {"2b7e151628aed2a6abf7158809cf4f3c",
         "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b273bed6b8e3c1743b7116e69e222295163ff1caa1681fac09120eca307586e1a7"},
        {"8e73b0f7da0e6452c810f32b809079e562f8ead2522c6b7b",
         "4f021db243bc633d7178183a9fa071e8b4d9ada9ad7dedf4e5e738763f69145a571b242012fb7ae07fa9baac3df102e008b0e27988598881d920a9e64f5615cd"},
        {"603deb1015ca71be2b73aef0857d77811f352c073b6108d72d9810a30914dff4",
         "f58c4c04d6e5f1ba779eabfb5f7bfbd69cfc4e967edb808d679f777bc6702c7d39f23369a9d9bacfa530e26304231461b2eb05e2c39be9fcda6c19078c6a9d1b"}};
    for (auto& v : cbc) {
        Bytes k = H(v[0]), ct = H(v[1]), o(pt.size());
        check(c::aes_cbc(true, k.data(), k.size(), iv.data(), pt.data(), o.data(), pt.size()) && o == ct, "cbc enc", k.size());
        check(c::aes_cbc(false, k.data(), k.size(), iv.data(), ct.data(), o.data(), ct.size()) && o == pt, "cbc dec", k.size());
    }

    // McGrew & Viega GCM test cases 1-6 (AES-128; 96-, 64- and 480-bit IVs), 14 and 16 (AES-256).
    struct G { const char *k, *iv, *aad, *p, *c, *t; };
    const char* k3 = "feffe9928665731c6d6a8f9467308308";
    const char* k16 = "feffe9928665731c6d6a8f9467308308feffe9928665731c6d6a8f9467308308";
    const char* p3 = "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b391aafd255";
    const char* p4 = "d9313225f88406e5a55909c5aff5269a86a7a9531534f7da2e4c303d8a318a721c3c0c95956809532fcf0e2449a6b525b16aedf5aa0de657ba637b39";
    const char* a4 = "feedfacedeadbeeffeedfacedeadbeefabaddad2";
    const G gs[] = {
        {"00000000000000000000000000000000", "000000000000000000000000", "", "", "", "58e2fccefa7e3061367f1d57a4e7455a"},
        {"00000000000000000000000000000000", "000000000000000000000000", "", "00000000000000000000000000000000",
         "0388dace60b6a392f328c2b971b2fe78", "ab6e47d42cec13bdf53a67b21257bddf"},
        {k3, "cafebabefacedbaddecaf888", "", p3,
         "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091473f5985",
         "4d5c2af327cd64a62cf35abd2ba6fab4"},
        {k3, "cafebabefacedbaddecaf888", a4, p4,
         "42831ec2217774244b7221b784d0d49ce3aa212f2c02a4e035c17e2329aca12e21d514b25466931c7d8f6a5aac84aa051ba30b396a0aac973d58e091",
         "5bc94fbc3221a5db94fae95ae7121a47"},
        {k3, "cafebabefacedbad", a4, p4,
         "61353b4c2806934a777ff51fa22a4755699b2a714fcdc6f83766e5f97b6c742373806900e49f24b22b097544d4896b424989b5e1ebac0f07c23f4598",
         "3612d2e79e3b0785561be14aaca2fccb"},
        {k3, "9313225df88406e555909c5aff5269aa6a7a9538534f7da1e4c303d2a318a728c3c0c95156809539fcf0e2429a6b525416aedbf5a0de6a57a637b39b",
         a4, p4,
         "8ce24998625615b603a033aca13fb894be9112a5c3a211a8ba262a3cca7e2ca701e4a9a4fba43c90ccdcb281d48c7c6fd62875d2aca417034c34aee5",
         "619cc5aefffe0bfa462af43c1699d050"},
        {"0000000000000000000000000000000000000000000000000000000000000000", "000000000000000000000000", "",
         "00000000000000000000000000000000", "cea7403d4d606b6e074ec5d3baf39d18", "d0d1c8a799996bf0265b98b5d48ab919"},
        {k16, "cafebabefacedbaddecaf888", a4, p4,
         "522dc1f099567d07f47f37a32a84427d643a8cdcbfe5c0c97598a2bd2555d1aa8cb08e48590dbb3da7b08b1056828838c5f61e6393ba7a0abcc9f662",
         "76fc6ece0f4e1768cddf8853bb2d551b"},
    };
    int no = 0;
    for (const G& g : gs) {
        Bytes k = H(g.k), v = H(g.iv), a = H(g.aad), p = H(g.p), want = H(g.c), t(16);
        const size_t n = p.size();
        p.resize(n + 1);   // CommonCrypto refuses null buffers even for no data
        Bytes o(n + 1);
        const bool ok = c::aes_gcm_encrypt(k.data(), k.size(), v.data(), v.size(), a.data(), a.size(), p.data(), o.data(), n, t.data());
        o.resize(n);
        check(ok && o == want && t == H(g.t), "gcm", ++no);
    }

    // Empty IV (kern/seed.cpp): values CommonCrypto produces. Counters start at 1, the tag of nothing is E(K, 0).
    uint8_t k[32], t[16], z[48] = {}, o[48];
    for (int i = 0; i < 32; i++) k[i] = (uint8_t)(i * 7 + 1);
    const char* h[3] = {"d32e0cdc2141c79e7b0cc0cc25061cf5", "4b16a8fff362d9c05dc3ce4c244ceac1", "f424cc437be43f01bdcfb5acffac1eeb"};
    for (int i = 0; i < 3; i++) {
        size_t kn = 16 + 8 * i;
        check(c::aes_gcm_encrypt(k, kn, nullptr, 0, nullptr, 0, z, o, 0, t) && Bytes(t, t + 16) == H(h[i]), "gcm empty iv, empty", kn);
        check(c::aes_gcm_encrypt(k, kn, nullptr, 0, nullptr, 0, z, o, 48, t), "gcm empty iv", kn);
        for (int b = 0; b < 3; b++) {   // the keystream is E(K, counter b + 1)
            uint8_t ctr[16] = {}, e[16];
            ctr[15] = (uint8_t)(b + 1);
            check(c::aes_cbc(true, k, kn, nullptr, ctr, e, 16) && !memcmp(e, o + 16 * b, 16), "gcm empty iv keystream", b);
        }
    }
}

static uint64_t g_rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return (uint32_t)(g_rng >> 16); }
static void fill(uint8_t* p, size_t n) { for (size_t i = 0; i < n; i++) p[i] = (uint8_t)rnd(); }

struct Digest {
    const char* name;
    const char* want;
    c::Sha256 h;
    void add(const void* p, size_t n) { h.update(p, n); }
    void finish() {
        uint8_t o[32];
        h.final(o);
        const std::string got = hex(o, 32);
        printf("%-10s %s\n", name, got.c_str());
        check(got == want, name);
    }
};

static void generated(const char* const want[6]) {
    Digest d1{"sha1", want[0]}, d2{"sha256", want[1]}, ds{"sha256inc", want[2]}, dh{"hmac", want[3]}, dc{"cbc", want[4]}, dg{"gcm", want[5]};
    Bytes buf(8192 + 64), out(8192 + 64), back(8192 + 64), key(256);
    // Every length 0..300, each at source offsets 0..7.
    for (size_t n = 0; n <= 300; n++)
        for (size_t off = 0; off < 8; off++) {
            uint8_t o[32];
            fill(buf.data(), off + n);
            const uint8_t* p = buf.data() + off;
            c::sha1(p, n, o); d1.add(o, 20);
            c::sha256(p, n, o); d2.add(o, 32);
            const size_t kn = (n * 3 + off * 41) % 201;   // 0..200: shorter and longer than a SHA-1 block
            fill(key.data(), kn);
            c::hmac_sha1(key.data(), kn, p, n, o); dh.add(o, 20);
        }
    for (size_t n = 0; n <= 300; n++) {   // hmac at every key length too
        uint8_t o[20];
        fill(buf.data(), 600);
        c::hmac_sha1(buf.data() + 1, n, buf.data() + 303, n % 97, o); dh.add(o, 20);
    }
    // Incremental SHA-256 in odd chunks.
    for (size_t step : {1, 3, 7, 13, 31, 63, 64, 65, 127, 129, 1021}) {
        const size_t n = 4096 + step;
        fill(buf.data(), n + 3);
        c::Sha256 s;
        for (size_t at = 0, i = 0; at < n; i++) {
            size_t take = i % 5 == 4 ? 0 : step;   // empty updates in between
            if (take > n - at) take = n - at;
            s.update(buf.data() + 3 + at, take);
            at += take;
        }
        uint8_t o[32], one[32];
        s.final(o);
        c::sha256(buf.data() + 3, n, one);
        check(!memcmp(o, one, 32), "sha256 chunks", step);
        ds.add(o, 32);
    }
    // CBC: 0..320 blocks, all key sizes, unaligned, null IV, in place.
    for (size_t blocks = 0; blocks <= 320; blocks += blocks < 40 ? 1 : 7)
        for (size_t kn = 16; kn <= 32; kn += 8) {
            const size_t n = blocks * 16, off = (blocks + kn) % 7;
            uint8_t iv[17];
            fill(key.data(), kn);
            fill(iv, 17);
            fill(buf.data(), off + n);
            const uint8_t* v = blocks % 5 == 0 ? nullptr : iv + 1;
            check(c::aes_cbc(true, key.data(), kn, v, buf.data() + off, out.data() + 1, n), "cbc gen enc", n);
            dc.add(out.data() + 1, n);
            check(c::aes_cbc(false, key.data(), kn, v, out.data() + 1, back.data() + 3, n) && !memcmp(back.data() + 3, buf.data() + off, n), "cbc round trip", n);
            memcpy(back.data(), out.data() + 1, n);   // in place, both ways
            check(c::aes_cbc(false, key.data(), kn, v, back.data(), back.data(), n) && !memcmp(back.data(), buf.data() + off, n), "cbc dec in place", n);
            check(c::aes_cbc(true, key.data(), kn, v, back.data(), back.data(), n) && !memcmp(back.data(), out.data() + 1, n), "cbc enc in place", n);
            check(c::aes_cbc(false, key.data(), kn, v, buf.data() + off, out.data() + 1, n), "cbc gen dec", n);
            dc.add(out.data() + 1, n);
        }
    // GCM: every length 0..300 with an empty IV and with IVs of several lengths; AAD of 0..40 bytes.
    for (size_t n = 0; n <= 300; n++)
        for (size_t ivn : {0, 1, 8, 12, 16, 60}) {
            const size_t kn = 16 + 8 * ((n + ivn) % 3), aadn = (n * 5 + ivn) % 41 * ((n & 1) ? 1 : 0), off = n % 8;
            uint8_t iv[64], aad[48], tag[16];
            fill(key.data(), kn);
            fill(iv, ivn);
            fill(aad, aadn);
            fill(buf.data(), off + n);
            check(c::aes_gcm_encrypt(key.data(), kn, ivn ? iv : nullptr, ivn, aadn ? aad : nullptr, aadn, buf.data() + off, out.data() + 1, n, tag), "gcm gen", n);
            dg.add(out.data() + 1, n);
            dg.add(tag, 16);
        }
    for (size_t ivn : {0, 12}) {   // one large one
        const size_t n = 1 << 20;
        Bytes p(n), o(n);
        uint8_t iv[12], tag[16];
        fill(key.data(), 32);
        fill(iv, 12);
        fill(p.data(), n);
        check(c::aes_gcm_encrypt(key.data(), 32, ivn ? iv : nullptr, ivn, nullptr, 0, p.data(), o.data(), n, tag), "gcm large", ivn);
        dg.add(o.data(), n);
        dg.add(tag, 16);
    }
    for (Digest* d : {&d1, &d2, &ds, &dh, &dc, &dg}) d->finish();
}

static void errors() {
    uint8_t k[40] = {}, b[64] = {}, t[16];
    for (size_t kn : {0, 8, 15, 33, 40}) {
        const bool cbc = c::aes_cbc(true, k, kn, nullptr, b, b, 16), gcm = c::aes_gcm_encrypt(k, kn, k, 12, nullptr, 0, b, b, 16, t);
        printf("key length %2zu: cbc %d gcm %d\n", kn, cbc, gcm);
        check(!cbc, "cbc bad key", kn);
    }
    check(!c::aes_cbc(true, k, 16, nullptr, b, b, 15), "cbc partial block");
    check(!c::aes_cbc(false, k, 16, nullptr, b, b, 17), "cbc partial block");
}

static void threads() {   // the first AES use from several threads at once
    std::vector<std::thread> ts;
    std::vector<Bytes> r(8);
    for (size_t i = 0; i < r.size(); i++)
        ts.emplace_back([&r, i] {
            uint8_t k[16] = {}, in[16] = {};
            r[i].assign(16, 0);
            c::aes_cbc(true, k, 16, nullptr, in, r[i].data(), 16);
        });
    for (auto& t : ts) t.join();
    for (auto& o : r) check(o == H("66e94bd4ef8a2c3b884cfa59ca342b2e"), "threaded aes");
}

static void bench() {
    using clk = std::chrono::steady_clock;
    const size_t big = 64 << 20;
    Bytes in(big), out(big);
    fill(in.data(), big);
    uint8_t k[32], mk[20], iv[16] = {};
    fill(k, sizeof k);
    fill(mk, sizeof mk);
    auto run = [&](const char* name, auto&& f) {
        f();   // warm up
        const auto t0 = clk::now();
        size_t passes = 0;
        do { f(); passes++; } while (clk::now() - t0 < std::chrono::seconds(1));
        const double s = std::chrono::duration<double>(clk::now() - t0).count();
        printf("%-34s %8.0f MB/s\n", name, passes * (double)big / 1e6 / s);
    };
    for (size_t kn : {16, 32}) {
        const std::string n = "aes-" + std::to_string(kn * 8) + "-cbc decrypt, ";
        run((n + "1 MiB calls").c_str(), [&] { for (size_t o = 0; o < big; o += 1 << 20) c::aes_cbc(false, k, kn, iv, &in[o], &out[o], 1 << 20); });
    }
    for (size_t bs : {512, 4096}) {   // ipsw/crypt.cpp: HMAC of the block number, then one CBC call per block
        const std::string n = "encrcdsa blocks of " + std::to_string(bs);
        run(n.c_str(), [&] {
            for (size_t o = 0; o < big; o += bs) {
                const uint32_t no = (uint32_t)(o / bs);
                uint8_t mac[20];
                c::hmac_sha1(mk, 20, &no, 4, mac);
                c::aes_cbc(false, k, 16, mac, &in[o], &out[o], bs);
            }
        });
    }
    run("aes-128-cbc encrypt", [&] { c::aes_cbc(true, k, 16, iv, in.data(), out.data(), big); });
    run("aes-256-gcm encrypt", [&] { uint8_t t[16]; c::aes_gcm_encrypt(k, 32, k, 12, nullptr, 0, in.data(), out.data(), big, t); });
    run("sha1", [&] { uint8_t o[20]; c::sha1(in.data(), big, o); });
    run("sha256", [&] { uint8_t o[32]; c::sha256(in.data(), big, o); });
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "bench")) { bench(); return 0; }
    // Printed by the Mac (CommonCrypto); Linux must give the same.
    const char* const want[6] = {"40b7cc1178b2323180381747987e306420002070020d7e18548c25a3e8b06291",
                                 "6272a13b95091928384d6c29a053ab6ce90b40f2f97fef932bd90a6671b265c0",
                                 "825a7a608377710cf017883ae9f7b693e1302e57abdde18aa46afbb94353c46e",
                                 "6ce7cf91bf4d996ba8ad99c350e5527411ea321fe01dd7bb739a51afe9c5a23b",
                                 "0d7ef31a4b6823c1f5c2502c755e6872e8eeed6cd907198a23fcb3e4071ee974",
                                 "5d7d788a01e67daa3c905ae3643998eaba516657b0d8481b3e16b79098898ba4"};
    threads();
    vectors();
    generated(want);
    errors();
    printf("crypto_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail != 0;
}
