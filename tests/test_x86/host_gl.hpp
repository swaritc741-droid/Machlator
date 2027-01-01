#pragma once
// What the bench (arm64, under qemu) and host_gl (the PC) share: see host_gl.cpp.
#include <atomic>
#include <cstdint>

enum : uint32_t { kIdle = 0, kAsked = 1 };
enum : uint32_t { kCall, kFind, kListen, kPicture, kLeave };

struct Slot {
    std::atomic<uint32_t> taken{0};
    std::atomic<uint32_t> state{kIdle};
    uint32_t what = 0;
    void* function = nullptr;
    const char* notation = nullptr;  // of the call (runtime/x86/x86_sig.hpp); kFind: the name; kPicture: the file
    uint64_t whole[8] = {}, real[8] = {}, stack[16] = {};
    uint64_t result = 0;
};
struct Desk {
    uint32_t magic = 0x4D4C5247;
    Slot slots[128];
};
