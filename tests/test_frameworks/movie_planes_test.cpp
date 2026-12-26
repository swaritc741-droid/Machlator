// runtime/frameworks/movie_planes.hpp: which layouts of a decoder's picture are read as plain rows.
#include <cstdio>
#include <vector>

#include "frameworks/movie_planes.hpp"

using machlator::frameworks::MoviePlane;
using machlator::frameworks::movie_planes_unreadable;

static int g_failed = 0;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            ++g_failed;                                                \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); \
        }                                                              \
    } while (0)

// A picture in one block of memory: brightness rows, then colours, two by two (NV12) or a plane each (I420).
struct Picture {
    std::vector<uint8_t> memory;
    MoviePlane p[3];
};
static Picture nv12(int w, int h, int row, int rows) {
    Picture out;
    out.memory.resize(static_cast<size_t>(row) * rows * 3 / 2);
    const uint8_t* const y = out.memory.data();
    const uint8_t* const uv = y + static_cast<size_t>(row) * rows;
    out.p[0] = {y, static_cast<int64_t>(row) * (h - 1) + w, row, 1};
    // The last value of a plane ends its memory: one byte short of a whole pair.
    out.p[1] = {uv, static_cast<int64_t>(row) * (h / 2 - 1) + w - 1, row, 2};
    out.p[2] = {uv + 1, static_cast<int64_t>(row) * (h / 2 - 1) + w - 1, row, 2};
    return out;
}
static bool readable(const Picture& a, int w, int h) { return movie_planes_unreadable(a.p, w, h) == nullptr; }

int main() {
    CHECK(readable(nv12(1920, 1080, 1920, 1080), 1920, 1080));
    CHECK(readable(nv12(1920, 1080, 2048, 1088), 1920, 1080));
    CHECK(readable(nv12(3840, 2160, 4096, 2176), 3840, 2160));
    CHECK(readable(nv12(64, 64, 512, 64), 64, 64));    // small pictures in rows of the hardware's own size
    CHECK(readable(nv12(2, 2, 1024, 2), 2, 2));

    // The compressed layout of issue 188: four times the width, in less memory than such rows need.
    CHECK(!readable(nv12(1920, 1080, 7680, 1080), 1920, 1080));
    CHECK(!readable(nv12(1280, 720, 5120, 720), 1280, 720));

    Picture a = nv12(1920, 1080, 1920, 1080);
    a.p[0].length = 1920 * 1000;
    CHECK(!readable(a, 1920, 1080));
    a.p[0].length = 0;  // not said
    CHECK(readable(a, 1920, 1080));
    a.p[1].length = 1920 * 500;
    CHECK(!readable(a, 1920, 1080));

    a = nv12(1920, 1080, 1920, 1080);
    a.p[2].at = nullptr;
    CHECK(!readable(a, 1920, 1080));
    a = nv12(1920, 1080, 1920, 1080);
    a.p[0].pixel = 2;
    CHECK(!readable(a, 1920, 1080));
    a = nv12(1920, 1080, 1920, 1080);
    a.p[1].pixel = 4;
    CHECK(!readable(a, 1920, 1080));
    a = nv12(1920, 1080, 1920, 1080);
    a.p[0].row = 1900;
    CHECK(!readable(a, 1920, 1080));
    a = nv12(1920, 1080, 1920, 1080);
    a.p[1].at = a.p[0].at + 1920 * 540;  // the colours inside the brightness rows
    CHECK(!readable(a, 1920, 1080));

    // A plane for each colour.
    a = nv12(1280, 720, 1280, 720);
    a.p[1] = {a.p[1].at, 640 * 360, 640, 1};
    a.p[2] = {a.p[1].at + 640 * 360, 640 * 360, 640, 1};
    CHECK(readable(a, 1280, 720));
    a.p[2].row = 600;
    CHECK(!readable(a, 1280, 720));
    CHECK(!readable(a, 0, 720));

    std::printf("Movie planes: %s\n", g_failed ? "FAILED" : "ok");
    return g_failed ? 1 : 0;
}
