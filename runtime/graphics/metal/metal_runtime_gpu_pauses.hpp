#pragma once
// The pauses of the GPU inside a timed frame: the time between the last unit of one command buffer (or of its part up to a wait
// for an event) and the first unit of the next, while no timed unit runs. "GPU busy" is the time from the submission to the end
// and has them in it; the profile's sum of units leaves them out without saying where they are.
//
// metal_runtime*: not a part of the translator, whose shaders stay as they are. No Vulkan here (gpu_pauses_test.cpp).

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace machlator::gfx::metal {

class GpuPauses {
public:
    // Units that follow one another without a break: from the beginning of the first to the end of the last, in GPU ticks.
    struct Piece {
        uint64_t from = 0, to = 0;
        std::string first, last;  // what the units at both ends are
    };
    struct Row {
        std::string where;
        uint64_t sum = 0, longest = 0;
        uint32_t count = 0;
    };
    struct Window {
        uint32_t frames = 0;
        uint64_t whole = 0;   // from the first unit of each frame to the end of its last one
        uint64_t paused = 0;  // the part of it with no unit running
        uint32_t pauses = 0;
        std::vector<Row> rows;  // the largest sum first
    };

    // Pieces may come in any order inside a frame. One that begins more than `apart` ticks after everything before it belongs
    // to another frame: only one frame in several is timed.
    void add(Piece p, uint64_t apart) {
        if (p.to <= p.from) return;
        if (!pieces_.empty() && p.from > latest_ && p.from - latest_ > apart) end_frame();
        latest_ = pieces_.empty() ? p.to : std::max(latest_, p.to);
        pieces_.push_back(std::move(p));
    }

    // What the frames that have ended gave since the last call. The frame still open is counted with the next window.
    Window take() {
        Window w = std::move(sum_);
        sum_ = {};
        w.rows.reserve(rows_.size());
        for (auto& [where, r] : rows_) {
            r.where = where;
            w.rows.push_back(std::move(r));
        }
        rows_.clear();
        std::sort(w.rows.begin(), w.rows.end(), [](const Row& a, const Row& b) { return a.sum > b.sum; });
        return w;
    }

private:
    void end_frame() {
        std::stable_sort(pieces_.begin(), pieces_.end(), [](const Piece& a, const Piece& b) { return a.from < b.from; });
        const Piece* behind = &pieces_.front();  // the piece that ended last so far
        ++sum_.frames;
        for (const Piece& p : pieces_) {
            if (p.from > behind->to) {
                const uint64_t pause = p.from - behind->to;
                sum_.paused += pause;
                ++sum_.pauses;
                Row& r = rows_["after " + behind->last + ", before " + p.first];
                r.sum += pause;
                r.longest = std::max(r.longest, pause);
                ++r.count;
            }
            if (p.to > behind->to) behind = &p;
        }
        sum_.whole += behind->to - pieces_.front().from;
        pieces_.clear();
    }

    std::vector<Piece> pieces_;
    uint64_t latest_ = 0;
    Window sum_;
    std::map<std::string, Row> rows_;
};

}  // namespace machlator::gfx::metal
