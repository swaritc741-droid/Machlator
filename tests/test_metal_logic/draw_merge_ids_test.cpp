// spirv_draw_merge.cpp: a number inside an instruction is not an id. The translator gives the argument table's address the
// same id in every vertex shader (50), and 50 is also the number of Fma in GLSL.std.450: the fog of Cronos: The New Dawn
// calls it 31 times and was refused for it.

#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

#include "graphics/metal/spirv_draw_merge.hpp"

namespace {
using namespace machlator::gfx::metal;

int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what, const std::string& why = {}) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s%s%s\n", what, why.empty() ? "" : ": ", why.c_str());
    }
}

using Words = std::vector<uint32_t>;
void op(Words& w, uint32_t code, std::initializer_list<uint32_t> rest) {
    w.push_back(static_cast<uint32_t>(rest.size() + 1) << 16 | code);
    w.insert(w.end(), rest);
}

constexpr uint32_t kFma = 50, kMembers = 21;
enum : uint32_t {
    kGlsl = 1, kMain, kVoid, kFnType, kUint, kUlong, kFloat, kBlock, kBlockPtr, kUlongPcPtr, kUintInPtr, kPush, kInstance, kBase,
    kZero, kSlot8, kOne, kLabel, kChain, kSum, kFused, kIdx, kBaseLoaded, kCase, kEnd,
    kTable = 50,  // where the translator puts it
    kBound
};

// A vertex shader that reads buffer 8's address from the table at `offset`. `number`: the GLSL.std.450 function it calls;
// `first`: that call's first operand. `selector`: also a switch over it whose only case is 50 (0: none).
Words shader(uint32_t offset, uint32_t number, uint32_t first, uint32_t selector = 0) {
    Words w{0x07230203, 0x00010600, 0, kBound, 0};
    op(w, 11, {kGlsl, 0x4C534C47, 0x6474732E, 0x3035342E, 0});  // OpExtInstImport "GLSL.std.450"
    op(w, 15, {0, kMain, 0x6E69616D, 0, kPush, kInstance, kBase});
    op(w, 71, {kInstance, 11, 43});   // BuiltIn InstanceIndex
    op(w, 71, {kBase, 11, 4425});     // BuiltIn BaseInstance
    for (uint32_t m = 0; m < kMembers; ++m) op(w, 72, {kBlock, m, 35, m * 8});  // Offset
    op(w, 71, {kBlock, 2});           // Block
    op(w, 19, {kVoid});
    op(w, 33, {kFnType, kVoid});
    op(w, 21, {kUint, 32, 0});
    op(w, 21, {kUlong, 64, 0});
    op(w, 22, {kFloat, 32});
    w.push_back((kMembers + 2) << 16 | 30);
    w.push_back(kBlock);
    w.insert(w.end(), kMembers, uint32_t{kUlong});
    op(w, 32, {kBlockPtr, 9, kBlock});
    op(w, 32, {kUlongPcPtr, 9, kUlong});
    op(w, 32, {kUintInPtr, 1, kUint});
    op(w, 59, {kBlockPtr, kPush, 9});
    op(w, 59, {kUintInPtr, kInstance, 1});
    op(w, 59, {kUintInPtr, kBase, 1});
    op(w, 43, {kUint, kZero, 0});
    op(w, 43, {kUlong, kSlot8, offset, 0});
    op(w, 43, {kFloat, kOne, 0x3F800000});
    op(w, 54, {kVoid, kMain, 0, kFnType});
    op(w, 248, {kLabel});
    op(w, 61, {kUint, kIdx, kInstance});
    op(w, 61, {kUint, kBaseLoaded, kBase});
    op(w, 65, {kUlongPcPtr, kChain, kPush, kZero});
    op(w, 61, {kUlong, kTable, kChain});
    op(w, 128, {kUlong, kSum, kTable, kSlot8});
    op(w, 12, {kFloat, kFused, kGlsl, number, first, kOne, kOne});
    if (selector) {
        op(w, 247, {kEnd, 0});                            // OpSelectionMerge
        op(w, 251, {selector, kEnd, kTable, kCase});      // OpSwitch: case 50
        op(w, 248, {kCase});
        op(w, 249, {kEnd});
        op(w, 248, {kEnd});
    }
    op(w, 253, {});
    op(w, 56, {});
    return w;
}

bool rewrites(const Words& in, std::string& why) {
    Words out;
    why.clear();
    return spirv_make_draw_merge(in, 232, kNoMergeAttr, out, why) && out.size() > in.size();
}
}  // namespace

int main() {
    std::string why;
    check(rewrites(shader(64, kFma + 1, kOne), why), "a function whose number is no id of the table", why);
    check(rewrites(shader(64, kFma, kOne), why), "a function whose number is the id of the table's address", why);
    check(rewrites(shader(64, kFma + 1, kOne, kIdx), why), "a switch with a case that is the id of the table's address", why);
    // What the check is for stays refused.
    check(!rewrites(shader(64, kFma + 1, kOne, kTable), why) && why.find("constant offsets") != std::string::npos,
          "a switch over the table's address", why);
    check(!rewrites(shader(64, kFma, kTable), why) && why.find("constant offsets") != std::string::npos,
          "the table's address as an operand of the function", why);
    check(!rewrites(shader(72, kFma, kOne), why) && why.find("another buffer address") != std::string::npos,
          "another slot of the table", why);
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
