#pragma once

// VTDecompressionSession's contract over a decoder that does not keep it.
//
// VideoToolbox gives the picture of an access unit from inside VTDecompressionSessionDecodeFrame, in decoding order;
// programs rely on it (the frame's own data is a pointer into the caller's stack). Android's decoders give pictures
// later and in the order they are shown, some only once more input has come.
//
// So the picture is handed out at once and its bytes follow: whoever reads them (CVPixelBufferLockBaseAddress and the
// like) waits here until the decoder has given that picture. When the decoder gives nothing for a while, it is told
// that the stream ends, which brings out all it holds. If the stream then goes on in the middle of a sequence, the
// sequence is decoded again from its key frame, and from then on nobody waits long: a picture that is not there in time
// shows the newest one there is. A reader never waits for ever.
//
// No Android here: tests/test_frameworks/picture_decoder_test.cpp runs it on a PC with decoders of its own.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "av_media.hpp"

namespace machlator::frameworks::av {

// A decoder for access units. `key` comes back with the picture (the decoders carry a time stamp through).
class PictureCodec {
public:
    virtual ~PictureCodec() = default;
    enum class Fed { kYes, kFull, kBroken };
    virtual Fed feed(const uint8_t* data, size_t n, int64_t key, bool end_of_stream) = 0;
    enum class Took { kNothing, kPicture, kEnd, kBroken };
    virtual Took take(int64_t wait_us, int64_t* key, std::shared_ptr<VideoFrame>* picture) = 0;
    virtual bool restart() = 0;  // after the end of the stream, or to drop everything: ready for a key frame
};

class PictureDecoder final : public PictureSource, public std::enable_shared_from_this<PictureDecoder> {
public:
    struct Limits {
        int64_t first_us = 800'000;  // without a sign of life: a decoder that has given no picture yet
        int64_t quiet_us = 80'000;   // later
        int64_t late_us = 4'000;     // once it is known to hold pictures back
        int64_t feed_us = 2'000'000;
        size_t history_bytes = 48u << 20;
    };
    using Unit = std::shared_ptr<const std::vector<uint8_t>>;
    using MakeFrame = std::shared_ptr<VideoFrame> (*)(int w, int h, int64_t pts_us);

    PictureDecoder(std::unique_ptr<PictureCodec> codec, int w, int h, MakeFrame make, Limits limits)
        : codec_(std::move(codec)), width_(w), height_(h), make_(make), limits_(limits) {}
    PictureDecoder(std::unique_ptr<PictureCodec> codec, int w, int h, MakeFrame make)
        : PictureDecoder(std::move(codec), w, h, make, Limits()) {}

    // Decodes one access unit. want_picture: *out is its picture, whose bytes come later. false: the decoder is gone.
    bool decode(Unit unit, bool key_frame, int64_t pts_us, bool want_picture, std::shared_ptr<VideoFrame>* out) {
        feeders_.fetch_add(1, std::memory_order_acq_rel);
        std::lock_guard<std::mutex> lock(mu_);
        feeders_.fetch_sub(1, std::memory_order_acq_rel);
        if (!codec_ || !unit) return false;
        forget_dropped();
        int64_t key = pts_us + base_;
        // A movie that starts over without a word: its times start over too, the keys must not.
        if (key_frame && key <= highest_key_) {
            base_ += highest_key_ + 1000 - key;
            key = pts_us + base_;
        }
        while (waiting_.count(key)) ++key;
        if (key_frame) {
            while (recent_.size() > 1) recent_.erase(recent_.begin());
            history_.clear();
            history_size_ = 0;
            history_whole_ = true;
        } else if (drained_ && !decode_again()) {
            return false;
        }
        drained_ = false;
        if (history_whole_) {
            history_size_ += unit->size();
            if (history_size_ > limits_.history_bytes) {
                history_.clear();
                history_whole_ = false;
            } else {
                history_.push_back({unit, key});
            }
        }
        std::shared_ptr<VideoFrame> frame;
        if (want_picture) {
            frame = make_(width_, height_, pts_us);
            if (!frame) return false;
            frame->source = shared_from_this();
            frame->waiting.store(true, std::memory_order_release);
            waiting_.emplace(key, frame);
        }
        highest_key_ = std::max(highest_key_, key);
        if (!feed(unit->data(), unit->size(), key, false)) return false;
        pump(0);
        if (out) *out = std::move(frame);
        return codec_ != nullptr;
    }

    // PictureSource: called by a reader of a picture's bytes.
    void finish(VideoFrame& frame) override {
        const int64_t asked = now_us();
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(mu_);
                if (!frame.waiting.load(std::memory_order_acquire)) return;
                pump(codec_ ? 2000 : 0);
                if (!frame.waiting.load(std::memory_order_acquire)) return;
                const int64_t now = now_us();
                const int64_t quiet = late_ ? now - asked : now - std::max(asked, last_life_us_);
                const int64_t limit = late_ ? limits_.late_us : pictures_ == 0 ? limits_.first_us : limits_.quiet_us;
                if (codec_ && quiet < limit) {
                    // wait on, below
                } else {
                    if (codec_ && !late_ && history_whole_ && !drained_) drain();
                    if (frame.waiting.load(std::memory_order_acquire)) {
                        late_ = true;  // nothing helps this decoder: no long waits from now on
                        give_up(&frame);
                    }
                    return;
                }
            }
            // A thread that has more input for the decoder goes first.
            for (int i = 0; i < 50 && feeders_.load(std::memory_order_acquire) > 0; ++i) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        }
    }

    // The session ends: every picture still held gets its bytes, the decoder goes.
    void close() {
        std::lock_guard<std::mutex> lock(mu_);
        forget_dropped();
        if (codec_ && !waiting_.empty()) {
            pump(0);
            if (!waiting_.empty() && !drained_) drain();
        }
        while (!waiting_.empty()) {
            const std::shared_ptr<VideoFrame> f = waiting_.begin()->second.lock();
            if (f) {
                give_up(f.get());
            } else {
                waiting_.erase(waiting_.begin());
            }
        }
        codec_.reset();
        history_.clear();
        recent_.clear();
    }

    struct Stats {
        uint32_t pictures = 0, drains = 0, repeats = 0, given_up = 0;
        bool late = false;
    };
    Stats stats() {
        std::lock_guard<std::mutex> lock(mu_);
        return {pictures_, drains_, repeats_, given_up_, late_};
    }

private:
    static int64_t now_us() {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    static void blacken(VideoFrame& f) {
        const size_t luma = f.y_stride * static_cast<size_t>(f.height);
        std::memset(f.data.data(), 16, std::min(luma, f.data.size()));
        if (f.data.size() > luma) std::memset(f.data.data() + luma, 128, f.data.size() - luma);
    }
    static void copy_picture(VideoFrame& to, VideoFrame& from) {
        if (from.width < to.width || from.height < to.height) blacken(to);
        const int w = std::min(to.width, from.width), h = std::min(to.height, from.height);
        for (int y = 0; y < h; ++y) {
            std::memcpy(to.plane(0) + to.y_stride * static_cast<size_t>(y), from.plane(0) + from.y_stride * static_cast<size_t>(y),
                        static_cast<size_t>(w));
        }
        for (int y = 0; y < h / 2; ++y) {
            std::memcpy(to.plane(1) + to.uv_stride * static_cast<size_t>(y), from.plane(1) + from.uv_stride * static_cast<size_t>(y),
                        static_cast<size_t>(w & ~1));
        }
    }
    void forget_dropped() {
        for (auto it = waiting_.begin(); it != waiting_.end();) it = it->second.expired() ? waiting_.erase(it) : std::next(it);
    }
    void broken() {
        codec_.reset();
        while (!waiting_.empty()) {
            const std::shared_ptr<VideoFrame> f = waiting_.begin()->second.lock();
            if (f) {
                give_up(f.get());
            } else {
                waiting_.erase(waiting_.begin());
            }
        }
    }
    // The picture's own bytes will not come (in time): the one shown before it, or black.
    void give_up(VideoFrame* f) {
        int64_t key = INT64_MAX;
        for (auto it = waiting_.begin(); it != waiting_.end(); ++it) {
            if (it->second.lock().get() != f) continue;
            key = it->first;
            waiting_.erase(it);
            break;
        }
        if (!recent_.empty()) {
            auto it = recent_.upper_bound(key);
            if (it != recent_.begin()) --it;
            copy_picture(*f, *it->second);
        } else {
            blacken(*f);
        }
        ++given_up_;
        f->waiting.store(false, std::memory_order_release);
    }
    // Takes what the decoder has; the first look may wait. true: the end of the stream came out.
    bool pump(int64_t wait_us) {
        while (codec_) {
            int64_t key = 0;
            std::shared_ptr<VideoFrame> picture;
            const PictureCodec::Took took = codec_->take(wait_us, &key, &picture);
            wait_us = 0;
            if (took == PictureCodec::Took::kNothing) return false;
            if (took == PictureCodec::Took::kEnd) return true;
            if (took == PictureCodec::Took::kBroken) {
                broken();
                return false;
            }
            last_life_us_ = now_us();
            ++pictures_;
            if (!picture) continue;
            const auto it = waiting_.find(key);
            if (it != waiting_.end()) {
                if (const std::shared_ptr<VideoFrame> f = it->second.lock()) {
                    copy_picture(*f, *picture);
                    f->waiting.store(false, std::memory_order_release);
                }
                waiting_.erase(it);
            }
            recent_[key] = std::move(picture);
            if (recent_.size() > 4) recent_.erase(recent_.begin());
        }
        return false;
    }
    bool feed(const uint8_t* data, size_t n, int64_t key, bool end) {
        const int64_t start = now_us();
        while (codec_) {
            const PictureCodec::Fed fed = codec_->feed(data, n, key, end);
            if (fed == PictureCodec::Fed::kYes) {
                last_life_us_ = now_us();
                return true;
            }
            if (fed == PictureCodec::Fed::kBroken || now_us() - start > limits_.feed_us) break;
            pump(3000);
        }
        if (codec_) broken();
        return false;
    }
    // Tells the decoder that nothing follows, takes everything out of it and makes it ready for a key frame.
    void drain() {
        ++drains_;
        if (!feed(nullptr, 0, highest_key_ + 1, true)) return;
        const int64_t start = now_us();
        bool ended = false;
        while (codec_ && !ended && now_us() - start < 1'000'000) ended = pump(5000);
        if (!codec_) return;
        if (!codec_->restart()) {
            broken();
            return;
        }
        drained_ = true;
    }
    // The stream goes on after a drain in the middle of a sequence: the decoder has lost its reference pictures.
    bool decode_again() {
        late_ = true;
        if (!history_whole_) return true;  // nothing to start from; the next key frame puts it right
        ++repeats_;
        for (const Coded& c : history_) {
            if (!feed(c.unit->data(), c.unit->size(), c.key, false)) return false;
            pump(0);
            if (!codec_) return false;
        }
        return true;
    }

    struct Coded {
        Unit unit;
        int64_t key;
    };
    std::mutex mu_;
    std::atomic<int> feeders_{0};  // threads about to give input
    std::unique_ptr<PictureCodec> codec_;
    const int width_, height_;
    const MakeFrame make_;
    const Limits limits_;
    std::map<int64_t, std::weak_ptr<VideoFrame>> waiting_;  // pictures handed out whose bytes have not come
    std::vector<Coded> history_;                            // the units since the last key frame
    size_t history_size_ = 0;
    bool history_whole_ = false;
    bool drained_ = false;
    bool late_ = false;
    std::map<int64_t, std::shared_ptr<VideoFrame>> recent_;  // the newest pictures that came out, by key
    int64_t base_ = 0, highest_key_ = INT64_MIN / 2, last_life_us_ = 0;
    uint32_t pictures_ = 0, drains_ = 0, repeats_ = 0, given_up_ = 0;
};

}  // namespace machlator::frameworks::av
