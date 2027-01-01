#pragma once

// The list behind NSEvent's local monitors, without the event objects around it (tests/test_frameworks).
// A dispatch keeps the entry objects it is walking; removal only takes them out of the list. The block is released by
// the entry when the list and every dispatch are done with it, never under the list lock (the release may run guest code).

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace machlator::frameworks {

class LocalEventMonitorList {
public:
    struct Entry {
        uint64_t mask;
        void* block;   // copied NSEvent* (^)(NSEvent*)
        void* handle;  // the opaque object returned to the caller
        void (*release)(void*);

        Entry(uint64_t mask_, void* block_, void* handle_, void (*release_)(void*))
            : mask(mask_), block(block_), handle(handle_), release(release_) {}
        ~Entry() {
            if (block && release) release(block);
        }

        bool active() const { return active_.load(std::memory_order_acquire); }
        void deactivate() { active_.store(false, std::memory_order_release); }

    private:
        std::atomic<bool> active_{true};
    };

    void add(uint64_t mask, void* block, void* handle, void (*release)(void*)) {
        auto entry = std::make_shared<Entry>(mask, block, handle, release);
        std::lock_guard lock(mtx_);
        entries_.push_back(std::move(entry));
    }

    bool remove(void* handle) {
        std::shared_ptr<Entry> gone;
        {
            std::lock_guard lock(mtx_);
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if ((*it)->handle == handle) {
                    (*it)->deactivate();
                    gone = *it;  // erase below must not be the last owner inside the lock
                    entries_.erase(it);
                    break;
                }
            }
        }
        return gone != nullptr;  // `gone` is destroyed outside the lock when no dispatch keeps the entry
    }

    // Runs `fn` for each entry still active at its turn, outside the list lock. false from `fn` stops the walk.
    template <typename Fn>
    void for_each_active(Fn&& fn) const {
        const std::vector<std::shared_ptr<Entry>> entries = snapshot();
        for (const std::shared_ptr<Entry>& entry : entries) {
            if (!entry->active()) continue;
            if (!fn(*entry)) return;
        }
    }

private:
    std::vector<std::shared_ptr<Entry>> snapshot() const {
        std::lock_guard lock(mtx_);
        return entries_;
    }

    mutable std::mutex mtx_;
    std::vector<std::shared_ptr<Entry>> entries_;
};

}  // namespace machlator::frameworks
