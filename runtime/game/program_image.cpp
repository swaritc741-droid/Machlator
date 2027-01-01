#include "program_image.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace machlator::game {
namespace {

constexpr uint32_t kMagic64 = 0xFEEDFACF;      // thin, little-endian
constexpr uint32_t kFatMagic = 0xCAFEBABE;     // universal, big-endian, 32-bit slice records
constexpr uint32_t kFatMagic64 = 0xCAFEBABF;   // the same with 64-bit ones
constexpr uint32_t kCpuArm64 = 0x0100000C;
constexpr uint32_t kCpuX86_64 = 0x01000007;
constexpr uint32_t kMhExecuteType = 2;
constexpr uint32_t kLoadDylib = 0xC;                // LC_LOAD_DYLIB
constexpr uint32_t kReexportDylib = 0x8000001F;     // LC_REEXPORT_DYLIB

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 | static_cast<uint32_t>(p[2]) << 16 |
           static_cast<uint32_t>(p[3]) << 24;
}
uint32_t be32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
           static_cast<uint32_t>(p[3]);
}

// The kind of the thin Mach-O file whose header is `h` (16 bytes).
ProgramKind thin_kind(const uint8_t* h) {
    if (le32(h) != kMagic64 || le32(h + 12) != kMhExecuteType) return ProgramKind::kUnknown;
    const uint32_t cpu = le32(h + 4);
    if (cpu == kCpuArm64) return ProgramKind::kArm64;
    if (cpu == kCpuX86_64) return ProgramKind::kX86_64;
    return ProgramKind::kOtherCpu;
}

}  // namespace

std::string normalize_program_path(const std::string& path, const std::string& cwd) {
    if (path.empty()) return {};
    const std::string full = path[0] == '/' ? path : cwd + "/" + path;
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < full.size()) {
        const size_t j = std::min(full.find('/', i), full.size());
        const std::string part = full.substr(i, j - i);
        i = j + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(part);
    }
    std::string out;
    for (const std::string& p : parts) out += "/" + p;
    return out.empty() ? "/" : out;
}

std::string bundle_of_executable(const std::string& exe_path) {
    static constexpr char kDir[] = ".app/Contents/MacOS/";
    const size_t at = exe_path.rfind(kDir);
    if (at == std::string::npos || at == 0 || exe_path[at - 1] == '/') return {};
    const size_t name = at + sizeof(kDir) - 1;
    if (name >= exe_path.size() || exe_path.find('/', name) != std::string::npos) return {};
    return exe_path.substr(0, at + 4);
}

bool path_inside(const std::string& path, const std::string& dir) {
    if (dir.empty()) return false;
    const size_t n = dir.back() == '/' ? dir.size() - 1 : dir.size();
    return path.size() > n + 1 && path.compare(0, n, dir, 0, n) == 0 && path[n] == '/';
}

ProgramKind probe_program(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return ProgramKind::kMissing;
    if (!S_ISREG(st.st_mode)) return ProgramKind::kNotAFile;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return ProgramKind::kMissing;
    uint8_t head[1024] = {};
    const size_t n = std::fread(head, 1, sizeof(head), f);
    ProgramKind kind = ProgramKind::kUnknown;
    if (n >= 2 && head[0] == '#' && head[1] == '!') {
        kind = ProgramKind::kScript;
    } else if (n >= 16 && le32(head) == kMagic64) {
        kind = thin_kind(head);
    } else if (n >= 8 && (be32(head) == kFatMagic || be32(head) == kFatMagic64)) {
        const bool wide = be32(head) == kFatMagic64;
        const uint32_t count = be32(head + 4);  // a Java class file has the same magic and a "count" of 45 and up
        const size_t record = wide ? 32 : 20;
        bool x86 = false, other = false;
        for (uint32_t i = 0; count <= 30 && i < count && 8 + (i + 1) * record <= n; ++i) {
            const uint8_t* r = head + 8 + i * record;
            const uint64_t offset = wide ? (static_cast<uint64_t>(be32(r + 8)) << 32 | be32(r + 12)) : be32(r + 8);
            uint8_t h[16];
            if (std::fseek(f, static_cast<long>(offset), SEEK_SET) != 0 || std::fread(h, 1, sizeof(h), f) != sizeof(h)) {
                continue;
            }
            const ProgramKind k = thin_kind(h);
            if (k == ProgramKind::kArm64) kind = k;
            x86 = x86 || k == ProgramKind::kX86_64;
            other = other || k == ProgramKind::kOtherCpu;
        }
        // arm64 runs natively; a universal binary with x86_64 and another CPU (but no arm64) is not a pure x86_64 one.
        if (kind != ProgramKind::kArm64) {
            if (x86 && !other) kind = ProgramKind::kX86_64;
            else if (other) kind = ProgramKind::kOtherCpu;
        }
    }
    std::fclose(f);
    return kind;
}

bool program_needs_library(const std::string& path, const std::string& library) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    const auto read_at = [&](uint64_t at, void* out, size_t n) {
        return std::fseek(f, static_cast<long>(at), SEEK_SET) == 0 && std::fread(out, 1, n, f) == n;
    };
    const auto arm64_at = [&](uint64_t at, uint8_t (&h)[32]) {
        return read_at(at, h, sizeof(h)) && le32(h) == kMagic64 && le32(h + 4) == kCpuArm64;
    };
    uint8_t h[32], fat[8];
    uint64_t base = 0;
    bool found = arm64_at(0, h);
    if (!found && read_at(0, fat, sizeof(fat)) && (be32(fat) == kFatMagic || be32(fat) == kFatMagic64)) {
        const bool wide = be32(fat) == kFatMagic64;
        const uint32_t count = be32(fat + 4);
        for (uint32_t i = 0; count <= 30 && i < count && !found; ++i) {
            uint8_t r[32];
            const size_t record = wide ? 32 : 20;
            if (!read_at(8 + i * record, r, record)) break;
            base = wide ? (static_cast<uint64_t>(be32(r + 8)) << 32 | be32(r + 12)) : be32(r + 8);
            found = arm64_at(base, h);
        }
    }
    bool needs = false;
    if (const uint32_t bytes = found ? le32(h + 20) : 0; bytes > 0 && bytes <= (16u << 20)) {
        std::vector<uint8_t> commands(bytes);
        if (read_at(base + sizeof(h), commands.data(), bytes)) {
            const uint32_t count = le32(h + 16);
            for (size_t at = 0, i = 0; i < count && at + 8 <= bytes; ++i) {
                const uint8_t* const cmd = commands.data() + at;
                const uint32_t kind = le32(cmd), size = le32(cmd + 4);
                if (size < 8 || size > bytes - at) break;
                at += size;
                if ((kind != kLoadDylib && kind != kReexportDylib) || size < 24) continue;
                const uint32_t name = le32(cmd + 8);
                if (name >= size) continue;
                const char* const text = reinterpret_cast<const char*>(cmd + name);
                const std::string full(text, ::strnlen(text, size - name));
                if (full.substr(full.rfind('/') + 1) == library) needs = true;
            }
        }
    }
    std::fclose(f);
    return needs;
}

const char* program_kind_text(ProgramKind kind) {
    switch (kind) {
        case ProgramKind::kMissing: return "no such file";
        case ProgramKind::kNotAFile: return "not a file";
        case ProgramKind::kArm64: return "an arm64 macOS program";
        case ProgramKind::kX86_64: return "an x86_64 macOS program";
        case ProgramKind::kOtherCpu: return "a macOS program without arm64 or x86_64 code";
        case ProgramKind::kScript: return "a script (there is no shell here)";
        case ProgramKind::kUnknown: break;
    }
    return "not a macOS program";
}

std::string xml_plist_string(const std::string& text, const std::string& key) {
    const std::string k = "<key>" + key + "</key>";
    size_t p = text.find(k);
    if (p == std::string::npos) return {};
    p += k.size();
    while (p < text.size() && std::isspace(static_cast<unsigned char>(text[p]))) ++p;
    if (text.compare(p, 8, "<string>") != 0) return {};
    const size_t e = text.find("</string>", p);
    return e == std::string::npos ? std::string() : text.substr(p + 8, e - p - 8);
}

std::vector<std::string> exec_arguments(const std::vector<std::string>& passed, const std::string& exe_path,
                                        const std::vector<std::string>& extra) {
    std::vector<std::string> out = passed;
    if (out.empty()) out.push_back(exe_path);
    // The launcher handed the player's arguments on (its own argv), or it did not: never twice.
    if (extra.empty() || std::search(out.begin() + 1, out.end(), extra.begin(), extra.end()) != out.end()) return out;
    out.insert(out.end(), extra.begin(), extra.end());
    return out;
}

}  // namespace machlator::game
