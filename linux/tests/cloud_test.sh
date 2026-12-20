#!/bin/sh
# Steam Cloud sync of the game's home, the import of the Windows build's saves (linux/host/host_cloud.cpp) and the
# two-way sync of its Auto-Cloud files (host_autocloud.cpp), between two devices, against a stand-in steamclient.so
# (fake_steamclient.cpp) and an appinfo.vdf written by fake_appinfo.cpp. Runs natively with g++ or clang++; run it as a normal user (root reads any file).
#   sh linux/tests/cloud_test.sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
CXX=${CXX:-c++}
W=$(mktemp -d)
trap 'chmod -R u+rwx "$W"; rm -rf "$W"' EXIT
"$CXX" -std=c++20 -O1 -shared -fPIC -o "$W/steamclient.so" "$here/fake_steamclient.cpp"
"$CXX" -std=c++20 -O1 -Wall -Wextra -I"$here/../host" -o "$W/driver" "$here/cloud_driver.cpp" "$here/../host/host_cloud.cpp" \
    "$here/../host/host_autocloud.cpp" -ldl
"$CXX" -std=c++20 -O1 -Wall -Wextra -o "$W/fake_appinfo" "$here/fake_appinfo.cpp"
export MACHLATOR_STEAM_LIBDIR="$W" SteamAppId=1 FAKE_CLOUD_DIR="$W/cloud"
G="Library/Application Support/com.example.game"
failed=0
check() {  # description, condition
    if eval "$2"; then echo "ok    $1"; else echo "FAIL  $1"; failed=1; fi
}
reset() { rm -rf "$W/A" "$W/B" "$W/cloud"; mkdir -p "$W/cloud"; }
# One game session: device, Steam's state at the start and at the end (ok, no_user, read_fail, damaged, ...:
# FAKE_MODE in fake_steamclient.cpp), what the game does.
run() { "$W/driver" "$W/$1" "$2" "$3" "$4" 2>>"$W/log"; }

# A device that never took the cloud's copy must not replace it: another device's saves would be deleted with it.
for mode in no_user read_fail damaged; do
    reset
    run A ok ok "mkdir -p '$W/A/home/$G' && echo progress > '$W/A/home/$G/save.dat'"
    run B "$mode" ok "mkdir -p '$W/B/home/Library/Preferences' && echo prefs > '$W/B/home/Library/Preferences/p.plist'"
    run A ok ok true
    check "B starts with Steam '$mode': A keeps its save" "[ \"\$(cat '$W/A/home/$G/save.dat' 2>/dev/null)\" = progress ]"
    check "B starts with Steam '$mode': B's home is kept as a conflict file" "ls '$W/B' | grep -q cloud-conflict"
done

reset
run A ok ok "mkdir -p '$W/A/home/$G' && echo one > '$W/A/home/$G/save.dat'"
run B ok ok "echo two > '$W/B/home/$G/save.dat'"
run A ok ok true
check "a save made on B reaches A" "[ \"\$(cat '$W/A/home/$G/save.dat')\" = two ]"
check "A keeps a backup of its home before taking the cloud's copy" "[ -s '$W/A/cloud-backup.mlrcloud' ]"

run B ok ok "rm '$W/B/home/$G/save.dat' && echo x > '$W/B/home/$G/other.dat'"
run A ok ok true
check "a save deleted on B is deleted on A" "[ ! -e '$W/A/home/$G/save.dat' ] && [ -e '$W/A/home/$G/other.dat' ]"

before=$(cat "$W/cloud/machlator-home.mlrcloud" | cksum)
run A ok ok "echo y > '$W/A/home/$G/other.dat' && echo z > '$W/A/home/$G/locked.dat' && chmod 000 '$W/A/home/$G/locked.dat'"
check "a file that cannot be read stops the upload" "[ \"\$(cat '$W/cloud/machlator-home.mlrcloud' | cksum)\" = \"$before\" ]"
mkdir -p "$W/A/home/$G/slots" && echo s > "$W/A/home/$G/slots/slot1"
run A ok ok "chmod 644 '$W/A/home/$G/locked.dat' && chmod 444 '$W/A/home/$G/slots'"
chmod 755 "$W/A/home/$G/slots"
check "a folder whose files cannot be reached stops the upload" \
    "[ \"\$(cat '$W/cloud/machlator-home.mlrcloud' | cksum)\" = \"$before\" ]"
run A ok ok "mkdir -p '$W/A/home/Library/Caches/c' && chmod 000 '$W/A/home/Library/Caches/c'"
chmod 755 "$W/A/home/Library/Caches/c"
check "a folder that is never kept does not stop the upload, even unreadable" \
    "[ \"\$(cat '$W/cloud/machlator-home.mlrcloud' | cksum)\" != \"$before\" ]"

# The Windows build's saves Steam set aside go where the game's Steam Cloud rules for macOS put them, once.
reset
mkdir -p "$W/client/appcache"
"$W/fake_appinfo" "$W/client/appcache/appinfo.vdf"
ac="$W/client/userdata/22/1/ac"
mkdir -p "$ac/WinAppDataLocalLow/Team Cherry/Game/22/sub" "$ac/WinMyDocuments/My Games/Game/Saves/slot" \
    "$ac/WinAppDataRoaming/Escape"
echo one > "$ac/WinAppDataLocalLow/Team Cherry/Game/22/user1.dat"
echo nested > "$ac/WinAppDataLocalLow/Team Cherry/Game/22/sub/user2.dat"
echo log > "$ac/WinAppDataLocalLow/Team Cherry/Game/22/player.log"
echo feral > "$ac/WinMyDocuments/My Games/Game/Saves/slot/save"
echo out > "$ac/WinAppDataRoaming/Escape/x"
mkdir -p "$ac/WinAppDataLocal/Settings" "$ac/GameInstall/saves" "$ac/WinSavedGames/NoMac" "$ac/WinMyPictures" \
    "$ac/WinMyVideos/sub"
echo drifter > "$ac/WinMyPictures/game.sav"
echo unknown > "$ac/WinMyVideos/sub/u.sav"
echo cc > "$ac/WinAppDataLocal/cc.save"
echo cult > "$ac/GameInstall/saves/slot_0.json"
echo nomac > "$ac/WinSavedGames/NoMac/n.sav"
echo win > "$ac/WinAppDataLocal/Settings/settings.ini"
mkdir -p "$ac/../esc"
echo esc > "$ac/../esc/e"
U="$W/A/home/Library/Application Support/unity.Team-Cherry.Game/22"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A ok no_user "rm '$U/user1.dat'"
check "a save is taken by the rule's transform, its token filled in" "[ -e '$U' ] && [ ! -e '$U/user1.dat' ]"
check "a rule's pattern and recursion are kept" "[ ! -e '$U/player.log' ] && [ ! -e '$U/sub/user2.dat' ]"
check "Windows separators and a lower-case os are understood" \
    "[ \"\$(cat '$W/A/home/Library/Application Support/Feral/Game/Saves/slot/save')\" = feral ]"
check "a rule that would leave the home is skipped" "[ ! -e '$W/outside' ] && [ ! -e '$W/A/outside' ]"
check "a root that would leave Steam's folder is skipped" "[ ! -e '$W/A/home/rootesc' ]"
check "a save deleted in the first session stays deleted" "[ ! -e '$U/user1.dat' ]"
check "a path of \".\" is the root, addpath tokens filled in" \
    "[ \"\$(cat '$W/A/home/Library/Application Support/CrossCode/76561197960265750/cc.save')\" = cc ]"
check "a rule kept to Windows is left out" "! ls -R '$W/A/home' | grep -q settings.ini"
check "the install folder's saves go where the Mac override puts them (Steam's folder named in its own case)" \
    "[ \"\$(cat '$W/A/home/Library/Application Support/Massive Monster/Cult/saves/slot_0.json')\" = cult ]"
check "a root the game gives no Mac place is left out" "! ls -R '$W/A/home' | grep -q n.sav"
check "an empty find puts the root's files in the folder it names" \
    "[ \"\$(cat '$W/A/home/Library/Application Support/com.example.Drifter/game.sav')\" = drifter ]"
check "an empty find with a path below the root is left out" "! ls -R '$W/A/home' | grep -q u.sav"
check "a done import says so" "[ \"\$(cat '$W/A/cloud.windows-import')\" = done ]"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "not imported again in a later session" "[ ! -e '$U/user1.dat' ]"

# Offline (no signed-in user) the import happens at the start, before the game makes saves of its own.
reset
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user \
    "[ -e '$U/user1.dat' ] && echo seen > '$W/A/seen'"
check "offline: imported at the start" "[ -e '$W/A/seen' ]"

# A home the game has used is left alone: its saves may be where the rules do not look.
reset
mkdir -p "$W/A/home/Library/Application Support/com.example.game"
echo mine > "$W/A/home/Library/Application Support/com.example.game/save"
: > "$W/log"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a home the game has used is left alone" "[ ! -e '$U' ] && [ ! -e '$W/A/cloud.windows-import' ]"
check "a home the game has used says how to take the Windows saves" "grep -q MACHLATOR_CLOUD_SAVES=import '$W/log'"

# The home cannot be kept: nothing is taken.
F="$W/A/home/Library/Application Support/Feral/Game/Saves/slot"
mkdir -p "$F"
echo mine > "$F/save"
chmod 555 "$W/A"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
chmod 755 "$W/A"
check "a home that cannot be kept is left as it is" \
    "[ \"\$(cat '$F/save')\" = mine ] && [ ! -e '$U' ] && [ ! -e '$W/A/cloud.windows-import' ]"

# A home with a folder that cannot be read cannot be kept whole: nothing is taken.
chmod 311 "$F"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
chmod 755 "$F"
check "a home with a folder that cannot be read is left as it is" \
    "[ \"\$(cat '$F/save')\" = mine ] && ! ls '$W/A' | grep -q windows-import"

# Asked for (MACHLATOR_CLOUD_SAVES=import), the Windows saves are taken into a used home over its own, once, the
# home kept first.
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "asked for, the Windows saves replace the home's" "[ \"\$(cat '$F/save')\" = feral ] && [ -e '$U/user1.dat' ]"
check "asked for, the home is kept first" "grep -aq mine \"\$(ls -d '$W/A'/windows-import-backup-*.mlrcloud)\""
check "a forced import says so" "[ \"\$(cat '$W/A/cloud.windows-import')\" = forced ]"
echo later > "$F/save"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "asked for, taken once" "[ \"\$(cat '$F/save')\" = later ]"
: > "$W/log"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "no word of the Windows saves once they were taken" "! grep -q MACHLATOR_CLOUD_SAVES=import '$W/log'"
rm "$W/A/cloud.windows-import"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "taken again once asked again, every home kept under its own name" \
    "[ \"\$(cat '$F/save')\" = feral ] && [ \"\$(ls '$W/A' | grep -c windows-import-backup)\" = 2 ]"

# A forced import is not repeated when a copy failed: it would replace what the game saved since.
reset
mkdir -p "$F/save" "$W/A/home/Library/Application Support/com.example.game"
echo mine > "$W/A/home/Library/Application Support/com.example.game/save"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user \
    "echo progress > '$U/user1.dat'"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a forced import with a failed copy is not repeated" \
    "[ \"\$(cat '$U/user1.dat')\" = progress ] && [ \"\$(ls '$W/A' | grep -c windows-import-backup)\" = 1 ]"

# Asked for after the import at the first start: taken over what the game saved since.
reset
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user "echo progress > '$U/user1.dat'"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "asked for after a done import, taken again" \
    "[ \"\$(cat '$U/user1.dat')\" = one ] && [ \"\$(cat '$W/A/cloud.windows-import')\" = forced ]"

# Asked for into a home the game has not used: nothing to keep.
reset
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "asked for into an unused home, nothing kept" "[ -e '$U/user1.dat' ] && ! ls '$W/A' | grep -q windows-import-backup"

# An import tried again keeps a save the game made meanwhile under the same name.
reset
mkdir -p "$W/A/home/Library/Application Support/Feral/Game/Saves/slot"
echo mine > "$W/A/home/Library/Application Support/Feral/Game/Saves/slot/save"
echo retry > "$W/A/cloud.windows-import"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a save the home has is kept, the rest taken" \
    "[ \"\$(cat '$W/A/home/Library/Application Support/Feral/Game/Saves/slot/save')\" = mine ] && [ -e '$U/user1.dat' ]"

# An import whose copies failed (a full disk, a folder it may not write) is tried again at the next start.
reset
mkdir -p "$W/A/home/Library/Application Support"
chmod 555 "$W/A/home/Library/Application Support"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
chmod 755 "$W/A/home/Library/Application Support"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a failed import is tried again" "[ -e '$U/user1.dat' ]"

# A failed import is not tried again when the game ends: the game may have made its saves elsewhere meanwhile.
reset
chmod 000 "$ac/WinAppDataLocalLow/Team Cherry/Game/22/user1.dat"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user \
    "chmod 644 '$ac/WinAppDataLocalLow/Team Cherry/Game/22/user1.dat'"
check "a failed import waits for the next start" \
    "[ ! -e '$U/user1.dat' ] && [ \"\$(cat '$W/A/cloud.windows-import')\" = retry ]"

# Steam's copy that cannot be listed (so its folders' own spelling is unknown) keeps the import open.
reset
chmod 311 "$ac"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
chmod 755 "$ac"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a copy that could not be listed is tried again" \
    "[ \"\$(cat '$W/A/home/Library/Application Support/Massive Monster/Cult/saves/slot_0.json' 2>/dev/null)\" = cult ]"

# A home that was kept in the cloud is the game's own, even if it is empty here.
reset
mkdir -p "$W/A"
echo 1234 > "$W/A/cloud.state"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a home once kept in the cloud is left alone" "[ ! -e '$U' ]"

# An appinfo.vdf that cannot be read takes nothing and leaves no import open.
reset
mkdir -p "$W/client2/appcache"
ln -sfn "$W/client/userdata" "$W/client2/userdata"
head -c 300 /dev/urandom > "$W/client2/appcache/appinfo.vdf"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client2" run A no_user no_user true
check "an unreadable appinfo.vdf takes nothing" "[ ! -e '$U' ] && [ ! -e '$W/A/cloud.windows-import' ]"

# Online, the home with a failed copy goes up at the end of the session; the copy is still tried again, and it leaves
# no part of the file behind.
reset
chmod 000 "$ac/WinAppDataLocalLow/Team Cherry/Game/22/user1.dat"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A ok ok true
chmod 644 "$ac/WinAppDataLocalLow/Team Cherry/Game/22/user1.dat"
check "a failed copy leaves nothing behind" "[ -e '$W/cloud/machlator-home.mlrcloud' ] && ! ls '$U' | grep -q user1"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A ok ok true
check "a failed import is tried again after the home went up" "[ \"\$(cat '$U/user1.dat')\" = one ]"

# A copy cut short (the process killed during the import, which had marked itself to be tried again) is not taken for
# the game's save, and the import goes on.
reset
mkdir -p "$U"
echo cut > "$U/user1.dat.mlrcloud-part"
echo retry > "$W/A/cloud.windows-import"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a copy cut short is made again" "[ \"\$(cat '$U/user1.dat')\" = one ] && [ ! -e '$U/user1.dat.mlrcloud-part' ]"

# A folder of the Windows saves that cannot be read keeps the import open.
reset
chmod 000 "$ac/WinMyDocuments/My Games/Game/Saves/slot"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
chmod 755 "$ac/WinMyDocuments/My Games/Game/Saves/slot"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "a folder that could not be read is tried again" \
    "[ -e '$W/A/home/Library/Application Support/Feral/Game/Saves/slot/save' ]"

# Only what the rules declare for macOS: a Unity game's folders the rules do not name, and files a rule keeps to
# Windows, stay out of the home even where the Mac build has a folder of the same name.
reset
rm -rf "$ac"
mkdir -p "$ac/WinAppDataLocalLow/Co/P1" "$ac/WinAppDataLocal/Settings" "$W/A/home/Library/Application Support/Co/P1" \
    "$W/A/home/Library/Application Support/CrossCode/76561197960265750/Settings"
echo a > "$ac/WinAppDataLocalLow/Co/P1/s.dat"
echo win > "$ac/WinAppDataLocal/Settings/settings.ini"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "undeclared folders and Windows-only files are not taken, and no import is left open" \
    "! ls -R '$W/A/home' | grep -qE 's.dat|settings.ini' && [ ! -e '$W/A/cloud.windows-import' ]"

echo mine > "$W/A/home/Library/Application Support/Co/P1/mine.dat"
MACHLATOR_CLOUD_SAVES=import STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run A no_user no_user true
check "asked for with nothing to take, nothing kept or marked" \
    "! ls '$W/A' | grep -qE 'windows-import'"

# Saves Steam set aside under userdata/0 name the account Steam was last signed in with; a newer copy without files
# does not hide them.
reset
mkdir -p "$W/client3/appcache" "$W/client3/userdata/0/1" "$W/client3/userdata/22/config" "$W/client3/userdata/22/1/ac"
cp "$W/client/appcache/appinfo.vdf" "$W/client3/appcache/"
mkdir -p "$W/client3/userdata/0/1/ac/WinAppDataLocalLow/Team Cherry/Game/22"
echo zero > "$W/client3/userdata/0/1/ac/WinAppDataLocalLow/Team Cherry/Game/22/user1.dat"
touch "$W/client3/userdata/22/config/localconfig.vdf"
mkdir -p "$W/client3/userdata/junk/config"
touch -d '1 hour' "$W/client3/userdata/junk/config/localconfig.vdf"
touch -d '1 hour ago' "$W/client3/userdata/0/1/ac"
mkdir -p "$W/client3/userdata/22 (copy)/1/ac/WinAppDataLocalLow/Team Cherry/Game/22 (copy)"
echo copy > "$W/client3/userdata/22 (copy)/1/ac/WinAppDataLocalLow/Team Cherry/Game/22 (copy)/user1.dat"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client3" run A no_user no_user true
check "saves set aside under userdata/0 are the signed-in account's, other folders' copies left out" "[ \"\$(cat '$U/user1.dat' 2>/dev/null)\" = zero ]"

# A copy whose only saves are in a folder that cannot be read is not taken for empty: the import is tried again.
reset
chmod 000 "$W/client3/userdata/0/1/ac/WinAppDataLocalLow/Team Cherry/Game"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client3" run A no_user no_user \
    "mkdir -p '$W/A/home/Library/Application Support/com.example.game' && echo mine > '$W/A/home/Library/Application Support/com.example.game/save'"
chmod 755 "$W/client3/userdata/0/1/ac/WinAppDataLocalLow/Team Cherry/Game"
STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client3" run A no_user no_user true
check "a copy that could not be read is tried again" "[ \"\$(cat '$U/user1.dat' 2>/dev/null)\" = zero ]"

# --- two-way sync of the game's Auto-Cloud files with its Steam Cloud (host_autocloud.cpp) ----------------------------
export FAKE_ACCOUNT=22
rm -rf "$W/client/userdata"
CL="$W/cloud/auto/%WinAppDataLocalLow%Team Cherry/Game/22"
F2="$W/A/home/Library/Application Support/Feral/Game/Saves"
CF="$W/cloud/auto/%WinMyDocuments%My Games/Game/Saves"
two() { MACHLATOR_CLOUD_SAVES=sync STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run "$@"; }
synced() { STEAM_COMPAT_CLIENT_INSTALL_PATH="$W/client" run "$@"; }
reset2() { reset; mkdir -p "$CL"; : > "$W/log"; }
is() { [ "$(cat "$1" 2>/dev/null)" = "$2" ]; }

reset2
echo pc > "$CL/user1.dat"
touch -d @1700000000 "$CL/user1.dat"
two A ok ok true
check "two-way: a PC save comes down where the Mac rules put it" "is '$U/user1.dat' pc && [ -e '$W/A/cloud.autocloud' ]"
check "two-way: a download keeps the cloud's time" "[ \"\$(stat -c %Y '$U/user1.dat')\" = 1700000000 ]"
check "two-way: Steam's HTTP client is asked to fail a transfer after 60 s without a byte moving" "is '$W/cloud/stall' 60"
synced A ok ok "echo mac > '$U/user1.dat' && touch -d @1700000100 '$U/user1.dat'"
check "two-way: sticky without the switch; a save changed here goes up" "is '$CL/user1.dat' mac"
check "two-way: an upload has the file's time and the rule's systems" \
    "grep -q 'user1.dat platforms 4294967295 time 1700000100' '$W/cloud/calls'"
check "two-way: the home's archive is not used" "[ ! -e '$W/cloud/machlator-home.mlrcloud' ]"
echo pc2 > "$CL/user1.dat"
synced A ok ok true
check "two-way: a save changed in the cloud comes down" "is '$U/user1.dat' pc2"

echo pc3 > "$CL/user1.dat"
echo mac3 > "$U/user1.dat"
echo new > "$U/user3.dat"
synced A ok ok true
check "two-way: changed on both sides, the cloud's copy is taken" "is '$U/user1.dat' pc3"
check "two-way: changed on both sides, this copy is kept in the data folder" \
    "grep -rqx mac3 '$W/A/windows-cloud-conflicts'"
check "two-way: a conflict does not hold back the folder's other files" "is '$CL/user3.dat' new && [ -e '$U/user3.dat' ]"
synced A ok ok "echo mac4 > '$U/user1.dat' && echo pc4 > '$CL/user1.dat'"
check "two-way: a conflict at exit is left as it is" "is '$CL/user1.dat' pc4 && is '$U/user1.dat' mac4"
synced A ok ok true
check "two-way: ... and taken at the next start" "is '$U/user1.dat' pc4 && grep -rqx mac4 '$W/A/windows-cloud-conflicts'"

rm "$U/user3.dat"
synced A ok ok true
check "two-way: deleted here, stays deleted, and the cloud's copy stays" "[ ! -e '$U/user3.dat' ] && [ -e '$CL/user3.dat' ]"
echo pc5 > "$CL/user3.dat"
synced A ok ok true
check "two-way: deleted here, then changed in the cloud: comes down" "is '$U/user3.dat' pc5"
rm "$CL/user3.dat"
: > "$W/cloud/calls"
synced A ok ok true
check "two-way: deleted in the cloud, stays here and is not uploaded again" \
    "[ -e '$U/user3.dat' ] && [ ! -e '$CL/user3.dat' ] && ! grep -q user3 '$W/cloud/calls'"
echo mac6 > "$U/user3.dat"
synced A ok ok true
check "two-way: deleted in the cloud, then changed here: goes up" "is '$CL/user3.dat' mac6"
rm "$U/user3.dat" "$CL/user3.dat"
synced A ok ok true
check "two-way: gone on both sides, forgotten" "! grep -q user3 '$W/A/cloud.autocloud'"

mkdir -p "$F2/slot" "$CF/SLOT"
echo pc > "$CF/SLOT/Save2"
synced A ok ok true
check "two-way: a download goes into the folder as it is spelled here" "is '$F2/slot/Save2' pc && [ ! -e '$F2/SLOT' ]"
: > "$W/cloud/calls"
synced A ok ok "echo mac > '$F2/slot/Save2'"
check "two-way: an upload keeps the cloud's spelling" \
    "grep -q 'file %WinMyDocuments%My Games/Game/Saves/SLOT/Save2 ' '$W/cloud/calls' && is '$CF/SLOT/Save2' mac"

for mode in enum_fail short_page dotdot; do
    echo "cloud-$mode" > "$CL/user1.dat"
    synced A "$mode" "$mode" "echo here-$mode > '$U/user2.dat'"
    check "two-way: $mode, nothing synced" "! is '$U/user1.dat' cloud-$mode && [ ! -e '$CL/user2.dat' ]"
done
chmod 000 "$F2/slot"
synced A ok ok true
chmod 755 "$F2/slot"
check "two-way: a folder of the rules that cannot be read stops the sync" "! is '$U/user1.dat' cloud-dotdot"
synced A ok ok true
check "two-way: then it syncs" "is '$U/user1.dat' cloud-dotdot && is '$CL/user2.dat' here-dotdot"

: > "$W/cloud/calls"
synced A ok kill_after_commit "echo k1 > '$U/user1.dat' && echo k2 > '$U/user2.dat'" || true
check "two-way: killed after one of two commits" "[ \"\$(grep -c ^commit '$W/cloud/calls')\" = 1 ]"
synced A ok ok true
check "two-way: the next sync uploads the rest" "is '$CL/user1.dat' k1 && is '$CL/user2.dat' k2"

: > "$W/cloud/calls"
synced A ok refuse_first "echo r1 > '$U/user1.dat' && echo r2 > '$U/user2.dat'"
check "two-way: a file Steam refuses does not hold back the next" "! is '$CL/user1.dat' r1 && is '$CL/user2.dat' r2"
synced A ok ok true
check "two-way: ... and goes up at the next sync" "is '$CL/user1.dat' r1"
FAKE_QUIT=0 synced A ok ok "echo q1 > '$U/user1.dat'"
check "two-way: after Steam's Stop, an upload that fits the time left is made" "is '$CL/user1.dat' q1"
: > "$W/log"
FAKE_QUIT=10 synced A ok ok "echo q2 > '$U/user1.dat'"
check "two-way: once the time after Steam's Stop is up, nothing is tried" \
    "is '$CL/user1.dat' q1 && grep -q 'no time left after Steam' '$W/log'"
synced A ok ok true
synced A ok busy "echo b1 > '$U/user1.dat'"
check "two-way: an upload that cannot begin (108) is left" "! is '$CL/user1.dat' b1"
synced A ok ok true
check "two-way: ... and done at the next sync" "is '$CL/user1.dat' b1"
FAKE_FREE=1 synced A ok ok "echo too-large > '$U/user1.dat'"
check "two-way: files that do not fit the cloud are not uploaded" "is '$CL/user1.dat' b1 && grep -q 'do not fit' '$W/log'"
synced A ok ok true

echo pc8 > "$CL/user1.dat"
echo pc8b > "$CL/user2.dat"
synced A corrupt_second get_fail true
check "two-way: a damaged download is not taken, nor the rest of its folder" \
    "! is '$U/user1.dat' pc8 && ! is '$U/user2.dat' pc8b && [ ! -e '$W/A/windows-cloud-staging' ]"
synced A get_fail get_fail true
check "two-way: a failed download is not taken" "! is '$U/user1.dat' pc8"
synced A ok ok true
check "two-way: ... and taken at the next sync" "is '$U/user1.dat' pc8 && is '$U/user2.dat' pc8b"

synced A no_user cloud_off "echo off > '$U/user1.dat'"
check "two-way: offline, nothing synced" "is '$CL/user1.dat' pc8"
synced A ok ok true
check "two-way: ... and synced at the next online start" "is '$CL/user1.dat' off"
: > "$W/log"
FAKE_ACCOUNT=23 synced A ok ok "echo other > '$U/user1.dat'"
check "two-way: another account's cloud is not touched" "is '$CL/user1.dat' off && grep -q 'another Steam account' '$W/log'"
echo off > "$U/user1.dat"

: > "$W/log"
mkdir -p "$W/A/home/Library/Preferences" "$W/cloud/auto/%WinMyMusic%Over"
echo p > "$W/A/home/Library/Preferences/p.plist"
echo s > "$W/cloud/auto/%WinMyMusic%Over/slot9.bin"
echo s > "$W/cloud/auto/%WinMyMusic%Over/a.sav"
MACHLATOR_CLOUD_SAVES=import synced A ok ok true
check "two-way: the import switch is not used, and says so" \
    "grep -q 'MACHLATOR_CLOUD_SAVES=import is not used' '$W/log' && [ ! -e '$W/A/cloud.windows-import' ]"
check "two-way: files outside the rules are counted" "grep -q 'outside the game.s Steam Cloud rules' '$W/log'"
check "two-way: a rule sharing files with another is left out" \
    "grep -q 'shares files' '$W/log' && is '$W/A/home/Library/Application Support/Over/a.sav' s && ! ls -R '$W/A/home' | grep -q slot9"

# Entering: the home's archive first; the saves only here are kept here until the game changes them.
reset2
synced A ok ok "mkdir -p '$U' && echo a-save > '$U/user7.dat'"
UB="$W/B/home/Library/Application Support/unity.Team-Cherry.Game/22"
: > "$W/cloud/calls"
two B ok ok true
check "two-way: entering takes the home's archive first" "is '$UB/user7.dat' a-save"
check "two-way: a save only here at entry is not uploaded as it is" \
    "[ ! -e '$CL/user7.dat' ] && ! grep -q user7 '$W/cloud/calls' && grep -q user7 '$W/B/cloud.autocloud'"
synced B ok ok "echo b-save > '$UB/user7.dat'"
check "two-way: ... and goes up once changed" "is '$CL/user7.dat' b-save"
reset2
mkdir -p "$U"
echo only-here > "$U/user8.dat"
two A ok ok true
echo pc-made > "$CL/user8.dat"
synced A ok ok true
check "two-way: a save that was only here at entry, then made in the cloud too, is a conflict: neither is lost" \
    "is '$U/user8.dat' pc-made && grep -rqx only-here '$W/A/windows-cloud-conflicts'"

reset2
mkdir -p "$U"
echo mine > "$U/user1.dat"
echo theirs > "$CL/user1.dat"
two A ok ok true
check "two-way: entering with a save made on both sides, the cloud's taken and this kept" \
    "is '$U/user1.dat' theirs && grep -rqx mine '$W/A/windows-cloud-conflicts'"
echo mine2 > "$U/user1.dat"
echo theirs2 > "$CL/user1.dat"
MACHLATOR_SYNC_RESOLVE=local synced A ok ok true
check "two-way, MACHLATOR_SYNC_RESOLVE=local: a conflict uploads this copy and keeps the cloud's" \
    "is '$U/user1.dat' mine2 && is '$CL/user1.dat' mine2 && grep -rqx theirs2 '$W/A/windows-cloud-conflicts'"
reset2
mkdir -p "$U"
echo mine > "$U/user1.dat"
echo theirs > "$CL/user1.dat"
MACHLATOR_SYNC_RESOLVE=local two A ok ok true
check "two-way, MACHLATOR_SYNC_RESOLVE=local: entering keeps this device's copy" \
    "[ -e '$W/A/cloud.autocloud' ] && is '$CL/user1.dat' mine && grep -rqx theirs '$W/A/windows-cloud-conflicts'"
reset2
two A no_user no_user true
check "two-way: not entered offline" "[ ! -e '$W/A/cloud.autocloud' ]"
MACHLATOR_CLOUD_SAVES=bogus synced A no_user no_user true
check "an unknown MACHLATOR_CLOUD_SAVES is said so" "grep -q 'MACHLATOR_CLOUD_SAVES=bogus is not known' '$W/log'"
mkdir -p "$U"
echo mine3 > "$U/user1.dat"
echo theirs3 > "$CL/user1.dat"
MACHLATOR_SYNC_RESOLVE=bogus two A ok ok true
check "an unknown MACHLATOR_SYNC_RESOLVE takes the cloud's copy, and is said so" \
    "is '$U/user1.dat' theirs3 && grep -q 'MACHLATOR_SYNC_RESOLVE=bogus is not known' '$W/log'"

# Entering: the Windows build's saves Steam set aside on this device for this account (a Proton session that never
# reached the cloud) count as made here; later syncs do not read them again.
reset2
acw="$W/client/userdata/22/1/ac/WinAppDataLocalLow/Team Cherry/Game/22"
mkdir -p "$acw" "$U"
echo offline-pc > "$acw/user4.dat"
echo old-pc > "$acw/user1.dat"
echo cloud-pc > "$CL/user1.dat"
echo pc-ac > "$acw/user2.dat"
echo mac > "$U/user2.dat"
two A ok ok true
check "entering: a Windows save the cloud lacks goes up" "is '$CL/user4.dat' offline-pc && is '$U/user4.dat' offline-pc"
check "entering: a Windows save that differs from the cloud's is a conflict" \
    "is '$U/user1.dat' cloud-pc && grep -rqx old-pc '$W/A/windows-cloud-conflicts'"
check "entering: the home's own file of the name is kept, and stays here" "is '$U/user2.dat' mac && [ ! -e '$CL/user2.dat' ]"
echo newer > "$acw/user5.dat"
synced A ok ok true
check "after entering, Steam's copy is not read again" "[ ! -e '$U/user5.dat' ]"
# A home whose folder or file is spelled in another case gets no twin (the game's own folder would stop syncing).
reset2
UL="$W/A/home/Library/Application Support/unity.team-cherry.game/22"
mkdir -p "$UL"
echo mine > "$UL/User1.dat"
echo pc-ac > "$acw/user1.dat"
two A ok ok true
check "entering: Steam's copy goes into the home's own spelling of the folder and file, no twins" \
    "[ ! -e '$U' ] && is '$UL/User1.dat' mine && is '$UL/user4.dat' offline-pc && [ ! -e '$UL/user1.dat' ]"
synced A ok ok "echo mine2 > '$UL/User1.dat'"
check "entering: ... and the game's own folder still syncs" "is '$CL/User1.dat' mine2"
reset2
rm -rf "$W/client/userdata"
mkdir -p "$W/client/userdata/23/1/ac/WinAppDataLocalLow/Team Cherry/Game/23"
echo other > "$W/client/userdata/23/1/ac/WinAppDataLocalLow/Team Cherry/Game/23/user6.dat"
two A ok ok true
check "entering: another account's copy is not taken" "! ls -R '$W/A/home' '$W/cloud/auto' 2>/dev/null | grep -q user6"
rm -rf "$W/client/userdata"

[ "$failed" = 0 ] || { echo "--- log"; cat "$W/log"; exit 1; }
