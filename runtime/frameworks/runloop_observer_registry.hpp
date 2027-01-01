#pragma once

// Membership bookkeeping for CFRunLoop observers, without the ObjC objects around it (tests/test_frameworks).
// The registry mutex is always taken before a run loop's mutex and is never held while a retain/release callback runs:
// releasing an observer may run its destructor, whose block release may run guest code.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace machlator::frameworks {

template <typename Observer, typename RunLoop>
class RunLoopObserverRegistry {
public:
    // Adds one run-loop reference. `retain` runs before any lock; when the add is refused `release` runs after every
    // lock has been left, so the net count is unchanged exactly as when a duplicate add is a no-op.
    template <typename Retain, typename Release>
    bool add(RunLoop* rl, Observer* o, const std::string& mode, Retain&& retain, Release&& release) {
        if (!rl || !o) return false;
        retain(o);
        bool added = false;
        {
            std::lock_guard lock(mtx_);
            if (o->valid.load(std::memory_order_acquire)) {
                std::lock_guard rl_lock(rl->mtx);
                bool present = false;
                for (const auto& [eo, em] : rl->observers) {
                    if (eo == o && em == mode) {
                        present = true;
                        break;
                    }
                }
                if (!present) {
                    rl->observers.emplace_back(o, mode);
                    memberships_[o].emplace_back(rl, mode);
                    added = true;
                }
            }
        }
        if (!added) release(o);
        return added;
    }

    // Removes one mode. true means the run loop's reference is now the caller's to release outside every lock.
    bool remove(RunLoop* rl, Observer* o, const std::string& mode) {
        if (!rl || !o) return false;
        bool removed = false;
        {
            std::lock_guard lock(mtx_);
            {
                std::lock_guard rl_lock(rl->mtx);
                for (auto it = rl->observers.begin(); it != rl->observers.end(); ++it) {
                    if (it->first == o && it->second == mode) {
                        rl->observers.erase(it);
                        removed = true;
                        break;
                    }
                }
            }
            if (removed) {
                auto mi = memberships_.find(o);
                if (mi != memberships_.end()) {
                    auto& modes = mi->second;
                    for (auto it = modes.begin(); it != modes.end(); ++it) {
                        if (it->first == rl && it->second == mode) {
                            modes.erase(it);
                            break;
                        }
                    }
                    if (modes.empty()) memberships_.erase(mi);
                }
            }
        }
        return removed;
    }

    // Marks invalid and removes every run-loop entry. The count is how many references the caller must release after
    // this function has returned (no release runs under a lock). It is idempotent.
    size_t invalidate(Observer* o) {
        if (!o) return 0;
        o->valid.store(false, std::memory_order_release);
        size_t references = 0;
        std::vector<std::pair<RunLoop*, std::string>> memberships;
        {
            std::lock_guard lock(mtx_);
            auto mi = memberships_.find(o);
            if (mi != memberships_.end()) {
                memberships = std::move(mi->second);
                memberships_.erase(mi);
            }
            std::vector<RunLoop*> loops;
            for (const auto& [rl, mode] : memberships) {
                (void)mode;
                if (std::find(loops.begin(), loops.end(), rl) == loops.end()) loops.push_back(rl);
            }
            for (RunLoop* rl : loops) {
                std::lock_guard rl_lock(rl->mtx);
                for (auto it = rl->observers.begin(); it != rl->observers.end();) {
                    if (it->first == o) {
                        it = rl->observers.erase(it);
                        ++references;
                    } else {
                        ++it;
                    }
                }
            }
        }
        return references;
    }

private:
    std::mutex mtx_;
    std::unordered_map<Observer*, std::vector<std::pair<RunLoop*, std::string>>> memberships_;
};

}  // namespace machlator::frameworks
