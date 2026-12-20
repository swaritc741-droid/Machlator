#pragma once

// Shared by the home's archive and the Windows saves' import (host_cloud.cpp) and the two-way sync of the game's Steam
// Auto-Cloud files (host_autocloud.cpp).

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

namespace machlator::linux_host::cloud_detail {

namespace fs = std::filesystem;

constexpr uint32_t kAllPlatforms = 0xffffffffu;

// A Steam Cloud rule of the game for macOS: its files are under the Windows root `root` at `from` (the cloud names them
// "%<root>%<from>/<file>"), and in the Mac home at `mac`; `pattern` (a file name pattern) and `recursive` as in the
// rule. `platforms`: the systems the rule is for, as Steam's mask (Windows 1, macOS 2, Linux 4; every one:
// kAllPlatforms).
struct CloudRule {
    std::string root, from, mac, pattern;
    bool recursive;
    uint32_t platforms;
};

void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
bool safe_rel(const std::string& rel);
bool unreadable(const std::error_code& ec);
std::string cloud_saves_mode();
bool write_file(const std::string& path, const std::vector<uint8_t>& data);
bool cloud_rules(const fs::path& client, uint32_t appid, const std::string& account, std::vector<CloudRule>& out);

// How the Windows build's saves are taken: only where the home has no file of the name, all of them over the home's
// (the player asked for them, MACHLATOR_CLOUD_SAVES=import), or none, only looking whether there are any.
enum class Take { kNew, kOver, kLook };
std::string account_of(const fs::path& client, const fs::path& user);
fs::path windows_saves_folder(const fs::path& client, const std::string& app);
bool has_files(const fs::path& dir);
fs::path resolve(const fs::path& home, const std::string& rel);
bool import_by_cloud_rules(const fs::path& home, const fs::path& client, const std::string& app, const fs::path& user,
                           Take take, bool& failed);

// Before the game starts: true when the data folder syncs the game's Auto-Cloud files two-way (it has cloud.autocloud),
// then synced, or enters that mode now (MACHLATOR_CLOUD_SAVES=sync; `archive_pull` runs first, so the saves another
// device kept in the home's archive are compared too). The home's archive and the Windows saves' import are not used by
// a data folder that syncs two-way.
bool autocloud_start(const std::string& data_dir, const std::function<void()>& archive_pull);
// When the game has ended: true when the data folder syncs two-way, then synced.
bool autocloud_finish(const std::string& data_dir);

}  // namespace machlator::linux_host::cloud_detail
