#pragma once

#include <string>

namespace machlator::linux_host {

// Steam Cloud for the game's Mac home (<data>/home: saves, preferences, application support), as one file of the game's
// own Steam Cloud. Steam's Linux client cannot sync a Mac game's Auto-Cloud files when the game runs through a
// compatibility tool (it skips every rule with a macOS root override), so the runtime keeps the home in the cloud
// itself, through ISteamRemoteStorage: every device that runs the game this way gets the same home.
//
// cloud_pull before the game starts: the cloud's copy replaces the home when it changed elsewhere since this device last
// synced (a home that changed here too is kept as cloud-conflict-<time>.mlrcloud next to it). cloud_push when the game
// has ended (run_game returned, the game called exit(), or Steam's stop timed out; once): the home goes up when it
// changed. Nothing is synced without a signed-in Steam client (MACHLATOR_STEAM_LIBDIR, SteamAppId) or with Steam Cloud
// off for the account or the game (as in Steam's offline mode). Once, into a home the game has not used yet, saves of
// the game's Windows build that Steam set aside when the game moved from Proton to this tool go where its Steam Cloud
// rules place them on macOS, online or not, and again at every start after a copy failed (host_cloud.cpp,
// import_windows_saves): a game played through Proton on this device before keeps its progress. Into a used home only
// when asked (MACHLATOR_CLOUD_SAVES=import), once.
//
// A game can instead sync its Steam Auto-Cloud files two-way with the cloud, where its rules place them on macOS, as
// Steam's Mac client would: the Windows build's saves come down, and the Mac build's go up for it
// (host_autocloud.cpp). MACHLATOR_CLOUD_SAVES=sync in the launch options turns it on for a game, once and for good
// (until <data>/cloud.autocloud is deleted); the home's archive and the import are then not used. A file changed on
// both sides takes the cloud's copy, or with MACHLATOR_SYNC_RESOLVE=local keeps this one; the other copy is kept in
// <data>/windows-cloud-conflicts.
void cloud_pull(const std::string& data_dir);
void cloud_push();
// Steam's Stop came (async-signal-safe): what is synced at exit has to fit the 10 s the process has left.
void cloud_quit_requested();

}  // namespace machlator::linux_host
