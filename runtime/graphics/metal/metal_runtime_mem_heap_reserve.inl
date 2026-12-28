// Blocks of heap memory made ahead of the game's next MTLHeap. Included by metal_runtime.cpp before
// metal_runtime_mem_heaps.inl; what is held and when it goes back: heap_reserve.hpp.
//
// MACHLATOR_HEAP_RESERVE=1, off by default. A placement heap gets its memory in one piece when the game places the first
// resource in it, and on this driver vkAllocateMemory takes 0.1-0.5 ms for a MiB: Cronos: The New Dawn makes a heap of
// 1 GiB at every zone line, and the game thread stood for 122-447 ms each time. The heap itself is made only 10-30 ms
// before, so its creation is no time to start either. Up to two blocks of the sizes the game used last stand ready, made
// by a thread of their own. Memory that stands idle is what gets a game ended on a phone with little of it (two blocks of
// 1 GiB with 360-500 MiB available took Assassin's Creed Shadows close to that), so the blocks go back when MemAvailable falls
// under 1.5 GiB or Android asks for memory. Up to 0.6.44 the Cronos profile turned it on with 14 GiB of RAM or more. Heaps in
// pieces (MACHLATOR_HEAP_PIECES, every Unreal Engine game) have no such blocks, and there this switch does nothing.
// A block of a heap that is gone is not taken over: new memory is zero, and nothing on the GPU can still be using it.
namespace heap_reserve {

std::mutex g_mtx;  // guards the two below; taken inside heapmem's lock, which the thread never takes
std::condition_variable g_cv;
HeapReserve g_reserve;
std::vector<HeapReserve::Held> g_going;  // to be freed by the thread

bool on() {
    static const bool s_on = [] {
        const char* v = std::getenv("MACHLATOR_HEAP_RESERVE");
        return v && v[0] == '1';
    }();
    return s_on;
}

long memory_available_mib() {
    std::FILE* f = std::fopen("/proc/meminfo", "re");
    if (!f) return -1;
    char line[128];
    long kib = -1;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::sscanf(line, "MemAvailable: %ld", &kib) == 1) break;
    }
    std::fclose(f);
    return kib < 0 ? -1 : kib >> 10;
}

double mib(uint64_t bytes) { return static_cast<double>(bytes) / (1024.0 * 1024.0); }

void thread_main() {
    pthread_setname_np(pthread_self(), "mlr-heap-ahead");
    vk::VkContext::mark_background_alloc_thread();
    for (;;) {
        {
            std::unique_lock lk(g_mtx);
            g_cv.wait_for(lk, std::chrono::seconds(2), [] { return g_reserve.looking() || !g_going.empty(); });
        }
        const long left = memory_available_mib();
        std::vector<HeapReserve::Held> gone;
        HeapReserve::Key key;
        bool make = false;
        size_t held = 0;
        {
            std::lock_guard lk(g_mtx);
            gone.swap(g_going);
            g_reserve.shed(left, gone);
            make = g_reserve.next(left, key);
            held = g_reserve.count();
        }
        for (const HeapReserve::Held& h : gone) {
            g_vk->free_block(reinterpret_cast<VkDeviceMemory>(h.mem), h.key.size, false);
            MLR_LOGI(kTag, "Heap memory held ready: %.0f MiB given back, %zu blocks still held (MemAvailable %ld MiB)",
                     mib(h.key.size), held, left);
        }
        if (!make) continue;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (!g_vk->allocate_block(key.size, key.type, mem)) mem = VK_NULL_HANDLE;
        bool added = false;
        {
            std::lock_guard lk(g_mtx);
            added = g_reserve.add(key, reinterpret_cast<uint64_t>(mem));
            held = g_reserve.count();
        }
        if (added) {
            MLR_LOGI(kTag, "Heap memory held ready: %.0f MiB of memory type %u made, %zu blocks (MemAvailable was %ld MiB)",
                     mib(key.size), key.type, held, left);
        } else if (mem != VK_NULL_HANDLE) {
            g_vk->free_block(mem, key.size, false);
        } else {
            MLR_LOGW(kTag, "Heap memory held ready: no %.0f MiB of memory type %u to be had", mib(key.size), key.type);
        }
    }
}

// A block for a heap: one that stands ready, or VK_NULL_HANDLE (the caller allocates). Any thread.
VkDeviceMemory take(VkDeviceSize size, uint32_t type) {
    if (!on() || !HeapReserve::worth_holding(size) || !g_vk) return VK_NULL_HANDLE;
    uint64_t mem = 0;
    {
        std::lock_guard lk(g_mtx);
        mem = g_reserve.take({size, type}, g_going);
        static bool s_started = false;
        if (!s_started) {
            s_started = true;
            std::thread(thread_main).detach();
        }
    }
    g_cv.notify_one();
    if (mem != 0) MLR_LOGI(kTag, "Heap memory held ready: %.0f MiB of memory type %u taken", mib(size), type);
    return reinterpret_cast<VkDeviceMemory>(mem);
}

// onTrimMemory: all of it goes back.
void trim() {
    if (!on()) return;
    {
        std::lock_guard lk(g_mtx);
        g_reserve.clear(g_going);
    }
    g_cv.notify_one();
}

}  // namespace heap_reserve
