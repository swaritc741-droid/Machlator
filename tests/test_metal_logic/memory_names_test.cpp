// "Other anonymous memory by name" (runtime/darwin/memory_names.hpp): the kind a mapping's name stands for, the rows
// and their order in the log line.

#include <cstdio>
#include <cstring>
#include <string>

#include "darwin/memory_names.hpp"

namespace mn = machlator::darwin::memory_names;

namespace {

int g_failed = 0;

void kind(const char* name, const char* want) {
    char out[mn::kNameBytes];
    mn::kind_of(name, out);
    if (std::strcmp(out, want) != 0) {
        ++g_failed;
        std::printf("FAIL kind_of(\"%s\") = \"%s\", wanted \"%s\"\n", name, out, want);
    }
}

void add(mn::Table& t, const char* name, uint64_t rss_kb, uint64_t swap_kb) {
    mn::Entry* e = mn::row(t, name);
    e->rss_kb += rss_kb;
    e->swap_kb += swap_kb;
    ++e->mappings;
}

}  // namespace

int main() {
    // One row for all threads' stacks, arenas and spaces; the kernel's line ends with a newline.
    kind("[anon:stack_and_tls:12345]\n", "stack_and_tls");
    kind("[anon:stack_and_tls:7]", "stack_and_tls");
    kind("[stack]\n", "stack");
    kind("[anon:dalvik-main space (region space)]\n", "dalvik-main space");
    kind("[anon:dalvik-/data/app/base.art]", "dalvik");
    kind("[anon:mlr_image]\n", "mlr_image");
    kind("[anon:mlr_driver_heap]", "mlr_driver_heap");
    kind("[anon:thread signal stack]", "thread signal stack");
    kind("[anon:bionic_alloc_small_objects]", "bionic_alloc_small_objects");
    kind("[anon_shmem:jit-cache]", "jit-cache");
    kind("[anon:arena 12]", "arena");
    kind("\n", "unnamed");
    kind("", "unnamed");
    kind("   ", "unnamed");
    kind("[anon:0123456789012345678901234567890123456789012345678901234567890123456789]", "unnamed");
    {
        // A name longer than a row holds is cut, not written past the row.
        char out[mn::kNameBytes + 8];
        std::memset(out, 'x', sizeof(out));
        mn::kind_of("[anon:abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz]", out);
        if (std::strlen(out) != mn::kNameBytes - 1 || out[mn::kNameBytes] != 'x') {
            ++g_failed;
            std::printf("FAIL a long name: \"%s\"\n", out);
        }
    }

    // Rows: the same kind adds up; the largest first; small ones and those past the limit are "the rest".
    mn::Table t;
    add(t, "[anon:stack_and_tls:1]", 40 * 1024, 2 * 1024);
    add(t, "[anon:stack_and_tls:2]", 24 * 1024, 0);
    add(t, "[anon:mlr_image]", 200 * 1024, 55 * 1024);
    add(t, "", 10 * 1024, 300 * 1024);
    add(t, "[anon:tiny]", 100, 0);
    add(t, "[anon:mlr_driver_heap]", 400 * 1024, 0);
    char text[512];
    mn::describe(t, 3, text, sizeof(text));
    const std::string want =
        "mlr_driver_heap 400 + 0 in 1, unnamed 10 + 300 in 1, mlr_image 200 + 55 in 1, the rest 64 + 2 in 3";
    if (text != want) {
        ++g_failed;
        std::printf("FAIL describe:\n  got    %s\n  wanted %s\n", text, want.c_str());
    }
    mn::describe(t, 14, text, sizeof(text));
    if (std::string(text).find("stack_and_tls 64 + 2 in 2") == std::string::npos ||
        std::string(text).find("the rest 0 + 0 in 1") == std::string::npos) {
        ++g_failed;
        std::printf("FAIL describe, all rows: %s\n", text);
    }

    // More kinds than rows: they are summed, nothing is lost and nothing is written past the table.
    mn::Table many;
    uint64_t total = 0;
    for (int i = 0; i < mn::kMost + 20; ++i) {
        char name[32];
        std::snprintf(name, sizeof(name), "[anon:kind%c%c]", 'a' + i / 26, 'a' + i % 26);
        add(many, name, 2048, 0);
        total += 2048;
    }
    uint64_t seen = many.rest.rss_kb;
    for (int i = 0; i < many.count; ++i) seen += many.entries[i].rss_kb;
    if (many.count != mn::kMost || seen != total || many.rest.mappings != 20) {
        ++g_failed;
        std::printf("FAIL many kinds: %d rows, %llu of %llu kB, %u in the rest\n", many.count,
                    static_cast<unsigned long long>(seen), static_cast<unsigned long long>(total), many.rest.mappings);
    }
    char small[80];
    const size_t n = mn::describe(many, 14, small, sizeof(small));  // a buffer too small for the rows
    if (n >= sizeof(small) || std::strlen(small) != n) {
        ++g_failed;
        std::printf("FAIL a small buffer: %zu bytes\n", n);
    }

    mn::Table empty;
    mn::describe(empty, 14, text, sizeof(text));
    if (text[0] != 0) {
        ++g_failed;
        std::printf("FAIL empty table: %s\n", text);
    }

    if (g_failed) {
        std::printf("memory_names: %d check(s) FAILED\n", g_failed);
        return 1;
    }
    std::printf("memory_names: passed\n");
    return 0;
}
