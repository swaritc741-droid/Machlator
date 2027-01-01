// fts_open / fts_read / fts_children / fts_set / fts_close (BSD's walk through a folder tree) with macOS's FTSENT
// layout. bionic has the functions too, with another layout and Linux's struct stat inside. Paths are the program's
// own: every file call goes through the runtime's (remap_darwin_path).

#include "darwin_fts.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "darwin_abi.hpp"

namespace machlator::darwin {
extern "C" int darwin_stat(const char* path, DarwinStat* out);
extern "C" int darwin_lstat(const char* path, DarwinStat* out);
extern "C" void* darwin_opendir(const char* name);
extern "C" DarwinDirent* darwin_readdir(void* raw_dir);
extern "C" int darwin_closedir(void* raw_dir);

namespace {

struct Entry {  // FTSENT
    Entry* cycle;
    Entry* parent;
    Entry* link;
    int64_t number;
    void* pointer;
    char* accpath;
    char* path;
    int32_t err;
    int32_t symfd;
    uint16_t pathlen;
    uint16_t namelen;
    uint64_t ino;
    int32_t dev;
    uint16_t nlink;
    int16_t level;
    uint16_t info;
    uint16_t flags;
    uint16_t instr;
    DarwinStat* statp;
    char name[1];
};
static_assert(offsetof(Entry, path) == 48 && offsetof(Entry, ino) == 72 && offsetof(Entry, level) == 86 &&
              offsetof(Entry, info) == 88 && offsetof(Entry, statp) == 96 && offsetof(Entry, name) == 104);

enum Info : uint16_t { kD = 1, kDC = 2, kDefault = 3, kDNR = 4, kDP = 6, kErr = 7, kF = 8, kNS = 10, kSL = 12, kSLNone = 13 };
enum Option : int { kComFollow = 1, kLogical = 2, kPhysical = 0x10, kSeeDot = 0x20, kXDev = 0x40 };
enum Instr : uint16_t { kAgain = 1, kFollow = 2, kNoInstr = 3, kSkip = 4 };

using Compare = int (*)(const Entry**, const Entry**);

// An entry with the memory its pointers lead to.
struct Node {
    std::string path;
    DarwinStat st{};
    std::unique_ptr<char, decltype(&std::free)> mem{nullptr, &std::free};
    Entry* e = nullptr;
};
struct Folder {
    std::vector<std::unique_ptr<Node>> children;
    size_t next = 0;
    Node* self = nullptr;  // whose children these are; null: the paths fts_open was given
};
struct Walk {
    int options = 0;
    Compare compare = nullptr;
    std::vector<Folder> stack;
    Node* current = nullptr;  // what fts_read gave last
    std::vector<std::unique_ptr<Node>> listed;  // fts_children's answer
    Entry root_parent{};
};

void look_at(Walk& w, Node& n, bool follow) {
    Entry& e = *n.e;
    const bool logical = follow || (w.options & kLogical) || (e.level == 0 && (w.options & kComFollow));
    e.err = 0;
    if ((logical ? darwin_stat(n.path.c_str(), &n.st) : darwin_lstat(n.path.c_str(), &n.st)) != 0) {
        const int err = *darwin_errno_ptr();
        if (logical && darwin_lstat(n.path.c_str(), &n.st) == 0) {
            e.info = kSLNone;  // a link that leads nowhere
            return;
        }
        e.info = kNS;
        e.err = err;
        return;
    }
    e.ino = n.st.st_ino;
    e.dev = n.st.st_dev;
    e.nlink = n.st.st_nlink;
    const unsigned type = n.st.st_mode & 0170000u;
    e.info = type == 0040000u ? kD : type == 0100000u ? kF : type == 0120000u ? kSL : kDefault;
    if (e.info != kD) return;
    for (Entry* p = e.parent; p && p->level >= 0; p = p->parent) {
        if (p->ino == e.ino && p->dev == e.dev) {
            e.info = kDC;  // a link back to a folder on the way here
            e.cycle = p;
            return;
        }
    }
}

std::unique_ptr<Node> make_node(Walk& w, const std::string& path, const std::string& name, Entry* parent) {
    auto n = std::make_unique<Node>();
    n->path = path;
    n->mem.reset(static_cast<char*>(std::calloc(1, sizeof(Entry) + name.size() + 8)));
    if (!n->mem) return nullptr;
    n->e = reinterpret_cast<Entry*>(n->mem.get());
    Entry& e = *n->e;
    e.parent = parent;
    e.path = e.accpath = n->path.data();
    e.pathlen = static_cast<uint16_t>(std::min<size_t>(path.size(), 0xFFFF));
    e.namelen = static_cast<uint16_t>(std::min<size_t>(name.size(), 0xFFFF));
    e.level = static_cast<int16_t>(parent->level + 1);
    e.instr = kNoInstr;
    e.symfd = -1;
    e.statp = &n->st;
    std::memcpy(e.name, name.c_str(), name.size() + 1);
    look_at(w, *n, false);
    return n;
}

void order(Walk& w, std::vector<std::unique_ptr<Node>>& nodes) {
    if (w.compare) {
        std::stable_sort(nodes.begin(), nodes.end(), [&w](const auto& a, const auto& b) {
            const Entry *x = a->e, *y = b->e;
            return w.compare(&x, &y) < 0;
        });
    }
    for (size_t i = 0; i < nodes.size(); ++i) nodes[i]->e->link = i + 1 < nodes.size() ? nodes[i + 1]->e : nullptr;
}

bool list_folder(Walk& w, Node& of, std::vector<std::unique_ptr<Node>>& out) {
    void* dir = darwin_opendir(of.path.c_str());
    if (!dir) return false;
    while (DarwinDirent* d = darwin_readdir(dir)) {
        const std::string name = d->d_name;
        if ((name == "." || name == "..") && !(w.options & kSeeDot)) continue;
        std::string path = of.path;
        if (path.empty() || path.back() != '/') path += '/';
        auto n = make_node(w, path + name, name, of.e);
        if (!n) continue;
        if (name == "." || name == "..") n->e->info = 5;  // FTS_DOT
        out.push_back(std::move(n));
    }
    const int read_err = errno;
    darwin_closedir(dir);
    if (read_err) {
        // A cut listing is no listing. closedir may write its own errno; fts_read reports the read's.
        out.clear();
        errno = read_err;
        sync_darwin_errno_from_host();
        return false;
    }
    order(w, out);
    return true;
}

}  // namespace

extern "C" void* darwin_fts_open(char* const* argv, int options, void* compare) {
    if (!argv || !*argv || !(options & (kLogical | kPhysical))) {
        *darwin_errno_ptr() = 22;  // EINVAL
        return nullptr;
    }
    auto* w = new Walk();
    w->options = options;
    w->compare = reinterpret_cast<Compare>(compare);
    w->root_parent.level = -1;
    Folder top;
    for (; *argv; ++argv) {
        const std::string path = *argv;
        std::string name = path;
        while (name.size() > 1 && name.back() == '/') name.pop_back();
        if (const size_t cut = name.rfind('/'); cut != std::string::npos && name.size() > 1) name.erase(0, cut + 1);
        if (auto n = make_node(*w, path, name, &w->root_parent)) top.children.push_back(std::move(n));
    }
    order(*w, top.children);
    w->stack.push_back(std::move(top));
    return w;
}

extern "C" void* darwin_fts_read(void* walk) {
    auto* w = static_cast<Walk*>(walk);
    if (!w) return nullptr;
    // What fts_children gave goes on as the folder's contents, with what the program noted in it (fts_set, fts_number).
    auto listed = std::move(w->listed);
    w->listed.clear();
    if (Node* n = w->current) {
        Entry& e = *n->e;
        const uint16_t instr = e.instr;
        e.instr = kNoInstr;
        if (instr == kAgain) {
            look_at(*w, *n, false);
            return &e;
        }
        if (instr == kFollow && (e.info == kSL || e.info == kSLNone)) {
            look_at(*w, *n, true);
            return &e;
        }
        if (e.info == kD) {
            const bool other_disk = (w->options & kXDev) && e.level > 0 && e.dev != w->stack.front().children.front()->e->dev;
            Folder in;
            in.self = n;
            if (instr != kSkip && !other_disk && !listed.empty()) {
                in.children = std::move(listed);
            } else if (instr != kSkip && !other_disk && !list_folder(*w, *n, in.children)) {
                e.info = kDNR;  // cannot be read: comes once more, with the reason
                e.err = *darwin_errno_ptr();
                return &e;
            }
            w->stack.push_back(std::move(in));
        }
    }
    while (!w->stack.empty()) {
        Folder& f = w->stack.back();
        if (f.next < f.children.size()) {
            w->current = f.children[f.next++].get();
            if (w->current->e->instr == kSkip) continue;  // set through fts_children
            return w->current->e;
        }
        Node* self = f.self;
        w->stack.pop_back();
        if (!self) break;
        w->current = self;
        self->e->info = kDP;  // the folder a second time, after what is in it
        return self->e;
    }
    w->stack.clear();
    w->current = nullptr;
    *darwin_errno_ptr() = 0;
    return nullptr;
}

extern "C" void* darwin_fts_children(void* walk, int /*names_only*/) {
    auto* w = static_cast<Walk*>(walk);
    if (!w) return nullptr;
    *darwin_errno_ptr() = 0;
    if (!w->current) {  // before the first fts_read: the paths fts_open was given
        return w->stack.empty() || w->stack.front().children.empty() ? nullptr : w->stack.front().children.front()->e;
    }
    w->listed.clear();
    if (w->current->e->info != kD || !list_folder(*w, *w->current, w->listed) || w->listed.empty()) return nullptr;
    return w->listed.front()->e;
}

extern "C" int darwin_fts_set(void* walk, void* entry, int instr) {
    if (!walk || !entry || instr < 0 || instr > kSkip) {
        *darwin_errno_ptr() = 22;
        return 1;
    }
    static_cast<Entry*>(entry)->instr = static_cast<uint16_t>(instr == 0 ? kNoInstr : instr);
    return 0;
}

extern "C" int darwin_fts_close(void* walk) {
    delete static_cast<Walk*>(walk);
    return 0;
}

}  // namespace machlator::darwin
