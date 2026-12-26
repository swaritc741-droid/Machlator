// The pauses of the GPU between the command buffers of a timed frame (metal_runtime_gpu_pauses.hpp).
#include "../../runtime/graphics/metal/metal_runtime_gpu_pauses.hpp"

#include <cstdio>

using machlator::gfx::metal::GpuPauses;

namespace {
int g_failed = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what);
}
GpuPauses::Piece piece(uint64_t from, uint64_t to, const char* first, const char* last) { return {from, to, first, last}; }
constexpr uint64_t kApart = 1000;
}  // namespace

int main() {
    {
        GpuPauses p;
        check(p.take().frames == 0, "nothing timed: no frame");
        // Two pauses of one frame: 200..230 and 300..310.
        p.add(piece(100, 200, "a", "b"), kApart);
        p.add(piece(230, 300, "c", "d"), kApart);
        p.add(piece(310, 400, "e", "f"), kApart);
        check(p.take().frames == 0, "the frame is still open");
        p.add(piece(5000, 5100, "a", "b"), kApart);  // the next timed frame closes it
        const GpuPauses::Window w = p.take();
        check(w.frames == 1 && w.whole == 300 && w.paused == 40 && w.pauses == 2, "the sums of the frame");
        check(w.rows.size() == 2 && w.rows[0].where == "after b, before c" && w.rows[0].sum == 30 && w.rows[1].sum == 10,
              "the longest pause first, named by the units around it");
        check(p.take().rows.empty(), "a window is given once");
    }
    {
        // Pieces that overlap or lie inside one another leave no pause, whatever order they came in.
        GpuPauses p;
        p.add(piece(150, 260, "c", "d"), kApart);
        p.add(piece(100, 400, "a", "b"), kApart);
        p.add(piece(300, 350, "e", "f"), kApart);
        p.add(piece(420, 500, "g", "h"), kApart);
        p.add(piece(9000, 9001, "x", "x"), kApart);
        const GpuPauses::Window w = p.take();
        check(w.frames == 1 && w.whole == 400 && w.paused == 20 && w.pauses == 1, "overlapping pieces");
        check(w.rows.size() == 1 && w.rows[0].where == "after b, before g", "after the piece that ended last, not the last to begin");
    }
    {
        // The same place in several frames is one row.
        GpuPauses p;
        for (uint64_t f = 0; f < 5; ++f) {
            p.add(piece(f * 10000 + 10, f * 10000 + 20, "a", "b"), kApart);
            p.add(piece(f * 10000 + 20 + f, f * 10000 + 50, "c", "d"), kApart);
        }
        const GpuPauses::Window w = p.take();
        check(w.frames == 4 && w.pauses == 3 && w.paused == 1 + 2 + 3, "four frames ended, the first without a pause");
        check(w.rows.size() == 1 && w.rows[0].count == 3 && w.rows[0].longest == 3, "one row for one place");
    }
    {
        GpuPauses p;
        p.add(piece(50, 50, "a", "a"), kApart);
        p.add(piece(60, 40, "a", "a"), kApart);
        p.add(piece(9000, 9010, "a", "a"), kApart);
        check(p.take().frames == 0, "pieces without a length are left out");
    }
    if (g_failed == 0) std::printf("gpu_pauses_test: all checks passed\n");
    return g_failed == 0 ? 0 : 1;
}
