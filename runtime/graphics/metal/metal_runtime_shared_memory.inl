// Part of metal_runtime.cpp (included there, inside its namespaces).
//
// The program's own memory as GPU memory (gfx::metal::share_game_memory, off unless an engine module asks for it).
// -newBufferWithBytesNoCopy: on a Mac gives the GPU the program's pages themselves: what the CPU writes later through
// its own pointer the GPU sees, and the other way round. The runtime's ordinary answer is a copy, which is enough for a
// program that uploads through such a buffer once. A program that keeps its GPU memory in its own address space (a
// console game's memory pools) needs the real thing.
//
// How: Vulkan memory (host-cached, coherent) is allocated for the range, the pages' contents move into it, and it is
// mapped at the very address the program uses (VK_EXT_map_memory_placed). The program keeps its pointers; the buffer is
// bound to that memory. While the contents move the range is read-only, and a thread that writes there waits in the
// fault hook until the new pages are in place.
//
// A region stays GPU memory after its buffers die (the next buffer over the same pages is bound at once) until the
// program unmaps or replaces the pages: before that its contents go back into ordinary memory (before_unmap).

namespace sharedmem {

struct Region {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    uint32_t mem_type = 0;
    uint32_t buffers = 0;  // VkBuffers bound to it
    bool mapped = false;   // at its address in the program's memory
};
using Table = SharedRegionTable<Region>;

std::atomic<bool> g_on{false};
std::mutex g_mtx;  // everything below; taken by the threads that make / free buffers and that unmap memory
Table g_table;
std::unordered_map<uint64_t, Table::Ptr> g_by_buffer;  // VkBuffer handle -> what it is bound to
uint64_t g_shared_bytes = 0;

// The range that is on the move, for the fault hook (signal context: atomics only), and the one before it: an access
// refused during the move may reach the hook after its end.
std::atomic<uintptr_t> g_moving_lo{0}, g_moving_hi{0}, g_moved_lo{0}, g_moved_hi{0};
std::atomic<uint64_t> g_moved_ns{0};
std::atomic<pid_t> g_mover{0};

uint64_t clock_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

bool on_fault(void* addr) {
    const auto a = reinterpret_cast<uintptr_t>(addr);
    const auto moving = [a] {
        const uintptr_t hi = g_moving_hi.load(std::memory_order_acquire);
        return a < hi && a >= g_moving_lo.load(std::memory_order_acquire);
    };
    if (g_mover.load(std::memory_order_acquire) == gettid()) return false;
    if (moving()) {
        const timespec nap{0, 100000};
        while (moving()) nanosleep(&nap, nullptr);
        return true;  // the access runs again, on the new pages
    }
    // A page the program itself keeps read-only is refused again and again: after this time it is the program's turn.
    return a < g_moved_hi.load(std::memory_order_acquire) && a >= g_moved_lo.load(std::memory_order_acquire) &&
           clock_ns() - g_moved_ns.load(std::memory_order_acquire) < 20000000ull;
}

// [lo, hi) is read-only for every thread while its contents move. g_mtx held.
struct Moving {
    uintptr_t lo, hi;
    Moving(uintptr_t from, uintptr_t to) : lo(from), hi(to) {
        g_mover.store(gettid(), std::memory_order_release);
        g_moving_lo.store(lo, std::memory_order_release);
        g_moving_hi.store(hi, std::memory_order_release);
        ::mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_READ);
    }
    ~Moving() {
        g_moved_hi.store(0, std::memory_order_release);
        g_moved_lo.store(lo, std::memory_order_release);
        g_moved_ns.store(clock_ns(), std::memory_order_release);
        g_moved_hi.store(hi, std::memory_order_release);
        g_moving_hi.store(0, std::memory_order_release);
        g_mover.store(0, std::memory_order_release);
    }
    Moving(const Moving&) = delete;
    Moving& operator=(const Moving&) = delete;
};

// core::g_memory_protect_hook: the program's own mprotect. It waits for a move to end, and no move starts between a
// look at what is protected and the new pages getting the same protection. Also called from the program's fault handler:
// no code that holds g_mtx makes an access the program could be asked about.
int protect(void* addr, size_t len, int prot) {
    std::lock_guard lock(g_mtx);
    return ::mprotect(addr, len, prot);
}

bool movable(uintptr_t lo, uintptr_t hi, std::vector<MemoryPart>& read_only) {
    std::unique_ptr<FILE, int (*)(FILE*)> f(std::fopen("/proc/self/maps", "re"), &std::fclose);
    if (!f) return false;
    char line[512];
    bool line_start = true;
    const auto next = [&](MapsLine& out) {
        while (std::fgets(line, sizeof(line), f.get())) {
            const bool first = line_start;
            line_start = std::strchr(line, '\n') != nullptr;  // the rest of a long path comes as lines of its own
            unsigned long long a = 0, b = 0;
            char prot[5] = {};
            if (!first || std::sscanf(line, "%llx-%llx %4s", &a, &b, prot) != 3) continue;
            out = {static_cast<uintptr_t>(a), static_cast<uintptr_t>(b), prot[0] == 'r', prot[1] == 'w', prot[2] == 'x',
                   prot[3] == 's'};
            return true;
        }
        return false;
    };
    const auto ours = [](uintptr_t a, uintptr_t b) {
        uintptr_t at = a;
        for (const Table::Entry& e : g_table.touching(a, b)) {
            if (e.start > at) return false;
            at = e.end;
        }
        return at >= b;
    };
    return movable_memory(lo, hi, next, ours, read_only);
}
void protect_again(const std::vector<MemoryPart>& read_only) {
    for (const MemoryPart& p : read_only) ::mprotect(reinterpret_cast<void*>(p.lo), p.hi - p.lo, PROT_READ);
}

void free_if_unused(const Table::Ptr& r) {
    if (r->mapped || r->buffers != 0 || r->mem == VK_NULL_HANDLE) return;
    g_vk->free_block(r->mem, r->size, false);
    r->mem = VK_NULL_HANDLE;
    g_shared_bytes -= r->size;
}

// New anonymous pages with `from`'s contents over [lo, hi).
bool put_ordinary_pages(uintptr_t lo, uintptr_t hi, const void* from) {
    const size_t n = hi - lo;
    void* tmp = ::mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tmp == MAP_FAILED) return false;
    std::memcpy(tmp, from, n);
    if (::mremap(tmp, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, reinterpret_cast<void*>(lo)) != MAP_FAILED) return true;
    ::munmap(tmp, n);
    return false;
}

// Makes [lo, hi) GPU memory. `inside`: regions wholly in it, whose place it takes. g_mtx held.
Table::Ptr make_region(uintptr_t lo, uintptr_t hi, uint32_t mem_type, const std::vector<Table::Entry>& inside,
                       const char*& why) {
    const VkDeviceSize size = hi - lo;
    std::vector<MemoryPart> read_only;
    if (!movable(lo, hi, read_only)) {
        why = "not all of it is the program's own ordinary memory";
        return nullptr;
    }
    auto r = std::make_shared<Region>();
    r->size = size;
    r->mem_type = mem_type;
    if (!g_vk->allocate_block(size, mem_type, r->mem)) {
        why = "no GPU memory for it";
        return nullptr;
    }
    void* to = nullptr;
    if (vkMapMemory(g_vk->device(), r->mem, 0, VK_WHOLE_SIZE, 0, &to) != VK_SUCCESS || !to) {
        g_vk->free_block(r->mem, size, false);
        why = "the GPU memory cannot be mapped";
        return nullptr;
    }
    const Moving moving(lo, hi);
    const PageMarks marks(reinterpret_cast<const void*>(lo), static_cast<size_t>(size), static_cast<size_t>(getpagesize()));
    std::memcpy(to, reinterpret_cast<const void*>(lo), static_cast<size_t>(size));
    vkUnmapMemory(g_vk->device(), r->mem);
    for (const Table::Entry& e : inside) {  // their addresses become a bare reservation, then the new pages
        g_vk->unmap_block_at(e.region->mem, e.region->size);
        e.region->mapped = false;
        g_table.remove(e.start);
    }
    r->mapped = g_vk->map_block_at(r->mem, size, reinterpret_cast<void*>(lo));
    if (!r->mapped) {
        why = "the GPU memory cannot be mapped at the program's address";
        to = nullptr;
        bool back = false;
        if (vkMapMemory(g_vk->device(), r->mem, 0, VK_WHOLE_SIZE, 0, &to) == VK_SUCCESS && to) {
            back = put_ordinary_pages(lo, hi, to);
            vkUnmapMemory(g_vk->device(), r->mem);
        }
        if (!back) ::mprotect(reinterpret_cast<void*>(lo), hi - lo, PROT_READ | PROT_WRITE);
        protect_again(read_only);
        g_vk->free_block(r->mem, size, false);
        for (const Table::Entry& e : inside) free_if_unused(e.region);
        return nullptr;
    }
    // Every page is touched while the mapping is still in one piece. The kernel driver (KGSL) fills in a page at its first
    // access and finds it by its distance from the start of the mapping; an mprotect of a part (the program write-protects
    // pages to learn what its CPU writes) splits the mapping, and a page of the second piece touched only then was another
    // page's memory: 51 pages of Mario Kart 8's memory held something else for the GPU than for the
    // CPU (2026-12-22, 0.5.65), none since.
    size_t first = 0;
    if (const size_t wrong = marks.differing(reinterpret_cast<const void*>(lo), first); wrong != 0) {
        static std::atomic<uint32_t> s_n{0};
        if (s_n.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGE(kTag, "Shared memory: %zu of %zu pages at %p hold something else after the move, the first is page %zu "
                     "(one page: the program may have written it just now)", wrong, marks.pages(),
                     reinterpret_cast<void*>(lo), first);
        }
    }
    protect_again(read_only);
    g_shared_bytes += size;
    for (const Table::Entry& e : inside) free_if_unused(e.region);
    g_table.add(lo, hi, r);
    return r;
}

// What a buffer over the program's memory asks for (vk::MemoryPlacer's ctx).
struct Want {
    uintptr_t addr = 0;
    uint64_t len = 0;
    const char* why = nullptr;  // why it became a copy
};
thread_local Want* t_want = nullptr;

bool place(void* ctx, const vk::MemoryPlaceRequest& req, vk::MemoryPlacement& out) {
    auto* want = static_cast<Want*>(ctx);
    const uintptr_t align = std::max<uintptr_t>(static_cast<uintptr_t>(g_vk->placed_map_alignment()),
                                                static_cast<uintptr_t>(getpagesize()));
    if (want->addr % align != 0) {
        want->why = "its address is not on a page";
        return false;
    }
    const uintptr_t lo = want->addr;
    const uintptr_t hi = (lo + std::max<uint64_t>(want->len, req.req.size) + align - 1) & ~(align - 1);
    std::lock_guard lock(g_mtx);
    std::vector<Table::Entry> found;
    Table::Ptr r;
    uintptr_t start = lo;
    switch (g_table.fit(lo, hi, found)) {
        case Table::Fit::kInside:
            r = found[0].region;
            start = found[0].start;
            break;
        case Table::Fit::kOverlaps:
            want->why = "it lies partly over an earlier one";
            return false;
        case Table::Fit::kFree:
        case Table::Fit::kCovers:
            r = make_region(lo, hi, req.mem_type, found, want->why);
            break;
    }
    if (!r) return false;
    const VkDeviceSize offset = lo - start;
    if (!(req.req.memoryTypeBits & (1u << r->mem_type)) || offset % std::max<VkDeviceSize>(1, req.req.alignment) != 0) {
        want->why = "the buffer cannot be bound at that place";
        return false;
    }
    ++r->buffers;
    g_by_buffer[req.handle] = r;
    out.memory = r->mem;
    out.offset = offset;
    out.mapped = reinterpret_cast<void*>(lo);
    return true;
}

// Before the VkBuffer's handle can be reused; give_back after it is destroyed.
Table::Ptr take(uint64_t handle) {
    if (!g_on.load(std::memory_order_acquire)) return nullptr;
    std::lock_guard lock(g_mtx);
    const auto it = g_by_buffer.find(handle);
    if (it == g_by_buffer.end()) return nullptr;
    Table::Ptr r = std::move(it->second);
    g_by_buffer.erase(it);
    return r;
}
void give_back(const Table::Ptr& r) {
    if (!r) return;
    std::lock_guard lock(g_mtx);
    --r->buffers;
    free_if_unused(r);
}
void cancel(void*, uint64_t handle) { give_back(take(handle)); }

// core::g_memory_keep_hook: part of [addr, addr + len) is GPU memory. Its pages must not be dropped (madvise): they would
// be filled in again at the next access, and after a split of the mapping with the wrong ones (see make_region).
bool holds(const void* addr, size_t len) {
    const auto lo = reinterpret_cast<uintptr_t>(addr);
    std::lock_guard lock(g_mtx);
    return !g_table.touching(lo, lo + len).empty();
}

// core::g_memory_unmap_hook: the program is about to unmap [addr, addr + len) or to map something else there.
void before_unmap(void* addr, size_t len) {
    const auto lo = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t hi = lo + len;
    std::lock_guard lock(g_mtx);
    for (const Table::Entry& e : g_table.touching(lo, hi)) {
        const size_t n = e.end - e.start;
        const bool whole = lo <= e.start && e.end <= hi;
        {
            std::vector<MemoryPart> read_only;
            if (!whole) (void)movable(e.start, e.end, read_only);
            const Moving moving(e.start, e.end);
            void* keep = MAP_FAILED;
            if (!whole) {
                keep = ::mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (keep != MAP_FAILED) std::memcpy(keep, reinterpret_cast<const void*>(e.start), n);
            }
            g_vk->unmap_block_at(e.region->mem, e.region->size);
            if (!whole) {
                if (keep == MAP_FAILED || ::mremap(keep, n, n, MREMAP_MAYMOVE | MREMAP_FIXED,
                                                   reinterpret_cast<void*>(e.start)) == MAP_FAILED) {
                    MLR_LOGE(kTag, "Shared memory: %p (%zu KiB) could not become ordinary memory again (errno %d): its "
                             "contents are lost", reinterpret_cast<void*>(e.start), n >> 10, errno);
                    if (keep != MAP_FAILED) ::munmap(keep, n);
                }
                protect_again(read_only);
            }
        }
        e.region->mapped = false;
        g_table.remove(e.start);
        MLR_LOGI(kTag, "Shared memory: %p (%zu KiB) is ordinary memory again: the program %s it", reinterpret_cast<void*>(e.start),
                 n >> 10, whole ? "gives back" : "changes a part of");
        free_if_unused(e.region);
    }
}

void note(const Want& w, bool shared) {
    static std::atomic<uint64_t> s_shared{0}, s_copied{0};
    const uint64_t n = (shared ? s_shared : s_copied).fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 16 && (n & (n - 1)) != 0) return;
    if (shared) {
        std::lock_guard lock(g_mtx);
        MLR_LOGI(kTag, "Shared memory: buffer #%llu over the program's own %p (%llu KiB); %zu range(s), %llu MiB in all",
                 static_cast<unsigned long long>(n), reinterpret_cast<void*>(w.addr),
                 static_cast<unsigned long long>(w.len >> 10), g_table.size(),
                 static_cast<unsigned long long>(g_shared_bytes >> 20));
    } else {
        MLR_LOGW(kTag, "Shared memory: buffer over %p (%llu KiB) is a copy (#%llu): %s; later writes through the program's "
                 "pointer do not reach it", reinterpret_cast<void*>(w.addr), static_cast<unsigned long long>(w.len >> 10),
                 static_cast<unsigned long long>(n), w.why ? w.why : "the driver refused the buffer");
    }
}

}  // namespace sharedmem
