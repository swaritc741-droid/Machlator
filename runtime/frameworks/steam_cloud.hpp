#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace machlator::frameworks {

// Steam Cloud saves on Android, both ways (MACHLATOR_CLOUD_SAVES, set by the launcher for every start with Steam: "sync", or
// "off" when its Steam settings say so; "download" only brings them down, and so does MACHLATOR_CLOUD_UPLOAD=0, a debug switch
// up to 0.6.14 that a game's variables may still hold): the game's
// Auto-Cloud files, in the folders its Steam Cloud rules give them on macOS in the game's home. The rules come from the
// launcher (<data_dir>/steam_cloud_rules.vdf, appinfo "ufs" read through its own Steam session), the files go through
// Valve's client the game uses (the Cloud service's calls and ISteamHTTP).
// Before the game: what changed in the cloud only comes down, what changed here only goes up, what changed on both sides
// is the player's choice, and so is a file that was uploaded from here and is an older one in the cloud now. After the
// game: its changed and new saves go up. A copy is kept in <data_dir>/steam-cloud-backup before it is replaced on
// either side; without the cloud's copy, or with an incomplete listing from Steam, nothing goes up. Nothing is deleted.
// A game without such rules that has files in its cloud keeps them there itself (ISteamRemoteStorage; Slay the Spire 2,
// written by timyang2005, pull request 196): they are synced with the folder of the home that has files of their names, and
// Valve's own copy of them (MACHLATOR_STEAM_HOME, the Steam client's home) is kept the same. Only names the cloud or that
// copy has go up. On a new phone this begins with the second start: the first one makes the folder.
// Does nothing outside Steam mode, and nothing on other systems (the Linux build syncs in its host).
void steam_cloud_before_start(const std::string& data_dir);
// The game is over: its changed saves go up, once. Whoever calls it second waits for the first one's upload.
void steam_cloud_after_game();
// steam_cloud_after_game() is at work.
bool steam_cloud_uploading_after_game();
// The player does not wait: what is not up yet goes at the next start. Any thread; the upload ends soon after.
void steam_cloud_stop_upload();

// Files that changed both here and in the cloud since they last were the same (or differ at the first download): the
// player chooses on the game's start screen. The sink (the launcher, through JNI) gets one line of tab-separated
// numbers (files, first download 0/1, the cloud's newest time and bytes, the phone's newest time and bytes) and
// returns 0 for the cloud's copies, 1 for the phone's, -1 without an answer (then the phone's stay).
struct CloudChoiceInfo {
    size_t files = 0;
    bool first = false;
    uint64_t cloud_time = 0, cloud_bytes = 0, phone_time = 0, phone_bytes = 0;
};
using CloudChoiceSink = int (*)(const char* line);
void set_cloud_choice_sink(CloudChoiceSink sink);

// How far an upload is, for the screen: "<0 before the game, 1 after it>\t<file, from 1; 0: Steam is being asked; -1: over,
// before the game only>\t<files>". On the thread that uploads.
using CloudUploadSink = void (*)(const char* line);
void set_cloud_upload_sink(CloudUploadSink sink);

// The launcher restarts the Steam host (Valve's Android client) so it reads the Remote Storage files a sync just wrote;
// true when it is ready again. Only for games whose saves go through ISteamRemoteStorage; called before the game starts.
using CloudHostRefreshSink = bool (*)();
void set_cloud_host_refresh_sink(CloudHostRefreshSink sink);

}  // namespace machlator::frameworks
