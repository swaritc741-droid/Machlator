// Which recorded pipelines a driver did not come back from.
//
// The PSO library is filled on any driver, and before the game starts its pipelines are built on the one in use. Where that
// one's compiler dies of a pipeline or never ends, every start would come to the same place and none to the game (Resident
// Evil Village on a Mali-G68, 2026-12-22: 2096 pipelines recorded on other drivers; on a new one the first start stood still
// at pipeline 186, the second ended with a SIGSEGV in the driver after half a second). So each pipeline is noted before the
// driver gets it and after ("+<its line>", "-<its line>"), in a file next to the driver's cache. One that was begun and not
// ended is left to the game from then on, which asks for it only when it needs it. The same is written when the player ends the
// program meanwhile: that costs the few pipelines in work their place in the start.
//
// Several lines can be one pipeline to the driver: other functions, the same shaders and state. The kind they share is noted
// with the line ("S <kind>"); else each of them would cost a start of its own.
//
// No Vulkan here: tests/test_metal_logic/begun_pipelines_test.cpp runs it on a PC.
#pragma once

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

namespace machlator::gfx::metal {

class BegunPipelines {
public:
    // An empty path: nothing is noted, nothing left out. The file is written from the first begin() on.
    explicit BegunPipelines(std::string path) : path_(std::move(path)) {
        FILE* f = path_.empty() ? nullptr : std::fopen(path_.c_str(), "r");
        if (!f) return;
        char line[2100];  // a sign and a line of states.txt
        while (std::fgets(line, sizeof(line), f)) {
            const std::string name(line + 1, std::strcspn(line + 1, "\r\n"));
            if (line[0] == '+' && !name.empty()) not_ended_.insert(name);
            if (line[0] == '-') not_ended_.erase(name);
        }
        std::fclose(f);
    }
    ~BegunPipelines() {
        if (f_) std::fclose(f_);
    }
    BegunPipelines(const BegunPipelines&) = delete;
    BegunPipelines& operator=(const BegunPipelines&) = delete;

    // By an earlier run.
    bool left_out(const std::string& name) const { return not_ended_.count(name) != 0; }

    // Any thread. `kind`: what the driver tells it by, "" = not known.
    void begin(const std::string& name, const std::string& kind = {}) { note('+', name, kind); }
    void end(const std::string& name, const std::string& kind = {}) { note('-', name, kind); }
    // An earlier run did not come back from one of this kind: `name` is not to be built, and is left out from now on.
    bool leave_out_kind(const std::string& name, const std::string& kind) {
        if (kind.empty() || !left_out(kKind + kind)) return false;
        note('+', name, {});
        return true;
    }

private:
    static constexpr const char* kKind = "S ";
    void note(char what, const std::string& name, const std::string& kind) {
        std::string lines = what + name + '\n';
        if (!kind.empty()) lines += what + (kKind + kind) + '\n';
        std::lock_guard lock(mtx_);
        if (path_.empty() || (!f_ && !open_locked())) return;
        std::fputs(lines.c_str(), f_);
        std::fflush(f_);  // the process may not live to the next line
    }
    // Anew, with nothing but what is left out: under another name until that is in it.
    bool open_locked() {
        const std::string tmp = path_ + ".tmp";
        f_ = std::fopen(tmp.c_str(), "w");
        if (!f_) return false;
        for (const std::string& name : not_ended_) std::fprintf(f_, "+%s\n", name.c_str());
        if (std::fflush(f_) == 0 && std::rename(tmp.c_str(), path_.c_str()) == 0) return true;
        std::fclose(f_);
        f_ = nullptr;
        std::remove(tmp.c_str());
        path_.clear();  // no room: this run notes nothing, the next one reads what is there
        return false;
    }

    std::string path_;
    std::unordered_set<std::string> not_ended_;
    std::mutex mtx_;
    FILE* f_ = nullptr;
};

}  // namespace machlator::gfx::metal
