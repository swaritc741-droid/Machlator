// CommonCrypto's ciphers (runtime/darwin/darwin_cryptor.cpp): the examples of NIST SP 800-38A, and what OpenSSL makes of the
// same bytes for every algorithm, mode and length below. Runner: tests/test_darwin/run_commoncrypto_test.py.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "darwin/darwin_commoncrypto.hpp"

namespace cc = machlator::darwin::cc;

namespace {

using Bytes = std::vector<uint8_t>;

Bytes run_of(size_t n, int step, int first) {
    Bytes out(n);
    for (size_t i = 0; i < n; ++i) out[i] = static_cast<uint8_t>(step * static_cast<int>(i) + first);
    return out;
}
Bytes text_of(size_t n) { return run_of(n, 7, 3); }
Bytes key_of(size_t n) { return run_of(n, 11, 5); }
const Bytes kIv = run_of(16, 13, 0xf0);

std::string hex(const Bytes& b) {
    std::string s;
    char two[3];
    for (const uint8_t v : b) {
        std::snprintf(two, sizeof(two), "%02x", v);
        s += two;
    }
    return s;
}
Bytes from_hex(const std::string& s) {
    Bytes out;
    for (size_t i = 0; i + 1 < s.size(); i += 2) out.push_back(static_cast<uint8_t>(std::stoi(s.substr(i, 2), nullptr, 16)));
    return out;
}
std::string sum(const Bytes& b) {
    Bytes md(32);
    cc::sha256(b.data(), static_cast<uint32_t>(b.size()), md.data());
    return hex(md).substr(0, 32);
}

struct Case {
    uint32_t algorithm;
    size_t key;
    uint32_t mode, padding;
    size_t text, made;
    const char* sum;  // the first 16 bytes of the SHA-256 of what OpenSSL made
};
const Case kCases[] = {
    {0, 16, 1, 0, 16, 16, "e977c18d4e89274607698df6d2aad7fc"},
    {0, 16, 1, 0, 1024, 1024, "8e0326e768242cfcbe1c7d81fbc66bc8"},
    {0, 16, 1, 1, 0, 16, "6a78db1832ff84d734bc1e6bc9d88ec5"},
    {0, 16, 1, 1, 5, 16, "7d3f5538fe7d60ba986885e4bf5846ea"},
    {0, 16, 1, 1, 16, 32, "0f474aded108c779584b1880cb178b25"},
    {0, 16, 1, 1, 100, 112, "97a7e5af7bf1f61d830de7aa6be6eb8e"},
    {0, 16, 1, 1, 1024, 1040, "625161eaa5a5adf7bf2d614b1990cae8"},
    {0, 16, 2, 0, 16, 16, "ca93b602c3d882fad0e21228a9400ba1"},
    {0, 16, 2, 0, 1024, 1024, "c8eccd2dcc3fc04c6ce69053923d5645"},
    {0, 16, 2, 1, 0, 16, "23aad8ac1c38526d263ce0f30a9c1f83"},
    {0, 16, 2, 1, 5, 16, "28b2c43bc36b3aff4e8d6b503796ef3b"},
    {0, 16, 2, 1, 16, 32, "35fbe8947f46d0c9ce8f6d09fa20caae"},
    {0, 16, 2, 1, 100, 112, "2655fdbd8a660d3dc0b023d9a81fd419"},
    {0, 16, 2, 1, 1024, 1040, "086771152310f3b9252c415847b7953a"},
    {0, 16, 3, 0, 1, 1, "b5c9a5f48292e3fbc1b4b3cd495d76cf"},
    {0, 16, 3, 0, 100, 100, "6dd6a8f82598290bc73d672ffb2daf12"},
    {0, 16, 3, 0, 1000, 1000, "636fa9b53f699baf4ecfe51c566ddfee"},
    {0, 16, 4, 0, 1, 1, "b5c9a5f48292e3fbc1b4b3cd495d76cf"},
    {0, 16, 4, 0, 100, 100, "525d400a0065858bd185e689a87719d6"},
    {0, 16, 4, 0, 1000, 1000, "974cec960c78eb36339b2de81f65b006"},
    {0, 16, 7, 0, 1, 1, "b5c9a5f48292e3fbc1b4b3cd495d76cf"},
    {0, 16, 7, 0, 100, 100, "61d1fe8d31be9fb8e887e0218d766d18"},
    {0, 16, 7, 0, 1000, 1000, "7f3ffacc5234ae4fbf5bb23d9e75ff60"},
    {0, 16, 10, 0, 1, 1, "b5c9a5f48292e3fbc1b4b3cd495d76cf"},
    {0, 16, 10, 0, 100, 100, "53104add215be99f7ce774de689c625f"},
    {0, 16, 10, 0, 1000, 1000, "96fc683c604a76a95e6ae73dc3c67b67"},
    {0, 24, 1, 0, 16, 16, "dbd836632301714c2f0fb448d23be9fb"},
    {0, 24, 1, 0, 1024, 1024, "868a4deb7a034755d5b45194ec8c9fe4"},
    {0, 24, 1, 1, 0, 16, "07ddb176716707344f5050f938a29aa9"},
    {0, 24, 1, 1, 5, 16, "3e18247240fa210c6b8a95e8bbb09c92"},
    {0, 24, 1, 1, 16, 32, "b107f5877c49e3cd052c5224c3c1ceae"},
    {0, 24, 1, 1, 100, 112, "8d2bcb96795aa0628256516d94865d97"},
    {0, 24, 1, 1, 1024, 1040, "f21ac8a7263bffdeb4ead7eb8a25f170"},
    {0, 24, 2, 0, 16, 16, "1fa498854075f5c083b2525a89502793"},
    {0, 24, 2, 0, 1024, 1024, "953a68dd5169a7b0cad0424269dfd9ef"},
    {0, 24, 2, 1, 0, 16, "cb631ef1a1c4303b5747f084a094c8f7"},
    {0, 24, 2, 1, 5, 16, "9832b9ecce33709d4fa8f4ef3d56affa"},
    {0, 24, 2, 1, 16, 32, "bd58a4d4f8f49531d26c0b446cc8e34f"},
    {0, 24, 2, 1, 100, 112, "1bb3352e90270264df674d326f4635a5"},
    {0, 24, 2, 1, 1024, 1040, "daf0af74e95ebb29363d1f257a462a83"},
    {0, 24, 3, 0, 1, 1, "3ebe1b59762a1c8020c1efe3747dd07f"},
    {0, 24, 3, 0, 100, 100, "4c57b36ea4ec363fa61a4b4302b483d2"},
    {0, 24, 3, 0, 1000, 1000, "c8dd722be928111fca06e8b54a63eef2"},
    {0, 24, 4, 0, 1, 1, "3ebe1b59762a1c8020c1efe3747dd07f"},
    {0, 24, 4, 0, 100, 100, "087c36b458ef72fa87106c376488a412"},
    {0, 24, 4, 0, 1000, 1000, "260347c342e7363e6cb549993dab0ac3"},
    {0, 24, 7, 0, 1, 1, "3ebe1b59762a1c8020c1efe3747dd07f"},
    {0, 24, 7, 0, 100, 100, "770bdca3b7fe9eddae6a74ec5c5d3330"},
    {0, 24, 7, 0, 1000, 1000, "84504adb30ba1bbdb2d0b3dd6fdf449f"},
    {0, 24, 10, 0, 1, 1, "3ebe1b59762a1c8020c1efe3747dd07f"},
    {0, 24, 10, 0, 100, 100, "4205c924c6b237936253519daff014c1"},
    {0, 24, 10, 0, 1000, 1000, "bde837e528e0a0eeb17a46719212f1c3"},
    {0, 32, 1, 0, 16, 16, "8cf19e6b1197892600dd94d182a906b5"},
    {0, 32, 1, 0, 1024, 1024, "4b6f4aa7403260389ca6c35619c2e9d3"},
    {0, 32, 1, 1, 0, 16, "fad342c240407433ac2714cd67213ef1"},
    {0, 32, 1, 1, 5, 16, "ef46d004baa654674c4dc5e54a0ff7ec"},
    {0, 32, 1, 1, 16, 32, "512452c0155cebc838d9a2850c71fc51"},
    {0, 32, 1, 1, 100, 112, "df917f83e0a7ea0419036cedc4594da5"},
    {0, 32, 1, 1, 1024, 1040, "5aa864c807d7e56dd9b167c05fb8fa25"},
    {0, 32, 2, 0, 16, 16, "818d218135ab01a8a90426b0641fbaff"},
    {0, 32, 2, 0, 1024, 1024, "162f48b1cdebe42b70e32a214a9ecc11"},
    {0, 32, 2, 1, 0, 16, "b64b1aebb2304db7fb5600c5d31923a2"},
    {0, 32, 2, 1, 5, 16, "7a6d11e0ff5baf31a5c180b1eff1f4f0"},
    {0, 32, 2, 1, 16, 32, "bee49f7f504c7f678098b93c4645e507"},
    {0, 32, 2, 1, 100, 112, "e680095f8b35c06aebdcf92a7ba2067a"},
    {0, 32, 2, 1, 1024, 1040, "f1393077f477f7b7bacecc5388878ccb"},
    {0, 32, 3, 0, 1, 1, "28969cdfa74a12c82f3bad960b0b000a"},
    {0, 32, 3, 0, 100, 100, "9d78d8c765890b1c3bdeddbc776f39dc"},
    {0, 32, 3, 0, 1000, 1000, "1ec63d3f9043f34a70f4ffdffb710269"},
    {0, 32, 4, 0, 1, 1, "28969cdfa74a12c82f3bad960b0b000a"},
    {0, 32, 4, 0, 100, 100, "4d005c934b13a6ce669c391058f57b8c"},
    {0, 32, 4, 0, 1000, 1000, "28d0c937b4afc082f9a7963e1ca87ea6"},
    {0, 32, 7, 0, 1, 1, "28969cdfa74a12c82f3bad960b0b000a"},
    {0, 32, 7, 0, 100, 100, "0b6590259fce90b601287ad1a80322c5"},
    {0, 32, 7, 0, 1000, 1000, "885fbf56bb49e9426f6120fe11dc2ea4"},
    {0, 32, 10, 0, 1, 1, "28969cdfa74a12c82f3bad960b0b000a"},
    {0, 32, 10, 0, 100, 100, "0ceacbcfa032c7373af4b6c16a37a348"},
    {0, 32, 10, 0, 1000, 1000, "25f3dd8e4f9b9f24a9d41032861823bd"},
    {1, 8, 1, 0, 16, 16, "e261652eaf86c4beb1d09ca7f2e26a3a"},
    {1, 8, 1, 0, 1024, 1024, "f7fce8f5ebadf31c20648d4e7c5f6fa3"},
    {1, 8, 1, 1, 0, 8, "d2b4dc9b0c4d00266ece78a1380e214c"},
    {1, 8, 1, 1, 5, 8, "95531f9b6e21d77ea5aa4266ef7f4cf8"},
    {1, 8, 1, 1, 16, 24, "ad75871a5b260930844e0c83bdbecb07"},
    {1, 8, 1, 1, 100, 104, "1c1be1e885fd120be5fa6f1eb11812dc"},
    {1, 8, 1, 1, 1024, 1032, "784fa5ae7a35ec002a15174178d8f71e"},
    {1, 8, 2, 0, 16, 16, "775ece0b49546d5e2b49ff308b96a512"},
    {1, 8, 2, 0, 1024, 1024, "b8c7959c5850777e6e8af219b31d258e"},
    {1, 8, 2, 1, 0, 8, "0bbcfbb4f28909d14cacc5b58d6eb8b6"},
    {1, 8, 2, 1, 5, 8, "15886c06057974fae1f2304d8a568d82"},
    {1, 8, 2, 1, 16, 24, "5aa106088bc0e32f8bb39b16c3a39c40"},
    {1, 8, 2, 1, 100, 104, "158881ec4cfa27cfe6b8cbf945a14068"},
    {1, 8, 2, 1, 1024, 1032, "092bd9985b187cd5b06b681137d48cd9"},
    {1, 8, 3, 0, 1, 1, "8a331fdde7032f33a71e1b2e257d8016"},
    {1, 8, 3, 0, 100, 100, "5e32e2e4ee9cdc09d81ab5a1c70867c5"},
    {1, 8, 3, 0, 1000, 1000, "f92319e3c0c04a6e26e98df52f609d93"},
    {1, 8, 7, 0, 1, 1, "8a331fdde7032f33a71e1b2e257d8016"},
    {1, 8, 7, 0, 100, 100, "0bdae099820e69cf1f120ee675bbe55b"},
    {1, 8, 7, 0, 1000, 1000, "ccb5ae9f7d0a28284dd0707e6782c8b8"},
    {1, 8, 10, 0, 1, 1, "8a331fdde7032f33a71e1b2e257d8016"},
    {1, 8, 10, 0, 100, 100, "919792bad79071db0094354681d443dd"},
    {1, 8, 10, 0, 1000, 1000, "bacfb13a75b179762fb42b03e1a673d6"},
    {2, 24, 1, 0, 16, 16, "bbe54a7e021e303132e0d285a9dbf5b3"},
    {2, 24, 1, 0, 1024, 1024, "0e4ea55013bc07f04fc79f08f15944ae"},
    {2, 24, 1, 1, 0, 8, "efcb95ea3e2d61e3f6f2085d3b4fb5ea"},
    {2, 24, 1, 1, 5, 8, "2496f3c1d8b8a5f80deec141dea598cc"},
    {2, 24, 1, 1, 16, 24, "737bf0e28953b89bfab92f621a4c55bc"},
    {2, 24, 1, 1, 100, 104, "7c9e10ebbf844377917f2b11ea4a22d8"},
    {2, 24, 1, 1, 1024, 1032, "64973e0928059a9e0ff76adae3c69227"},
    {2, 24, 2, 0, 16, 16, "03981f78124f6eb9d270a5883eac2a8f"},
    {2, 24, 2, 0, 1024, 1024, "0a1da4e2257765dd628b3c58555b4cf1"},
    {2, 24, 2, 1, 0, 8, "b4a66a77be0d991c353e73f4f9a793bd"},
    {2, 24, 2, 1, 5, 8, "6675b3c6be86f5ecc0723466040ae389"},
    {2, 24, 2, 1, 16, 24, "b245646146c3d56c7bf857b16b6755f0"},
    {2, 24, 2, 1, 100, 104, "b2e74d32e95ad1f0302955d3a88966e0"},
    {2, 24, 2, 1, 1024, 1032, "866e40af321dae35df75359594d5dbb2"},
    {2, 24, 3, 0, 1, 1, "c557e71380112b980eaf1145fa806211"},
    {2, 24, 3, 0, 100, 100, "480433266b6bd80b14d79e14b119e7ba"},
    {2, 24, 3, 0, 1000, 1000, "bc1587ee52596259c542556fc68844d6"},
    {2, 24, 7, 0, 1, 1, "c557e71380112b980eaf1145fa806211"},
    {2, 24, 7, 0, 100, 100, "f9232f6385aaf08dd07256ecea422b9a"},
    {2, 24, 7, 0, 1000, 1000, "15300acdcef51d06bf034d526d34c32e"},
    {2, 24, 10, 0, 1, 1, "c557e71380112b980eaf1145fa806211"},
    {2, 24, 10, 0, 100, 100, "c2fccdd4ab96aecdff56ee7b0a981782"},
    {2, 24, 10, 0, 1000, 1000, "657029ef18d89603c13c64e05e70fbee"},
    {4, 5, 9, 0, 777, 777, "ea21d8a6d8196fc8a50689a3061a29d6"},
    {4, 16, 9, 0, 777, 777, "fe70dafde4e693f4459faeef8220a3a2"},
};

// In pieces of `step` bytes; `in_place`: written over the input.
Bytes pieces(uint32_t operation, const Case& c, const Bytes& in, size_t step, bool in_place) {
    void* cryptor = nullptr;
    const Bytes key = key_of(c.key);
    EXPECT_EQ(cc::cryptor_create_with_mode(operation, c.mode, c.algorithm, c.padding, kIv.data(), key.data(), key.size(), nullptr, 0, 0,
                                           0, &cryptor), 0);
    Bytes out(in.size() + 16);
    if (in_place) std::copy(in.begin(), in.end(), out.begin());
    const uint8_t* from = in_place ? out.data() : in.data();
    size_t made = 0, moved = 0;
    for (size_t at = 0; at < in.size(); at += step) {
        const size_t n = std::min(step, in.size() - at);
        const size_t told = cc::cryptor_output_length(cryptor, n, false);
        EXPECT_EQ(cc::cryptor_update(cryptor, from + at, n, out.data() + made, out.size() - made, &moved), 0);
        EXPECT_LE(moved, told);
        made += moved;
    }
    EXPECT_EQ(cc::cryptor_final(cryptor, out.data() + made, out.size() - made, &moved), 0);
    out.resize(made + moved);
    EXPECT_EQ(cc::cryptor_release(cryptor), 0);
    return out;
}

}  // namespace

TEST(Cryptor, NistExamples) {
    const Bytes key = from_hex("2b7e151628aed2a6abf7158809cf4f3c");
    const Bytes text = from_hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    const Bytes iv = from_hex("000102030405060708090a0b0c0d0e0f"), counter = from_hex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    const struct {
        uint32_t mode;
        const Bytes& iv;
        const char* expected;
    } cases[] = {
        {1, iv, "3ad77bb40d7a3660a89ecaf32466ef97f5d3d58503b9699de785895a96fdbaaf"},
        {2, iv, "7649abac8119b246cee98e9b12e9197d5086cb9b507219ee95db113a917678b2"},
        {3, iv, "3b3fd92eb72dad20333449f8e83cfb4ac8a64537a0b3a93fcde3cdad9f1ce58b"},
        {7, iv, "3b3fd92eb72dad20333449f8e83cfb4a7789508d16918f03f53c52dac54ed825"},
        {4, counter, "874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff"},
    };
    for (const auto& c : cases) {
        void* cryptor = nullptr;
        // Both ways of calling: with the last arguments apart, and with two of them in one slot.
        ASSERT_EQ(cc::cryptor_create_with_mode_arm64(0, c.mode, 0, 0, c.iv.data(), key.data(), 16, nullptr, 0, 0, &cryptor), 0);
        Bytes out(32);
        size_t moved = 0;
        EXPECT_EQ(cc::cryptor_update(cryptor, text.data(), 32, out.data(), 32, &moved), 0);
        EXPECT_EQ(moved, 32u);
        EXPECT_EQ(hex(out), c.expected) << c.mode;
        // Again from the start, with the IV given anew.
        EXPECT_EQ(cc::cryptor_reset(cryptor, c.iv.data()), 0);
        EXPECT_EQ(cc::cryptor_update(cryptor, text.data(), 32, out.data(), 32, &moved), 0);
        EXPECT_EQ(hex(out), c.expected) << c.mode;
        EXPECT_EQ(cc::cryptor_final(cryptor, nullptr, 0, &moved), 0);
        EXPECT_EQ(moved, 0u);
        cc::cryptor_release(cryptor);
    }
}

TEST(Cryptor, AsOpenSslDoes) {
    for (const Case& c : kCases) {
        const Bytes text = text_of(c.text);
        const std::string name = "algorithm " + std::to_string(c.algorithm) + ", key " + std::to_string(c.key) + ", mode " +
                                 std::to_string(c.mode) + ", padding " + std::to_string(c.padding) + ", " + std::to_string(c.text) + " bytes";
        for (const size_t step : {size_t{1}, size_t{7}, size_t{16}, size_t{33}, size_t{4096}}) {
            for (const bool in_place : {false, true}) {
                const Bytes made = pieces(0, c, text, step, in_place);
                ASSERT_EQ(made.size(), c.made) << name;
                ASSERT_EQ(sum(made), c.sum) << name << ", in pieces of " << step << (in_place ? ", in place" : "");
                ASSERT_EQ(hex(pieces(1, c, made, step, in_place)), hex(text)) << name << ", back in pieces of " << step;
            }
        }
        if (c.mode > 2) continue;
        const uint32_t options = c.padding | (c.mode == 1 ? 2u : 0u);
        const Bytes key = key_of(c.key);
        Bytes made(c.made), back(c.made);
        size_t moved = 0;
        ASSERT_EQ(cc::crypt(0, c.algorithm, options, key.data(), key.size(), kIv.data(), text.data(), text.size(), made.data(), made.size(),
                            &moved), 0) << name;
        ASSERT_EQ(moved, c.made) << name;
        ASSERT_EQ(sum(made), c.sum) << name;
        ASSERT_EQ(cc::crypt(1, c.algorithm, options, key.data(), key.size(), kIv.data(), made.data(), made.size(), back.data(), text.size(),
                            &moved), 0) << name;
        back.resize(moved);
        ASSERT_EQ(hex(back), hex(text)) << name;
    }
}

TEST(Cryptor, WhatIsRefused) {
    const Bytes key = key_of(32), text = text_of(100);
    Bytes out(256);
    size_t moved = 99;
    // Too little room: how much is needed is told.
    EXPECT_EQ(cc::crypt(0, 0, 1, key.data(), 32, nullptr, text.data(), 100, out.data(), 100, &moved), -4301);
    EXPECT_EQ(moved, 112u);
    EXPECT_EQ(cc::crypt(0, 0, 0, key.data(), 32, nullptr, text.data(), 100, out.data(), 256, &moved), -4303);  // not whole blocks
    EXPECT_EQ(moved, 0u);
    EXPECT_EQ(cc::crypt(0, 0, 1, key.data(), 15, nullptr, text.data(), 100, out.data(), 256, &moved), -4310);  // no such key
    EXPECT_EQ(cc::crypt(0, 5, 1, key.data(), 16, nullptr, text.data(), 100, out.data(), 256, &moved), -4305);  // RC2
    EXPECT_EQ(cc::crypt(0, 0, 1, nullptr, 16, nullptr, text.data(), 100, out.data(), 256, &moved), -4300);
    // Padding that is none: the wrong key.
    ASSERT_EQ(cc::crypt(0, 0, 1, key.data(), 32, nullptr, text.data(), 100, out.data(), 256, &moved), 0);
    const Bytes made(out.begin(), out.begin() + static_cast<long>(moved));
    Bytes other = key;
    other[0] ^= 1;
    EXPECT_EQ(cc::crypt(1, 0, 1, other.data(), 32, nullptr, made.data(), made.size(), out.data(), 256, &moved), -4304);
    EXPECT_EQ(cc::cryptor_update(nullptr, text.data(), 16, out.data(), 256, &moved), -4300);
    EXPECT_EQ(cc::cryptor_release(nullptr), 0);
}
