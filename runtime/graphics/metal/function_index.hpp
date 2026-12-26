#pragma once

// The function index: what the runtime needs of a game's function it has translated before, without reading its SPIR-V.
//
// newFunctionWithName is asked for every shader of the game at every start, thousands in a large game, and the pipelines
// made of them are in the driver's cache. Up to 0.4.14 each call read the shader's SPIR-V from the disk cache, hashed and
// scanned it and made a VkShaderModule of it, only to learn which inputs it has (ShaderFacts) and the name the driver
// knows it by (VK_EXT_shader_module_identifier), and dropped it all again: 904 MiB for the 10 324 functions of RoboCop. Now
// those few numbers are kept here, one record per function. The words are read when the driver has to compile.
//
// One file per driver (its identifier algorithm) and translation variant, in the shader cache's folder: it goes when the
// translator changes, as the words do. Records are only ever appended; one that was cut off (the process was killed) is
// dropped with what follows it. No Vulkan here, so tests/test_metal_logic runs it on a PC.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "shader_facts.hpp"

namespace machlator::gfx::metal {

struct FunctionRecord {
    uint64_t key = 0;           // of the function (stage, name, AIR): its names in the disk cache and the PSO library
    uint64_t air_hash = 0;      // the first bytes of the library's own hash of it, against a key two functions share
    uint32_t air_bytes = 0;
    uint32_t spirv_words = 0;
    uint64_t spirv_hash = 0;
    uint64_t words_key = 0;     // the function whose disk cache entry holds the words: itself, or one with the same SPIR-V
    uint64_t pack_key = 0;      // particle kernels (metal_runtime_particles.hpp): the kind and the key in their file
    ShaderFacts facts;
    uint8_t stage = 0;          // ShaderStage
    uint8_t kind = 0;           // KernelKind
    uint8_t id_size = 0;
    uint8_t id[32] = {};        // the driver's identifier of the shader module
};
static_assert(std::is_trivially_copyable_v<FunctionRecord>);

class FunctionIndex {
public:
    // Raise when a record means something else: a change of kernel_kind (not part of the translator id), of the fields.
    static constexpr uint32_t kVersion = 2;  // 2: ShaderFacts::threadgroup_args

    ~FunctionIndex() { close(); }

    // Reads the file, making it when there is none or it is of another version.
    bool open(const std::string& path) {
        std::lock_guard lock(mtx_);
        close();
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) return false;
        struct stat st{};
        if (::fstat(fd_, &st) != 0) {
            close();
            return false;
        }
        std::vector<uint8_t> all(static_cast<size_t>(st.st_size));
        size_t got = 0;
        while (got < all.size()) {
            const ssize_t n = ::pread(fd_, all.data() + got, all.size() - got, static_cast<off_t>(got));
            if (n <= 0) break;
            got += static_cast<size_t>(n);
        }
        const Head mine;
        if (got >= sizeof(Head) && std::memcmp(all.data(), &mine, sizeof(Head)) == 0) {
            end_ = sizeof(Head);
            records_.reserve((got - sizeof(Head)) / sizeof(Entry) + 1024);
            for (; end_ + sizeof(Entry) <= got; end_ += sizeof(Entry)) {
                Entry e;
                std::memcpy(&e, all.data() + end_, sizeof(e));
                if (e.check != check_of(e)) break;
                FunctionRecord r;
                std::memcpy(&r, e.bytes, sizeof(r));
                records_[r.key] = r;
            }
            if (end_ == static_cast<uint64_t>(st.st_size) || ::ftruncate(fd_, static_cast<off_t>(end_)) == 0) return true;
        } else if (::ftruncate(fd_, 0) == 0 && ::pwrite(fd_, &mine, sizeof(mine), 0) == sizeof(mine)) {
            end_ = sizeof(mine);
            return true;
        }
        close();
        return false;
    }

    bool is_open() const {
        std::lock_guard lock(mtx_);
        return fd_ >= 0;
    }
    size_t size() const {
        std::lock_guard lock(mtx_);
        return records_.size();
    }

    // The record of the function with this key, hash and length of its AIR.
    bool find(uint64_t key, uint64_t air_hash, uint64_t air_bytes, FunctionRecord& out) const {
        std::lock_guard lock(mtx_);
        const auto it = records_.find(key);
        if (it == records_.end() || it->second.air_hash != air_hash || it->second.air_bytes != air_bytes) return false;
        out = it->second;
        return true;
    }

    // Keeps it for this run and the next ones; a function that is there already stays as it is. False = it could not be
    // written (it is known in this run all the same).
    bool add(const FunctionRecord& r) {
        Entry e;
        std::memcpy(e.bytes, &r, sizeof(r));
        e.check = check_of(e);
        std::lock_guard lock(mtx_);
        if (fd_ < 0 || !records_.emplace(r.key, r).second) return true;
        if (::pwrite(fd_, &e, sizeof(e), static_cast<off_t>(end_)) != static_cast<ssize_t>(sizeof(e))) {
            (void)!::ftruncate(fd_, static_cast<off_t>(end_));  // no room: what is there stays readable
            return false;
        }
        end_ += sizeof(e);
        return true;
    }

    template <typename F>
    void each(F&& f) const {
        std::lock_guard lock(mtx_);
        for (const auto& [key, r] : records_) f(r);
    }

private:
    struct Head {
        char magic[8] = {'M', 'L', 'R', 'F', 'N', 'I', 'D', 'X'};
        uint32_t version = kVersion;
        uint32_t record = sizeof(FunctionRecord);
    };
    static_assert(sizeof(Head) == 16);
    struct Entry {
        uint8_t bytes[sizeof(FunctionRecord)];
        uint64_t check;  // of the bytes
    };

    static uint64_t check_of(const Entry& e) {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (const uint8_t b : e.bytes) h = (h ^ b) * 0x100000001b3ULL;
        return h;
    }
    void close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        end_ = 0;
        records_.clear();
    }

    mutable std::mutex mtx_;
    int fd_ = -1;
    uint64_t end_ = 0;
    std::unordered_map<uint64_t, FunctionRecord> records_;
};

}  // namespace machlator::gfx::metal
