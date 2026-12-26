// Part of metal_runtime_shared_memory.inl (included there, inside namespace sharedmem).
//
// Keeps the number of the regions' mappings down (why and how: metal_runtime_one_piece.hpp). A thread of its own looks at
// them now and then while the program changes protections, and puts the pieces with the most needless cuts together again.
//
// What is slow (reading the process's list of mappings, touching a piece's pages) happens without the lock; the program's
// changes of protection meanwhile are noted and applied to what was read. Under the lock are only the moves of one piece.

constexpr size_t kJoinFrom = 8000;           // mappings of the regions that are worth the work
constexpr uintptr_t kJoinPiece = 32u << 20;  // what is put together at a time
constexpr uint32_t kJoinLook = 1024;         // changes of protection before a look
constexpr size_t kMaxChanges = 16384;

struct ProtectChange {
    uintptr_t lo, hi;
    int prot;
};
// g_mtx held for these. A fixed array: protect() also runs in the program's fault handler.
ProtectChange g_changes[kMaxChanges];
size_t g_change_count = 0;
bool g_note_changes = false;
bool g_joins_watched = false;  // the thread is there
uint32_t g_protects = 0;       // since its last look

sem_t g_join_wanted;

void note_protection(uintptr_t lo, uintptr_t hi, int prot) {
    if (!g_joins_watched) return;
    if (g_note_changes) {
        if (g_change_count < kMaxChanges) g_changes[g_change_count] = {lo, hi, prot};
        ++g_change_count;
    }
    if (++g_protects == kJoinLook) ::sem_post(&g_join_wanted);
}

struct JoinPiece {
    Table::Ptr region;
    uintptr_t start;  // of the region
    size_t mappings = 0;
    size_t needed = 0;
    PageProtections pages;
    JoinPiece(Table::Ptr r, uintptr_t region_start, uintptr_t lo, uintptr_t hi)
        : region(std::move(r)), start(region_start), pages(lo, hi, page_size()) {}
};

// The regions at their own addresses, cut into pieces, in the order of their addresses. Each region is kept from being
// freed until let_go. g_mtx held.
std::vector<JoinPiece> pieces_to_join() {
    std::vector<JoinPiece> out;
    for (const Table::Entry& e : g_table.touching(0, UINTPTR_MAX)) {
        if (e.view || !e.region->mapped) continue;
        for (uintptr_t lo = e.start; lo < e.end; lo += std::min<uintptr_t>(kJoinPiece, e.end - lo)) {
            ++e.region->buffers;
            out.emplace_back(e.region, e.start, lo, std::min<uintptr_t>(lo + kJoinPiece, e.end));
        }
    }
    return out;
}
void let_go(const std::vector<JoinPiece>& pieces) {  // g_mtx held
    for (const JoinPiece& p : pieces) {
        --p.region->buffers;
        free_if_unused(p.region);
    }
}

// Fills in the pieces' protections; gives the number of mappings they lie in.
size_t read_protections(std::vector<JoinPiece>& pieces) {
    std::unique_ptr<FILE, int (*)(FILE*)> f(std::fopen("/proc/self/maps", "re"), &std::fclose);
    if (!f || pieces.empty()) return 0;
    char line[512];
    bool line_start = true;
    size_t first = 0, total = 0;
    while (std::fgets(line, sizeof(line), f.get())) {
        const bool begins = line_start;
        line_start = std::strchr(line, '\n') != nullptr;
        uintptr_t lo = 0, hi = 0;
        int prot = 0;
        if (!begins || !range_of_line(line, lo, hi, prot)) continue;
        while (first < pieces.size() && pieces[first].pages.hi() <= lo) ++first;
        if (first == pieces.size()) break;
        if (pieces[first].pages.lo() >= hi) continue;
        ++total;
        for (size_t i = first; i < pieces.size() && pieces[i].pages.lo() < hi; ++i) {
            ++pieces[i].mappings;
            pieces[i].pages.set(lo, hi, prot);
        }
    }
    return total;
}

// Puts one piece together. false: not possible any more, for this one (errno 0) or at all.
bool join_piece(JoinPiece& p) {
    const size_t page = page_size(), len = p.pages.hi() - p.pages.lo(), from = p.pages.lo() - p.start;
    MemoryObject o;
    {
        std::lock_guard lock(g_mtx);
        const bool known = p.region->mapped && object_of(*p.region, p.start, o);
        errno = 0;
        if (!known) return false;
    }
    OnePiece whole(o, from, len, page);  // the region is kept (pieces_to_join), so is the object
    if (!whole.ready()) return false;
    std::lock_guard lock(g_mtx);
    errno = 0;
    const std::vector<Table::Entry> now = g_table.touching(p.pages.lo(), p.pages.hi());
    if (now.size() != 1 || now[0].region != p.region || now[0].view || now[0].start != p.start || !p.region->mapped) return false;
    if (g_change_count > kMaxChanges) return false;
    for (size_t i = 0; i < g_change_count; ++i) p.pages.set(g_changes[i].lo, g_changes[i].hi, g_changes[i].prot);
    const std::vector<PageProtections::Part> parts = p.pages.parts();
    if (parts.empty()) return false;
    p.needed = parts.size();
    return whole.move_to(parts);
}

// One look. `from`: how many mappings are worth the work; gives the number for the next look, 0 = never again.
size_t join_look(size_t from) {
    std::vector<JoinPiece> pieces;
    {
        std::lock_guard lock(g_mtx);
        const char* why = nullptr;
        if (!second_views_work(why)) return 0;
        pieces = pieces_to_join();
        g_change_count = 0;
        g_note_changes = true;
    }
    const uint64_t began = clock_ns();
    const size_t before = read_protections(pieces);
    size_t joined = 0, less = 0;
    int refused = 0;
    if (before >= from) {
        std::vector<JoinPiece*> order;
        for (JoinPiece& p : pieces) {
            p.needed = p.pages.parts().size();
            if (p.needed != 0 && p.mappings >= 32 && p.mappings >= 2 * p.needed) order.push_back(&p);
        }
        std::sort(order.begin(), order.end(), [](const JoinPiece* a, const JoinPiece* b) {
            return a->mappings - a->needed > b->mappings - b->needed;
        });
        for (JoinPiece* p : order) {
            if (join_piece(*p)) {
                ++joined;
                less += p->mappings - std::min(p->mappings, p->needed);
            } else if (errno != 0) {
                refused = errno;
                break;
            }
            const timespec nap{0, 2000000};
            ::nanosleep(&nap, nullptr);
        }
    }
    {
        std::lock_guard lock(g_mtx);
        g_note_changes = false;
        let_go(pieces);
    }
    if (before < from) return from;
    const size_t after = before - std::min(before, less);
    MLR_LOGI(kTag, "Shared memory: %zu mappings of the GPU memory the program sees are about %zu now (%zu piece(s) of %zu put "
             "together again in %llu ms)", before, after, joined, pieces.size(),
             static_cast<unsigned long long>((clock_ns() - began) / 1000000));
    if (refused != 0) {
        MLR_LOGW(kTag, "Shared memory: a piece could not be put together (errno %d): the mappings stay as they are", refused);
        return 0;
    }
    // What is left are the protections the program has at the moment: looking again at the same number gives nothing.
    return std::max(kJoinFrom, after * 2);
}

void join_main() {
    ::pthread_setname_np(::pthread_self(), "mlr-one-piece");
    size_t from = kJoinFrom;
    for (;;) {
        while (::sem_wait(&g_join_wanted) != 0) {}
        from = join_look(from);
        if (from == 0) break;
        ::sleep(10);
        std::lock_guard lock(g_mtx);
        g_protects = 0;
    }
    std::lock_guard lock(g_mtx);
    g_joins_watched = false;
}

void watch_joins() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        if (kgsl_fd() < 0) return;  // others: the number was never seen to grow, and no second mapping
        ::sem_init(&g_join_wanted, 0, 0);
        {
            std::lock_guard lock(g_mtx);
            g_joins_watched = true;
        }
        std::thread(join_main).detach();
    });
}
