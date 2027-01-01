// CommonCrypto's ciphers as a program calls them (darwin_cryptor.cpp): with eleven and twelve arguments, the last of which lie
// on the stack: apart for an Intel program, packed by their size for an arm64 one.
#include "bench.h"
typedef void* CCCryptorRef;
int32_t CCCrypt(uint32_t, uint32_t, uint32_t, const void*, size_t, const void*, const void*, size_t, void*, size_t, size_t*);
int32_t CCCryptorCreate(uint32_t, uint32_t, uint32_t, const void*, size_t, const void*, CCCryptorRef*);
int32_t CCCryptorCreateWithMode(uint32_t, uint32_t, uint32_t, uint32_t, const void*, const void*, size_t, const void*, size_t, int, uint32_t,
                                CCCryptorRef*);
int32_t CCCryptorUpdate(CCCryptorRef, const void*, size_t, void*, size_t, size_t*);
int32_t CCCryptorFinal(CCCryptorRef, void*, size_t, size_t*);
int32_t CCCryptorReset(CCCryptorRef, const void*);
int32_t CCCryptorRelease(CCCryptorRef);
size_t CCCryptorGetOutputLength(CCCryptorRef, size_t, _Bool);

// NIST SP 800-38A
static const uint8_t kKey[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
static const uint8_t kText[16] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a};
static const uint8_t kCounter[16] = {0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff};
static const uint8_t kCbc[16] = {0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46, 0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d};
static const uint8_t kCtr[16] = {0x87, 0x4d, 0x61, 0x91, 0xb6, 0x20, 0xe3, 0x26, 0x1b, 0xef, 0x68, 0x64, 0x99, 0x0d, 0xb6, 0xce};

int main(void)
{
    uint8_t iv[16], out[64], back[64];
    for (int i = 0; i < 16; i++) iv[i] = (uint8_t)i;
    size_t moved = 0;
    check(CCCrypt(0, 0, 1, kKey, 16, iv, kText, 16, out, sizeof(out), &moved) == 0 && moved == 32 && memcmp(out, kCbc, 16) == 0,
          "AES in CBC mode, in one call");
    check(CCCrypt(1, 0, 1, kKey, 16, iv, out, 32, back, sizeof(back), &moved) == 0 && moved == 16 && memcmp(back, kText, 16) == 0,
          "and back");
    // As .NET does it: whole blocks, no padding.
    CCCryptorRef c = (CCCryptorRef)1;
    check(CCCryptorCreateWithMode(0, 2, 0, 0, iv, kKey, 16, NULL, 0, 0, 0, &c) == 0 && c && c != (CCCryptorRef)1, "a cryptor with its mode");
    check(CCCryptorGetOutputLength(c, 16, 1) == 16, "how much it will write");
    check(CCCryptorUpdate(c, kText, 16, out, sizeof(out), &moved) == 0 && moved == 16 && memcmp(out, kCbc, 16) == 0, "a block through it");
    check(CCCryptorFinal(c, out, sizeof(out), &moved) == 0 && moved == 0, "nothing left at the end");
    check(CCCryptorReset(c, iv) == 0 && CCCryptorUpdate(c, kText, 16, out, sizeof(out), &moved) == 0 && memcmp(out, kCbc, 16) == 0,
          "from the start again");
    CCCryptorRelease(c);
    c = NULL;
    check(CCCryptorCreateWithMode(0, 4, 0, 0, kCounter, kKey, 16, NULL, 0, 0, 2, &c) == 0 && c &&
              CCCryptorUpdate(c, kText, 16, out, sizeof(out), &moved) == 0 && memcmp(out, kCtr, 16) == 0, "a counter, with its option");
    CCCryptorRelease(c);
    c = NULL;
    check(CCCryptorCreate(1, 0, 1, kKey, 16, iv, &c) == 0 && c, "a cryptor of the older kind");
    CCCryptorRelease(c);
    exit(finish());
}
