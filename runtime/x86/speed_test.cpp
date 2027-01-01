#include "x86/speed_test.hpp"

#include <dirent.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "core/logger.hpp"
#include "darwin/darwin_crt.hpp"
#include "loader/dyld_compat.hpp"
#include "x86/guest.hpp"

namespace machlator::darwin {
void init_darwin_sys_context(loader::DyldRuntime* dyld, const std::string& exe_path);
}
extern "C" void darwin_set_program_args(int argc, char** argv);  // darwin_sysctl_env.cpp

namespace machlator::x86 {
namespace own {
#include "x86/speed/speed_tests.inl"
}  // namespace own

namespace {
struct Row {
    std::string name;
    double ns[2] = {0, 0};
    unsigned long long sum[2] = {0, 0};
};
std::vector<Row> g_rows;
int g_side = 0;

void result(const char* name, double ns, unsigned long long sum) {
    Row* row = nullptr;
    for (Row& r : g_rows) {
        if (r.name == name) row = &r;
    }
    if (!row) {
        g_rows.push_back({name});
        row = &g_rows.back();
    }
    row->ns[g_side] = ns;
    row->sum[g_side] = sum;
}

void on_fault(int sig, siginfo_t* si, void* context) {
    if (fault(sig, si, context)) return;
    signal(sig, SIG_DFL);  // once more, and the process ends
}

// The cores this process may use with their highest clocks, the fastest last.
std::vector<std::pair<long, int>> cores_by_speed() {
    std::vector<std::pair<long, int>> out;
    cpu_set_t may;
    CPU_ZERO(&may);
    if (sched_getaffinity(0, sizeof(may), &may) != 0) return out;
    for (int i = 0; i < CPU_SETSIZE; ++i) {
        if (!CPU_ISSET(i, &may)) continue;
        char path[96];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        long v = 0;
        if (std::FILE* f = std::fopen(path, "re")) {
            if (std::fscanf(f, "%ld", &v) != 1) v = 0;
            std::fclose(f);
        }
        out.emplace_back(v, i);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The fastest of them, so that both sides and both runs have the same one.
int choose_core(const std::vector<std::pair<long, int>>& cores) {
    if (cores.empty() || cores.back().first <= 0) return -1;
    const int best = cores.back().second;
    cpu_set_t one;
    CPU_ZERO(&one);
    CPU_SET(best, &one);
    return sched_setaffinity(0, sizeof(one), &one) == 0 ? best : -1;
}

#include "x86/speed/order_cost.inl"

struct Job {
    std::string program;
    int order = 0;
    std::string said;
};

std::string run_translated(const std::string& program, int order) {
    setenv("MACHLATOR_X86_ORDER", order ? "1" : "0", 1);
    struct sigaction sa {};
    sa.sa_sigaction = &on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    for (const int s : {SIGSEGV, SIGBUS, SIGILL, SIGTRAP}) sigaction(s, &sa, nullptr);
    if (!begin(Guest::kIntel)) return "the translator did not start";
    static loader::SymbolResolver resolver;
    static loader::DyldRuntime dyld(resolver);
    darwin::register_darwin_symbols(resolver, &dyld, program);
    register_intel_symbols(resolver);
    resolver.register_host_symbol("_speed_result", host_fn(&result));
    darwin::init_darwin_sys_context(&dyld, program);
    std::string why;
    loader::LoadedImage* const image = dyld.load_image(program, why, false);
    if (!image) return why;
    static std::string name = program;
    static char* args[2] = {name.data(), nullptr};
    darwin_set_program_args(1, args);
    dyld.run_all_initializers();
    g_side = 1;
    run_main(reinterpret_cast<uintptr_t>(image->entry_point()), image->parsed.start_vmaddr != 0, 1, args, environ, args);
    return {};
}

void* work(void* p) {
    auto* const job = static_cast<Job*>(p);
    const auto cores = cores_by_speed();
    if (!job->order) job->said = order_costs(cores);
    const int core = choose_core(cores);
    char text[160];
    std::snprintf(text, sizeof(text), "# core %d, up to %ld MHz\n", core, core < 0 ? 0 : cores.back().first / 1000);
    job->said += text;
    own::speed_tests();
    if (!job->program.empty()) {
        const std::string why = run_translated(job->program, job->order);
        if (!why.empty()) job->said += "# " + why + "\n";
    }
    return nullptr;
}
}  // namespace

namespace own {
u64 side_nanoseconds(void) {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<u64>(t.tv_sec) * 1000000000ull + static_cast<u64>(t.tv_nsec);
}
void* side_memory(u64 bytes) { return std::calloc(bytes + 64, 1); }
void side_result(const char* name, double ns, u64 sum) { result(name, ns, sum); }
void side_sort(void* at, u64 count, u64 size, int (*compare)(const void*, const void*)) { std::qsort(at, count, size, compare); }
void side_copy(void* to, const void* from, u64 bytes) { std::memcpy(to, from, bytes); }
double side_sine(double x) { return std::sin(x); }
}  // namespace own

std::string speed_test(const std::string& program, int order) {
    mallopt(-204, 0);  // M_BIONIC_SET_HEAP_TAGGING_LEVEL, none: as in a game's process
    Job job{program, order, {}};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t thread;
    if (pthread_create(&thread, &attr, &work, &job) != 0) return "# no thread\n";
    pthread_join(thread, nullptr);
    std::string out = job.said;
    for (const Row& r : g_rows) {
        char line[160];
        std::snprintf(line, sizeof(line), "%s\t%.4f\t%.4f\t%d\n", r.name.c_str(), r.ns[0], r.ns[1], r.sum[0] == r.sum[1]);
        out += line;
    }
    MLR_LOGI("MLR_X86", "Speed test (memory order %d):\n%s", order, out.c_str());
    return out;
}
}  // namespace machlator::x86
