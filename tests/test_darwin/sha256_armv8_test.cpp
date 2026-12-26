// The SHA-256 of runtime/darwin/sha256_armv8.hpp against the portable one. On the PC the processor's instructions are those of
// sha256_model/arm_neon.h; on a phone (--device) they are the real ones, and darwin_commoncrypto.cpp uses them as well: there
// its published test vectors are the check. Runner: tests/test_darwin/run_commoncrypto_test.py.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <random>
#include <vector>

#include "darwin/darwin_commoncrypto.hpp"
#include "darwin/sha256_armv8.hpp"

#if defined(__aarch64__)
#include <sys/auxv.h>
#endif

namespace cc = machlator::darwin::cc;

namespace {

using u128 = unsigned __int128;

// FIPS 180-4: the first 32 bits of the fractions of the cube roots of the first 64 primes.
std::vector<uint32_t> constants() {
    std::vector<uint32_t> k;
    for (uint32_t p = 2; k.size() < 64; ++p) {
        bool prime = true;
        for (uint32_t d = 2; d * d <= p; ++d) prime = prime && p % d != 0;
        if (!prime) continue;
        uint64_t root = 0;  // of p * 2^96
        for (int bit = 35; bit >= 0; --bit) {
            const uint64_t r = root | (uint64_t{1} << bit);
            if (static_cast<u128>(r) * r * r <= static_cast<u128>(p) << 96) root = r;
        }
        k.push_back(static_cast<uint32_t>(root));
    }
    return k;
}
const std::vector<uint32_t> kConstants = constants();
const uint32_t kStart[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

bool has_instructions() {
#if defined(__aarch64__)
    return (::getauxval(AT_HWCAP) & (1UL << 6)) != 0;  // HWCAP_SHA2
#else
    return true;
#endif
}

// The whole digest, its blocks given `at_once` at a time.
std::vector<uint8_t> digest(const uint8_t* p, size_t n, size_t at_once) {
    uint32_t h[8];
    std::memcpy(h, kStart, sizeof(h));
    const size_t whole = n / 64;
    for (size_t b = 0; b < whole; b += at_once) {
        cc::sha256_blocks_armv8(h, p + b * 64, std::min(at_once, whole - b), kConstants.data());
    }
    std::vector<uint8_t> tail(p + whole * 64, p + n);
    tail.push_back(0x80);
    while (tail.size() % 64 != 56) tail.push_back(0);
    for (int i = 7; i >= 0; --i) tail.push_back(static_cast<uint8_t>(static_cast<uint64_t>(n) * 8 >> (8 * i)));
    cc::sha256_blocks_armv8(h, tail.data(), tail.size() / 64, kConstants.data());
    std::vector<uint8_t> out;
    for (const uint32_t w : h) {
        for (int i = 3; i >= 0; --i) out.push_back(static_cast<uint8_t>(w >> (8 * i)));
    }
    return out;
}
std::vector<uint8_t> expected(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out(32);
    cc::sha256(p, static_cast<uint32_t>(n), out.data());
    return out;
}

}  // namespace

TEST(Sha256Armv8, SameAsThePortableCode) {
    if (!has_instructions()) GTEST_SKIP() << "no SHA-256 instructions";
    std::mt19937 rng(20261223);
    std::vector<uint8_t> data(70000);
    for (uint8_t& b : data) b = static_cast<uint8_t>(rng());
    for (size_t n = 0; n <= 520; ++n) {
        const uint8_t* p = data.data() + n % 17;  // not aligned
        ASSERT_EQ(digest(p, n, 1000), expected(p, n)) << n;
        ASSERT_EQ(digest(p, n, 1), expected(p, n)) << n;
    }
    for (int i = 0; i < 300; ++i) {
        const size_t from = rng() % 4096, n = rng() % (data.size() - from);
        ASSERT_EQ(digest(data.data() + from, n, 1 + rng() % 40), expected(data.data() + from, n)) << from << " " << n;
    }
    for (const int fill : {0x00, 0xff, 0x80, 0x7f}) {
        const std::vector<uint8_t> same(4096, static_cast<uint8_t>(fill));
        EXPECT_EQ(digest(same.data(), same.size(), 7), expected(same.data(), same.size())) << fill;
    }
}

TEST(Sha256Armv8, NoBlocksChangeNothing) {
    if (!has_instructions()) GTEST_SKIP() << "no SHA-256 instructions";
    uint32_t h[8];
    std::memcpy(h, kStart, sizeof(h));
    cc::sha256_blocks_armv8(h, nullptr, 0, kConstants.data());
    EXPECT_EQ(std::memcmp(h, kStart, sizeof(h)), 0);
}
