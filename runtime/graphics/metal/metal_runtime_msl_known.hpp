#pragma once

// What earlier runs learned of the shader sources a game hands over (newLibraryWithSource:): that a source compiles, which
// functions it has, and how their argument buffers are laid out.
//
// A library made from source is compiled in whole, for the errors Metal reports there, and the SPIR-V of its functions is in
// the disk cache from the second start on: the compile was then for nothing, at every start, for every source of the game (a
// 90 KB source of SPIRV-Cross with eleven vertex functions: 100 ms on a PC). The same source gives the same answer until the
// compiler changes: its number (tools/translator_id.py msl) is in the file's head, and with another one the file is started
// anew.
//
// Only sources that compiled are here: one that did not is compiled again and reports its error again. Records are only ever
// appended; one that was cut off (the process was killed) is dropped with what follows it. No Vulkan here, so
// tests/test_metal_logic runs it on a PC.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "air_module.hpp"
#include "msl_to_air.hpp"

namespace machlator::gfx::metal::msl {

// Answers kept under (kind, content of what was asked about).
class KnownAnswers {
public:
    // Raise when an answer is written another way or content_key() changes.
    static constexpr uint32_t kVersion = 2;
    static constexpr uint32_t kLibrary = 0;         // a source with its defines -> encode_functions()
    static constexpr uint32_t kArgumentBuffer = 1;  // + [[buffer(n)]]: a function as it was made -> encode_param()

    KnownAnswers() = default;
    KnownAnswers(const KnownAnswers&) = delete;
    KnownAnswers& operator=(const KnownAnswers&) = delete;
    ~KnownAnswers() { close(); }

    // Reads the file, making it when there is none or it is of another version or of another compiler.
    bool open(const std::string& path, uint64_t compiler) {
        std::lock_guard lock(mtx_);
        close();
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) return false;
        struct stat st{};
        if (::fstat(fd_, &st) != 0) {
            close();
            return false;
        }
        std::string all(static_cast<size_t>(st.st_size), '\0');
        size_t got = 0;
        while (got < all.size()) {
            const ssize_t n = ::pread(fd_, all.data() + got, all.size() - got, static_cast<off_t>(got));
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        Head mine;
        mine.compiler = compiler;
        if (got >= sizeof(Head) && std::memcmp(all.data(), &mine, sizeof(Head)) == 0) {
            end_ = sizeof(Head);
            while (got - end_ >= sizeof(Entry) + sizeof(uint64_t)) {
                Entry e;
                std::memcpy(&e, all.data() + end_, sizeof(e));
                if (e.bytes > kMaxBytes || got - end_ - sizeof(Entry) - sizeof(uint64_t) < e.bytes) break;
                const size_t length = sizeof(Entry) + e.bytes;
                uint64_t check = 0;
                std::memcpy(&check, all.data() + end_ + length, sizeof(check));
                if (check != check_of(all.data() + end_, length)) break;
                answers_[{e.kind, e.a, e.b, e.size}] = all.substr(end_ + sizeof(Entry), e.bytes);
                end_ += length + sizeof(check);
            }
            if (end_ == static_cast<uint64_t>(st.st_size) || ::ftruncate(fd_, static_cast<off_t>(end_)) == 0) return true;
        } else if (::ftruncate(fd_, 0) == 0 && ::pwrite(fd_, &mine, sizeof(mine), 0) == sizeof(mine)) {
            end_ = sizeof(mine);
            return true;
        }
        close();
        return false;
    }

    size_t size() const {
        std::lock_guard lock(mtx_);
        return answers_.size();
    }

    bool find(uint32_t kind, const ContentKey& key, std::string& answer) const {
        std::lock_guard lock(mtx_);
        const auto it = answers_.find({kind, key.a, key.b, key.size});
        if (it == answers_.end()) return false;
        answer = it->second;
        return true;
    }

    // Keeps it for this run and the next ones; what is there already stays as it is. False = it could not be written (it is
    // known in this run all the same).
    bool add(uint32_t kind, const ContentKey& key, const std::string& answer) {
        if (answer.size() > kMaxBytes) return true;
        const Entry e{static_cast<uint32_t>(answer.size()), kind, key.a, key.b, key.size};
        std::string bytes(reinterpret_cast<const char*>(&e), sizeof(e));
        bytes += answer;
        const uint64_t check = check_of(bytes.data(), bytes.size());
        bytes.append(reinterpret_cast<const char*>(&check), sizeof(check));
        std::lock_guard lock(mtx_);
        if (fd_ < 0 || !answers_.emplace(Key{kind, key.a, key.b, key.size}, answer).second) return true;
        if (::pwrite(fd_, bytes.data(), bytes.size(), static_cast<off_t>(end_)) != static_cast<ssize_t>(bytes.size())) {
            (void)!::ftruncate(fd_, static_cast<off_t>(end_));  // no room: what is there stays readable
            return false;
        }
        end_ += bytes.size();
        return true;
    }

private:
    using Key = std::tuple<uint32_t, uint64_t, uint64_t, uint64_t>;
    static constexpr uint32_t kMaxBytes = 1u << 20;
    struct Head {
        char magic[8] = {'M', 'L', 'R', 'M', 'S', 'L', 'K', 'N'};
        uint32_t version = kVersion;
        uint32_t zero = 0;
        uint64_t compiler = 0;
    };
    static_assert(sizeof(Head) == 24);
    struct Entry {
        uint32_t bytes, kind;
        uint64_t a, b, size;
    };
    static_assert(sizeof(Entry) == 32);

    static uint64_t check_of(const char* p, size_t n) {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<uint8_t>(p[i])) * 0x100000001b3ULL;
        return h;
    }
    void close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        end_ = 0;
        answers_.clear();
    }

    mutable std::mutex mtx_;
    int fd_ = -1;
    uint64_t end_ = 0;
    std::map<Key, std::string> answers_;
};

// --- The answers as bytes ---------------------------------------------------------------------------------------------
namespace known {

struct Writer {
    std::string out;
    void num(uint32_t v) { out.append(reinterpret_cast<const char*>(&v), sizeof(v)); }
    void text(const std::string& s) {
        num(static_cast<uint32_t>(s.size()));
        out += s;
    }
};
// Past the end everything reads as 0 / "", and ok() is false.
struct Reader {
    const std::string& in;
    size_t at = 0;
    bool good = true;
    uint32_t num() {
        uint32_t v = 0;
        if (!good || in.size() - at < sizeof(v)) {
            good = false;
            return 0;
        }
        std::memcpy(&v, in.data() + at, sizeof(v));
        at += sizeof(v);
        return v;
    }
    std::string text() {
        const uint32_t n = num();
        if (!good || in.size() - at < n) {
            good = false;
            return {};
        }
        at += n;
        return in.substr(at - n, n);
    }
    // The number of elements that follow, each of at least four bytes.
    uint32_t count() {
        const uint32_t n = num();
        if (n > (in.size() - at) / 4) good = false;
        return good ? n : 0;
    }
    bool ok() const { return good && at == in.size(); }
};

using StructMember = air::AirParamMeta::StructMember;

inline void put_members(Writer& w, const std::vector<StructMember>& members) {
    w.num(static_cast<uint32_t>(members.size()));
    for (const StructMember& m : members) {
        w.num(m.offset);
        w.num(m.size);
        w.num(m.count);
        w.text(m.type);
        w.text(m.name);
        w.text(m.kind);
        w.num(m.id);
        put_members(w, m.members);
    }
}
inline void get_members(Reader& r, std::vector<StructMember>& out, int depth) {
    if (depth > 32) r.good = false;
    for (uint32_t n = r.count(); n > 0 && r.good; --n) {
        StructMember m;
        m.offset = r.num();
        m.size = r.num();
        m.count = r.num();
        m.type = r.text();
        m.name = r.text();
        m.kind = r.text();
        m.id = r.num();
        get_members(r, m.members, depth + 1);
        out.push_back(std::move(m));
    }
}

}  // namespace known

// A library's functions: what list_msl_entry_points and the check of each gave.
struct KnownFunction {
    MslEntryPoint entry;
    std::vector<StageInAttr> stage_in_attrs;
};
inline std::string encode_functions(const std::vector<KnownFunction>& functions) {
    known::Writer w;
    w.num(static_cast<uint32_t>(functions.size()));
    for (const KnownFunction& f : functions) {
        w.text(f.entry.name);
        w.num(static_cast<uint32_t>(f.entry.stage));
        w.num(static_cast<uint32_t>(f.stage_in_attrs.size()));
        for (const StageInAttr& a : f.stage_in_attrs) w.num(a.location | a.data_type << 8 | a.role << 16);
    }
    return std::move(w.out);
}
inline bool decode_functions(const std::string& bytes, std::vector<KnownFunction>& out) {
    out.clear();
    known::Reader r{bytes};
    for (uint32_t n = r.count(); n > 0 && r.good; --n) {
        KnownFunction f;
        f.entry.name = r.text();
        f.entry.stage = static_cast<ShaderStage>(r.num());
        for (uint32_t k = r.count(); k > 0 && r.good; --k) {
            const uint32_t v = r.num();
            StageInAttr a;
            a.location = static_cast<uint8_t>(v);
            a.data_type = static_cast<uint8_t>(v >> 8);
            a.role = static_cast<uint8_t>(v >> 16);
            f.stage_in_attrs.push_back(a);
        }
        out.push_back(std::move(f));
    }
    return r.ok();
}

// An argument buffer: what msl_argument_buffer_layout gave.
inline std::string encode_param(const air::AirParamMeta& p) {
    known::Writer w;
    w.num(p.arg_idx);
    w.text(p.semantic);
    w.text(p.unknown);
    w.num(p.location_idx);
    w.num(p.location_count);
    w.num((p.unused ? 1u : 0u) | (p.interp_flat ? 2u : 0u) | (p.interp_no_perspective ? 4u : 0u) | (p.interp_centroid ? 8u : 0u) |
          (p.interp_sample ? 16u : 0u));
    w.text(p.arg_name);
    w.text(p.type_name);
    w.text(p.user_name);
    w.num(static_cast<uint32_t>(p.arg_members.size()));
    for (const auto& m : p.arg_members) {
        w.num(m.offset);
        w.num(m.size);
        w.num(m.id);
        w.num(m.count);
        w.text(m.kind);
        w.text(m.name);
    }
    w.num(p.arg_size);
    w.num(p.arg_align);
    w.text(p.access);
    known::put_members(w, p.struct_members);
    return std::move(w.out);
}
inline bool decode_param(const std::string& bytes, air::AirParamMeta& p) {
    p = air::AirParamMeta{};
    known::Reader r{bytes};
    p.arg_idx = r.num();
    p.semantic = r.text();
    p.unknown = r.text();
    p.location_idx = r.num();
    p.location_count = r.num();
    const uint32_t flags = r.num();
    p.unused = flags & 1;
    p.interp_flat = flags & 2;
    p.interp_no_perspective = flags & 4;
    p.interp_centroid = flags & 8;
    p.interp_sample = flags & 16;
    p.arg_name = r.text();
    p.type_name = r.text();
    p.user_name = r.text();
    for (uint32_t n = r.count(); n > 0 && r.good; --n) {
        air::AirParamMeta::ArgBufMember m;
        m.offset = r.num();
        m.size = r.num();
        m.id = r.num();
        m.count = r.num();
        m.kind = r.text();
        m.name = r.text();
        p.arg_members.push_back(std::move(m));
    }
    p.arg_size = r.num();
    p.arg_align = r.num();
    p.access = r.text();
    known::get_members(r, p.struct_members, 0);
    return r.ok();
}

// The key of a source as it is compiled: its defines, in order, and its text.
inline ContentKey source_key(const std::string& source, const MslOptions& opts) {
    known::Writer w;
    w.out.reserve(source.size() + 64);
    w.num(static_cast<uint32_t>(opts.defines.size()));
    for (const auto& [name, value] : opts.defines) {
        w.text(name);
        w.text(value);
    }
    w.out += source;
    return content_key(w.out.data(), w.out.size());
}

}  // namespace machlator::gfx::metal::msl
