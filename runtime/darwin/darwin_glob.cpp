// glob(3) and globfree(3) as macOS has them: its structure, its flags' numbers and its error numbers. The host's glob does
// the search. Gear Up (Traktor) looks for its libraries this way before anything else and read the list of a call that had
// never happened.

#include <glob.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../core/logger.hpp"
#include "darwin_abi.hpp"

namespace machlator::darwin {

namespace {

constexpr const char* kTag = "MLR_FS";

struct DarwinGlob {
    size_t count;    // gl_pathc: the paths so far
    int matched;     // gl_matchc: those the last pattern gave
    size_t offset;   // gl_offs: empty places in front (kDoOffs)
    int flags;       // gl_flags
    char** paths;    // gl_pathv
    void* error_fn;  // gl_errfunc
    void* dir_fns[5];
};
static_assert(sizeof(DarwinGlob) == 88);

enum : int {
    kAppend = 0x1, kDoOffs = 0x2, kErr = 0x4, kMark = 0x8, kNoCheck = 0x10, kNoSort = 0x20, kAltDirFunc = 0x40,
    kBrace = 0x80, kMagChar = 0x100, kNoMagic = 0x200, kQuote = 0x400, kTilde = 0x800, kNoEscape = 0x2000,
};
constexpr int kNoSpace = -1, kAborted = -2, kNoMatch = -3;

int host_flags(int flags) {
    int f = 0;
    if (flags & kErr) f |= GLOB_ERR;
    if (flags & kMark) f |= GLOB_MARK;
    if (flags & kNoSort) f |= GLOB_NOSORT;
    if (flags & kNoEscape) f |= GLOB_NOESCAPE;
#ifdef GLOB_BRACE
    if (flags & kBrace) f |= GLOB_BRACE;
#endif
    return f;
}

bool has_magic(const char* pattern, int flags) {
    for (const char* c = pattern; *c; ++c) {
        if (*c == '*' || *c == '?' || *c == '[') return true;
        if (*c == '\\' && !(flags & kNoEscape) && c[1]) ++c;
    }
    return false;
}

// The part of a pattern that names a folder without any special character: up to and with its last '/'.
size_t plain_folder(const std::string& pattern) {
    const size_t special = pattern.find_first_of("*?[\\{");
    const size_t slash = pattern.rfind('/', special == std::string::npos ? std::string::npos : special);
    return slash == std::string::npos ? 0 : slash + 1;
}

std::string escaped(const std::string& path, int flags) {
    if (flags & kNoEscape) return path;
    std::string out;
    for (const char c : path) {
        if (c == '*' || c == '?' || c == '[' || c == '\\' || ((flags & kBrace) && (c == '{' || c == '}'))) out += '\\';
        out += c;
    }
    return out;
}

bool add(DarwinGlob* g, const std::vector<std::string>& found) {
    const size_t front = (g->flags & kDoOffs) ? g->offset : 0;
    auto** list = static_cast<char**>(std::realloc(g->paths, (front + g->count + found.size() + 1) * sizeof(char*)));
    if (!list) return false;
    if (!g->paths) std::memset(list, 0, front * sizeof(char*));
    g->paths = list;
    for (const std::string& path : found) {
        char* copy = ::strdup(path.c_str());
        if (!copy) return false;
        list[front + g->count++] = copy;
        list[front + g->count] = nullptr;
    }
    list[front + g->count] = nullptr;
    return true;
}

}  // namespace

extern "C" int darwin_glob(const char* pattern, int flags, int (*on_error)(const char*, int), void* out) {
    auto* g = static_cast<DarwinGlob*>(out);
    if (!pattern || !g) return kNoSpace;
    if (!(flags & kAppend)) {
        g->count = 0;
        g->paths = nullptr;
        if (!(flags & kDoOffs)) g->offset = 0;
    }
    g->flags = flags & ~kMagChar;
    g->error_fn = reinterpret_cast<void*>(on_error);
    g->matched = 0;
    if ((flags & kAltDirFunc) || on_error) {
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true)) MLR_LOGW(kTag, "glob: the program's own functions for folders or errors are not called");
    }
    if (has_magic(pattern, flags)) g->flags |= kMagChar;

    std::string asked = pattern;
    if ((flags & kTilde) && asked[0] == '~' && (asked.size() == 1 || asked[1] == '/')) {
        if (const char* home = std::getenv("HOME")) asked = home + asked.substr(1);
    }
    // The folder goes the way of every path of the program's; what is found is told with the folder as the program wrote it.
    const size_t cut = plain_folder(asked);
    const std::string folder = asked.substr(0, cut);
    std::string host_folder = remap_darwin_path(folder.empty() ? "." : folder.c_str());
    if (host_folder.empty() || host_folder.back() != '/') host_folder += '/';

    glob_t host{};
    const int r = ::glob((escaped(host_folder, flags) + asked.substr(cut)).c_str(), host_flags(flags), nullptr, &host);
    std::vector<std::string> found;
    if (r == 0) {
        for (size_t i = 0; i < host.gl_pathc; ++i) {
            const std::string path = host.gl_pathv[i];
            found.push_back(path.compare(0, host_folder.size(), host_folder) == 0 ? folder + path.substr(host_folder.size()) : path);
        }
    }
    const int host_errno = errno;
    ::globfree(&host);
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI(kTag, "glob('%s', 0x%x): %zu found%s", pattern, static_cast<unsigned>(flags), found.size(),
                 r == 0 || r == GLOB_NOMATCH ? "" : ", the search failed");
    }
    if (r != 0 && r != GLOB_NOMATCH) {
        errno = host_errno;
        sync_darwin_errno_from_host();
        return r == GLOB_NOSPACE ? kNoSpace : kAborted;
    }
    g->matched = static_cast<int>(found.size());
    if (found.empty()) {
        const bool itself = (flags & kNoCheck) || ((flags & kNoMagic) && !(g->flags & kMagChar));
        if (!itself) {
            // As the BSDs do: a call without a match leaves a list that is empty, not one that is missing
            return add(g, {}) ? kNoMatch : kNoSpace;
        }
        found.emplace_back(pattern);
    }
    return add(g, found) ? 0 : kNoSpace;
}

extern "C" void darwin_globfree(void* out) {
    auto* g = static_cast<DarwinGlob*>(out);
    if (!g || !g->paths) return;
    const size_t front = (g->flags & kDoOffs) ? g->offset : 0;
    for (size_t i = 0; i < g->count; ++i) std::free(g->paths[front + i]);
    std::free(g->paths);
    g->paths = nullptr;
    g->count = 0;
}

}  // namespace machlator::darwin
