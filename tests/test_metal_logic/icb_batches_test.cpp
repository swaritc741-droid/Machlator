// Batches of indexed draws read from the Anvil engine's own tables (metal_runtime_icb_batches.hpp), on a PC. Built and run by
// run_metal_logic_test.py.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <initializer_list>
#include <vector>

#include "../../runtime/graphics/metal/metal_runtime_icb_batches.hpp"

using namespace machlator::gfx::metal;

static int g_bad = 0;
#define CHECK(c)                                          \
    do {                                                  \
        if (!(c)) {                                       \
            printf("FAILED line %d: %s\n", __LINE__, #c); \
            ++g_bad;                                      \
        }                                                 \
    } while (0)

constexpr uint64_t kRanges = 0x5000100000, kCommands = 65535;

// The engine's side: 512 batches a table, filled just before a batch is executed.
struct Engine {
    std::vector<uint8_t> heads = std::vector<uint8_t>(512 * 16), args = std::vector<uint8_t>(512 * 24);
    uint32_t next_command = 0;

    void write(uint32_t k, uint64_t counter, uint32_t max, uint32_t prim, uint32_t type, uint64_t indices, uint64_t list) {
        const uint32_t head[2] = {max, next_command};
        memcpy(&heads[k * 16], &counter, 8);
        memcpy(&heads[k * 16 + 8], head, 8);
        const uint32_t kinds[2] = {prim, type};
        memcpy(&args[k * 24], kinds, 8);
        memcpy(&args[k * 24 + 8], &indices, 8);
        memcpy(&args[k * 24 + 16], &list, 8);
        next_command += max;
    }
    BatchTables tables() const { return {kRanges, 0x5000200000, {heads.data(), heads.size()}, {args.data(), args.size()}}; }
};

static BatchFound find(const Engine& e, uint32_t k, BatchHead& h, BatchArgs& a) {
    return find_batch(e.tables(), kRanges + k * 8, kCommands, h, a);
}

int main() {
    Engine e;
    BatchHead h;
    BatchArgs a;

    e.write(0, 0, 3, 3, 0, 0x6000000200, 0x7000000000);
    e.write(1, 0x7100000010, 64, 4, 1, 0x6000000400, 0x7000000100);
    CHECK(find(e, 0, h, a) == BatchFound::kYes);
    CHECK(h.counter == 0 && h.max_draws == 3 && h.first_command == 0);
    CHECK(a.primitive == 3 && a.index_type == 0 && a.indices == 0x6000000200 && a.args == 0x7000000000);
    CHECK(find(e, 1, h, a) == BatchFound::kYes);
    CHECK(h.counter == 0x7100000010 && h.max_draws == 64 && h.first_command == 3);
    CHECK(a.primitive == 4 && a.index_type == 1 && a.indices == 0x6000000400 && a.args == 0x7000000100);

    // The last entry of a table, and the one after it.
    e.write(511, 0, 1, 3, 0, 0x6000000000, 0x7000000000);
    CHECK(find(e, 511, h, a) == BatchFound::kYes);
    CHECK(find(e, 512, h, a) == BatchFound::kNo);

    // No draws; and an entry nobody filled is no draws either.
    e.write(2, 0, 0, 3, 0, 0x6000000000, 0x7000000000);
    CHECK(find(e, 2, h, a) == BatchFound::kEmpty);
    CHECK(find(e, 100, h, a) == BatchFound::kEmpty);

    // Ranges that are none of this encoder's.
    CHECK(find_batch(e.tables(), kRanges - 8, kCommands, h, a) == BatchFound::kNo);
    CHECK(find_batch(e.tables(), kRanges + 4, kCommands, h, a) == BatchFound::kNo);
    CHECK(find_batch(e.tables(), kRanges + (uint64_t{1} << 40), kCommands, h, a) == BatchFound::kNo);
    CHECK(find_batch(BatchTables{}, kRanges, kCommands, h, a) == BatchFound::kNo);
    BatchTables half = e.tables();
    half.args = {};
    CHECK(!half.ready());
    CHECK(find_batch(half, kRanges, kCommands, h, a) == BatchFound::kNo);

    // Entries that make no sense are left to the command buffer.
    struct Bad {
        uint64_t counter;
        uint32_t max, prim, type;
        uint64_t indices, list;
    };
    for (const Bad& b : {Bad{0, 1, 5, 0, 0x6000000000, 0x7000000000}, Bad{0, 1, 3, 2, 0x6000000000, 0x7000000000},
                         Bad{0, 1, 3, 0, 0, 0x7000000000}, Bad{0, 1, 3, 0, 0x6000000001, 0x7000000000},
                         Bad{0, 1, 3, 1, 0x6000000002, 0x7000000000}, Bad{0, 1, 3, 0, 0x6000000000, 0},
                         Bad{0, 1, 3, 0, 0x6000000000, 0x7000000002}, Bad{0x7100000001, 1, 3, 0, 0x6000000000, 0x7000000000},
                         Bad{0, 65536, 3, 0, 0x6000000000, 0x7000000000}}) {
        e.next_command = 0;
        e.write(3, b.counter, b.max, b.prim, b.type, b.indices, b.list);
        CHECK(find(e, 3, h, a) == BatchFound::kNo);
    }
    // The commands of a batch must fit into the command buffer.
    e.next_command = 65500;
    e.write(4, 0, 35, 3, 0, 0x6000000000, 0x7000000000);
    CHECK(find(e, 4, h, a) == BatchFound::kYes);
    e.next_command = 65500;
    e.write(4, 0, 36, 3, 0, 0x6000000000, 0x7000000000);
    CHECK(find(e, 4, h, a) == BatchFound::kNo);

    printf(g_bad ? "%d checks FAILED\n" : "icb batches: all checks passed\n", g_bad);
    return g_bad ? 1 : 0;
}
