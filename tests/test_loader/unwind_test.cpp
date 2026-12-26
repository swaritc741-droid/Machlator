// C++ exceptions through a Mach-O image's functions (loader/macho_unwind.cpp) on this PC: an image of 300,000 functions
// made up here, with Darwin's compact unwind table, and the NDK's own libunwind. run_unwind_test.py builds it as a static
// Android x86-64 program and runs it through WSL; the functions are x86-64 code (macho_unwind.cpp names that machine's
// registers there), the tables and the way libunwind finds them are the phone's.

#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <unwind.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

#include "loader/macho_unwind.hpp"

extern "C" int __android_log_print(int, const char*, const char*, ...) { return 0; }

// The runtime asks libdl for the system's dl_iterate_phdr. A static program has none: this one shows the program itself.
extern "C" const ElfW(Ehdr) __ehdr_start;
static int own_module(int (*cb)(dl_phdr_info*, size_t, void*), void* data) {
    dl_phdr_info info{};
    info.dlpi_name = "test";
    info.dlpi_phdr = reinterpret_cast<const ElfW(Phdr)*>(reinterpret_cast<const char*>(&__ehdr_start) + __ehdr_start.e_phoff);
    info.dlpi_phnum = __ehdr_start.e_phnum;
    return cb(&info, sizeof(info), data);
}
extern "C" void* dlopen(const char*, int) { return const_cast<ElfW(Ehdr)*>(&__ehdr_start); }
extern "C" void* dlsym(void*, const char* name) {
    return std::strcmp(name, "dl_iterate_phdr") == 0 ? reinterpret_cast<void*>(&own_module) : nullptr;
}

namespace machlator::loader {
void FileBytes::reset() {}
LoadedImage::~LoadedImage() = default;
const ParsedSection* ParsedImage::find_section(const char* seg, const char* sect) const {
    for (const auto& s : segments) {
        if (s.segname != seg) continue;
        for (const auto& x : s.sections) {
            if (x.sectname == sect) return &x;
        }
    }
    return nullptr;
}
}  // namespace machlator::loader

using namespace machlator::loader;

namespace {

int g_checks = 0, g_failed = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        ++g_checks;                                                 \
        if (!(c)) {                                                 \
            ++g_failed;                                             \
            std::printf("FAILED line %d: %s\n", __LINE__, #c);      \
        }                                                           \
    } while (0)

constexpr uint32_t kFrame = 0x04000000, kDwarf = 0x03000000, kHasLsda = 0x40000000, kPersonality1 = 0x10000000;
constexpr size_t kFuncBytes = 16;
constexpr size_t kPerPage = 500;

struct Call {
    void (*step)(Call*);
    const uint8_t* text;
    std::vector<size_t> funcs;  // the image's functions to go through, one inside the other
    size_t at = 0;
};

void step(Call* c) {
    if (c->at == c->funcs.size()) throw 42;
    const auto fn = reinterpret_cast<void (*)(Call*)>(const_cast<uint8_t*>(c->text + c->funcs[c->at++] * kFuncBytes));
    fn(c);
    asm volatile("");  // no tail call
}

// The personality routine of some of the image's functions: takes down what it is shown.
std::vector<std::pair<uintptr_t, uintptr_t>> g_seen;  // region start, language data
_Unwind_Reason_Code personality(int, _Unwind_Action a, uint64_t, _Unwind_Exception*, _Unwind_Context* ctx) {
    if (a & _UA_SEARCH_PHASE) g_seen.emplace_back(_Unwind_GetRegionStart(ctx), (uintptr_t)_Unwind_GetLanguageSpecificData(ctx));
    return _URC_CONTINUE_UNWIND;
}

struct Image {
    LoadedImage img;
    uint8_t* mem = nullptr;
    size_t count;

    // Function i: a frame; every 7th has the personality routine, of those every other one language data; every 1000th is
    // left to __eh_frame, and the one after it has no unwind information at all.
    static bool dwarf(size_t i) { return i % 1000 == 999; }
    static bool none(size_t i) { return i % 1000 == 0; }
    static bool with_personality(size_t i) { return i % 7 == 3 && !dwarf(i) && !none(i); }
    static bool with_lsda(size_t i) { return with_personality(i) && i % 2 == 0; }
    static uint32_t lsda_of(size_t i) { return static_cast<uint32_t>(0x100 + i); }

    explicit Image(size_t n, const char* name) : count(n) {
        const size_t text = n * kFuncBytes, got = text, info = got + 16;
        std::vector<uint8_t> ui = compact_table(static_cast<uint32_t>(got));
        std::vector<uint8_t> eh = eh_frame();
        const size_t eh_at = (info + ui.size() + 15) & ~size_t{15};
        const size_t size = (eh_at + eh.size() + 4095) & ~size_t{4095};
        mem = static_cast<uint8_t*>(::mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        static const uint8_t code[kFuncBytes] = {0x55, 0x48, 0x89, 0xe5, 0xff, 0x17, 0x5d, 0xc3};  // push rbp; mov rbp, rsp; call [rdi]
        for (size_t i = 0; i < n; ++i) std::memcpy(mem + i * kFuncBytes, code, kFuncBytes);
        const auto p = reinterpret_cast<uintptr_t>(&personality);
        std::memcpy(mem + got, &p, 8);
        std::memcpy(mem + info, ui.data(), ui.size());
        fix_eh_frame(eh);
        std::memcpy(mem + eh_at, eh.data(), eh.size());

        constexpr uint64_t kVm = 0x100000000;
        img.base = img.span_start = reinterpret_cast<uintptr_t>(mem);
        img.span_size = size;
        img.min_vm = kVm;
        img.parsed.path = name;
        ParsedSegment seg;
        seg.segname = "__TEXT";
        ParsedSection s;
        s.segname = "__TEXT";
        s.sectname = "__unwind_info";
        s.addr = kVm + info;
        s.size = ui.size();
        seg.sections.push_back(s);
        s.sectname = "__eh_frame";
        s.addr = kVm + eh_at;
        s.size = eh.size();
        seg.sections.push_back(s);
        img.parsed.segments.push_back(seg);
        register_image_unwind(img);
    }

    std::vector<uint8_t> compact_table(uint32_t got) const {
        std::vector<uint8_t> o;
        auto u32 = [&](uint32_t v) { o.insert(o.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); };
        auto at = [&](size_t pos, uint32_t v) { std::memcpy(o.data() + pos, &v, 4); };
        const size_t pages = (count + kPerPage - 1) / kPerPage;
        for (uint32_t v : {1u, 28u, 0u, 28u, 1u, 32u, static_cast<uint32_t>(pages + 1)}) u32(v);
        u32(got);
        const size_t index = o.size();
        o.resize(o.size() + (pages + 1) * 12);
        std::vector<uint32_t> lsda_at(pages + 1);
        for (size_t p = 0; p <= pages; ++p) {
            lsda_at[p] = static_cast<uint32_t>(o.size());
            for (size_t i = p * kPerPage; p < pages && i < count && i < (p + 1) * kPerPage; ++i) {
                if (with_lsda(i)) u32(static_cast<uint32_t>(i * kFuncBytes)), u32(lsda_of(i));
            }
        }
        for (size_t p = 0; p < pages; ++p) {
            at(index + p * 12, static_cast<uint32_t>(p * kPerPage * kFuncBytes));
            at(index + p * 12 + 4, static_cast<uint32_t>(o.size()));
            at(index + p * 12 + 8, lsda_at[p]);
            const size_t n = count - p * kPerPage < kPerPage ? count - p * kPerPage : kPerPage;
            u32(2);
            u32(8 | static_cast<uint32_t>(n) << 16);
            for (size_t i = p * kPerPage; i < p * kPerPage + n; ++i) {
                u32(static_cast<uint32_t>(i * kFuncBytes));
                u32(none(i) ? 0 : dwarf(i) ? kDwarf : kFrame | (with_personality(i) ? kPersonality1 : 0) | (with_lsda(i) ? kHasLsda : 0));
            }
        }
        at(index + pages * 12, static_cast<uint32_t>(count * kFuncBytes));
        at(index + pages * 12 + 8, lsda_at[pages]);
        return o;
    }

    // The functions left to DWARF: one CIE, and an FDE each with an absolute address (filled in by fix_eh_frame).
    std::vector<uint8_t> eh_frame() const {
        std::vector<uint8_t> o = {20, 0, 0, 0, 0, 0, 0, 0, 1, 'z', 'R', 0, 1, 0x78, 16, 1, 0x00,
                                  0x0c, 6, 16, 0x90, 1, 0x86, 2};  // CFA = rbp + 16, rip at -8, rbp at -16
        for (size_t i = 0; i < count; ++i) {
            if (!dwarf(i)) continue;
            const size_t at = o.size();
            o.resize(at + 32);
            const uint32_t len = 28, cie = static_cast<uint32_t>(at + 4);
            const uint64_t start = i * kFuncBytes, size = kFuncBytes;
            std::memcpy(&o[at], &len, 4);
            std::memcpy(&o[at + 4], &cie, 4);
            std::memcpy(&o[at + 8], &start, 8);
            std::memcpy(&o[at + 16], &size, 8);
        }
        return o;
    }
    void fix_eh_frame(std::vector<uint8_t>& o) const {
        for (size_t at = 24; at < o.size(); at += 32) {
            uint64_t v;
            std::memcpy(&v, &o[at + 8], 8);
            v += reinterpret_cast<uintptr_t>(mem);
            std::memcpy(&o[at + 8], &v, 8);
        }
    }
};

bool passes(const Image& m, std::vector<size_t> funcs) {
    Call c{&step, m.mem, std::move(funcs)};
    try {
        step(&c);
    } catch (int v) {
        return v == 42;
    }
    return false;
}

double us_per_throw(const Image& m, const std::vector<size_t>& funcs, int n) {
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < n; ++i) passes(m, funcs);
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / n;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const size_t n = argc > 1 ? std::strtoul(argv[1], nullptr, 10) : 300'000;
    const auto t0 = std::chrono::steady_clock::now();
    static Image big(n, "/big"), small(3000, "/small"), plain(700, "/plain");
    std::printf("  tables of %zu functions made in %.0f ms\n", n,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());

    CHECK(passes(big, {}));                                    // none of the image's functions
    CHECK(passes(big, {1}));                                   // the first function that has any information
    CHECK(passes(big, {n - 2, n / 2 + 1, 2, 1234, 7, n / 3 + 1}));
    CHECK(passes(small, {1, 2998, 1500, 1501}));
    CHECK(passes(plain, {1, 699, 350}));                       // the last function of an image
    CHECK(passes(big, {999, 1999, 5, n - 1}));                 // from __eh_frame
    CHECK(passes(small, {999, 2999, 5}));

    // The right description, not a neighbour's: the personality routine sees each function's own start and data.
    g_seen.clear();
    std::vector<size_t> with;
    for (size_t i = 3; with.size() < 12; i = (i * 7 + 11) % n) {
        if (Image::with_personality(i)) with.push_back(i);
    }
    CHECK(passes(big, with));
    CHECK(g_seen.size() == with.size());
    for (size_t k = 0; k < g_seen.size() && g_seen.size() == with.size(); ++k) {
        const size_t i = with[with.size() - 1 - k];
        CHECK(g_seen[k].first == reinterpret_cast<uintptr_t>(big.mem) + i * kFuncBytes);
        CHECK(g_seen[k].second == (Image::with_lsda(i) ? reinterpret_cast<uintptr_t>(big.mem) + Image::lsda_of(i) : 0));
    }

    const std::vector<size_t> deep = {n / 9 + 1, 2 * n / 9 + 1, 3 * n / 9 + 1, 4 * n / 9 + 1, 5 * n / 9 + 1, 6 * n / 9 + 1, 7 * n / 9 + 1, 8 * n / 9 + 1};
    std::printf("  a throw through 8 functions of the image: %.1f us\n", us_per_throw(big, deep, 300));
    std::printf("  through 8 of an image with 3,000: %.1f us\n", us_per_throw(small, {1, 401, 801, 1201, 1601, 2002, 2401, 2801}, 300));
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}