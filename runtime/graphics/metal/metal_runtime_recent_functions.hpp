#pragma once

// Which shader functions the game made in its last runs, in the order it asked for them.
//
// The SPIR-V cache is emptied when the translator changes, and another driver may need modules of another kind: a run after
// that translated everything again while the game was drawing. The functions themselves (AIR, or the Metal source with its
// defines) are in the PSO library, which outlives both; this list says which of them are worth translating before the start,
// and in what order. It is beside them, holds no shader, and nothing is ever served from it: a key without a file, or with a
// file of other contents, is left out.
//
// Records are only ever appended; one that was cut off (the process was killed) is dropped with what follows it. No Vulkan
// here, so tests/test_metal_logic runs it on a PC.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace machlator::gfx::metal {

struct RecentFunction {
    uint64_t key = 0;  // shader_function_key
    uint32_t stage = 0;
    bool operator==(const RecentFunction&) const = default;
};

class RecentFunctions {
public:
    static constexpr uint32_t kVersion = 1;
    static constexpr size_t kMost = 12000;      // functions of the earlier runs, those of the last run first
    static constexpr size_t kRewrite = 48000;   // records (768 KB): the file is written anew with what is kept

    RecentFunctions() = default;
    RecentFunctions(const RecentFunctions&) = delete;
    RecentFunctions& operator=(const RecentFunctions&) = delete;
    ~RecentFunctions() { close(); }

    // Reads the file, making it when there is none or it is of another version. `made`: whether it was.
    bool open(const std::string& path, bool* made = nullptr) {
        std::lock_guard lock(mtx_);
        close();
        if (made) *made = false;
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) return false;
        struct stat st{};
        std::vector<Record> all;
        bool same = false;
        if (::fstat(fd_, &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(Head))) {
            Head h;
            const Head mine;
            same = ::pread(fd_, &h, sizeof(h), 0) == sizeof(h) && std::memcmp(&h, &mine, sizeof(h)) == 0;
            if (same) {
                all.resize((static_cast<size_t>(st.st_size) - sizeof(Head)) / sizeof(Record));
                size_t got = 0;
                while (got < all.size() * sizeof(Record)) {
                    const ssize_t n = ::pread(fd_, reinterpret_cast<char*>(all.data()) + got, all.size() * sizeof(Record) - got,
                                              static_cast<off_t>(sizeof(Head) + got));
                    if (n <= 0) break;
                    got += static_cast<size_t>(n);
                }
                all.resize(got / sizeof(Record));
            }
        }
        size_t good = 0;
        while (good < all.size() && all[good].check == check_of(all[good])) ++good;
        all.resize(good);
        earlier_ = in_order(all);
        if (made) *made = !same;
        if (!same || all.size() > kRewrite) {
            std::vector<RecentFunction> keep = earlier_;
            if (!write_anew(path, keep)) {
                close();
                return false;
            }
            return true;
        }
        end_ = sizeof(Head) + good * sizeof(Record);
        if (end_ != static_cast<uint64_t>(st.st_size) && ::ftruncate(fd_, static_cast<off_t>(end_)) != 0) {
            close();
            return false;
        }
        return true;
    }

    // What the earlier runs made: the last run first, each run in its order, no function twice.
    std::vector<RecentFunction> earlier() const {
        std::lock_guard lock(mtx_);
        return earlier_;
    }

    // For a list that is new: what is known from elsewhere, taken for one earlier run.
    void start_with(const std::vector<RecentFunction>& functions) {
        std::lock_guard lock(mtx_);
        if (fd_ < 0 || !earlier_.empty() || begun_) return;
        for (const RecentFunction& f : functions) {
            if (earlier_.size() == kMost) break;
            if (f.key != 0) earlier_.push_back(f);
        }
        std::vector<Record> out;
        for (const RecentFunction& f : earlier_) out.push_back(record(f));
        append(out.data(), out.size());
    }

    // This run made it. Any thread; written once in a run.
    void made(uint64_t key, uint32_t stage) {
        if (key == 0) return;
        std::lock_guard lock(mtx_);
        if (fd_ < 0 || !now_.insert(key).second) return;
        const Record r[2] = {record({0, 0}), record({key, stage})};  // a run begins with a key of zero
        if (begun_) append(r + 1, 1);
        else begun_ = append(r, 2);
    }

private:
    struct Head {
        char magic[8] = {'M', 'L', 'R', 'R', 'C', 'N', 'T', 'F'};
        uint32_t version = kVersion;
        uint32_t zero = 0;
    };
    static_assert(sizeof(Head) == 16);
    struct Record {
        uint64_t key;
        uint32_t stage;
        uint32_t check;
    };
    static_assert(sizeof(Record) == 16);

    static uint32_t check_of(const Record& r) {
        uint64_t h = (r.key ^ 0x9e3779b97f4a7c15ULL) * 0xff51afd7ed558ccdULL;
        h = (h ^ (h >> 32) ^ r.stage) * 0xc4ceb9fe1a85ec53ULL;
        return static_cast<uint32_t>(h >> 32);
    }
    static Record record(const RecentFunction& f) {
        Record r{f.key, f.stage, 0};
        r.check = check_of(r);
        return r;
    }

    static std::vector<RecentFunction> in_order(const std::vector<Record>& all) {
        std::vector<RecentFunction> out;
        std::unordered_set<uint64_t> seen;
        for (size_t end = all.size(); end > 0 && out.size() < kMost;) {
            size_t begin = end;
            while (begin > 0 && all[begin - 1].key != 0) --begin;
            for (size_t i = begin; i < end && out.size() < kMost; ++i) {
                if (seen.insert(all[i].key).second) out.push_back({all[i].key, all[i].stage});
            }
            end = begin > 0 ? begin - 1 : 0;
        }
        return out;
    }

    // Beside the old file, which stays whole until the new one takes its name.
    bool write_anew(const std::string& path, const std::vector<RecentFunction>& keep) {
        const std::string tmp = path + ".tmp";
        const int fd = ::open(tmp.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        ::close(fd_);
        fd_ = fd;
        end_ = 0;
        const Head mine;
        std::vector<Record> out;
        for (const RecentFunction& f : keep) out.push_back(record(f));
        if (::pwrite(fd_, &mine, sizeof(mine), 0) != sizeof(mine)) return false;
        end_ = sizeof(mine);
        return append(out.data(), out.size()) && ::rename(tmp.c_str(), path.c_str()) == 0;
    }

    bool append(const Record* r, size_t n) {
        const size_t bytes = n * sizeof(Record);
        if (bytes != 0 && ::pwrite(fd_, r, bytes, static_cast<off_t>(end_)) != static_cast<ssize_t>(bytes)) {
            (void)!::ftruncate(fd_, static_cast<off_t>(end_));  // no room: what is there stays readable
            return false;
        }
        end_ += bytes;
        return true;
    }
    void close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        end_ = 0;
        begun_ = false;
        earlier_.clear();
        now_.clear();
    }

    mutable std::mutex mtx_;
    int fd_ = -1;
    uint64_t end_ = 0;
    bool begun_ = false;
    std::vector<RecentFunction> earlier_;
    std::unordered_set<uint64_t> now_;
};

}  // namespace machlator::gfx::metal
