// MSL source compiler: the memory of a syntax tree (msl_parser.hpp).
//
// A source of 100 KB has some twenty thousand nodes. They live and die together, so they lie one after the other in blocks of
// the tree's own (Arena) and nothing walks the tree to free it; what is written in the source twice is one string (Names).
// Part of the MSL -> AIR compiler (msl_to_air.hpp).

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace machlator::gfx::metal::msl {

class Arena {
public:
    Arena() = default;
    Arena(Arena&& o) noexcept { swap(o); }
    Arena& operator=(Arena&& o) noexcept {
        Arena taken(std::move(o));
        swap(taken);
        return *this;
    }
    ~Arena() {
        for (const Owned& o : owned_) o.destroy(o.at);
    }

    // `size` bytes for anything of an alignment up to 8.
    void* bytes(size_t size) {
        size = (size + 7) & ~size_t{7};
        if (size > left_) {
            const size_t block = size > kBlock / 4 ? size : kBlock;
            blocks_.emplace_back(new std::byte[block]);
            if (block != kBlock) return blocks_.back().get();  // the current block goes on being used
            at_ = blocks_.back().get();
            left_ = block;
        }
        void* p = at_;
        at_ += size;
        left_ -= size;
        return p;
    }
    // A T that lives as long as the arena.
    template <typename T, typename... A>
    T* make(A&&... a) {
        static_assert(alignof(T) <= 8);
        T* p = new (bytes(sizeof(T))) T(std::forward<A>(a)...);
        if constexpr (!std::is_trivially_destructible_v<T>) owned_.push_back({p, [](void* x) { static_cast<T*>(x)->~T(); }});
        return p;
    }

private:
    static constexpr size_t kBlock = 32u << 10;
    struct Owned {
        void* at;
        void (*destroy)(void*);
    };
    void swap(Arena& o) {
        blocks_.swap(o.blocks_);
        owned_.swap(o.owned_);
        std::swap(at_, o.at_);
        std::swap(left_, o.left_);
    }

    std::vector<std::unique_ptr<std::byte[]>> blocks_;
    std::vector<Owned> owned_;
    std::byte* at_ = nullptr;
    size_t left_ = 0;
};

// A node of an arena, or none.
template <typename T>
class Ref {
public:
    Ref() = default;
    Ref(std::nullptr_t) {}
    explicit Ref(T* p) : p_(p) {}
    T* get() const { return p_; }
    T& operator*() const { return *p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }

private:
    T* p_ = nullptr;
};

// The nodes below a node.
template <typename T>
class Refs {
public:
    explicit Refs(Arena& a) : arena_(&a) {}
    void push_back(Ref<T> r) {
        if (size_ == room_) {
            room_ = room_ ? room_ * 2 : 2;
            auto* p = static_cast<Ref<T>*>(arena_->bytes(room_ * sizeof(Ref<T>)));
            if (size_) std::memcpy(static_cast<void*>(p), static_cast<const void*>(p_), size_ * sizeof(Ref<T>));
            p_ = p;
        }
        new (p_ + size_++) Ref<T>(r);
    }
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    Ref<T>& operator[](size_t i) { return p_[i]; }
    const Ref<T>& operator[](size_t i) const { return p_[i]; }
    Ref<T>& back() { return p_[size_ - 1]; }
    const Ref<T>& back() const { return p_[size_ - 1]; }
    const Ref<T>* begin() const { return p_; }
    const Ref<T>* end() const { return p_ + size_; }

private:
    Arena* arena_;
    Ref<T>* p_ = nullptr;
    uint32_t size_ = 0, room_ = 0;
};

// A string that Names keeps: the same characters are the same object there.
class Name {
public:
    Name() = default;
    operator const std::string&() const { return *s_; }
    const std::string& str() const { return *s_; }
    bool empty() const { return s_->empty(); }
    size_t size() const { return s_->size(); }
    size_t rfind(const char* what, size_t from = std::string::npos) const { return s_->rfind(what, from); }
    std::string substr(size_t at, size_t n = std::string::npos) const { return s_->substr(at, n); }
    friend bool operator==(const Name& a, const Name& b) { return a.s_ == b.s_ || *a.s_ == *b.s_; }
    friend bool operator==(const Name& a, const std::string& b) { return *a.s_ == b; }
    friend bool operator==(const Name& a, std::string_view b) { return *a.s_ == b; }
    friend bool operator==(const Name& a, const char* b) { return std::string_view(*a.s_) == b; }
    friend std::string operator+(const char* a, const Name& b) { return a + *b.s_; }
    friend std::string operator+(const std::string& a, const Name& b) { return a + *b.s_; }
    friend std::string operator+(const Name& a, const char* b) { return *a.s_ + b; }

private:
    friend class Names;
    explicit Name(const std::string* s) : s_(s) {}
    static inline const std::string kNone;
    const std::string* s_ = &kNone;
};

class Names {
public:
    Name operator()(std::string_view s) {
        if (used_ * 2 >= slots_.size()) grow();
        const uint64_t h = hash(s);
        size_t i = h & (slots_.size() - 1);
        for (; slots_[i].name; i = (i + 1) & (slots_.size() - 1)) {
            if (slots_[i].hash == h && *slots_[i].name == s) return Name(slots_[i].name);
        }
        ++used_;
        slots_[i] = {h, arena_.make<std::string>(s)};
        return Name(slots_[i].name);
    }

    static uint64_t hash(std::string_view s) {
        uint64_t h = 0x9e3779b97f4a7c15ULL ^ s.size();
        size_t i = 0;
        uint64_t w;
        for (; i + 8 <= s.size(); i += 8) {
            std::memcpy(&w, s.data() + i, 8);
            h = (h ^ w) * 0xff51afd7ed558ccdULL;
            h ^= h >> 32;
        }
        w = 0;
        for (size_t k = 0; i + k < s.size(); ++k) w |= static_cast<uint64_t>(static_cast<uint8_t>(s[i + k])) << (8 * k);
        h = (h ^ w) * 0xff51afd7ed558ccdULL;
        return h ^ h >> 32;
    }

private:
    struct Slot {
        uint64_t hash = 0;
        const std::string* name = nullptr;
    };
    void grow() {
        std::vector<Slot> old(slots_.empty() ? 256 : slots_.size() * 2);
        old.swap(slots_);
        for (const Slot& s : old) {
            if (!s.name) continue;
            size_t i = s.hash & (slots_.size() - 1);
            while (slots_[i].name) i = (i + 1) & (slots_.size() - 1);
            slots_[i] = s;
        }
    }

    Arena arena_;
    std::vector<Slot> slots_;
    size_t used_ = 0;
};

// Numbers given to things by a key of a few words, the same number for the same key.
class Ids {
public:
    // The key's number, null when it has none yet.
    const uint32_t* find(const uint32_t* key, size_t n) const {
        if (slots_.empty()) return nullptr;
        const Slot& s = slots_[slot(key, n)];
        return s.words ? &s.id : nullptr;
    }
    void add(const uint32_t* key, size_t n, uint32_t id) {
        if (used_ * 2 >= slots_.size()) grow();
        Slot& s = slots_[slot(key, n)];
        used_ += s.words == 0;
        s = {hash(key, n), static_cast<uint32_t>(words_.size()), static_cast<uint32_t>(n), id};
        words_.insert(words_.end(), key, key + n);
    }

private:
    struct Slot {
        uint64_t hash = 0;
        uint32_t at = 0, words = 0;  // the key in words_; words == 0: free
        uint32_t id = 0;
    };
    static uint64_t hash(const uint32_t* key, size_t n) {
        uint64_t h = 0x9e3779b97f4a7c15ULL ^ n;
        for (size_t i = 0; i < n; ++i) {
            h = (h ^ key[i]) * 0xff51afd7ed558ccdULL;
            h ^= h >> 32;
        }
        return h;
    }
    size_t slot(const uint32_t* key, size_t n) const {  // the key's, or the free one it would get
        const uint64_t h = hash(key, n);
        size_t i = h & (slots_.size() - 1);
        for (; slots_[i].words; i = (i + 1) & (slots_.size() - 1)) {
            const Slot& s = slots_[i];
            if (s.hash == h && s.words == n && std::memcmp(words_.data() + s.at, key, n * sizeof(uint32_t)) == 0) break;
        }
        return i;
    }
    void grow() {
        std::vector<Slot> old(slots_.empty() ? 128 : slots_.size() * 2);
        old.swap(slots_);
        for (const Slot& s : old) {
            if (!s.words) continue;
            size_t i = s.hash & (slots_.size() - 1);
            while (slots_[i].words) i = (i + 1) & (slots_.size() - 1);
            slots_[i] = s;
        }
    }

    std::vector<Slot> slots_;
    std::vector<uint32_t> words_;
    size_t used_ = 0;
};

}  // namespace machlator::gfx::metal::msl
