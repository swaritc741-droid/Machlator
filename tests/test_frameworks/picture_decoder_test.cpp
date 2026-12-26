// The pieces of runtime/frameworks/video_toolbox.cpp that need no phone: the H.264 parameter set, access units from
// lengths to start codes, and the pictures handed out before their bytes are there (picture_decoder.hpp) over decoders
// that behave as Android's do.

#include "../../runtime/frameworks/h264_stream.hpp"
#include "../../runtime/frameworks/picture_decoder.hpp"

#include <cstdio>
#include <deque>
#include <set>

using namespace machlator::frameworks::av;

static int g_checks = 0, g_failed = 0;
#define CHECK(c)                                                    \
    do {                                                            \
        ++g_checks;                                                 \
        if (!(c)) {                                                 \
            ++g_failed;                                             \
            std::printf("FAILED line %d: %s\n", __LINE__, #c);      \
        }                                                           \
    } while (0)

static int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static std::shared_ptr<VideoFrame> new_frame(int w, int h, int64_t pts) {
    auto f = std::make_shared<VideoFrame>();
    f->width = w;
    f->height = h;
    f->pts_us = pts;
    f->y_stride = f->uv_stride = static_cast<size_t>(w);
    f->data.assign(static_cast<size_t>(w) * h * 3 / 2, uint8_t{1});  // as av::make_frame, whose bytes are not set: 1 is no picture's
    return f;
}

// --- Parameter sets -------------------------------------------------------------------------------------------------
struct Writer {
    std::vector<uint8_t> b;
    int n = 0;
    void u(uint32_t v, int bits) {
        for (int i = bits - 1; i >= 0; --i) {
            if (n % 8 == 0) b.push_back(0);
            b.back() = static_cast<uint8_t>(b.back() | (((v >> i) & 1) << (7 - n % 8)));
            ++n;
        }
    }
    void ue(uint32_t v) {
        int len = 0;
        while (((v + 1) >> len) > 1) ++len;
        u(0, len);
        u(v + 1, len + 1);
    }
    std::vector<uint8_t> nal() {
        u(1, 1);
        std::vector<uint8_t> out{0x67};
        int zeros = 0;
        for (uint8_t c : b) {
            if (zeros >= 2 && c <= 3) {
                out.push_back(3);
                zeros = 0;
            }
            out.push_back(c);
            zeros = c == 0 ? zeros + 1 : 0;
        }
        return out;
    }
};

static std::vector<uint8_t> sps(int profile, int mbs_w, int units_h, bool frames_only, std::vector<uint32_t> crop, int matrix, bool full) {
    Writer w;
    w.u(static_cast<uint32_t>(profile), 8);
    w.u(0, 8);
    w.u(31, 8);
    w.ue(0);
    if (profile == 100) {
        w.ue(1);
        w.ue(0);
        w.ue(0);
        w.u(0, 1);
        w.u(1, 1);  // scaling lists: the first with one coded step, then the default ones
        w.u(1, 1);
        w.ue(16);  // -8: 8 - 8 = 0, "use the default list"
        w.u(0, 7);
    }
    w.ue(0);
    w.ue(0);
    w.ue(2);
    w.ue(4);
    w.u(0, 1);
    w.ue(static_cast<uint32_t>(mbs_w - 1));
    w.ue(static_cast<uint32_t>(units_h - 1));
    w.u(frames_only, 1);
    if (!frames_only) w.u(0, 1);
    w.u(1, 1);
    w.u(!crop.empty(), 1);
    for (uint32_t c : crop) w.ue(c);
    w.u(matrix >= 0, 1);
    if (matrix >= 0) {
        w.u(1, 1);
        w.u(255, 8);
        w.u(1, 16);
        w.u(1, 16);
        w.u(0, 1);
        w.u(1, 1);
        w.u(5, 3);
        w.u(full, 1);
        w.u(1, 1);
        w.u(1, 8);
        w.u(1, 8);
        w.u(static_cast<uint32_t>(matrix), 8);
    }
    return w.nal();
}

static void parameter_sets() {
    std::vector<uint8_t> n = sps(77, 32, 38, true, {}, -1, false);
    SpsInfo s = read_sps(n.data(), n.size());
    CHECK(s.ok && s.width == 512 && s.height == 608 && s.profile == 77 && s.level == 31 && s.matrix == 0 && !s.full_range);
    n = sps(100, 120, 68, true, {0, 0, 0, 4}, 1, false);  // 1080 lines out of 1088
    s = read_sps(n.data(), n.size());
    CHECK(s.ok && s.width == 1920 && s.height == 1080 && s.matrix == 709 && !s.full_range);
    n = sps(100, 45, 18, false, {0, 0, 0, 0}, 6, true);  // fields: 18 map units are 36 rows of macroblocks
    s = read_sps(n.data(), n.size());
    CHECK(s.ok && s.width == 720 && s.height == 576 && s.matrix == 601 && s.full_range);
    n = sps(66, 20, 15, true, {1, 2, 3, 4}, 9, false);
    s = read_sps(n.data(), n.size());
    CHECK(s.ok && s.width == 320 - 6 && s.height == 240 - 14 && s.matrix == 2020);
    // An encoder's own (x264, High profile, level 3.1).
    const uint8_t x264[] = {0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x50, 0x05, 0xbb, 0x01, 0x10, 0x00, 0x00, 0x03,
                            0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0xf1, 0x83, 0x19, 0x60};
    s = read_sps(x264, sizeof x264);
    CHECK(s.ok && s.width == 1280 && s.height == 720 && s.profile == 100 && s.level == 31);
    // Cut off anywhere, or not a parameter set: refused or read, never past its end.
    for (size_t i = 0; i < n.size(); ++i) (void)read_sps(n.data(), i);

    // The same sets with nothing to hold back: read again they say the same of the picture, and 0 for the order.
    const auto same = [](const std::vector<uint8_t>& from, bool told, uint32_t reorder, uint32_t frames) {
        SpsOrder was, now;
        const std::vector<uint8_t> to = without_reordering(from, &was);
        CHECK(was.ok && was.told == told && was.reorder == reorder && was.frames == (told ? frames : 0));
        const SpsInfo a = read_sps(from.data(), from.size()), b = read_sps(to.data(), to.size());
        CHECK(b.ok && a.width == b.width && a.height == b.height && a.profile == b.profile && a.level == b.level &&
              a.matrix == b.matrix && a.full_range == b.full_range);
        const std::vector<uint8_t> again = without_reordering(to, &now);
        CHECK(now.ok && now.told && now.reorder == 0 && now.frames == frames && again == to);
    };
    same(std::vector<uint8_t>(x264, x264 + sizeof x264), true, 2, 4);
    same(sps(77, 32, 38, true, {}, -1, false), false, 0, 4);
    same(sps(100, 120, 68, true, {0, 0, 0, 4}, -1, false), false, 0, 4);
    {   // A VUI with everything in it: both HRDs, timing with zero bytes (emulation prevention), four pictures to reorder.
        Writer w;
        w.u(66, 8), w.u(0, 8), w.u(31, 8), w.ue(0), w.ue(0), w.ue(2), w.ue(5), w.u(0, 1), w.ue(19), w.ue(14), w.u(1, 1), w.u(1, 1), w.u(0, 1);
        w.u(1, 1);                                    // VUI
        w.u(1, 1), w.u(1, 8), w.u(1, 1), w.u(0, 1), w.u(1, 1), w.u(5, 3), w.u(0, 1), w.u(0, 1);
        w.u(1, 1), w.ue(0), w.ue(3);                  // chroma place
        w.u(1, 1), w.u(0, 32), w.u(1, 32), w.u(1, 1);  // timing
        for (int i = 0; i < 2; ++i) {
            w.u(1, 1), w.ue(1), w.u(0x12, 8);
            for (int k = 0; k < 2; ++k) w.ue(70000), w.ue(9), w.u(0, 1);
            w.u(0x12345, 20);
        }
        w.u(0, 1), w.u(1, 1);
        w.u(1, 1), w.u(1, 1), w.ue(0), w.ue(0), w.ue(11), w.ue(9), w.ue(4), w.ue(7);
        const std::vector<uint8_t> all = w.nal();
        same(all, true, 4, 7);
        const std::vector<uint8_t> to = without_reordering(all);
        CHECK(std::equal(all.begin(), all.begin() + 30, to.begin()));
        for (size_t i = 0; i < all.size(); ++i) {  // cut short: as it was, or readable
            const std::vector<uint8_t> cut(all.begin(), all.begin() + static_cast<std::ptrdiff_t>(i));
            SpsOrder o;
            const std::vector<uint8_t> c = without_reordering(cut, &o);
            CHECK(o.ok ? read_sps(c.data(), c.size()).ok : c == cut);
        }
    }
    CHECK(without_reordering({0x68, 1, 2, 3, 4, 5}) == (std::vector<uint8_t>{0x68, 1, 2, 3, 4, 5}));
    CHECK(!read_sps(n.data(), 6).ok);
    n[0] = 0x68;
    CHECK(!read_sps(n.data(), n.size()).ok);
    CHECK(!read_sps(nullptr, 10).ok);
}

static void access_units() {
    const uint8_t au[] = {0, 0, 0, 2, 0x06, 0xAA, 0, 0, 0, 3, 0x65, 1, 2, 0, 0, 0, 0};
    std::vector<uint8_t> out;
    bool key = false;
    CHECK(to_annex_b(au, sizeof au, 4, &out, &key) && key);
    CHECK((out == std::vector<uint8_t>{0, 0, 0, 1, 0x06, 0xAA, 0, 0, 0, 1, 0x65, 1, 2}));
    CHECK(!to_annex_b(au, sizeof au - 5, 4, &out, &key) && out.empty() && !key);
    CHECK(!to_annex_b(au, 0, 4, &out, &key));
    CHECK(!to_annex_b(au, sizeof au, 3, &out, &key));
    const uint8_t huge[] = {0xFF, 0xFF, 0xFF, 0xFF, 0x65};
    CHECK(!to_annex_b(huge, sizeof huge, 4, &out, &key) && out.empty());
    const uint8_t two[] = {0, 1, 0x41, 0, 1, 0x01};
    CHECK(to_annex_b(two, sizeof two, 2, &out, &key) && !key && out.size() == 10);
}

// --- A decoder as Android's ------------------------------------------------------------------------------------------
// A unit is {id, is key frame, id of the last unit before it}. Pictures come out in the order of their keys, each once
// `hold` later ones are in the decoder (or at the end). A unit whose predecessor was not decoded comes out as 255.
struct Rules {
    int hold = 2;
    size_t input = 4;       // units it takes before it is full (each take makes room)
    int break_at = -1;      // the unit it dies on
    bool mute = false;      // gives nothing, ever
    int64_t slow_us = 0;    // a unit takes this long
    int height = 16;        // rows of its pictures
};
struct Log {
    int fed = 0, ends = 0, restarts = 0;
    bool alive = true;
};
class Fake final : public PictureCodec {
public:
    Fake(Rules r, Log* log) : r_(r), log_(log) {}
    ~Fake() override { log_->alive = false; }
    Fed feed(const uint8_t* d, size_t n, int64_t key, bool end) override {
        if (end) {
            end_ = true;
            ++log_->ends;
            return Fed::kYes;
        }
        if (n != 3) return Fed::kBroken;
        if (d[0] == r_.break_at) return Fed::kBroken;
        if (in_.size() >= r_.input) return Fed::kFull;
        ++log_->fed;
        const bool good = d[1] || (any_ && before_ == d[2]);
        any_ = true;
        before_ = good ? d[0] : 254;
        in_.push_back({key, good ? d[0] : uint8_t{255}, now_us() + r_.slow_us});
        return Fed::kYes;
    }
    Took take(int64_t wait, int64_t* key, std::shared_ptr<VideoFrame>* out) override {
        const int64_t until = now_us() + wait;
        do {
            while (!in_.empty() && in_.front().ready <= now_us()) {
                held_[in_.front().key] = in_.front().id;
                in_.pop_front();
            }
            if (r_.mute) held_.clear();
            if (!held_.empty() && (static_cast<int>(held_.size()) > r_.hold || (end_ && in_.empty()))) {
                *key = held_.begin()->first;
                *out = new_frame(16, r_.height, 0);
                std::fill((*out)->data.begin(), (*out)->data.end(), held_.begin()->second);
                held_.erase(held_.begin());
                return Took::kPicture;
            }
            if (end_ && in_.empty() && !r_.mute) {
                end_ = false;
                return Took::kEnd;
            }
            if (wait) std::this_thread::sleep_for(std::chrono::microseconds(200));
        } while (now_us() < until);
        return Took::kNothing;
    }
    bool restart() override {
        ++log_->restarts;
        in_.clear();
        held_.clear();
        end_ = any_ = false;
        return true;
    }

private:
    struct In {
        int64_t key;
        uint8_t id;
        int64_t ready;
    };
    Rules r_;
    Log* log_;
    std::deque<In> in_;
    std::map<int64_t, uint8_t> held_;
    bool end_ = false, any_ = false;
    uint8_t before_ = 0;
};

// A movie of groups of `group` units: a key frame, then P B B P B B in decoding order. The program keeps two pictures
// for the order they are shown in, as one that reads the stream's reorder depth does, and reads each as it leaves.
struct Movie {
    struct Unit {
        uint8_t id;
        bool key;
        uint8_t before;
        int64_t pts;
    };
    std::vector<Unit> units;
    explicit Movie(int groups, int group = 13) {
        uint8_t id = 20, last = 0;  // 16 is black
        for (int g = 0; g < groups; ++g) {
            const int64_t base = static_cast<int64_t>(g) * group;
            auto add = [&](bool key, int64_t at) {
                units.push_back({id, key, last, (base + at) * 16667});
                last = id++;
            };
            add(true, 0);
            for (int i = 3; i < group; i += 3) {
                add(false, i);
                add(false, i - 2);
                add(false, i - 1);
            }
        }
    }
};
struct Shown {
    int64_t pts;
    uint8_t id;
    uint8_t got;
    int64_t waited;
};
static PictureDecoder::Unit unit(const Movie::Unit& u) {
    return std::make_shared<std::vector<uint8_t>>(std::vector<uint8_t>{u.id, static_cast<uint8_t>(u.key), u.before});
}
static uint8_t read(const std::shared_ptr<VideoFrame>& f) {  // CVPixelBufferLockBaseAddress and a look
    if (f->waiting.load()) f->source->finish(*f);
    const uint8_t luma = f->data[0], chroma = luma == 16 ? 128 : luma;
    const size_t n = f->y_stride * static_cast<size_t>(f->height);
    for (size_t i = 0; i < f->data.size(); ++i) {
        if (f->data[i] != (i < n ? luma : chroma)) return 1;  // not written whole
    }
    return luma;
}
static std::vector<Shown> play(PictureDecoder& d, const Movie& m, int64_t shift = 0, bool drain = true) {
    struct Held {
        std::shared_ptr<VideoFrame> f;
        uint8_t id;
    };
    std::map<int64_t, Held> queue;
    std::vector<Shown> shown;
    auto show = [&] {
        const int64_t t = now_us();
        const uint8_t got = read(queue.begin()->second.f);
        shown.push_back({queue.begin()->first, queue.begin()->second.id, got, now_us() - t});
        queue.erase(queue.begin());
    };
    for (const Movie::Unit& u : m.units) {
        std::shared_ptr<VideoFrame> f;
        CHECK(d.decode(unit(u), u.key, u.pts + shift, true, &f));
        if (!f) return shown;
        queue[u.pts] = {f, u.id};
        while (queue.size() > 2) show();
    }
    while (drain && !queue.empty()) show();
    return shown;
}
static int wrong(const std::vector<Shown>& s) {
    int n = 0;
    for (const Shown& x : s) n += x.id != x.got;
    return n;
}

static void pictures() {
    {   // As the stream asks: every picture right, the last ones brought out by one end of the stream.
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{}, &log), 16, 16, &new_frame);
        const Movie m(3);
        const std::vector<Shown> s = play(*d, m);
        CHECK(s.size() == m.units.size() && wrong(s) == 0);
        CHECK(log.ends == 1 && log.restarts == 1 && log.fed == static_cast<int>(m.units.size()));
        // The movie starts over, its times with it: right again, and nothing is decoded twice.
        const std::vector<Shown> again = play(*d, m);
        CHECK(again.size() == m.units.size() && wrong(again) == 0);
        CHECK(log.fed == 2 * static_cast<int>(m.units.size()));
        const PictureDecoder::Stats st = d->stats();
        CHECK(st.repeats == 0 && !st.late && st.given_up == 0 && st.drains == 2);
        d->close();
        CHECK(!log.alive);
    }
    {   // In decoding order at once (a "low latency" decoder).
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{.hold = 0}, &log), 16, 16, &new_frame);
        CHECK(wrong(play(*d, Movie(2))) == 0 && log.ends == 0);
    }
    {   // Slow, and with little room: the caller waits, the pictures are right.
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{.input = 1, .slow_us = 4000}, &log), 16, 16, &new_frame);
        CHECK(wrong(play(*d, Movie(2))) == 0 && d->stats().repeats == 0);
    }
    {   // Holds four pictures more than the stream asks for: found out once, decoded again once, then late pictures
        // but short waits.
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{.hold = 6}, &log), 16, 16, &new_frame);
        const std::vector<Shown> s = play(*d, Movie(4));
        const PictureDecoder::Stats st = d->stats();
        CHECK(st.late && st.drains == 1 && st.repeats == 1 && s.size() == 52);
        int64_t waited = 0;
        uint8_t before = 0;
        int back = 0, never_decoded = 0;
        for (const Shown& x : s) {
            waited += x.waited;
            never_decoded += x.got == 255 || x.got == 16;
            // What is shown is never newer than asked for, and time does not run back.
            const auto at = [&](uint8_t id) {
                for (const Movie::Unit& u : Movie(4).units) if (u.id == id) return u.pts;
                return int64_t{-1};
            };
            back += at(x.got) < at(before) || at(x.got) > x.pts;
            before = x.got;
        }
        CHECK(never_decoded == 0);
        CHECK(back == 0);
        CHECK(waited < 2'500'000);
    }
    {   // Never gives anything: no reader waits for ever, the picture is black.
        Log log;
        PictureDecoder::Limits l;
        l.first_us = 50'000;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{.input = 1000, .mute = true}, &log), 16, 16, &new_frame, l);
        const int64_t t = now_us();
        const std::vector<Shown> s = play(*d, Movie(1));
        CHECK(s.size() == 13 && s[0].got == 16 && s[12].got == 16);
        CHECK(now_us() - t < 2'500'000);
        CHECK(d->stats().late);
    }
    {   // Pictures smaller than the stream says: black below them.
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{.hold = 0, .height = 8}, &log), 16, 16, &new_frame);
        const Movie m(1);
        std::shared_ptr<VideoFrame> f;
        CHECK(d->decode(unit(m.units[0]), true, 0, true, &f) && f);
        read(f);
        CHECK(!f->waiting.load() && f->data[0] == m.units[0].id && f->data[16 * 8 - 1] == m.units[0].id && f->data[16 * 8] == 16);
        CHECK(f->data[16 * 16] == m.units[0].id && f->data[16 * 20 - 1] == m.units[0].id && f->data[16 * 20] == 128 && f->data.back() == 128);
    }
    {   // Dies on the way: the decode call says so, the pictures handed out before stay readable.
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{.break_at = 24}, &log), 16, 16, &new_frame);
        const Movie m(1);
        std::vector<std::shared_ptr<VideoFrame>> f(5);
        for (int i = 0; i < 4; ++i) CHECK(d->decode(unit(m.units[static_cast<size_t>(i)]), i == 0, m.units[static_cast<size_t>(i)].pts, true, &f[static_cast<size_t>(i)]));
        CHECK(!d->decode(unit(m.units[4]), false, m.units[4].pts, true, &f[4]) && !log.alive);
        for (int i = 0; i < 4; ++i) CHECK(f[static_cast<size_t>(i)] && !f[static_cast<size_t>(i)]->waiting.load());
        CHECK(!d->decode(unit(m.units[0]), true, 0, true, &f[4]));
    }
    {   // The session ends with pictures still held: they get their bytes, and outlive it.
        Log log;
        std::vector<std::shared_ptr<VideoFrame>> kept;
        {
            auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{}, &log), 16, 16, &new_frame);
            for (const Movie::Unit& u : Movie(1).units) {
                std::shared_ptr<VideoFrame> f;
                d->decode(unit(u), u.key, u.pts, true, &f);
                kept.push_back(f);
            }
            d->close();
        }
        CHECK(!log.alive);
        int bad = 0;
        for (size_t i = 0; i < kept.size(); ++i) bad += read(kept[i]) != i + 20;
        CHECK(bad == 0);
    }
    {   // Pictures nobody keeps cost nothing, and none is wanted for a replay's units.
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{}, &log), 16, 16, &new_frame);
        for (const Movie::Unit& u : Movie(3).units) CHECK(d->decode(unit(u), u.key, u.pts, false, nullptr));
        d->close();
        CHECK(log.ends == 0);
    }
    {   // One thread decodes, another reads.
        Log log;
        auto d = std::make_shared<PictureDecoder>(std::make_unique<Fake>(Rules{.input = 2, .slow_us = 500}, &log), 16, 16, &new_frame);
        std::mutex mu;
        std::deque<std::pair<std::shared_ptr<VideoFrame>, uint8_t>> q;
        std::atomic<bool> over{false};
        int bad = 0, seen = 0;
        std::thread reader([&] {
            for (;;) {
                std::pair<std::shared_ptr<VideoFrame>, uint8_t> x;
                {
                    std::lock_guard<std::mutex> lock(mu);
                    if (q.empty() && over) return;
                    if (!q.empty()) {
                        x = q.front();
                        q.pop_front();
                    }
                }
                if (!x.first) {
                    std::this_thread::yield();
                    continue;
                }
                bad += read(x.first) != x.second;
                ++seen;
            }
        });
        const Movie m(12);
        for (const Movie::Unit& u : m.units) {
            std::shared_ptr<VideoFrame> f;
            d->decode(unit(u), u.key, u.pts, true, &f);
            std::lock_guard<std::mutex> lock(mu);
            q.emplace_back(std::move(f), u.id);
        }
        over = true;
        reader.join();
        CHECK(seen == static_cast<int>(m.units.size()) && bad == 0);
        CHECK(d->stats().repeats == 0);
    }
}

int main() {
    parameter_sets();
    access_units();
    pictures();
    std::printf("picture_decoder: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed != 0;
}
