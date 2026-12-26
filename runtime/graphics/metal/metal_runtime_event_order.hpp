#pragma once
// In which order committed command buffers reach the one Vulkan queue when the game orders them with MTLEvents.
// Device-free: tests/test_metal_logic/event_order_test.cpp. The runtime's side: metal_runtime_submit_event_order.inl.
//
// A game with two MTLCommandQueues (graphics and "async compute") commits their buffers in any order and tells the GPU with
// -encodeSignalEvent:value: / -encodeWaitForEvent:value: which part of one waits for which part of the other. Everything here
// goes into one Vulkan queue. Up to 0.5.90 it went there in the order of -commit and the events were ignored. That is right
// for a game with one queue. Assassin's Creed Shadows commits the frame's compute buffer (bones, skinning, clouds, ambient
// occlusion, the arguments of indirect draws) after the graphics buffers that draw with its results: they drew with whatever
// lay in that memory (2026-12-23).
//
// A command buffer is a row of chunks (VkCommandBuffers), cut where it waits for an event. Chunks of one MTLCommandQueue stay
// in the order of -commit. A chunk is submitted once what stands before it in its queue is, and its waits are met by signals
// already submitted: every chunk begins with a full barrier, so what is submitted before it is also finished before it.

#include <algorithm>
#include <cstdint>
#include <list>
#include <vector>

namespace machlator::gfx::metal {

// In the MTLEvent: the highest value signalled by work that is in the Vulkan queue.
struct EventValue {
    uint64_t submitted = 0;
    uint64_t taken = 0;  // ... or stands in the next vkQueueSubmit (EventOrder::done, `in_queue`); only next() goes by it
};

// One -encodeSignalEvent: or -encodeWaitForEvent: of a command buffer, in the order they were encoded.
struct EventUse {
    EventValue* event = nullptr;
    uint64_t value = 0;
    uint32_t chunk = 0;  // a wait: this chunk and those after it wait; a signal: given once this chunk is submitted
    bool wait = false;
    void* owner = nullptr;  // the MTLEvent, retained (the runtime's; not looked at here)
};

class EventOrder {
public:
    struct Buffer {
        void* cb = nullptr;
        const void* queue = nullptr;
        uint32_t chunks = 1;  // the last one goes with the buffer's own commit (its number, fence and present)
        std::vector<EventUse> uses;
        bool after_all = false;  // goes after everything committed before it, whatever the queue (the present worker's)
        int64_t since = 0;       // since when it is the first of its queue, or was committed
        int64_t added = 0;       // for the statistics: when it was committed
        uint32_t sent = 0;       // chunks submitted
        bool forced = false;     // waits for no event any more
        bool stood = false;      // it could not go at once
        bool presents = false;
    };
    // Chunks [from, to) of `b` may be submitted; `last`: with them the buffer is complete.
    struct Step {
        Buffer* b = nullptr;
        uint32_t from = 0, to = 0;
        bool last = false;
    };

    bool empty() const { return held_.empty(); }
    size_t size() const { return held_.size(); }

    // Is there anything a buffer of `queue` committed now would have to go behind?
    bool blocks(const void* queue, bool after_all) const {
        if (after_all) return !held_.empty();
        return std::any_of(held_.begin(), held_.end(), [queue](const Buffer& b) { return b.queue == queue; });
    }

    // Must the work encoded from here on be kept apart from what is encoded already? Not when the signal is submitted, and
    // not when the buffer gave it itself further up.
    static bool wait_needed(const std::vector<EventUse>& uses, const EventValue* event, uint64_t value) {
        return event->submitted < value && !own_signal(uses, uses.size(), event, value);
    }

    // Must what `chunk` holds already go into the queue without the wait that comes behind it? Only when it gives a signal:
    // somebody may need that before the awaited value can come. Without one nothing outside knows of it before the whole
    // buffer is done, and the chunk may wait as a whole: one VkCommandBuffer less. (It then goes later than it could. That
    // costs nothing where the awaited work is committed soon after: mtl_events::encode_wait.)
    static bool cut_needed(const std::vector<EventUse>& uses, uint32_t chunk) {
        return std::any_of(uses.begin(), uses.end(), [chunk](const EventUse& u) { return !u.wait && u.chunk == chunk; });
    }

    void add(Buffer b) { held_.push_back(std::move(b)); }

    // The next chunks that may go; b == nullptr: none. The buffer stays where it is until done().
    Step next() {
        std::vector<const void*> blocked;
        for (auto it = held_.begin(); it != held_.end(); ++it) {
            Buffer& b = *it;
            if (std::find(blocked.begin(), blocked.end(), b.queue) != blocked.end()) continue;
            const uint32_t to = b.after_all && it != held_.begin() && !b.forced ? b.sent : ready_up_to(b);
            if (to > b.sent) return {&b, b.sent, to, to == b.chunks};
            b.stood = true;
            blocked.push_back(b.queue);
        }
        return {};
    }

    // The step's chunks are in the Vulkan queue. After a `last` one the buffer is gone from here (`uses`: gets its events).
    // `in_queue` false (never with a `last` step): they are taken, and go with the vkQueueSubmit of a later step or before
    // settle(). What comes after them in this order may be taken as well. Nobody else may go by their signals yet: a thread
    // that encodes a wait would find it met, and its buffer could reach the queue in front of them.
    void done(const Step& s, int64_t now, std::vector<EventUse>* uses = nullptr, bool in_queue = true) {
        if (in_queue) settle();  // what was taken went with it
        for (const EventUse& u : s.b->uses) {
            if (u.wait || u.chunk < s.from || u.chunk >= s.to) continue;
            u.event->taken = std::max(u.event->taken, u.value);
            if (in_queue) {
                u.event->submitted = std::max(u.event->submitted, u.value);
            } else {
                taken_.push_back({u.event, u.value});
            }
        }
        s.b->sent = s.to;
        if (!s.last) return;
        const auto it = std::find_if(held_.begin(), held_.end(), [&s](const Buffer& b) { return &b == s.b; });
        const void* queue = it->queue;
        const auto behind = std::find_if(std::next(it), held_.end(), [queue](const Buffer& b) { return b.queue == queue; });
        if (behind != held_.end()) behind->since = std::max(behind->since, now);
        if (uses) *uses = std::move(it->uses);
        held_.erase(it);
    }

    // Everything taken is in the queue.
    void settle() {
        for (const Taken& t : taken_) t.event->submitted = std::max(t.event->submitted, t.value);
        taken_.clear();
    }

    // The wait that holds `b` back where it stands; nullptr: none (it is behind another one, or may go).
    const EventUse* unmet(const Buffer& b) const {
        for (size_t i = 0; i < b.uses.size(); ++i) {
            const EventUse& u = b.uses[i];
            if (u.wait && u.chunk == b.sent && !met(b, i)) return &u;
        }
        return nullptr;
    }

    // Nothing moves: the buffer whose wait is the reason, i.e. one that waits for a value no held buffer is going to give
    // (or the first of a circle). nullptr: something can move.
    Buffer* culprit() {
        if (held_.empty()) return nullptr;
        Buffer* b = &held_.front();
        for (size_t n = 0; n <= held_.size(); ++n) {
            const EventUse* u = b->forced ? nullptr : unmet(*b);
            if (!u) return nullptr;
            Buffer* giver = nullptr;
            for (Buffer& o : held_) {
                if (std::any_of(o.uses.begin(), o.uses.end(), [u](const EventUse& s) {
                        return !s.wait && s.event == u->event && s.value >= u->value;
                    })) {
                    giver = &o;
                    break;
                }
            }
            if (!giver) return b;
            // What stands first in the giver's queue is what has to move.
            Buffer* first = &*std::find_if(held_.begin(), held_.end(), [giver](const Buffer& o) { return o.queue == giver->queue; });
            if (first == b) return b;  // it waits for something behind itself
            b = first;
        }
        return &held_.front();
    }

    Buffer* find(const void* cb) {
        const auto it = std::find_if(held_.begin(), held_.end(), [cb](const Buffer& b) { return b.cb == cb; });
        return it == held_.end() ? nullptr : &*it;
    }

    // `b` and what stands before it in its queue wait no longer (and before a present worker's one: everything).
    void force(Buffer* b) {
        for (Buffer& o : held_) {
            if (&o == b || b->after_all || o.queue == b->queue) o.forced = true;
            if (&o == b) break;
        }
    }

    // The first held buffer that shows a drawable; nullptr: none.
    Buffer* first_present() {
        const auto it = std::find_if(held_.begin(), held_.end(), [](const Buffer& b) { return b.presents; });
        return it == held_.end() ? nullptr : &*it;
    }

    // From now on nothing waits: the events are ignored, as they were before.
    void give_up() { ignore_ = true; }
    bool gave_up() const { return ignore_; }

private:
    static bool own_signal(const std::vector<EventUse>& uses, size_t before, const EventValue* event, uint64_t value) {
        for (size_t i = 0; i < before; ++i) {
            if (!uses[i].wait && uses[i].event == event && uses[i].value >= value) return true;
        }
        return false;
    }
    bool met(const Buffer& b, size_t i) const {
        const EventUse& u = b.uses[i];
        return ignore_ || b.forced || std::max(u.event->submitted, u.event->taken) >= u.value ||
               own_signal(b.uses, i, u.event, u.value);
    }
    // The first chunk from `sent` on that has to wait, or the number of chunks. Waits of earlier chunks were met.
    uint32_t ready_up_to(const Buffer& b) const {
        uint32_t to = b.chunks;
        for (size_t i = 0; i < b.uses.size(); ++i) {
            const EventUse& u = b.uses[i];
            if (u.wait && u.chunk >= b.sent && u.chunk < to && !met(b, i)) to = u.chunk;
        }
        return to;
    }

    // A signal of chunks that were taken. Its event lives: the buffer is held until its last step, which settles it.
    struct Taken {
        EventValue* event;
        uint64_t value;
    };

    std::list<Buffer> held_;  // in the order of -commit
    std::vector<Taken> taken_;
    bool ignore_ = false;
};

}  // namespace machlator::gfx::metal
