#pragma once

#include <cstddef>
#include <cstdint>

// CommonCrypto digests with libSystem's C signatures (darwin_commoncrypto.cpp). Init / Update / Final take the
// caller's CC_*_CTX and return 1; the one-shot forms return `md`.
namespace machlator::darwin::cc {

int md4_init(void* c);
int md4_update(void* c, const void* d, uint32_t n);
int md4_final(uint8_t* md, void* c);
uint8_t* md4(const void* d, uint32_t n, uint8_t* md);
int md5_init(void* c);
int md5_update(void* c, const void* d, uint32_t n);
int md5_final(uint8_t* md, void* c);
uint8_t* md5(const void* d, uint32_t n, uint8_t* md);
int sha1_init(void* c);
int sha1_update(void* c, const void* d, uint32_t n);
int sha1_final(uint8_t* md, void* c);
uint8_t* sha1(const void* d, uint32_t n, uint8_t* md);
int sha224_init(void* c);
int sha224_final(uint8_t* md, void* c);
uint8_t* sha224(const void* d, uint32_t n, uint8_t* md);
int sha256_init(void* c);
int sha256_update(void* c, const void* d, uint32_t n);
int sha256_final(uint8_t* md, void* c);
uint8_t* sha256(const void* d, uint32_t n, uint8_t* md);
int sha384_init(void* c);
int sha384_final(uint8_t* md, void* c);
uint8_t* sha384(const void* d, uint32_t n, uint8_t* md);
int sha512_init(void* c);
int sha512_update(void* c, const void* d, uint32_t n);
int sha512_final(uint8_t* md, void* c);
uint8_t* sha512(const void* d, uint32_t n, uint8_t* md);

// HMAC (RFC 2104). `algorithm`: CCHmacAlgorithm, 0 SHA1, 1 MD5, 2 SHA256, 3 SHA384, 4 SHA512, 5 SHA224; another one does
// nothing, as there is no way to say so. `c`: the caller's CCHmacContext (384 bytes).
void hmac_init(void* c, uint32_t algorithm, const void* key, size_t key_length);
void hmac_update(void* c, const void* data, size_t n);
void hmac_final(void* c, void* mac);
void hmac(uint32_t algorithm, const void* key, size_t key_length, const void* data, size_t n, void* mac);
// CCKeyDerivationPBKDF (RFC 8018, PBKDF2). `prf`: 1 SHA1, 2 SHA224, 3 SHA256, 4 SHA384, 5 SHA512. 0, or kCCParamError.
int32_t pbkdf2(uint32_t algorithm, const char* password, size_t password_length, const uint8_t* salt, size_t salt_length,
               uint32_t prf, uint32_t rounds, uint8_t* key, size_t key_length);

}  // namespace machlator::darwin::cc
