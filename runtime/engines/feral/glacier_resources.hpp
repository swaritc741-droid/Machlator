// Resources of IO Interactive's Glacier engine (Deus Ex: Mankind Divided) as they lie in the game's memory, read to say which
// of them did not load. A scene is one resource that refers to others, those to more. When one fails, all that need it are
// marked as failed too, up to the scene, and the game ends itself with a zhalt_exception that names nothing.
//
// A resource: its number (+0x08), its state (+0x10), four letters of its type (+0x14; none before it was found in a library),
// its references (+0x28: where, +0x30: how many), each 0x14 bytes that begin with the other resource's address.

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace machlator::engines::feral {

struct GlacierResource {
    enum State : uint8_t { kNone = 0, kFailed = 3, kValid = 4 };
    uint64_t number = 0, refs_at = 0;
    uint32_t refs = 0;
    uint8_t state = 0;
    std::string type;
    std::string kind() const { return type.empty() ? "(in no library)" : type; }
    std::string name() const {
        char t[32];
        std::snprintf(t, sizeof(t), " %016llx", static_cast<unsigned long long>(number));
        return kind() + t;
    }
};

// read(to, from, n): false when the memory is not there.
template <typename Read>
bool read_glacier_resource(Read&& read, uint64_t at, GlacierResource& r) {
    uint8_t b[0x34];
    if (at < 0x10000 || (at & 7) != 0 || !read(b, at, sizeof(b))) return false;
    std::memcpy(&r.number, b + 0x08, 8);
    r.state = b[0x10];
    r.type.clear();
    uint32_t letters = 0;
    std::memcpy(&letters, b + 0x14, 4);
    for (int i = 3; letters && i >= 0; --i) {  // kept as a number: the last letter comes first
        const uint8_t c = b[0x14 + i];
        if ((c < 'A' || c > 'Z') && (c < '0' || c > '9') && c != ' ' && c != '_') return false;
        r.type += static_cast<char>(c);
    }
    std::memcpy(&r.refs_at, b + 0x28, 8);
    std::memcpy(&r.refs, b + 0x30, 4);
    return r.state <= 6 && r.refs < 1u << 20;
}

// The lines for the log: of the failed resources among `roots` and below them those that need no other failed one, so the
// failure began with them.
template <typename Read>
std::vector<std::string> failed_glacier_resources(Read&& read, const std::vector<uint64_t>& roots, size_t most = 40) {
    std::deque<uint64_t> next(roots.begin(), roots.end());
    std::unordered_set<uint64_t> seen(roots.begin(), roots.end());
    std::unordered_map<uint64_t, uint64_t> needed_by;
    std::map<std::string, size_t> failed, first;
    struct Line {
        uint64_t at;
        std::string name, more;
    };
    std::vector<Line> lines;
    size_t looked = 0;
    GlacierResource r;
    while (!next.empty() && looked < 400000) {
        const uint64_t at = next.front();
        next.pop_front();
        if (!read_glacier_resource(read, at, r)) continue;
        ++looked;
        if (r.state != GlacierResource::kFailed) continue;  // what a loaded one needs is loaded
        ++failed[r.kind()];
        std::vector<uint8_t> refs(size_t{r.refs} * 0x14);
        size_t below = 0;
        std::string waits;
        if (!refs.empty() && read(refs.data(), r.refs_at, refs.size())) {
            for (uint32_t i = 0; i < r.refs; ++i) {
                uint64_t to = 0;
                uint32_t flags = 0;
                std::memcpy(&to, refs.data() + i * 0x14, 8);
                std::memcpy(&flags, refs.data() + i * 0x14 + 0x10, 4);
                GlacierResource o;
                if (!to || !read_glacier_resource(read, to, o)) {
                    char t[64];
                    std::snprintf(t, sizeof(t), " [%u: nothing, flags %08x]", i, flags);
                    if (waits.size() < 200) waits += t;
                    continue;
                }
                if (o.state == GlacierResource::kFailed) {
                    ++below;
                    needed_by.try_emplace(to, at);
                    if (seen.insert(to).second) next.push_back(to);
                } else if (o.state != GlacierResource::kValid && waits.size() < 200) {
                    waits += " [" + std::to_string(i) + ": " + o.name() + " in state " + std::to_string(o.state) + "]";
                }
            }
        }
        if (below) continue;
        ++first[r.kind()];
        if (lines.size() < most) {
            lines.push_back({at, r.name(), ", " + std::to_string(r.refs) + " references" + (waits.empty() ? "" : "; not loaded:" + waits)});
        }
    }
    const auto list = [](const std::map<std::string, size_t>& m) {
        std::string t;
        for (const auto& [type, n] : m) t += (t.empty() ? "" : ", ") + type + " " + std::to_string(n);
        return t.empty() ? std::string("none") : t;
    };
    std::vector<std::string> out{"of " + std::to_string(looked) + " looked at failed: " + list(failed) + "; the first to fail: " + list(first)};
    for (const Line& l : lines) {
        const auto from = needed_by.find(l.at);
        const bool has = from != needed_by.end() && read_glacier_resource(read, from->second, r);
        out.push_back(l.name + (has ? ", needed by " + r.name() : std::string()) + l.more);
    }
    return out;
}

// All resources the game knows. The table: +0x04 its size, a power of two, +0x10 where: a byte per place (bit 0: taken), then
// per place the number and an object {size, count, where} with the same of the resources that have it.
template <typename Read>
std::vector<uint64_t> all_glacier_resources(Read&& read, uint64_t table) {
    struct {
        int32_t begin, size, count, pad;
        uint64_t where;
    } t{};
    std::vector<uint64_t> out;
    if (!read(&t, table, sizeof(t)) || t.size <= 0 || t.size > 1 << 22 || (t.size & (t.size - 1)) != 0) return out;
    std::vector<uint8_t> taken(static_cast<size_t>(t.size));
    if (!read(taken.data(), t.where, taken.size())) return out;
    constexpr size_t kPart = 4096;
    std::vector<uint64_t> places(kPart * 2);
    for (size_t from = 0; from < taken.size(); from += kPart) {
        const size_t n = std::min(kPart, taken.size() - from);
        if (!read(places.data(), t.where + taken.size() + from * 16, n * 16)) continue;
        for (size_t i = 0; i < n; ++i) {
            struct {
                int32_t size, count;
                uint64_t where;
            } v{};
            if ((taken[from + i] & 1) == 0 || !read(&v, places[i * 2 + 1], sizeof(v)) || v.size <= 0 || v.size > 256) continue;
            std::vector<uint8_t> b(static_cast<size_t>(v.size) * 9);
            if (!read(b.data(), v.where, b.size())) continue;
            for (int32_t k = 0; k < v.size; ++k) {
                uint64_t at = 0;
                std::memcpy(&at, b.data() + v.size + k * 8, 8);
                if (b[static_cast<size_t>(k)] & 1) out.push_back(at);
            }
        }
    }
    return out;
}

// What is known about the scene whose command object is at `command`. The addresses are those of the Steam build of Deus Ex.
template <typename Read>
std::vector<std::string> scene_that_failed(Read&& read, uint64_t command) {
    static constexpr struct {
        const char* name;
        uint64_t functions;
    } kCommands[] = {{"ZPreloadResourceSceneCommand", 0x1052e5138}, {"ZPreloadSceneFromLibraryCommand", 0x1052e51f8}};
    constexpr uint64_t kTable = 0x10701f718, kLibraries = 0x10701fe48;
    uint64_t c[12] = {};  // +0x00 its functions, +0x08 what it was asked for, +0x58 the scene's resource, or its library's
    if (!read(c, command, sizeof(c))) return {"there is no object of a scene"};
    const char* name = nullptr;
    uint64_t slide = 0;
    for (const auto& k : kCommands) {
        if (c[0] >= k.functions && ((c[0] - k.functions) & 0xfff) == 0) name = k.name, slide = c[0] - k.functions;
    }
    GlacierResource r;
    const bool known = read_glacier_resource(read, c[11], r);
    std::vector<std::string> out{std::string(name ? name : "an object of another kind") + ", its resource " +
                                 (known ? r.name() + " in state " + std::to_string(r.state) + ", " + std::to_string(r.refs) + " references"
                                        : "cannot be read")};
    // The texts and numbers it was asked with: the scene's path is among them.
    uint64_t asked = 0, w[12] = {};
    std::string texts;
    if (c[1] >= 0x10000 && read(&asked, c[1] + 0x10, 8) && asked >= 0x10000 && read(w, asked, sizeof(w))) {
        for (const uint64_t v : w) {
            char t[161] = {};
            size_t n = 0;
            if (v >= 0x10000 && (read(t, v, 160) || read(t, v, 16))) {
                while (t[n] >= 0x20 && t[n] < 0x7f) ++n;
            }
            char number[24];
            std::snprintf(number, sizeof(number), " %llx", static_cast<unsigned long long>(v));
            texts += n >= 4 && t[n] == 0 ? " '" + std::string(t, n) + "'" : number;
        }
    }
    out.push_back("asked for:" + (texts.empty() ? " cannot be read" : texts));
    std::vector<uint64_t> all;
    if (name) {
        struct {
            uint64_t where;
            uint32_t count;
            int32_t room;  // below zero: the list lies in the place of its address
        } l{};
        if (read(&l, slide + kLibraries, sizeof(l)) && l.count < 4096) {
            std::string libraries;
            for (uint32_t i = 0; i < std::min(l.count, 32u); ++i) {
                uint64_t library = 0, resource = 0;
                const uint64_t place = (l.room < 0 ? slide + kLibraries : l.where) + i * 8;
                const bool has = read(&library, place, 8) && library >= 0x10000 && read(&resource, library + 0xe8, 8) &&
                                 read_glacier_resource(read, resource, r);
                libraries += (i ? ", " : "") + (has ? r.name() : std::string("?"));
            }
            out.push_back(std::to_string(l.count) + " libraries: " + libraries);
        }
        all = all_glacier_resources(read, slide + kTable);
    }
    if (all.empty()) all.push_back(c[11]);
    for (std::string& line : failed_glacier_resources(read, all)) out.push_back(std::move(line));
    return out;
}

}  // namespace machlator::engines::feral
