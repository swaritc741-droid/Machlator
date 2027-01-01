// C++ and Objective-C exceptions through the frames of an Intel program.
//
// The program throws with the runtime's own __cxa_throw, so an exception is the same object on both sides and is unwound
// by the runtime's own libunwind. To it all the program's frames between two calls into the host are one frame: the
// translated code that made the call (described below) or the interpreter's call (mlr_vm.c), both with frame_personality.
// That routine does what a personality routine and an unwinder do together: goes over the program's own frames by the
// unwind tables of its images, reads their exception tables, and either says that a handler is there, or enters a landing
// pad, or lets the exception on into the host code that had called the program.
#include "exceptions.hpp"

#include <unwind.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <typeinfo>

#include "../core/logger.hpp"
#include "../loader/macho_unwind.hpp"
#include "guest.hpp"

namespace machlator::x86 {
namespace {

constexpr const char* kTag = "MLR_X86";

FrameLibrary g_lib{};

// DWARF's numbers of the registers
enum : int { kRax = 0, kRdx = 1, kRbx = 3, kRbp = 6, kRsp = 7, kR12 = 12, kRip = 16, kRegs = 17 };
struct Frame {
    uint64_t r[kRegs] = {};
};
// the order of ocerz_guest_frame
constexpr int kKept[8] = {kRip, kRsp, kRbp, kRbx, kR12, kR12 + 1, kR12 + 2, kR12 + 3};

template <typename T> T load(uint64_t at)
{
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
    return v;
}

// ---- encoded values --------------------------------------------------------------------------------------------------

uint64_t uleb(uint64_t& p)
{
    uint64_t v = 0;
    for (int shift = 0;; shift += 7) {
        const auto b = load<uint8_t>(p++);
        if (shift < 64) v |= uint64_t{b & 0x7Fu} << shift;
        if (!(b & 0x80u)) return v;
    }
}
int64_t sleb(uint64_t& p)
{
    uint64_t v = 0;
    int shift = 0;
    uint8_t b;
    do {
        b = load<uint8_t>(p++);
        if (shift < 64) v |= uint64_t{b & 0x7Fu} << shift;
        shift += 7;
    } while (b & 0x80u);
    if (shift < 64 && (b & 0x40u)) v |= ~uint64_t{0} << shift;
    return static_cast<int64_t>(v);
}
constexpr uint8_t kOmit = 0xFF;
// DW_EH_PE_*: the low four bits say the form, the next three what it is relative to, the last that the value is at the
// address so found. `whole` false: the number alone.
uint64_t encoded(uint64_t& p, uint8_t enc, bool whole = true)
{
    if (enc == kOmit) return 0;
    const uint64_t at = p;
    uint64_t v = 0;
    switch (enc & 0x0Fu) {
        case 0x00: case 0x04: case 0x0C: v = load<uint64_t>(p); p += 8; break;
        case 0x01: v = uleb(p); break;
        case 0x02: v = load<uint16_t>(p); p += 2; break;
        case 0x03: v = load<uint32_t>(p); p += 4; break;
        case 0x09: v = static_cast<uint64_t>(sleb(p)); break;
        case 0x0A: v = static_cast<uint64_t>(int64_t{load<int16_t>(p)}); p += 2; break;
        case 0x0B: v = static_cast<uint64_t>(int64_t{load<int32_t>(p)}); p += 4; break;
        default: return 0;
    }
    if (!whole || v == 0) return v;
    if ((enc & 0x70u) == 0x10u) v += at;
    if (enc & 0x80u) v = load<uint64_t>(v);
    return v;
}
unsigned encoded_size(uint8_t enc)
{
    switch (enc & 0x0Fu) {
        case 0x02: case 0x0A: return 2;
        case 0x03: case 0x0B: return 4;
        default: return 8;
    }
}

// ---- where the frames are described -----------------------------------------------------------------------------------

struct Function {
    uint64_t start = 0, end = 0;
    uint64_t lsda = 0;
    uint64_t personality = 0;
    uint32_t compact = 0;  // its encoding, unless
    uint64_t fde = 0;      // DWARF describes the frame
};

struct Fde {
    uint64_t start, end, at;
};
struct Image {
    UnwindImage from;
    std::vector<Fde> fdes;  // by address
};
constexpr unsigned kMaxImages = 1024;
std::atomic<const Image*> g_images[kMaxImages];
std::atomic<unsigned> g_image_count{0};
std::mutex g_images_mtx;

struct Cie {
    uint64_t code_align = 1;
    int64_t data_align = -8;
    uint8_t pointer = 0, lsda = kOmit;
    uint64_t personality = 0;
    uint64_t instructions = 0, end = 0;
};
bool read_cie(uint64_t at, Cie& cie)
{
    uint64_t p = at;
    const auto length = load<uint32_t>(p);
    p += 4;
    if (length == 0 || length == 0xFFFFFFFFu) return false;
    cie.end = p + length;
    if (load<uint32_t>(p) != 0) return false;
    p += 4;
    const auto version = load<uint8_t>(p++);
    if (version != 1 && version != 3) return false;
    const auto* text = reinterpret_cast<const char*>(p);
    p += std::strlen(text) + 1;
    cie.code_align = uleb(p);
    cie.data_align = sleb(p);
    if (version == 1) ++p;
    else uleb(p);
    if (*text == 'z') {
        uint64_t q = p;
        const uint64_t size = uleb(q);
        p = q + size;
        for (const char* c = text + 1; *c; ++c) {
            if (*c == 'P') {
                const auto enc = load<uint8_t>(q++);
                cie.personality = encoded(q, enc);
            } else if (*c == 'L') {
                cie.lsda = load<uint8_t>(q++);
            } else if (*c == 'R') {
                cie.pointer = load<uint8_t>(q++);
            }
        }
    }
    cie.instructions = p;
    return true;
}
// The function a frame description is for; its rules are in [instructions, end).
bool read_fde(uint64_t at, Cie& cie, Function& f, uint64_t* instructions, uint64_t* end)
{
    uint64_t p = at;
    const auto length = load<uint32_t>(p);
    p += 4;
    if (length == 0 || length == 0xFFFFFFFFu) return false;
    *end = p + length;
    const auto back = load<uint32_t>(p);
    if (back == 0 || !read_cie(p - back, cie)) return false;
    p += 4;
    f.fde = at;
    f.start = encoded(p, cie.pointer);
    f.end = f.start + encoded(p, cie.pointer & 0x0Fu);
    f.personality = cie.personality;
    f.lsda = 0;
    const uint64_t size = uleb(p);
    if (size && cie.lsda != kOmit) {
        uint64_t q = p;
        f.lsda = encoded(q, cie.lsda);
    }
    *instructions = p + size;
    return true;
}

// what __register_frame was given: programs that make code themselves
std::mutex g_made_mtx;
std::vector<Fde> g_made;

constexpr uint32_t kModeMask = 0x0F000000u;
constexpr uint32_t kModeRbp = 0x01000000u, kModeStack = 0x02000000u, kModeStackFar = 0x03000000u, kModeDwarf = 0x04000000u;

const Fde* find_fde(const std::vector<Fde>& all, uint64_t pc)
{
    auto it = std::upper_bound(all.begin(), all.end(), pc, [](uint64_t a, const Fde& f) { return a < f.start; });
    if (it == all.begin()) return nullptr;
    --it;
    return pc < it->end ? &*it : nullptr;
}

bool find_function(uint64_t pc, Function& f)
{
    Cie cie;
    uint64_t from, end;
    const unsigned n = g_image_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < n; ++i) {
        const Image& im = *g_images[i].load(std::memory_order_relaxed);
        if (pc < im.from.lo || pc >= im.from.hi) continue;
        const auto& funcs = im.from.functions;
        const auto off = static_cast<uint32_t>(pc - im.from.base);
        auto it = std::upper_bound(funcs.begin(), funcs.end(), off,
                                   [](uint32_t a, const UnwindImage::Function& g) { return a < g.off; });
        if (it != funcs.begin() && off < im.from.end) {
            const auto next = it--;
            const uint32_t mode = it->enc & kModeMask;
            if (mode == kModeDwarf && im.from.eh_frame) {
                return read_fde(im.from.eh_frame + (it->enc & 0x00FFFFFFu), cie, f, &from, &end);
            }
            if (mode != 0) {
                f.start = im.from.base + it->off;
                f.end = im.from.base + (next != funcs.end() ? next->off : im.from.end);
                f.compact = it->enc;
                f.lsda = it->lsda ? im.from.base + it->lsda : 0;
                const uint32_t p = (it->enc >> 28) & 3u;
                f.personality = p && p <= im.from.personalities.size() ? load<uint64_t>(im.from.personalities[p - 1]) : 0;
                return true;
            }
        }
        const Fde* d = find_fde(im.fdes, pc);
        return d && read_fde(d->at, cie, f, &from, &end);
    }
    std::lock_guard lock(g_made_mtx);
    const Fde* d = find_fde(g_made, pc);
    return d && read_fde(d->at, cie, f, &from, &end);
}

// The translator leaves a function's arrays among its locals out of x86's memory order when rbp holds the frame.
int rbp_frame(uint64_t pc)
{
    const unsigned n = g_image_count.load(std::memory_order_acquire);
    for (unsigned i = 0; i < n; ++i) {
        const UnwindImage& im = g_images[i].load(std::memory_order_relaxed)->from;
        if (pc < im.lo || pc >= im.hi) continue;
        const auto off = static_cast<uint32_t>(pc - im.base);
        auto it = std::upper_bound(im.functions.begin(), im.functions.end(), off,
                                   [](uint32_t a, const UnwindImage::Function& g) { return a < g.off; });
        return it != im.functions.begin() && off < im.end && ((it - 1)->enc & kModeMask) == kModeRbp;
    }
    return 0;
}

// ---- one frame up ----------------------------------------------------------------------------------------------------

bool step_compact(const Function& f, Frame& fr)
{
    static constexpr int kReg[8] = {-1, kRbx, kR12, kR12 + 1, kR12 + 2, kR12 + 3, kRbp, -1};
    const uint32_t enc = f.compact;
    if ((enc & kModeMask) == kModeRbp) {
        const uint64_t rbp = fr.r[kRbp];
        uint64_t at = rbp - 8 * uint64_t{(enc >> 16) & 0xFFu};
        for (int i = 0; i < 5; ++i, at += 8) {
            const int reg = kReg[(enc >> (3 * i)) & 7u];
            if (reg >= 0 && reg != kRbp) fr.r[reg] = load<uint64_t>(at);
        }
        fr.r[kRbp] = load<uint64_t>(rbp);
        fr.r[kRip] = load<uint64_t>(rbp + 8);
        fr.r[kRsp] = rbp + 16;
        return true;
    }
    uint64_t size = 8 * uint64_t{(enc >> 16) & 0xFFu};
    if ((enc & kModeMask) == kModeStackFar) {
        // the size is in the function's own "sub rsp, imm32"; what was pushed before it is counted here
        size = uint64_t{load<uint32_t>(f.start + ((enc >> 16) & 0xFFu))} + 8 * uint64_t{(enc >> 13) & 7u};
    } else if ((enc & kModeMask) != kModeStack) {
        return false;
    }
    // which registers were pushed, in which order: a permutation of six, as one number
    static constexpr unsigned kBase[7][6] = {{},             {1},                {5, 1},              {20, 4, 1},
                                             {60, 12, 3, 1}, {120, 24, 6, 2, 1}, {120, 24, 6, 2, 1, 1}};
    const unsigned count = (enc >> 10) & 7u;
    if (count > 6) return false;
    unsigned code = enc & 0x3FFu;
    bool used[7] = {};
    uint64_t at = fr.r[kRsp] + size - 8 - 8 * uint64_t{count};
    for (unsigned i = 0; i < count; ++i, at += 8) {
        unsigned left = code / kBase[count][i];
        code %= kBase[count][i];
        for (unsigned k = 1; k < 7; ++k) {
            if (used[k]) continue;
            if (left-- == 0) {
                used[k] = true;
                fr.r[kReg[k]] = load<uint64_t>(at);
                break;
            }
        }
    }
    fr.r[kRip] = load<uint64_t>(at);
    fr.r[kRsp] = at + 8;
    return true;
}

std::optional<uint64_t> expression(uint64_t p, uint64_t size, const Frame& fr, std::optional<uint64_t> first)
{
    uint64_t st[32];
    int n = 0;
    if (first) st[n++] = *first;
    for (const uint64_t end = p + size; p < end;) {
        const auto op = load<uint8_t>(p++);
        if (n > 30) return std::nullopt;
        if (op >= 0x30 && op <= 0x4F) {  // DW_OP_lit
            st[n++] = op - 0x30u;
            continue;
        }
        if (op >= 0x50 && op <= 0x60) {  // DW_OP_reg
            st[n++] = fr.r[op - 0x50u];
            continue;
        }
        if (op >= 0x70 && op <= 0x80) {  // DW_OP_breg
            st[n++] = fr.r[op - 0x70u] + static_cast<uint64_t>(sleb(p));
            continue;
        }
        const bool constant = (op >= 0x08 && op <= 0x11) || op == 0x03;
        const bool two = op == 0x16 || op == 0x1A || op == 0x1C || op == 0x1E || op == 0x21 || op == 0x22 ||
                         (op >= 0x24 && op <= 0x2E);
        if (n < (constant ? 0 : two ? 2 : 1)) return std::nullopt;
        uint64_t& a = st[n >= 2 ? n - 2 : 0];
        uint64_t& b = st[n >= 1 ? n - 1 : 0];
        const auto signed_a = static_cast<int64_t>(a), signed_b = static_cast<int64_t>(b);
        switch (op) {
            case 0x03: case 0x0E: case 0x0F: st[n++] = load<uint64_t>(p); p += 8; break;
            case 0x06: b = load<uint64_t>(b); break;
            case 0x08: st[n++] = load<uint8_t>(p); p += 1; break;
            case 0x09: st[n++] = static_cast<uint64_t>(int64_t{load<int8_t>(p)}); p += 1; break;
            case 0x0A: st[n++] = load<uint16_t>(p); p += 2; break;
            case 0x0B: st[n++] = static_cast<uint64_t>(int64_t{load<int16_t>(p)}); p += 2; break;
            case 0x0C: st[n++] = load<uint32_t>(p); p += 4; break;
            case 0x0D: st[n++] = static_cast<uint64_t>(int64_t{load<int32_t>(p)}); p += 4; break;
            case 0x10: st[n++] = uleb(p); break;
            case 0x11: st[n++] = static_cast<uint64_t>(sleb(p)); break;
            case 0x12: st[n] = b; ++n; break;
            case 0x13: --n; break;
            case 0x16: std::swap(a, b); break;
            case 0x1A: a &= b; --n; break;
            case 0x1C: a -= b; --n; break;
            case 0x1E: a *= b; --n; break;
            case 0x1F: b = ~b + 1; break;
            case 0x20: b = ~b; break;
            case 0x21: a |= b; --n; break;
            case 0x22: a += b; --n; break;
            case 0x23: b += uleb(p); break;
            case 0x24: a <<= b & 63; --n; break;
            case 0x25: a >>= b & 63; --n; break;
            case 0x26: a = static_cast<uint64_t>(signed_a >> (b & 63)); --n; break;
            case 0x27: a ^= b; --n; break;
            case 0x29: a = a == b; --n; break;
            case 0x2A: a = signed_a >= signed_b; --n; break;
            case 0x2B: a = signed_a > signed_b; --n; break;
            case 0x2C: a = signed_a <= signed_b; --n; break;
            case 0x2D: a = signed_a < signed_b; --n; break;
            case 0x2E: a = a != b; --n; break;
            case 0x96: break;
            default: return std::nullopt;
        }
    }
    return n ? std::optional(st[n - 1]) : std::nullopt;
}

struct Rule {
    enum Kind : uint8_t { kSame, kAt, kValue, kRegister, kExpression, kValueExpression } kind = kSame;
    int64_t offset = 0;  // from the frame's address; or the register; or the expression's length
    uint64_t text = 0;
};
struct Rules {
    uint64_t cfa_reg = kRsp;
    int64_t cfa_off = 8;
    uint64_t cfa_text = 0, cfa_size = 0;
    Rule r[kRegs];
};

// Runs the rules [p, end) up to the instruction `pc` is in. `first`: what the common part left, to go back to.
bool run_rules(uint64_t p, uint64_t end, uint64_t at, uint64_t pc, const Cie& cie, const Rules& first, Rules& now)
{
    std::vector<Rules> kept;
    const auto set = [&](uint64_t reg, Rule::Kind kind, int64_t off, uint64_t text = 0) {
        if (reg < kRegs) now.r[reg] = Rule{kind, off, text};
    };
    const auto unsigned_off = [&] { return static_cast<int64_t>(uleb(p)) * cie.data_align; };
    const auto signed_off = [&] { return sleb(p) * cie.data_align; };
    while (p < end && at <= pc) {
        const auto op = load<uint8_t>(p++);
        const unsigned low = op & 0x3Fu;
        uint64_t r = 0;
        switch (op & 0xC0u) {
            case 0x40u: at += low * cie.code_align; continue;
            case 0x80u: set(low, Rule::kAt, unsigned_off()); continue;
            case 0xC0u:
                if (low < kRegs) now.r[low] = first.r[low];
                continue;
            default: break;
        }
        switch (op) {
            case 0x00: break;
            case 0x01: at = encoded(p, cie.pointer); break;
            case 0x02: at += load<uint8_t>(p) * cie.code_align; p += 1; break;
            case 0x03: at += load<uint16_t>(p) * cie.code_align; p += 2; break;
            case 0x04: at += load<uint32_t>(p) * cie.code_align; p += 4; break;
            case 0x05: r = uleb(p); set(r, Rule::kAt, unsigned_off()); break;
            case 0x06:
                r = uleb(p);
                if (r < kRegs) now.r[r] = first.r[r];
                break;
            case 0x07: case 0x08: set(uleb(p), Rule::kSame, 0); break;
            case 0x09: r = uleb(p); set(r, Rule::kRegister, static_cast<int64_t>(uleb(p))); break;
            case 0x0A: kept.push_back(now); break;
            case 0x0B:
                if (kept.empty()) return false;
                now = kept.back();
                kept.pop_back();
                break;
            case 0x0C:
                now.cfa_reg = uleb(p);
                now.cfa_off = static_cast<int64_t>(uleb(p));
                now.cfa_text = 0;
                break;
            case 0x0D: now.cfa_reg = uleb(p); now.cfa_text = 0; break;
            case 0x0E: now.cfa_off = static_cast<int64_t>(uleb(p)); break;
            case 0x0F: now.cfa_size = uleb(p); now.cfa_text = p; p += now.cfa_size; break;
            case 0x10: case 0x16: {
                r = uleb(p);
                const uint64_t size = uleb(p);
                set(r, op == 0x10 ? Rule::kExpression : Rule::kValueExpression, static_cast<int64_t>(size), p);
                p += size;
                break;
            }
            case 0x11: r = uleb(p); set(r, Rule::kAt, signed_off()); break;
            case 0x12: now.cfa_reg = uleb(p); now.cfa_off = signed_off(); now.cfa_text = 0; break;
            case 0x13: now.cfa_off = signed_off(); break;
            case 0x14: r = uleb(p); set(r, Rule::kValue, unsigned_off()); break;
            case 0x15: r = uleb(p); set(r, Rule::kValue, signed_off()); break;
            case 0x2E: uleb(p); break;  // the size of the arguments pushed
            case 0x2F: r = uleb(p); set(r, Rule::kAt, -unsigned_off()); break;
            default: return false;
        }
    }
    return true;
}

bool step_dwarf(const Function& f, uint64_t pc, Frame& fr)
{
    Cie cie;
    Function same;
    uint64_t from, to;
    if (!read_fde(f.fde, cie, same, &from, &to)) return false;
    Rules first, now;
    if (!run_rules(cie.instructions, cie.end, 0, ~uint64_t{0}, cie, Rules{}, first)) return false;
    now = first;
    if (!run_rules(from, to, f.start, pc, cie, first, now)) return false;

    uint64_t cfa;
    if (now.cfa_text) {
        const auto v = expression(now.cfa_text, now.cfa_size, fr, std::nullopt);
        if (!v) return false;
        cfa = *v;
    } else {
        if (now.cfa_reg >= kRegs) return false;
        cfa = fr.r[now.cfa_reg] + static_cast<uint64_t>(now.cfa_off);
    }
    if (now.r[kRip].kind == Rule::kSame) return false;  // nothing returns from there
    Frame up = fr;
    up.r[kRsp] = cfa;
    for (int i = 0; i < kRegs; ++i) {
        const Rule& rule = now.r[i];
        switch (rule.kind) {
            case Rule::kSame: break;
            case Rule::kAt: up.r[i] = load<uint64_t>(cfa + static_cast<uint64_t>(rule.offset)); break;
            case Rule::kValue: up.r[i] = cfa + static_cast<uint64_t>(rule.offset); break;
            case Rule::kRegister: up.r[i] = rule.offset < kRegs ? fr.r[rule.offset] : 0; break;
            case Rule::kExpression:
            case Rule::kValueExpression: {
                const auto v = expression(rule.text, static_cast<uint64_t>(rule.offset), fr, cfa);
                if (!v) return false;
                up.r[i] = rule.kind == Rule::kExpression ? load<uint64_t>(*v) : *v;
                break;
            }
        }
    }
    fr = up;
    return true;
}

bool step(const Function& f, uint64_t pc, Frame& fr) { return f.fde ? step_dwarf(f, pc, fr) : step_compact(f, fr); }

// ---- what a frame does with an exception -----------------------------------------------------------------------------

// libc++abi's exceptions: "CLNGC++\0", the last byte 1 for a copy made by rethrow_exception
constexpr uint64_t kCxxClass = 0x434C4E47432B2B00ull;
bool is_cxx(uint64_t cls) { return (cls & ~uint64_t{0xFF}) == kCxxClass; }

// The part of libc++abi's __cxa_exception before the _Unwind_Exception.
struct CxxHeader {
    void* reserve;
    void* primary_or_count;
    std::type_info* type;
    void (*destructor)(void*);
    void (*unexpected)();
    void (*terminate)();
    void* next;
    int handlers;
    int switch_value;
    const uint8_t* action;
    const uint8_t* lsda;
    void* catch_temp;
    void* adjusted;
};
static_assert(sizeof(CxxHeader) == 96);
CxxHeader* header_of(_Unwind_Exception* e) { return reinterpret_cast<CxxHeader*>(e) - 1; }
void* thrown_object(uint64_t cls, _Unwind_Exception* e)
{
    return (cls & 0xFF) == 1 ? header_of(e)->primary_or_count : static_cast<void*>(e + 1);
}

// libc++abi's descriptions of types answer for themselves whether they catch a type: the fifth function of their table.
// The program's own descriptions have the runtime's tables, so this runs the runtime's code for them too.
class CatchType : public std::type_info {
public:
    virtual void noop1() const;
    virtual void noop2() const;
    virtual bool can_catch(const CatchType* thrown, void*& adjusted) const = 0;
};

struct Pad {
    uint64_t at = 0;
    int64_t selector = 0;
};
enum class Does { kNothing, kCatches, kCleansUp };

Does read_table(const Function& f, uint64_t pc, bool forced, uint64_t cls, _Unwind_Exception* exc, Pad& pad)
{
    uint64_t p = f.lsda;
    const auto start_enc = load<uint8_t>(p++);
    const uint64_t lp_start = start_enc == kOmit ? f.start : encoded(p, start_enc);
    const auto type_enc = load<uint8_t>(p++);
    uint64_t types = 0;
    if (type_enc != kOmit) {
        const uint64_t off = uleb(p);
        types = p + off;
    }
    const auto site_enc = load<uint8_t>(p++);
    const uint64_t site_size = uleb(p);
    const uint64_t actions = p + site_size;
    const bool cxx = is_cxx(cls);
    // A description this runtime does not have stands for an import nobody answers: memory full of zeros. Such a type
    // catches nothing and is caught by catch (...) alone.
    const auto described = [](const void* type) { return type && *static_cast<const void* const*>(type); };
    const auto* const thrown =
        cxx && described(header_of(exc)->type) ? static_cast<const CatchType*>(header_of(exc)->type) : nullptr;
    // whether the type with this number takes the exception; no type: catch (...)
    const auto takes_type = [&](uint64_t number, void*& object) {
        uint64_t q = types - number * encoded_size(type_enc);
        const auto* type = reinterpret_cast<const CatchType*>(encoded(q, type_enc));
        return !type || (thrown && described(type) && type->can_catch(thrown, object));
    };
    while (p < actions) {
        const uint64_t start = encoded(p, site_enc, false);
        const uint64_t size = encoded(p, site_enc, false);
        const uint64_t landing = encoded(p, site_enc, false);
        const uint64_t action = uleb(p);
        const uint64_t off = pc - f.start;
        if (off < start) break;  // they are in order of address
        if (off >= start + size) continue;
        if (!landing) return Does::kNothing;
        pad = {lp_start + landing, 0};
        if (!action) return Does::kCleansUp;
        bool cleanup = false;
        for (uint64_t a = actions + action - 1;;) {
            const int64_t selector = sleb(a);
            const uint64_t here = a;
            const int64_t next = sleb(a);
            if (selector == 0) {
                cleanup = true;
            } else if (!forced && types) {
                void* object = thrown_object(cxx ? cls : 0, exc);
                bool takes;
                if (selector > 0) {
                    takes = takes_type(static_cast<uint64_t>(selector), object);
                } else {
                    // throw(A, B): all but these is taken, to end the program. Numbers of types, a zero behind them.
                    takes = true;
                    for (uint64_t q = types + static_cast<uint64_t>(-selector) - 1; takes;) {
                        const uint64_t number = uleb(q);
                        if (!number) break;
                        void* same = object;
                        takes = !takes_type(number, same);
                    }
                }
                if (takes) {
                    pad.selector = selector;
                    if (cxx) {
                        CxxHeader* h = header_of(exc);
                        h->switch_value = static_cast<int>(selector);
                        h->lsda = reinterpret_cast<const uint8_t*>(f.lsda);
                        h->catch_temp = reinterpret_cast<void*>(pad.at);
                        h->adjusted = object;
                    }
                    return Does::kCatches;
                }
            }
            if (!next) break;
            a = here + static_cast<uint64_t>(next);
        }
        return cleanup ? Does::kCleansUp : Does::kNothing;
    }
    return Does::kNothing;
}

// ---- the program's own personality routines (LuaJIT, compilers of other languages) ------------------------------------

// What such a routine gets as its _Unwind_Context, and what the _Unwind_* functions given to the program understand.
constexpr uint64_t kContextMark = 0x4D4C525F58383643ull;
struct Context {
    uint64_t mark = kContextMark;
    const Function* f = nullptr;
    Frame fr;
    uint64_t cfa = 0;
};
Context* own_context(void* c)
{
    auto* x = static_cast<Context*>(c);
    return x && x->mark == kContextMark ? x : nullptr;
}
using Personality = int (*)(int, int, uint64_t, void*, void*);
thread_local struct { const void* exception; uint64_t rsp; } t_taken_by;

struct Landing {
    void* level;
    uint64_t regs[8];
    uint64_t rax, rdx;
};
thread_local Landing t_landing;

enum class Walk { kOut, kHandler, kLand, kLost };

Walk walk(Frame fr, bool search, bool forced, uint64_t cls, _Unwind_Exception* exc, Landing* landing)
{
    for (int depth = 0; depth < 1 << 20; ++depth) {
        if (fr.r[kRip] == g_lib.top) return Walk::kOut;
        const uint64_t pc = fr.r[kRip] - 1;
        Function f;
        if (!find_function(pc, f)) {
            static std::atomic<int> said{0};
            if (said.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "an exception came to 0x%llx, for which the program has no unwind table",
                         static_cast<unsigned long long>(fr.r[kRip]));
            }
            return Walk::kLost;
        }
        Pad pad;
        Does does = Does::kNothing;
        uint64_t rax = reinterpret_cast<uint64_t>(exc);
        if (f.personality && is_program_code(f.personality)) {
            Context c;
            c.f = &f;
            c.fr = fr;
            c.cfa = fr.r[kRsp];
            const bool taken = !search && t_taken_by.exception == exc && t_taken_by.rsp == fr.r[kRsp];
            const int actions = search ? static_cast<int>(_UA_SEARCH_PHASE)
                                       : _UA_CLEANUP_PHASE | (taken ? _UA_HANDLER_FRAME : 0) | (forced ? _UA_FORCE_UNWIND : 0);
            const int answer = callable(reinterpret_cast<Personality>(f.personality))(1, actions, cls, exc, &c);
            if (search && answer == _URC_HANDLER_FOUND) {
                t_taken_by = {exc, fr.r[kRsp]};
                does = Does::kCatches;
            } else if (!search && answer == _URC_INSTALL_CONTEXT) {
                does = Does::kCleansUp;
                fr = c.fr;
                pad = {c.fr.r[kRip], static_cast<int64_t>(c.fr.r[kRdx])};
                rax = c.fr.r[kRax];
            }
        } else if (f.lsda) {
            does = read_table(f, pc, forced, cls, exc, pad);
        }
        if (search && does == Does::kCatches) return Walk::kHandler;
        if (!search && does != Does::kNothing) {
            for (int i = 0; i < 8; ++i) landing->regs[i] = fr.r[kKept[i]];
            landing->regs[0] = pad.at;
            landing->rax = rax;
            landing->rdx = static_cast<uint64_t>(pad.selector);
            return Walk::kLand;
        }
        if (!step(f, pc, fr)) {
            MLR_LOGW(kTag, "the frame of the program's function at 0x%llx cannot be read (%s 0x%llx)",
                     static_cast<unsigned long long>(f.start), f.fde ? "frame description at" : "compact encoding",
                     static_cast<unsigned long long>(f.fde ? f.fde : f.compact));
            return Walk::kLost;
        }
    }
    return Walk::kLost;
}

// Where the unwinder goes on for a landing pad: on the host's stack at the program's call into the host.
[[noreturn]] void land()
{
    const Landing l = t_landing;
    g_lib.land(l.level, l.regs, l.rax, l.rdx);
    __builtin_unreachable();
}

int frame_personality(int, int actions, uint64_t cls, void* exception, void* context)
{
    auto* const ctx = static_cast<_Unwind_Context*>(context);
    auto* const exc = static_cast<_Unwind_Exception*>(exception);
    void* level = nullptr;
    uint64_t regs[8];
    if (!g_lib.frame_of(_Unwind_GetCFA(ctx), &level, regs)) return _URC_CONTINUE_UNWIND;
    Frame fr;
    for (int i = 0; i < 8; ++i) fr.r[kKept[i]] = regs[i];
    const bool search = actions & _UA_SEARCH_PHASE;
    switch (walk(fr, search, actions & _UA_FORCE_UNWIND, cls, exc, &t_landing)) {
        case Walk::kHandler: return _URC_HANDLER_FOUND;
        case Walk::kLand:
            t_landing.level = level;
            _Unwind_SetIP(ctx, reinterpret_cast<uintptr_t>(&land));
            return _URC_INSTALL_CONTEXT;
        case Walk::kOut:
            if (!search) g_lib.leave(level);
            return _URC_CONTINUE_UNWIND;
        case Walk::kLost: break;
    }
    return search ? _URC_FATAL_PHASE1_ERROR : _URC_FATAL_PHASE2_ERROR;
}

// The program's innermost frame on this thread; false when it runs nothing of the program.
bool here(Frame& fr)
{
    void* level = nullptr;
    uint64_t regs[8];
    if (!g_lib.frame_of || !g_lib.frame_of(reinterpret_cast<uint64_t>(__builtin_frame_address(0)), &level, regs)) return false;
    for (int i = 0; i < 8; ++i) fr.r[kKept[i]] = regs[i];
    return true;
}

}  // namespace

void add_unwind_image(UnwindImage image)
{
    auto made = std::make_unique<Image>();
    made->from = std::move(image);
    const UnwindImage& im = made->from;
    // The compact table names the descriptions it leaves frames to; the rest are looked for only in its gaps.
    bool gaps = im.functions.empty();
    for (const auto& f : im.functions) gaps |= (f.enc & kModeMask) == 0;
    if (im.eh_frame && gaps) {
        for (uint64_t at = im.eh_frame, end = im.eh_frame + im.eh_frame_size; at + 8 <= end;) {
            const auto length = load<uint32_t>(at);
            if (length == 0 || length == 0xFFFFFFFFu || at + 4 + length > end) break;
            Cie cie;
            Function f;
            uint64_t from, to;
            if (load<uint32_t>(at + 4) != 0 && read_fde(at, cie, f, &from, &to)) made->fdes.push_back({f.start, f.end, at});
            at += 4 + uint64_t{length};
        }
        std::sort(made->fdes.begin(), made->fdes.end(), [](const Fde& a, const Fde& b) { return a.start < b.start; });
    }
    MLR_LOGI(kTag, "Unwind tables of %s: %zu functions, %zu frame descriptions beside them", im.name.c_str(),
             im.functions.size(), made->fdes.size());
    std::lock_guard lock(g_images_mtx);
    const unsigned n = g_image_count.load(std::memory_order_relaxed);
    if (n == kMaxImages) return;
    g_images[n].store(made.release(), std::memory_order_relaxed);
    g_image_count.store(n + 1, std::memory_order_release);
}

void start_exceptions(const FrameLibrary& library)
{
    g_lib = library;
    *library.personality = frame_personality;
    *library.rbp_frame = rbp_frame;

    // Every block of translated code has the same frame, found by x29 (ocerz_jit_arena): one description for all of it.
    static std::vector<uint8_t> text;
    const auto bytes = [&](std::initializer_list<unsigned> v) {
        for (unsigned b : v) text.push_back(static_cast<uint8_t>(b));
    };
    const auto word = [&](auto v) {
        const auto* p = reinterpret_cast<const uint8_t*>(&v);
        text.insert(text.end(), p, p + sizeof v);
    };
    const auto ends = [&](size_t from) {
        while (text.size() & 3u) text.push_back(0);
        const auto n = static_cast<uint32_t>(text.size() - from - 4);
        std::memcpy(text.data() + from, &n, 4);
    };
    word(uint32_t{0});
    word(uint32_t{0});
    bytes({1, 'z', 'P', 'R', 0, 1, 0x78, 30, 10, 0x00});
    word(reinterpret_cast<uint64_t>(&frame_personality));
    bytes({0x00});
    ends(0);
    const size_t fde = text.size();
    word(uint32_t{0});
    word(static_cast<uint32_t>(fde + 4));
    word(library.lo);
    word(library.hi - library.lo);
    bytes({0, 0x0C, 29, (library.frame & 0x7Fu) | 0x80u, library.frame >> 7});  // the frame's address: x29 + frame
    bytes({0x80 | 30, 1, 0x80 | 29, 2, 0x80 | 20, 3, 0x80 | 19, 4});
    unsigned slot = 4;
    for (unsigned d = 8; d < 16; d += 2) {  // d0 is 64
        bytes({0x05, 64 + d + 1, slot + 1, 0x05, 64 + d, slot + 2});
        slot += 2;
    }
    for (unsigned x = 21; x < 29; x += 2) {
        bytes({0x80 | (x + 1), slot + 1, 0x80 | x, slot + 2});
        slot += 2;
    }
    ends(fde);
    loader::add_code_unwind(library.lo, library.hi - library.lo, reinterpret_cast<uintptr_t>(text.data()) + fde);
}

// ---- what a program asks of the unwinder itself -----------------------------------------------------------------------

int unwind_backtrace(int (*step_fn)(void*, void*), void* arg)
{
    Context c;
    if (!here(c.fr)) return _URC_END_OF_STACK;
    const auto each = callable(step_fn);
    for (int depth = 0; depth < 4096 && c.fr.r[kRip] != g_lib.top; ++depth) {
        Function f;
        const uint64_t pc = c.fr.r[kRip] - 1;
        if (!find_function(pc, f)) break;
        c.f = &f;
        c.cfa = c.fr.r[kRsp];
        if (each(&c, arg) != _URC_NO_REASON) return _URC_FATAL_PHASE1_ERROR;
        if (!step(f, pc, c.fr)) break;
    }
    return _URC_END_OF_STACK;
}

uint64_t unwind_get(void* context, UnwindAsk what, int reg)
{
    const Context* c = own_context(context);
    if (!c) return 0;
    switch (what) {
        case UnwindAsk::kIp: return c->fr.r[kRip];
        case UnwindAsk::kCfa: return c->cfa;
        case UnwindAsk::kRegister: return reg >= 0 && reg < kRegs ? c->fr.r[reg] : 0;
        case UnwindAsk::kLsda: return c->f->lsda;
        case UnwindAsk::kRegion: return c->f->start;
    }
    return 0;
}
void unwind_set(void* context, int reg, uint64_t v)
{
    Context* c = own_context(context);
    if (c && reg >= 0 && reg < kRegs) c->fr.r[reg] = v;
}

void unwind_register_frame(const void* fde)
{
    const auto at = reinterpret_cast<uint64_t>(fde);
    Cie cie;
    Function f;
    uint64_t from, to;
    if (!read_fde(at, cie, f, &from, &to)) return;
    std::lock_guard lock(g_made_mtx);
    const Fde made{f.start, f.end, at};
    g_made.insert(std::upper_bound(g_made.begin(), g_made.end(), made,
                                   [](const Fde& a, const Fde& b) { return a.start < b.start; }),
                  made);
}
void unwind_forget_frame(const void* fde)
{
    std::lock_guard lock(g_made_mtx);
    std::erase_if(g_made, [&](const Fde& f) { return f.at == reinterpret_cast<uint64_t>(fde); });
}

int program_backtrace(void** to, int max)
{
    Frame fr;
    if (!active() || !here(fr)) return 0;
    int n = 0;
    while (n < max && fr.r[kRip] != g_lib.top) {
        to[n++] = reinterpret_cast<void*>(fr.r[kRip]);
        Function f;
        const uint64_t pc = fr.r[kRip] - 1;
        if (!find_function(pc, f) || !step(f, pc, fr)) break;
    }
    return n;
}

}  // namespace machlator::x86
