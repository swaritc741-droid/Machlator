// The placement-heap overlap index (metal_runtime_span_index.hpp) on a PC: exact removal at duplicate offsets,
// completeness of overlap candidates against a brute-force model, and a streaming-like insertion/removal workload.
// Built and run by run_metal_logic_test.py.
#include "graphics/metal/metal_runtime_span_index.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <unordered_map>
#include <vector>

using machlator::gfx::metal::SpanOffsetIndex;

namespace {

int g_bad = 0;
#define CHECK(c)                                             \
    do {                                                     \
        if (!(c)) {                                          \
            std::printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                         \
        }                                                    \
    } while (0)

struct Span {
    uint64_t off = 0, len = 0;
};

std::unordered_map<uint64_t, uint64_t> candidates(const SpanOffsetIndex& ix, uint64_t off, uint64_t end) {
    std::unordered_map<uint64_t, uint64_t> out;  // handle -> the offset it was indexed at
    ix.for_overlap_candidates(off, end, [&](uint64_t at, uint64_t handle) { out[handle] = at; });
    return out;
}

void require_complete(const SpanOffsetIndex& ix, const std::unordered_map<uint64_t, Span>& model,
                      uint64_t off, uint64_t len) {
    const uint64_t end = off + len;
    const std::unordered_map<uint64_t, uint64_t> got = candidates(ix, off, end);
    for (const auto& [handle, sp] : model) {
        const bool active_overlap = sp.off < end && sp.off + sp.len > off;
        if (active_overlap) CHECK(got.count(handle) != 0);
    }
    for (const auto& [handle, indexed_off] : got) {
        auto it = model.find(handle);
        CHECK(it != model.end());
        if (it != model.end()) CHECK(indexed_off == it->second.off);
    }
}

}  // namespace

int main() {
    {
        SpanOffsetIndex ix;
        ix.insert(100, 100, 1);
        ix.insert(150, 10, 2);
        ix.insert(250, 50, 3);
        ix.insert(50, 40, 4);
        const auto got = candidates(ix, 120, 130);
        CHECK(got.count(1) != 0);
        CHECK(got.count(2) == 0);  // starts past the query end
        CHECK(got.count(3) == 0);
        CHECK(got.count(4) != 0);  // a candidate that the caller must reject: it ends before the query
    }
    {
        SpanOffsetIndex ix;
        constexpr uint64_t at = 4096;
        for (uint64_t h = 1; h <= 200; ++h) ix.insert(at, 256, h);
        CHECK(ix.size() == 200);
        for (uint64_t h = 1; h <= 200; h += 2) ix.erase(at, h);
        CHECK(ix.size() == 100);
        const auto got = candidates(ix, at, at + 1);
        CHECK(got.size() == 100);
        for (uint64_t h = 2; h <= 200; h += 2) CHECK(got.count(h) != 0);
        ix.erase(at, 2);
        CHECK(ix.size() == 99);
        CHECK(candidates(ix, at, at + 1).count(2) == 0);
    }
    {
        SpanOffsetIndex ix;
        std::unordered_map<uint64_t, Span> model;
        std::mt19937_64 rng(0x5eed);
        uint64_t next_handle = 1;
        for (int step = 0; step < 30000; ++step) {
            if (!model.empty() && (rng() % 100) < 45) {
                auto it = model.begin();
                std::advance(it, rng() % model.size());
                const uint64_t handle = it->first;
                ix.erase(it->second.off, handle);
                model.erase(it);
            } else {
                // Power-of-two placement offsets are common in the heaps, so duplicate starts are intentional here.
                const uint64_t off = (rng() % 4096) * 256;
                const uint64_t len = 256 + (rng() % 32) * 256;
                const uint64_t handle = next_handle++;
                ix.insert(off, len, handle);
                model[handle] = {off, len};
            }
            if ((step % 97) == 0) {
                const uint64_t qoff = (rng() % 4096) * 256;
                require_complete(ix, model, qoff, 256 + (rng() % 64) * 256);
            }
        }
        while (!model.empty()) {
            auto it = model.begin();
            const uint64_t handle = it->first;
            ix.erase(it->second.off, handle);
            model.erase(it);
        }
        CHECK(ix.size() == 0);
    }
    {
        // Streaming-shaped load: tens of thousands of mostly small live spans in a 1 GiB heap, duplicate-aligned
        // offsets, constant churn, and a small texture index like the one a normal buffer placement scans. The count
        // is deterministic even though the time is only informational.
        SpanOffsetIndex bufs, texs;
        std::unordered_map<uint64_t, Span> live;
        std::vector<uint64_t> live_handles;
        std::mt19937_64 rng(0xcafe);
        uint64_t next_handle = 1;
        uint64_t tex_scanned = 0, buf_scanned = 0, insertions = 0;
        constexpr uint64_t kPages = 262144;  // 1 GiB at 4 KiB
        const auto t0 = std::chrono::steady_clock::now();
        auto add_buffer = [&] {
            const uint64_t h = next_handle++;
            const uint64_t off = (rng() % kPages) * 4096;
            const uint64_t len = 4096 + (rng() % 16) * 4096;
            // A production placement scans the live spans before adding itself.
            texs.for_overlap_candidates(off, off + len, [&](uint64_t, uint64_t) { ++tex_scanned; });
            bufs.for_overlap_candidates(off, off + len, [&](uint64_t, uint64_t) { ++buf_scanned; });
            bufs.insert(off, len, h);
            live[h] = {off, len};
            live_handles.push_back(h);
            ++insertions;
        };
        for (int i = 0; i < 55000; ++i) add_buffer();
        tex_scanned = buf_scanned = insertions = 0;  // measure the churn, not the initial fill
        for (uint64_t h = 1; h <= 240; ++h) {
            texs.insert((rng() % kPages) * 4096, 64 * 1024 + (rng() % 32) * 64 * 1024, 1000000 + h);
        }
        for (int i = 0; i < 126000; ++i) {
            if (!live.empty() && (rng() % 100) < 48) {
                const size_t at = rng() % live_handles.size();
                const uint64_t h = live_handles[at];
                auto it = live.find(h);
                bufs.erase(it->second.off, h);
                live.erase(it);
                live_handles[at] = live_handles.back();
                live_handles.pop_back();
            } else {
                add_buffer();
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::printf("span index stress: %zu live buffer entries, %llu texture candidates against %llu same-kind "
                    "candidates in %.2f ms\n", live.size(), static_cast<unsigned long long>(tex_scanned),
                    static_cast<unsigned long long>(buf_scanned), ms);
        CHECK(insertions > 30000);
        CHECK(buf_scanned > tex_scanned * 5);
    }

    std::printf(g_bad ? "%d FAILED\n" : "span index: all checks passed\n", g_bad);
    return g_bad ? 1 : 0;
}
