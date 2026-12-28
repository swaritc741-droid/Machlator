// CommonCrypto digests (runtime/darwin/darwin_commoncrypto.cpp) against the published test vectors (RFC 1320,
// RFC 1321, FIPS 180-4 examples). Runner: tests/test_darwin/run_commoncrypto_test.py (on the PC with zig, or on the
// phone).

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <vector>

#include "darwin/darwin_commoncrypto.hpp"

namespace cc = machlator::darwin::cc;

namespace {

std::string hex(const uint8_t* p, size_t n) {
    std::string s;
    char b[3];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof(b), "%02x", p[i]);
        s += b;
    }
    return s;
}

using OneShot = uint8_t* (*)(const void*, uint32_t, uint8_t*);
std::string one(OneShot f, const std::string& in, size_t len) {
    uint8_t md[64];
    f(in.data(), static_cast<uint32_t>(in.size()), md);
    return hex(md, len);
}

// Init / Update in pieces of `step` bytes / Final, in a context of Apple's size with a guard after it.
template <size_t CtxSize>
std::string pieces(int (*init)(void*), int (*update)(void*, const void*, uint32_t), int (*fin)(uint8_t*, void*),
                   const std::string& in, size_t step, size_t len) {
    std::vector<uint8_t> ctx(CtxSize + 16, 0xAB);
    init(ctx.data());
    for (size_t i = 0; i < in.size(); i += step) {
        update(ctx.data(), in.data() + i, static_cast<uint32_t>(std::min(step, in.size() - i)));
    }
    uint8_t md[64];
    fin(md, ctx.data());
    for (size_t i = CtxSize; i < ctx.size(); ++i) EXPECT_EQ(ctx[i], 0xAB) << "context overflow at " << i;
    return hex(md, len);
}

const std::string kAbc = "abc";
const std::string kTwoBlocks = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
const std::string kMillionA(1000000, 'a');

}  // namespace

TEST(CommonCrypto, Md4) {
    EXPECT_EQ(one(cc::md4, "", 16), "31d6cfe0d16ae931b73c59d7e0c089c0");
    EXPECT_EQ(one(cc::md4, kAbc, 16), "a448017aaf21d8525fc10ae87aa6729d");
    EXPECT_EQ(one(cc::md4, "message digest", 16), "d9130a8164549fe818874806e1c7014b");
    EXPECT_EQ((pieces<92>(cc::md4_init, cc::md4_update, cc::md4_final, kMillionA, 997, 16)), one(cc::md4, kMillionA, 16));
}

TEST(CommonCrypto, Md5) {
    EXPECT_EQ(one(cc::md5, "", 16), "d41d8cd98f00b204e9800998ecf8427e");
    EXPECT_EQ(one(cc::md5, kAbc, 16), "900150983cd24fb0d6963f7d28e17f72");
    EXPECT_EQ(one(cc::md5, kMillionA, 16), "7707d6ae4e027c70eea2a935c2296f21");
    EXPECT_EQ((pieces<92>(cc::md5_init, cc::md5_update, cc::md5_final, kMillionA, 63, 16)), "7707d6ae4e027c70eea2a935c2296f21");
}

TEST(CommonCrypto, Sha1) {
    EXPECT_EQ(one(cc::sha1, kAbc, 20), "a9993e364706816aba3e25717850c26c9cd0d89d");
    EXPECT_EQ(one(cc::sha1, kTwoBlocks, 20), "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    EXPECT_EQ((pieces<96>(cc::sha1_init, cc::sha1_update, cc::sha1_final, kMillionA, 1000, 20)),
              "34aa973cd4c4daa4f61eeb2bdbad27316534016f");
}

TEST(CommonCrypto, Sha224And256) {
    EXPECT_EQ(one(cc::sha224, kAbc, 28), "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7");
    EXPECT_EQ(one(cc::sha256, kAbc, 32), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    EXPECT_EQ(one(cc::sha256, kTwoBlocks, 32), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    EXPECT_EQ((pieces<104>(cc::sha256_init, cc::sha256_update, cc::sha256_final, kMillionA, 65, 32)),
              "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
    EXPECT_EQ((pieces<104>(cc::sha224_init, cc::sha256_update, cc::sha224_final, kAbc, 1, 28)),
              "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7");
}

TEST(CommonCrypto, Sha384And512) {
    EXPECT_EQ(one(cc::sha384, kAbc, 48),
              "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
    EXPECT_EQ(one(cc::sha512, kAbc, 64),
              "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    EXPECT_EQ((pieces<208>(cc::sha512_init, cc::sha512_update, cc::sha512_final, kMillionA, 129, 64)),
              "e718483d0ce769644e2e42c7bc15b4638e1f98b13b2044285632a803afa973ebde0ff244877ea60a4cb0432ce577c31beb009c5c2c49aa2e4eadb217ad8cc09b");
    EXPECT_EQ((pieces<208>(cc::sha384_init, cc::sha512_update, cc::sha384_final, kAbc, 2, 48)),
              "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7");
}

std::string hex_of(const uint8_t* p, size_t n) {
    static const char* const kDigits = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) (out += kDigits[p[i] >> 4]) += kDigits[p[i] & 15];
    return out;
}

// The key of RFC 4231's case 2, and one longer than any digest's block (case 6).
TEST(CommonCrypto, Hmac) {
    const std::string data = "what do ya want for nothing?", short_key = "Jefe", long_key(131, '\xaa');
    const struct {
        uint32_t algorithm;
        size_t size;
        const char *with_short, *with_long;
    } cases[] = {
        {0, 20, "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79",
         "e793242774e7d0328842004759e696c4ceee0127"},
        {1, 16, "750c783e6ab0b503eaa86e310a5db738",
         "a48bb76c062d756bc9f81e39ed6f58be"},
        {2, 32, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
         "bbdac401abeea01d2e53972bc420224af5faf9b35f65738d35b1bae551738199"},
        {3, 48, "af45d2e376484031617f78d2b58a6b1b9c7ef464f5a01b47e42ec3736322445e8e2240ca5e69e2c78b3239ecfab21649",
         "962366fff63e5ac0578bd4c26fedf892ac7d06bd8b31eecb8729f9031ee0bb08601ac82648381121cd652be04a8113a2"},
        {4, 64, "164b7a7bfcf819e2e395fbe73b56e0a387bd64222e831fd610270cd7ea2505549758bf75c05a994a6d034f65f8f0e6fdcaeab1a34d4a6b4b636e070a38bce737",
         "23612f1c767d023f0a0d618698befd28efd2909c00597eacd2b50e2310c8cc3f91decbe658279d59c93eb5a92f1ae6368e0980e7adfeec411ac4a770f09ab658"},
        {5, 28, "a30e01098bc6dbbf45690f3a7e9e6d0f8bbea2a39e6148008fd05e44",
         "4ff70ae451565e72b0f6cd02e62c3a3bbcb15aedcfbc0727b3b7b6db"},
    };
    for (const auto& c : cases) {
        for (const std::string* key : {&short_key, &long_key}) {
            const char* const expected = key == &short_key ? c.with_short : c.with_long;
            uint8_t mac[64 + 1];
            std::memset(mac, 0x5a, sizeof(mac));
            cc::hmac(c.algorithm, key->data(), key->size(), data.data(), data.size(), mac);
            EXPECT_EQ(hex_of(mac, c.size), expected) << c.algorithm;
            EXPECT_EQ(mac[c.size], 0x5a) << c.algorithm;
            uint8_t context[384 + 1];
            context[384] = 0x5a;
            cc::hmac_init(context, c.algorithm, key->data(), key->size());
            for (char b : data) cc::hmac_update(context, &b, 1);
            cc::hmac_final(context, mac);
            EXPECT_EQ(hex_of(mac, c.size), expected) << c.algorithm;
            EXPECT_EQ(context[384], 0x5a);
        }
    }
}

TEST(CommonCrypto, Pbkdf2) {
    const std::string password = "passwordPASSWORDpassword", salt = "saltSALTsaltSALTsaltSALTsaltSALTsalt";
    const auto* s = reinterpret_cast<const uint8_t*>(salt.data());
    const struct {
        uint32_t prf;
        const char* expected;
    } cases[] = {
        {1, "3d2eec4fe41c849b80c8d83662c0e44a8b291a964cf2f07038b6b89a48612c5a25284e6605e123296ec60ddb0cc22fb85e81dbde1e397d82fefe8c5c5b7fb1f93ff03beb5d7a49aab3f4da"},
        {2, "056c4ba438ded91fc14e0594e6f52b87e1f3690c0dc0fbc05784ed9a754ca780e6c017e80c8de278f68324e2d6d80ae20813ea18451e5347d005e920c9636f05e43d109a21cf1586ab4fe3"},
        {3, "348c89dbcbd32b2f32d814b8116e84cf2b17347ebc1800181c4e2a1fb8dd53e1c635518c7dac47e94561f2686056e5fcd3989bf8960bb2a36c90340586c4faca44d5627a75ce351154b9ff"},
        {4, "819143ad66df9a552559b9e131c52ae6c5c1b0eed18f4d283b8c5c9eaeb92b392c147cc2d2869d58ffe2f7da13d15f8d925721f0ed1afafa24480d55cf6060b17f112a3de74cae25fdf356"},
        {5, "8c0511f4c6e597c6ac6315d8f0362e225f3c501495ba23b868c005174dc4ee71115b59f9e60cd9532fa33e0f75aefe30225c583a186cd82bd4daea9724a3d3b804f75bdd41494fa324cab2"},
    };
    uint8_t key[75];
    for (const auto& c : cases) {
        ASSERT_EQ(cc::pbkdf2(2, password.data(), password.size(), s, salt.size(), c.prf, 4096, key, sizeof(key)), 0);
        EXPECT_EQ(hex_of(key, sizeof(key)), c.expected) << c.prf;
    }
    EXPECT_NE(cc::pbkdf2(2, password.data(), password.size(), s, salt.size(), 6, 1, key, sizeof(key)), 0);
    EXPECT_NE(cc::pbkdf2(2, password.data(), password.size(), s, salt.size(), 1, 0, key, sizeof(key)), 0);
    EXPECT_NE(cc::pbkdf2(1, password.data(), password.size(), s, salt.size(), 1, 1, key, sizeof(key)), 0);
}
