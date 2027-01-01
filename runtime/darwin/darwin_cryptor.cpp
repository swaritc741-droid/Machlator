// CommonCrypto's ciphers: CCCrypt and the CCCryptor functions, with libSystem's C signatures (darwin_commoncrypto.hpp).
// AES, DES, triple DES and RC4, in the modes ECB, CBC, CFB, CFB8, OFB and CTR. .NET programs encrypt with them: Terraria
// and tModLoader keep a player's file as AES in CBC mode, and could not save a new character while every call was refused.
//
// Written from FIPS 197 (AES), FIPS 46-3 (DES) and NIST SP 800-38A (modes). Tests: tests/test_darwin/cryptor_test.cpp.

#include "darwin_commoncrypto.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <new>
#include <vector>

namespace machlator::darwin::cc {
namespace {

// CommonCryptoError.h
constexpr int32_t kParamError = -4300, kBufferTooSmall = -4301, kMemoryFailure = -4302, kAlignmentError = -4303,
                  kDecodeError = -4304, kUnimplemented = -4305, kKeySizeError = -4310;
// CommonCryptor.h
enum Operation : uint32_t { kEncrypt = 0, kDecrypt = 1 };
enum Algorithm : uint32_t { kAes = 0, kDes = 1, kTripleDes = 2, kRc4 = 4 };
enum Mode : uint32_t { kEcb = 1, kCbc = 2, kCfb = 3, kCtr = 4, kOfb = 7, kRc4Mode = 9, kCfb8 = 10 };
constexpr uint32_t kOptionPadding = 1, kOptionEcb = 2;
constexpr size_t kMostBlock = 16;

constexpr uint32_t load32(const uint8_t* p) {
    return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
}
constexpr void store32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}

// ---- AES ----

constexpr uint8_t times(uint8_t a, uint8_t b) {  // in GF(2^8), modulo x^8 + x^4 + x^3 + x + 1
    uint8_t out = 0;
    for (; b; b >>= 1) {
        if (b & 1) out ^= a;
        a = static_cast<uint8_t>(a << 1 ^ (a & 0x80 ? 0x1b : 0));
    }
    return out;
}

struct AesTables {
    std::array<uint8_t, 256> box{}, unbox{};
    std::array<uint32_t, 256> mix{}, unmix{};  // a byte's part of its column after the S-box and MixColumns; and back
};

constexpr AesTables make_aes_tables() {
    AesTables t;
    // Powers of 3 run through every byte but 0; the inverse of 3^i is 3^(255 - i).
    std::array<uint8_t, 256> power{};
    uint8_t x = 1;
    for (int i = 0; i < 255; ++i) {
        power[i] = x;
        x = times(x, 3);
    }
    for (int i = 0; i < 256; ++i) {
        uint8_t inverse = 0;
        for (int k = 0; i && k < 255; ++k) {
            if (power[k] == i) inverse = power[(255 - k) % 255];
        }
        const uint8_t s = static_cast<uint8_t>(inverse ^ std::rotl(inverse, 1) ^ std::rotl(inverse, 2) ^ std::rotl(inverse, 3) ^
                                               std::rotl(inverse, 4) ^ 0x63);
        t.box[i] = s;
        t.unbox[s] = static_cast<uint8_t>(i);
    }
    for (int i = 0; i < 256; ++i) {
        const uint8_t s = t.box[i], u = t.unbox[i];
        t.mix[i] = uint32_t{times(s, 2)} << 24 | uint32_t{s} << 16 | uint32_t{s} << 8 | times(s, 3);
        t.unmix[i] = uint32_t{times(u, 14)} << 24 | uint32_t{times(u, 9)} << 16 | uint32_t{times(u, 13)} << 8 | times(u, 11);
    }
    return t;
}

const AesTables& aes_tables() {
    static const AesTables s_tables = make_aes_tables();
    return s_tables;
}

struct AesKey {
    uint32_t words[60];
    uint32_t rounds;
};

void aes_key(AesKey& k, const uint8_t* key, size_t length, bool backwards) {
    const AesTables& t = aes_tables();
    const auto boxed = [&](uint32_t w) {
        return uint32_t{t.box[w >> 24]} << 24 | uint32_t{t.box[w >> 16 & 255]} << 16 | uint32_t{t.box[w >> 8 & 255]} << 8 |
               t.box[w & 255];
    };
    const uint32_t n = static_cast<uint32_t>(length / 4);
    k.rounds = n + 6;
    const uint32_t all = 4 * (k.rounds + 1);
    uint8_t round_constant = 1;
    for (uint32_t i = 0; i < all; ++i) {
        if (i < n) {
            k.words[i] = load32(key + 4 * i);
            continue;
        }
        uint32_t w = k.words[i - 1];
        if (i % n == 0) {
            w = boxed(std::rotl(w, 8)) ^ uint32_t{round_constant} << 24;
            round_constant = times(round_constant, 2);
        } else if (n > 6 && i % n == 4) {
            w = boxed(w);
        }
        k.words[i] = k.words[i - n] ^ w;
    }
    if (!backwards) return;
    // The equivalent inverse cipher: the round keys from the last to the first, the inner ones through InvMixColumns.
    for (uint32_t a = 0, b = all - 4; a < b; a += 4, b -= 4) std::swap_ranges(k.words + a, k.words + a + 4, k.words + b);
    for (uint32_t i = 4; i < all - 4; ++i) {
        const uint32_t w = k.words[i];
        k.words[i] = t.unmix[t.box[w >> 24]] ^ std::rotr(t.unmix[t.box[w >> 16 & 255]], 8) ^
                     std::rotr(t.unmix[t.box[w >> 8 & 255]], 16) ^ std::rotr(t.unmix[t.box[w & 255]], 24);
    }
}

template <bool kBackwards>
void aes_block(const AesKey& k, const uint8_t* in, uint8_t* out) {
    const AesTables& t = aes_tables();
    const auto& mix = kBackwards ? t.unmix : t.mix;
    const auto& box = kBackwards ? t.unbox : t.box;
    // ShiftRows takes a column's second byte from the next column, going back from the one before.
    constexpr int kStep = kBackwards ? 3 : 1;
    uint32_t s[4], n[4];
    const uint32_t* key = k.words;
    for (int i = 0; i < 4; ++i) s[i] = load32(in + 4 * i) ^ key[i];
    for (uint32_t round = 1; round < k.rounds; ++round) {
        key += 4;
        for (int i = 0; i < 4; ++i) {
            n[i] = mix[s[i] >> 24] ^ std::rotr(mix[s[(i + kStep) & 3] >> 16 & 255], 8) ^
                   std::rotr(mix[s[(i + 2) & 3] >> 8 & 255], 16) ^ std::rotr(mix[s[(i + 3 * kStep) & 3] & 255], 24) ^ key[i];
        }
        std::copy(n, n + 4, s);
    }
    key += 4;
    for (int i = 0; i < 4; ++i) {
        n[i] = (uint32_t{box[s[i] >> 24]} << 24 | uint32_t{box[s[(i + kStep) & 3] >> 16 & 255]} << 16 |
                uint32_t{box[s[(i + 2) & 3] >> 8 & 255]} << 8 | box[s[(i + 3 * kStep) & 3] & 255]) ^ key[i];
    }
    for (int i = 0; i < 4; ++i) store32(out + 4 * i, n[i]);
}

// ---- DES ----

// The bits of `v` (`width` of them, numbered from 1 at the top as in the standard) in the order of `table`.
template <size_t N>
constexpr uint64_t permuted(uint64_t v, int width, const std::array<uint8_t, N>& table) {
    uint64_t out = 0;
    for (const uint8_t bit : table) out = out << 1 | (v >> (width - bit) & 1);
    return out;
}

constexpr std::array<uint8_t, 64> kFirst = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4,
                                            62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
                                            57, 49, 41, 33, 25, 17, 9,  1, 59, 51, 43, 35, 27, 19, 11, 3,
                                            61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
constexpr std::array<uint8_t, 64> make_last() {
    std::array<uint8_t, 64> out{};
    for (int i = 0; i < 64; ++i) out[kFirst[i] - 1] = static_cast<uint8_t>(i + 1);
    return out;
}
constexpr std::array<uint8_t, 64> kLast = make_last();
constexpr std::array<uint8_t, 32> kSpread = {16, 7, 20, 21, 29, 12, 28, 17, 1,  15, 23, 26, 5,  18, 31, 10,
                                             2,  8, 24, 14, 32, 27, 3,  9,  19, 13, 30, 6,  22, 11, 4,  25};
constexpr std::array<uint8_t, 56> kKeyFirst = {57, 49, 41, 33, 25, 17, 9,  1,  58, 50, 42, 34, 26, 18, 10, 2,  59, 51, 43,
                                               35, 27, 19, 11, 3,  60, 52, 44, 36, 63, 55, 47, 39, 31, 23, 15, 7,  62, 54,
                                               46, 38, 30, 22, 14, 6,  61, 53, 45, 37, 29, 21, 13, 5,  28, 20, 12, 4};
constexpr std::array<uint8_t, 48> kKeyRound = {14, 17, 11, 24, 1,  5,  3,  28, 15, 6,  21, 10, 23, 19, 12, 4,
                                               26, 8,  16, 7,  27, 20, 13, 2,  41, 52, 31, 37, 47, 55, 30, 40,
                                               51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
constexpr uint8_t kDesBoxes[8][64] = {
    {14, 4,  13, 1, 2,  15, 11, 8,  3,  10, 6,  12, 5,  9,  0, 7, 0,  15, 7, 4, 14, 2, 13, 1, 10, 6,  12, 11, 9,  5,  3, 8,
     4,  1,  14, 8, 13, 6,  2,  11, 15, 12, 9,  7,  3,  10, 5, 0, 15, 12, 8, 2, 4,  9, 1,  7, 5,  11, 3,  14, 10, 0,  6, 13},
    {15, 1,  8, 14, 6,  11, 3,  4, 9, 7, 2,  13, 12, 0, 5, 10, 3,  13, 4,  7, 15, 2,  8, 14, 12, 0, 1, 10, 6, 9, 11, 5,
     0,  14, 7, 11, 10, 4,  13, 1, 5, 8, 12, 6,  9,  3, 2, 15, 13, 8,  10, 1, 3,  15, 4, 2,  11, 6, 7, 12, 0, 5, 14, 9},
    {10, 0, 9, 14, 6, 3,  15, 5, 1,  13, 12, 7,  11, 4,  2,  8, 13, 7,  0,  9, 3, 4, 6, 10, 2, 8,  5,  14, 12, 11, 15, 1,
     13, 6, 4, 9,  8, 15, 3,  0, 11, 1,  2,  12, 5,  10, 14, 7, 1,  10, 13, 0, 6, 9, 8, 7,  4, 15, 14, 3,  11, 5,  2,  12},
    {7,  13, 14, 3, 0,  6,  9, 10, 1,  2, 8, 5,  11, 12, 4, 15, 13, 8,  11, 5, 6,  15, 0,  3, 4, 7, 2, 12, 1,  10, 14, 9,
     10, 6,  9,  0, 12, 11, 7, 13, 15, 1, 3, 14, 5,  2,  8, 4,  3,  15, 0,  6, 10, 1,  13, 8, 9, 4, 5, 11, 12, 7,  2,  14},
    {2, 12, 4, 1,  7,  10, 11, 6, 8,  5, 3,  15, 13, 0, 14, 9,  14, 11, 2,  12, 4, 7,  13, 1,  5, 0,  15, 10, 3,  9, 8, 6,
     4, 2,  1, 11, 10, 13, 7,  8, 15, 9, 12, 5,  6,  3, 0,  14, 11, 8,  12, 7,  1, 14, 2,  13, 6, 15, 0,  9,  10, 4, 5, 3},
    {12, 1,  10, 15, 9, 2, 6,  8, 0, 13, 3, 4,  14, 7,  5,  11, 10, 15, 4, 2,  7, 12, 9,  5,  6,  1,  13, 14, 0, 11, 3, 8,
     9,  14, 15, 5,  2, 8, 12, 3, 7, 0,  4, 10, 1,  13, 11, 6,  4,  3,  2, 12, 9, 5,  15, 10, 11, 14, 1,  7,  6, 0,  8, 13},
    {4, 11, 2,  14, 15, 0, 8, 13, 3,  12, 9, 7, 5, 10, 6, 1, 13, 0,  11, 7, 4, 9, 1,  10, 14, 3, 5, 12, 2,  15, 8, 6,
     1, 4,  11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5,  9, 2, 6,  11, 13, 8, 1, 4, 10, 7,  9,  5, 0, 15, 14, 2,  3, 12},
    {13, 2,  8, 4, 6, 15, 11, 1, 10, 9, 3,  14, 5,  0, 12, 7, 1, 15, 13, 8, 10, 3,  7, 4,  12, 5,  6, 11, 0, 14, 9, 2,
     7,  11, 4, 1, 9, 12, 14, 2, 0,  6, 10, 13, 15, 3, 5,  8, 2, 1,  14, 7, 4,  10, 8, 13, 15, 12, 9, 0,  3, 5,  6, 11},
};

// Each S-box's answer already at its place in the 32 bits.
const std::array<std::array<uint32_t, 64>, 8>& des_boxes() {
    static const auto s_boxes = [] {
        std::array<std::array<uint32_t, 64>, 8> out{};
        for (int box = 0; box < 8; ++box) {
            for (int i = 0; i < 64; ++i) {
                const int row = (i >> 4 & 2) | (i & 1), column = i >> 1 & 15;
                const uint64_t v = uint64_t{kDesBoxes[box][16 * row + column]} << (28 - 4 * box);
                out[box][i] = static_cast<uint32_t>(permuted(v, 32, kSpread));
            }
        }
        return out;
    }();
    return s_boxes;
}

struct DesKey {
    uint64_t rounds[16];
};

uint64_t load64(const uint8_t* p) { return uint64_t{load32(p)} << 32 | load32(p + 4); }

void des_key(DesKey& k, const uint8_t* key, bool backwards) {
    const uint64_t bits = permuted(load64(key), 64, kKeyFirst);
    uint32_t c = static_cast<uint32_t>(bits >> 28), d = static_cast<uint32_t>(bits & 0x0fffffff);
    const auto turned = [](uint32_t v, int by) { return (v << by | v >> (28 - by)) & 0x0fffffff; };
    for (int i = 0; i < 16; ++i) {
        const int by = i == 0 || i == 1 || i == 8 || i == 15 ? 1 : 2;
        c = turned(c, by);
        d = turned(d, by);
        k.rounds[backwards ? 15 - i : i] = permuted(uint64_t{c} << 28 | d, 56, kKeyRound);
    }
}

// The sixteen rounds, between the first and the last change of order; the halves come out changed over.
uint64_t des_rounds(const DesKey& k, uint64_t v) {
    const auto& boxes = des_boxes();
    uint32_t left = static_cast<uint32_t>(v >> 32), right = static_cast<uint32_t>(v);
    for (const uint64_t key : k.rounds) {
        uint32_t f = 0;
        for (int box = 0; box < 8; ++box) {
            // Six bits of the right half: four of its own, and one of each neighbour's.
            f ^= boxes[box][(std::rotl(right, 4 * box + 5) ^ static_cast<uint32_t>(key >> (42 - 6 * box))) & 63];
        }
        left ^= f;
        std::swap(left, right);
    }
    return uint64_t{right} << 32 | left;
}

// ---- the cryptor ----

struct Rc4State {
    uint8_t s[256];
    uint8_t i, j;
};

struct Cryptor {
    uint32_t algorithm, mode;
    bool encrypt, padding;
    uint32_t block;           // 16 or 8; 1: any number of bytes goes through at once
    uint8_t chain[kMostBlock];  // the IV, then what the mode carries from block to block
    uint8_t held[kMostBlock];   // CBC and ECB: bytes that do not make a block yet, or the last block, whose padding Final
                                // takes off. The others: the key stream's block
    uint32_t held_bytes;        // of them; the others: how many of the key stream's bytes are used up
    union {
        AesKey aes;
        DesKey des[3];
        Rc4State rc4;
    };
};

bool by_blocks(const Cryptor& c) { return c.mode == kEcb || c.mode == kCbc; }

// One block through the cipher, in the direction its key was made for.
void cipher(const Cryptor& c, const uint8_t* in, uint8_t* out) {
    if (c.algorithm == kAes) {
        if (c.encrypt || !by_blocks(c)) aes_block<false>(c.aes, in, out);
        else aes_block<true>(c.aes, in, out);
        return;
    }
    uint64_t v = permuted(load64(in), 64, kFirst);
    for (int i = 0; i < (c.algorithm == kTripleDes ? 3 : 1); ++i) v = des_rounds(c.des[i], v);
    v = permuted(v, 64, kLast);
    store32(out, static_cast<uint32_t>(v >> 32));
    store32(out + 4, static_cast<uint32_t>(v));
}

void one_block(Cryptor& c, const uint8_t* in, uint8_t* out) {
    uint8_t was[kMostBlock], made[kMostBlock];
    std::memcpy(was, in, c.block);
    if (c.mode == kEcb) {
        cipher(c, was, out);
        return;
    }
    if (c.encrypt) {
        for (uint32_t i = 0; i < c.block; ++i) c.chain[i] ^= was[i];
        cipher(c, c.chain, c.chain);
        std::memcpy(out, c.chain, c.block);
    } else {
        cipher(c, was, made);
        for (uint32_t i = 0; i < c.block; ++i) out[i] = made[i] ^ c.chain[i];
        std::memcpy(c.chain, was, c.block);
    }
}

// The modes that turn the cipher into a stream of bytes.
void stream(Cryptor& c, const uint8_t* in, size_t n, uint8_t* out) {
    if (c.mode == kRc4Mode) {
        Rc4State& r = c.rc4;
        for (size_t at = 0; at < n; ++at) {
            r.j = static_cast<uint8_t>(r.j + r.s[++r.i]);
            std::swap(r.s[r.i], r.s[r.j]);
            out[at] = in[at] ^ r.s[static_cast<uint8_t>(r.s[r.i] + r.s[r.j])];
        }
        return;
    }
    const uint32_t block = c.algorithm == kAes ? 16 : 8;
    for (size_t at = 0; at < n; ++at) {
        const uint8_t given = in[at];
        if (c.mode == kCfb8) {
            cipher(c, c.chain, c.held);
            out[at] = given ^ c.held[0];
            std::memmove(c.chain, c.chain + 1, block - 1);
            c.chain[block - 1] = c.encrypt ? out[at] : given;
            continue;
        }
        if (c.held_bytes == block) {
            cipher(c, c.chain, c.held);
            c.held_bytes = 0;
            if (c.mode == kCtr) {
                for (uint32_t i = block; i-- > 0 && ++c.chain[i] == 0;) {}
            } else if (c.mode == kOfb) {
                std::memcpy(c.chain, c.held, block);
            }
        }
        const uint32_t k = c.held_bytes++;
        out[at] = given ^ c.held[k];
        if (c.mode == kCfb) c.chain[k] = c.encrypt ? out[at] : given;
    }
}

void begin(Cryptor& c, const void* iv) {
    std::memset(c.chain, 0, sizeof c.chain);
    if (iv && c.mode != kEcb && c.mode != kRc4Mode) std::memcpy(c.chain, iv, c.algorithm == kAes ? 16 : 8);
    std::memset(c.held, 0, sizeof c.held);
    c.held_bytes = by_blocks(c) ? 0 : c.algorithm == kAes ? 16 : 8;
}

int32_t set_up(Cryptor& c, uint32_t operation, uint32_t mode, uint32_t algorithm, bool padding, const void* iv, const void* key,
               size_t key_length) {
    if (operation > kDecrypt || !key) return kParamError;
    c.algorithm = algorithm;
    c.mode = algorithm == kRc4 ? static_cast<uint32_t>(kRc4Mode) : mode;
    c.encrypt = operation == kEncrypt;
    const auto* k = static_cast<const uint8_t*>(key);
    switch (c.mode) {
        case kRc4Mode:
            if (algorithm != kRc4) return kParamError;
            break;
        case kEcb: case kCbc: case kCfb: case kCtr: case kOfb: case kCfb8: break;
        default: return kUnimplemented;
    }
    const bool backwards = !c.encrypt && by_blocks(c);
    switch (algorithm) {
        case kAes:
            if (key_length != 16 && key_length != 24 && key_length != 32) return kKeySizeError;
            aes_key(c.aes, k, key_length, backwards);
            break;
        case kDes:
            if (key_length != 8) return kKeySizeError;
            des_key(c.des[0], k, backwards);
            break;
        case kTripleDes:  // there with the first key, back with the second, there with the third
            if (key_length != 24) return kKeySizeError;
            for (int i = 0; i < 3; ++i) des_key(c.des[i], k + 8 * (backwards ? 2 - i : i), backwards != (i == 1));
            break;
        case kRc4:
            if (key_length < 1 || key_length > 512) return kKeySizeError;
            for (int i = 0; i < 256; ++i) c.rc4.s[i] = static_cast<uint8_t>(i);
            for (int i = 0, j = 0; i < 256; ++i) {
                j = (j + c.rc4.s[i] + k[static_cast<size_t>(i) % key_length]) & 255;
                std::swap(c.rc4.s[i], c.rc4.s[j]);
            }
            c.rc4.i = c.rc4.j = 0;
            break;
        default: return kUnimplemented;  // CAST, RC2, Blowfish
    }
    c.block = !by_blocks(c) ? 1 : algorithm == kAes ? 16 : 8;
    c.padding = padding && by_blocks(c);
    begin(c, iv);
    return 0;
}

int32_t update(Cryptor& c, const uint8_t* in, size_t n, uint8_t* out, size_t room, size_t* moved) {
    *moved = 0;
    if (n == 0) return 0;
    if (!in) return kParamError;
    if (!by_blocks(c)) {
        if (n > room) return kBufferTooSmall;
        if (!out) return kParamError;
        stream(c, in, n, out);
        *moved = n;
        return 0;
    }
    const size_t all = c.held_bytes + n;
    size_t keep = all % c.block;
    if (keep == 0 && c.padding && !c.encrypt) keep = c.block;
    const size_t give = all - keep;
    if (give > room) return kBufferTooSmall;
    if (give && !out) return kParamError;
    // In place, with bytes held from the call before, a block would be written over input that is not read yet.
    std::vector<uint8_t> copy;
    if (c.held_bytes && give && in < out + give && out < in + n) {
        copy.assign(in, in + n);
        in = copy.data();
    }
    for (size_t at = 0; at < give; at += c.block) {
        if (c.held_bytes) {
            const size_t more = c.block - c.held_bytes;
            std::memcpy(c.held + c.held_bytes, in, more);
            in += more;
            n -= more;
            c.held_bytes = 0;
            one_block(c, c.held, out + at);
        } else {
            one_block(c, in, out + at);
            in += c.block;
            n -= c.block;
        }
    }
    std::memcpy(c.held + c.held_bytes, in, n);
    c.held_bytes += static_cast<uint32_t>(n);
    *moved = give;
    return 0;
}

int32_t finish(Cryptor& c, uint8_t* out, size_t room, size_t* moved) {
    *moved = 0;
    if (!by_blocks(c)) return 0;
    if (!c.padding) return c.held_bytes ? kAlignmentError : 0;
    if (c.encrypt) {
        if (room < c.block) return kBufferTooSmall;
        if (!out) return kParamError;
        std::memset(c.held + c.held_bytes, static_cast<int>(c.block - c.held_bytes), c.block - c.held_bytes);
        one_block(c, c.held, out);
        c.held_bytes = 0;
        *moved = c.block;
        return 0;
    }
    if (c.held_bytes == 0) return 0;  // nothing came
    if (c.held_bytes != c.block) return kAlignmentError;
    uint8_t last[kMostBlock], chain[kMostBlock];
    std::memcpy(chain, c.chain, sizeof chain);
    one_block(c, c.held, last);
    const uint32_t pad = last[c.block - 1];
    if (pad == 0 || pad > c.block) return kDecodeError;
    for (uint32_t i = c.block - pad; i < c.block; ++i) {
        if (last[i] != pad) return kDecodeError;
    }
    const size_t left = c.block - pad;
    if (left > room) {
        std::memcpy(c.chain, chain, sizeof chain);  // may be asked again with more room
        return kBufferTooSmall;
    }
    if (left && !out) return kParamError;
    if (left) std::memcpy(out, last, left);
    c.held_bytes = 0;
    *moved = left;
    return 0;
}

int32_t make(void** cryptor, uint32_t operation, uint32_t mode, uint32_t algorithm, bool padding, const void* iv, const void* key,
             size_t key_length) {
    if (!cryptor) return kParamError;
    *cryptor = nullptr;
    auto* c = new (std::nothrow) Cryptor{};
    if (!c) return kMemoryFailure;
    const int32_t status = set_up(*c, operation, mode, algorithm, padding, iv, key, key_length);
    if (status != 0) delete c;
    else *cryptor = c;
    return status;
}

}  // namespace

int32_t cryptor_create(uint32_t operation, uint32_t algorithm, uint32_t options, const void* key, size_t key_length, const void* iv,
                       void** cryptor) {
    return make(cryptor, operation, options & kOptionEcb ? kEcb : kCbc, algorithm, options & kOptionPadding, iv, key, key_length);
}

int32_t cryptor_create_with_mode(uint32_t operation, uint32_t mode, uint32_t algorithm, uint32_t padding, const void* iv,
                                 const void* key, size_t key_length, const void*, size_t, int32_t, uint32_t, void** cryptor) {
    return make(cryptor, operation, mode, algorithm, padding == 1, iv, key, key_length);
}

int32_t cryptor_create_with_mode_arm64(uint32_t operation, uint32_t mode, uint32_t algorithm, uint32_t padding, const void* iv,
                                       const void* key, size_t key_length, const void*, size_t, uint64_t, void** cryptor) {
    return make(cryptor, operation, mode, algorithm, padding == 1, iv, key, key_length);
}

int32_t cryptor_update(void* cryptor, const void* in, size_t n, void* out, size_t room, size_t* moved) {
    size_t made = 0;
    const int32_t status = cryptor ? update(*static_cast<Cryptor*>(cryptor), static_cast<const uint8_t*>(in), n,
                                            static_cast<uint8_t*>(out), room, &made)
                                   : kParamError;
    if (moved) *moved = made;
    return status;
}

int32_t cryptor_final(void* cryptor, void* out, size_t room, size_t* moved) {
    size_t made = 0;
    const int32_t status = cryptor ? finish(*static_cast<Cryptor*>(cryptor), static_cast<uint8_t*>(out), room, &made) : kParamError;
    if (moved) *moved = made;
    return status;
}

int32_t cryptor_reset(void* cryptor, const void* iv) {
    if (!cryptor) return kParamError;
    auto& c = *static_cast<Cryptor*>(cryptor);
    if (c.mode == kRc4Mode) return kUnimplemented;
    begin(c, iv);
    return 0;
}

int32_t cryptor_release(void* cryptor) {
    if (!cryptor) return 0;
    auto* c = static_cast<Cryptor*>(cryptor);
    volatile auto* bytes = reinterpret_cast<volatile uint8_t*>(c);  // the key does not stay behind in the heap
    for (size_t i = 0; i < sizeof(Cryptor); ++i) bytes[i] = 0;
    delete c;
    return 0;
}

size_t cryptor_output_length(void* cryptor, size_t n, bool with_final) {
    if (!cryptor) return 0;
    const auto& c = *static_cast<const Cryptor*>(cryptor);
    if (!by_blocks(c)) return n;
    const size_t all = c.held_bytes + n;
    if (!with_final) return all - all % c.block;
    return c.padding && c.encrypt ? (all / c.block + 1) * c.block : all;
}

int32_t crypt(uint32_t operation, uint32_t algorithm, uint32_t options, const void* key, size_t key_length, const void* iv,
              const void* in, size_t n, void* out, size_t room, size_t* moved) {
    if (moved) *moved = 0;
    Cryptor c{};
    int32_t status = set_up(c, operation, options & kOptionEcb ? kEcb : kCbc, algorithm, options & kOptionPadding, iv, key, key_length);
    if (status != 0) return status;
    // The room that is needed is told with the refusal: the caller asks again.
    const size_t whole = cryptor_output_length(&c, n, true);
    if (by_blocks(c) && n % c.block && !(c.encrypt && c.padding)) return kAlignmentError;
    size_t first = 0, last = 0;
    if (whole > room && (c.encrypt || !c.padding)) {
        status = kBufferTooSmall;
    } else {
        status = update(c, static_cast<const uint8_t*>(in), n, static_cast<uint8_t*>(out), room, &first);
        if (status == 0) status = finish(c, out ? static_cast<uint8_t*>(out) + first : nullptr, room - first, &last);
    }
    if (moved) *moved = status == kBufferTooSmall ? whole : status == 0 ? first + last : 0;
    return status;
}

}  // namespace machlator::darwin::cc
