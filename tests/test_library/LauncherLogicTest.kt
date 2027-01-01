// PC test of two Android-free pieces of the launcher (0.2.17):
//  - LaunchScript: a bundle's launch shell script read as data (executable, arguments, folder, variables);
//  - StoreInstalls: which store tab shows a game as installed, and the migration of entries from before store ids;
//  - LibraryIds (0.3.59): the library's key of a bundle, where two bundles of one installation have one bundle id.
// Run by tests/test_library/run_launcher_logic_test.py. The script samples are written for this test in the shapes such
// bootstraps take (a .NET / FNA one like ScourgeBringer's, a Unity-style one, a Godot-style one); no game file is used.

import com.K1rAQu.Machlator.AppRelease
import com.K1rAQu.Machlator.CarouselMath
import com.K1rAQu.Machlator.Control
import com.K1rAQu.Machlator.DriverCaches
import com.K1rAQu.Machlator.GameOption
import com.K1rAQu.Machlator.GameOptions
import com.K1rAQu.Machlator.GameProfiles
import com.K1rAQu.Machlator.Https
import com.K1rAQu.Machlator.RecordNames
import com.K1rAQu.Machlator.RecordedHudPlace
import com.K1rAQu.Machlator.LaunchScript
import com.K1rAQu.Machlator.LibraryIds
import com.K1rAQu.Machlator.LibraryOrder
import com.K1rAQu.Machlator.NfruFile
import com.K1rAQu.Machlator.NpuFiles
import com.K1rAQu.Machlator.NpuPacks
import com.K1rAQu.Machlator.NxNativeFiles
import com.K1rAQu.Machlator.PadGeometry
import com.K1rAQu.Machlator.CpuFeatures
import com.K1rAQu.Machlator.ProcessEnd
import com.K1rAQu.Machlator.RunRecord
import com.K1rAQu.Machlator.SteamCm
import com.K1rAQu.Machlator.SteamHostIdle
import com.K1rAQu.Machlator.SteamOffline
import com.K1rAQu.Machlator.StoreInstalls
import com.K1rAQu.Machlator.RunningGameNotice
import com.K1rAQu.Machlator.RuntimeVars
import com.K1rAQu.Machlator.TextTable
import com.K1rAQu.Machlator.str
import com.K1rAQu.Machlator.stringsLanguage

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private fun <T> eq(what: String, got: T, want: T) = check(what, got == want, "got <$got>, want <$want>")

/** The launcher's own languages (L10n.LANGUAGES, but for "System"), which run_launcher_logic_test.py reads there. */
private val L10N_TAGS = System.getProperty("launcher.languages").split(",").toTypedArray()

private val APP = "/storage/emulated/0/Games/Demo/Demo.app"
private val MACOS = "$APP/Contents/MacOS"

private fun parse(text: String, script: String = "$MACOS/Launch.sh") = LaunchScript.parse(text, script)

fun launchOptionsTests() {
    fun args(text: String) = LaunchScript.launchOptions(text).args
    eq("options: none", args("  \n "), emptyList<String>())
    eq("options: words", args("-windowed  -w 1280\n-nosound"), listOf("-windowed", "-w", "1280", "-nosound"))
    eq("options: quotes", args("-name \"My World\" -x='a b' \"\""), listOf("-name", "My World", "-x=a b", ""))
    eq("options: backslashes", args("a\\ b \"c\\\"d\" 'e\\f' \"g\\h\""), listOf("a b", "c\"d", "e\\f", "g\\h"))
    eq("options: an unclosed quote", args("-a \"b c"), listOf("-a", "b c"))
    val steam = LaunchScript.launchOptions("A=1 B=\"x y\" wrapper %command% -novid C=2")
    eq("options: %command% variables", steam.env, listOf("A=1", "B=x y"))
    eq("options: %command% arguments", steam.args, listOf("-novid", "C=2"))
    eq("options: NAME=value alone is an argument", args("C=2"), listOf("C=2"))
}

fun runtimeVarsTests() {
    eq("vars: a line added", RuntimeVars.with("A=1", "B", "2"), "A=1\nB=2")
    eq("vars: a line replaced", RuntimeVars.with("export B = 5\n\nA=1\nBB=3", "B", "2"), "A=1\nBB=3\nB=2")
    eq("vars: a line removed", RuntimeVars.with("A=1\nB=2\n# B=3\nword", "B", null), "A=1\n# B=3\nword")
    eq("vars: switches that are gone leave, the others and an own line stay",
        RuntimeVars.withoutGone("A=1\nexport MACHLATOR_KEEP_PIPELINES=1\nMACHLATOR_CLOUD_SAVES=off\nMACHLATOR_ICB_UNPACK=1"),
        "A=1\nMACHLATOR_CLOUD_SAVES=off")
    eq("vars: nothing gone, the text as it was", RuntimeVars.withoutGone("A=1\n\nMACHLATOR_ROW_LOADS=1\n"), "A=1\n\nMACHLATOR_ROW_LOADS=1\n")
    eq("switch: off by default, not set / set", listOf(null, "1").map { RuntimeVars.ticked(it, "1", false) }, listOf(false, true))
    eq("switch: on by default, not set / turned off / set to on by hand",
        listOf(null, "0", "1").map { RuntimeVars.ticked(it, "0", true) }, listOf(true, false, true))
    eq("switch: the line of a tick and of no tick, off by default",
        listOf(true, false).map { RuntimeVars.valueFor(it, "1", false) }, listOf("1", null))
    eq("switch: the line of a tick and of no tick, on by default",
        listOf(true, false).map { RuntimeVars.valueFor(it, "0", true) }, listOf(null, "0"))
    eq("switch: an emptied field (no line) is every default",
        listOf("1" to false, "0" to true, "off" to true).map { (v, on) ->
            RuntimeVars.ticked(null, v, on) }, listOf(false, true, true))
    eq("pad order of Windows: a converted game, two builds for the Mac, one with both parts, no Rewired, no folder", listOf(
        listOf("Assembly-CSharp.dll", "Rewired_CSharp.dll", "Rewired_Core.dll", "Rewired_Windows.dll", "Rewired_Windows_Functions.dll"),
        listOf("Rewired_Core.dll", "Rewired_OSX.dll"), listOf("Rewired_Core.dll", "Rewired_OSX_Lib.dll"),
        listOf("Rewired_Core.dll", "Rewired_Linux.dll", "Rewired_OSX.dll", "Rewired_Windows.dll"),
        listOf("Assembly-CSharp.dll", "Rewired_Windows.xml"), emptyList()).map { RuntimeVars.windowsRewired(it) },
        listOf(true, false, false, false, false, false))
    fun moved(text: String, profile: Boolean = false) = RuntimeVars.moveOut(text, profile).let { it.text to it.textureSide }
    eq("vars: the old switches leave the field",
        moved("MACHLATOR_TEXTURE_MAX=256\nMACHLATOR_SPARSE_HEAPS=1\nMACHLATOR_DRIVER_HEAP=1"), "MACHLATOR_SPARSE_HEAPS=1" to 256)
    eq("vars: the last of two lines counts", moved("MACHLATOR_TEXTURE_MAX=256\nexport MACHLATOR_TEXTURE_MAX=\"512\""), "" to 512)
    eq("vars: a size the setting lacks stays", moved("MACHLATOR_TEXTURE_MAX=128"), "MACHLATOR_TEXTURE_MAX=128" to 0)
    eq("vars: the heap turned off stays", moved("MACHLATOR_DRIVER_HEAP=0"), "MACHLATOR_DRIVER_HEAP=0" to 0)
    eq("vars: an empty field", moved(""), "" to 0)
    eq("vars: a memory profile has its own heap switch",
        moved("A=1\nMACHLATOR_SPARSE_HEAPS=1\nMACHLATOR_SPARSE_SYNC=1", true), "A=1\nMACHLATOR_SPARSE_SYNC=1" to 0)
    val robocop = "com.nacon.robocoproguecitysteam"
    eq("memory profile: phones of 8, 12, 16 GB, unknown",
        listOf(7400, 11170, 15100, 0).map { GameProfiles.savesMemoryByItself(robocop, it) }, listOf(true, true, false, false))
    val shadows = "com.ubisoft.assassinscreed.Red.mobile"
    eq("memory profile: Assassin's Creed Shadows on phones of 8, 12, 16, 24 GB, unknown",
        listOf(7400, 11170, 15234, 23100, 0).map { GameProfiles.savesMemoryByItself(shadows, it) }, listOf(true, true, true, false, false))
    eq("memory profile: Assassin's Creed Shadows with 16 GB, what it saves",
        Triple(GameProfiles.textureSideByItself(shadows, 15234), GameProfiles.sparseHeapsByItself(shadows, 15234),
            GameProfiles.coldMemoryByItself(shadows, 15234)), Triple(256, false, false))
    eq("memory profile: Assassin's Creed Shadows, heaps backed where used on 8 and 12 GB only",
        listOf(7400, 11170, 15234, 23100, 0).map { GameProfiles.sparseHeapsByItself(shadows, it) }, listOf(true, true, false, false, false))
    eq("memory profile: Assassin's Creed Shadows, textures in the heaps",
        listOf(11170, 15234, 23100, 0).map { GameProfiles.heapTexturesByItself(shadows, it) }, listOf(true, true, false, false))
    eq("memory profile: no other game's textures in its heaps by themselves",
        listOf(robocop, "uk.co.hellogames.nms", "com.aspyr.civ6.steam").map { GameProfiles.heapTexturesByItself(it, 7400) },
        listOf(false, false, false))
    val nms = "uk.co.hellogames.nms"
    eq("memory profile: No Man's Sky, textures of 512, heaps as they are",
        GameProfiles.textureSideByItself(nms, 11170) to GameProfiles.sparseHeapsByItself(nms, 11170), 512 to false)
    eq("memory profile: RoboCop, textures of 256, heaps where used",
        GameProfiles.textureSideByItself(robocop, 11170) to GameProfiles.sparseHeapsByItself(robocop, 11170), 256 to true)
    eq("memory profile: nothing by itself with 16 GB",
        GameProfiles.textureSideByItself(nms, 15100) to GameProfiles.sparseHeapsByItself(robocop, 15100), 0 to false)
    val rust = "com.Facepunch-Studios-LTD.Rust"
    eq("memory profile: Rust, textures of 512, unused memory on storage", listOf(7400, 11170, 15100).map {
        GameProfiles.textureSideByItself(rust, it) to GameProfiles.coldMemoryByItself(rust, it) }, listOf(512 to true, 512 to true, 0 to false))
    eq("memory profile: unused memory stays for the others",
        listOf(robocop, nms, "com.aspyr.civ6.steam").map { GameProfiles.coldMemoryByItself(it, 7400) }, listOf(false, false, false))
    eq("memory profile: no texture limit for another game", GameProfiles.textureSideByItself("com.aspyr.civ6.steam", 7400), 0)
    val at = java.time.LocalDateTime.of(2026, 12, 19, 23, 5, 9)
    eq("video name: plain", RecordNames.file("No Man's Sky", at), "No Man's Sky 2026-12-19_23-05-09.mp4")
    eq("video name: signs a file name cannot hold", RecordNames.file("RoboCop: Rogue/City?", at), "RoboCop Rogue City 2026-12-19_23-05-09.mp4")
    eq("video name: no name", RecordNames.file(" ..", at), "Machlator 2026-12-19_23-05-09.mp4")
    eq("video HUD: the picture fills the screen", RecordedHudPlace.of(40f, 20f, 400, 100, 2760, 1260, 1380, 630),
        RecordedHudPlace(20, 10, 200, 50, 0.5f))
    eq("video HUD: the card stands beside a 16:9 picture", RecordedHudPlace.of(-200f, 20f, 400, 100, 1920, 1080, 1280, 720)
        ?.let { it.x to it.y }, 0 to 13)
    eq("video HUD: at the far corner it stays inside", RecordedHudPlace.of(1700f, 1000f, 401, 99, 1920, 1080, 1280, 720)
        ?.let { it.x + it.w to it.y + it.h }, 1280 to 720)
    eq("video HUD: a card wider than the picture is made smaller", RecordedHudPlace.of(0f, 0f, 2000, 100, 1000, 500, 1000, 500)?.w, 1000)
    eq("video HUD: not laid out yet", RecordedHudPlace.of(0f, 0f, 0, 0, 1000, 500, 1000, 500), null)
    eq("Java options: none for another game", GameProfiles.javaOptionsByItself("com.aspyr.civ6.steam", 7400), "")
    eq("Java options: Project Zomboid with 12 GB keeps the game's own heap",
        GameProfiles.javaOptionsByItself("Project Zomboid", 11170).let { it.contains("-Xmx") to it.contains("MaxGCPauseMillis=120") }, false to true)
    eq("Java options: 2 GB of heap with 8 GB", GameProfiles.javaOptionsByItself("Project Zomboid", 7400).contains("-Xmx2048m"), true)
    eq("LRZ on Turnip: off for Dead Island 2 only",
        listOf("com.plaion.DeadIsland2", "jp.co.capcom.VillageUS", "").map { GameProfiles.hangsWithLrz(it) }, listOf(true, false, false))
    eq("preamble on Turnip: off for Baldur's Gate 3 on an Adreno 7xx only",
        listOf("com.larian.bg3" to "QCS8550", "com.larian.bg3" to "SM8650-AC", "com.larian.bg3" to "SM8850", "com.larian.bg3" to "",
            "com.plaion.DeadIsland2" to "SM8550").map { GameProfiles.flickersWithPreamble(it.first, it.second) },
        listOf(true, true, false, false, false))
    eq("memory profile: no other game", GameProfiles.savesMemoryByItself("com.aspyr.civ6.steam", 7400), false)
}

fun launchScriptTests() {
    // 1. The .NET Core bootstrap shape (backquoted dirname, uname test, export into DYLD_LIBRARY_PATH, a test on an
    //    unset variable, chmod, then the binary with $@).
    val dotnet = """
        #!/bin/bash
        # bootstrap for a .NET game
        cd "`dirname "${'$'}0"`"
        OSNAME=`uname`
        if [ "${'$'}OSNAME" == "Darwin" ]; then
        	export DYLD_LIBRARY_PATH=${'$'}DYLD_LIBRARY_PATH:./
        	if [ "${'$'}HOST_INSERT" != "" ] && [ "${'$'}DYLD_INSERT_LIBRARIES" == "" ]; then
        		export DYLD_INSERT_LIBRARIES="${'$'}HOST_INSERT"
        	fi
        else
        	LD_LIBRARY_PATH=./
        	export LD_LIBRARY_PATH
        fi
        chmod +x ./Demo
        ./Demo ${'$'}@
    """.trimIndent()
    val p1 = parse(dotnet)
    eq("dotnet: executable", p1.executable, "$MACOS/Demo")
    eq("dotnet: no arguments", p1.args, emptyList<String>())
    eq("dotnet: working folder", p1.workDir, MACOS)
    eq("dotnet: DYLD_LIBRARY_PATH", p1.env["DYLD_LIBRARY_PATH"], ":./")
    check("dotnet: no DYLD_INSERT_LIBRARIES", !p1.env.containsKey("DYLD_INSERT_LIBRARIES"), p1.env.toString())
    check("dotnet: Linux branch skipped", !p1.env.containsKey("LD_LIBRARY_PATH"), p1.env.toString())

    // 2. $(cd "$(dirname "$0")" && pwd), a variable path, exec, arguments and "$@".
    val exec = """
        #!/bin/sh
        set -e
        HERE="${'$'}(cd "${'$'}(dirname "${'$'}0")" && pwd)"
        export GAME_DATA="${'$'}HERE/../Resources/Data"
        export LANG=${'$'}{LANG:-en_US.UTF-8}
        exec "${'$'}HERE/Game Binary" -screen-fullscreen 1 --data "${'$'}GAME_DATA" "${'$'}@"
    """.trimIndent()
    val p2 = parse(exec)
    eq("exec: executable", p2.executable, "$MACOS/Game Binary")
    eq("exec: arguments", p2.args, listOf("-screen-fullscreen", "1", "--data", "$MACOS/../Resources/Data"))
    eq("exec: LANG default", p2.env["LANG"], "en_US.UTF-8")
    eq("exec: GAME_DATA", p2.env["GAME_DATA"], "$MACOS/../Resources/Data")

    // 3. A launcher.sh at the bundle's root that cd's into Contents/MacOS, an architecture test, and comments after code.
    val root = """
        #!/usr/bin/env bash
        BASE=${'$'}(dirname "${'$'}0")   # the .app
        cd "${'$'}BASE/Contents/MacOS"
        if [[ "${'$'}(uname -m)" == "arm64" ]]; then
          BIN=./game_arm64
        elif [ "${'$'}(uname -m)" = "x86_64" ]; then
          BIN=./game_x86
        else
          BIN=./game_any
        fi
        "${'$'}BIN" --windowed
    """.trimIndent()
    val p3 = parse(root, "$APP/launcher.sh")
    eq("root: executable (arm64 branch)", p3.executable, "$MACOS/game_arm64")
    eq("root: arguments", p3.args, listOf("--windowed"))
    eq("root: working folder", p3.workDir, MACOS)

    // 4. Line continuations, ';'-separated statements and a plain NAME=value prefix on the start line.
    val cont = "#!/bin/sh\ncd \"\$(dirname \"\$0\")\"; export A=1\nMODE=fast ./Runner \\\n  --level 3 \\\n  \"\$*\"\n"
    val p4 = parse(cont)
    eq("cont: executable", p4.executable, "$MACOS/Runner")
    eq("cont: arguments", p4.args, listOf("--level", "3"))
    eq("cont: exported A", p4.env["A"], "1")
    eq("cont: start-line variable", p4.env["MODE"], "fast")

    // 5. A script that starts nothing.
    val none = "#!/bin/sh\necho hello\n"
    check("none: no executable", parse(none).executable == null)

    // 6. A test it cannot decide is false, and noted.
    val unknown = "#!/bin/sh\nif some_command --check; then\n ./A\nelse\n ./B\nfi\n"
    val p6 = parse(unknown)
    eq("unknown condition: else branch", p6.executable, "$MACOS/B")
    check("unknown condition: noted", p6.notes.isNotEmpty())
}

fun storeInstallsTests() {
    val dir = "/storage/emulated/0/Games"
    val recs = listOf(
        // Steam, with its id (0.2.17 on).
        StoreInstalls.Rec("steam", "123", "$dir/Demo", "$dir/Demo/Demo.app"),
        // GOG, before 0.2.17: no id yet.
        StoreInstalls.Rec("gog", "", "$dir/Other Game", "$dir/Other Game/Other.app"),
        // Added by hand into a folder named like a store's game.
        StoreInstalls.Rec("", "", "", "$dir/Hand/Hand.app"),
    )
    check("steam row of its own game", StoreInstalls.isInstalled(recs, "steam", "123", "$dir/Demo"))
    check("gog row of the same title is not installed", !StoreInstalls.isInstalled(recs, "gog", "999", "$dir/Demo"))
    check("epic row of the same title is not installed", !StoreInstalls.isInstalled(recs, "epic", "Demo", "$dir/Demo"))
    check("steam row of another id in the same folder", !StoreInstalls.isInstalled(recs, "steam", "124", "$dir/Demo"))
    check("legacy gog entry matches by folder", StoreInstalls.isInstalled(recs, "gog", "777", "$dir/Other Game/"))
    check("legacy gog entry is not steam's", !StoreInstalls.isInstalled(recs, "steam", "5", "$dir/Other Game"))
    check("hand-added game is no store's", !StoreInstalls.isInstalled(recs, "steam", "1", "$dir/Hand"))

    val m = StoreInstalls.migrate(recs, "gog", listOf("777" to "$dir/Other Game", "778" to "$dir/Third"))
    eq("migration gives the legacy gog entry its id", m, mapOf(1 to "777"))
    val ambiguous = StoreInstalls.migrate(recs, "gog", listOf("777" to "$dir/Other Game", "778" to "$dir/Other Game"))
    eq("two games for one folder: no id", ambiguous, emptyMap<Int, String>())
    eq("migration leaves other stores alone", StoreInstalls.migrate(recs, "steam", listOf("9" to "$dir/Other Game")), emptyMap<Int, String>())
}

/** The list as GameLibrary.add changes it: the entry with the bundle's key goes, the bundle's entry comes. */
private fun added(list: List<LibraryIds.Rec>, bundleId: String, appDir: String, beside: List<String> = emptyList()): List<LibraryIds.Rec> {
    val id = LibraryIds.keyFor(list, bundleId, appDir, beside)
    return list.filter { it.id != id } + LibraryIds.Rec(id, appDir)
}

private fun shown(list: List<LibraryIds.Rec>) = list.map { it.id to it.appDir }

fun libraryIdsTests() {
    // The Long Dark from Steam with WINTERMUTE (issue 13): three bundles in one folder, two with one bundle id.
    val tld = "com.Hinterland.The-Long-Dark"
    val old = "com.Hinterland.TheLongDark"
    val dir = "/storage/emulated/0/Games/The Long Dark"
    val root = "$dir/tld.app"
    val ep5 = "$dir/tld_dlc/episode5/tld.app"
    val wm = "$dir/tld_dlc/wintermute/tld.app"
    val all = listOf(root, ep5, wm)
    var lib = emptyList<LibraryIds.Rec>()
    lib = added(lib, tld, root, all)
    lib = added(lib, tld, ep5, all)
    lib = added(lib, old, wm, all)
    eq("one installation, two bundles of one id: both stay", shown(lib), listOf(tld to root, "$tld~episode5" to ep5, old to wm))
    eq("the bundle id of a tagged key", LibraryIds.bundleIdOf("$tld~episode5"), tld)
    eq("the bundle id of a plain key", LibraryIds.bundleIdOf(tld), tld)
    // One game's copies from several stores.
    for ((id, want) in listOf("com.neowiz.game.lop.steam" to "com.neowiz.game.lop", "com.neowiz.game.lop" to "com.neowiz.game.lop",
        "com.coffeestain.valheim-steam" to "com.coffeestain.valheim", "com.nacon.robocoproguecitysteam" to "com.nacon.robocoproguecity",
        "com.aspyr.civ6.Steam" to "com.aspyr.civ6", "a.b.macappstore" to "a.b", "a.b.epic" to "a.b", "a.b.christmas" to "a.b.christmas",
        "org.steam" to "org", "steam" to "steam", tld to tld)) {
        eq("$id without its store", LibraryIds.withoutStore(id), want)
    }
    // The same installation read again (files checked, an add-on added): nothing moves.
    var again = lib
    for ((id, path) in listOf(tld to root, tld to ep5, old to wm)) again = added(again, id, path, all)
    eq("added again: the same keys", shown(again).toSet(), shown(lib).toSet())
    // What 0.3.58 left behind: Episode 5 under the plain key, the survival game not listed. It comes back beside it.
    val broken = listOf(LibraryIds.Rec(tld, ep5), LibraryIds.Rec(old, wm))
    eq("the bundle an earlier version left out: its own key", shown(added(broken, tld, root, all)),
        listOf(tld to ep5, old to wm, "$tld~The_Long_Dark" to root))
    // A game that starts another app of its own with its bundle id keeps its tile.
    eq("the app a game asked for: both stay", shown(added(listOf(LibraryIds.Rec(tld, root)), tld, ep5, listOf(root))),
        listOf(tld to root, "$tld~episode5" to ep5))
    // As before: the same game somewhere else (moved, a second copy) takes the entry's place and its key.
    eq("another place, nothing said to belong together: replaced", shown(added(listOf(LibraryIds.Rec(tld, root)), tld, "/sdcard/x/tld.app")),
        listOf(tld to "/sdcard/x/tld.app"))
    // An installation of two such bundles moved: each new bundle takes the key of the one it was.
    val to = "/storage/ABCD-1234/Games/TLD"
    val moved = listOf("$to/tld.app", "$to/tld_dlc/episode5/tld.app")
    var m = lib
    m = added(m, tld, moved[0], moved)
    m = added(m, tld, moved[1], moved)
    eq("a moved installation keeps its keys", shown(m).toSet(), setOf(old to wm, tld to moved[0], "$tld~episode5" to moved[1]))
    // Two folders of one name: the second key gets a number.
    val three = listOf("/g/G.app", "/g/a/x/G.app", "/g/b/x/G.app")
    var t = emptyList<LibraryIds.Rec>()
    for (p in three) t = added(t, "com.x.g", p, three)
    eq("two holders of one name", t.map { it.id }, listOf("com.x.g", "com.x.g~x", "com.x.g~x-2"))
    eq("a tag keeps to the characters of a key", LibraryIds.tagOf("/s/Игры (new)/A B.app/"), "Игры__new_")
    eq("a bundle at the top of the storage", LibraryIds.tagOf("/tld.app"), "2")
    // Other games are not looked at.
    eq("another bundle id: untouched", shown(added(lib, "com.other.game", "$dir/Other.app", all)).take(3), shown(lib))

    // Tiles: the bundles under the one bundle at the top of an installation are that game's further programs.
    fun tiles(vararg e: Triple<String, String, String>) = e.map { LibraryIds.Tile(it.first, it.second, it.third) }
    eq("three bundles of one installation: the two under the top one are its parts",
        LibraryIds.partsOf(tiles(Triple(tld, root, dir), Triple("$tld~episode5", ep5, dir), Triple(old, wm, "$dir/"))),
        mapOf("$tld~episode5" to tld, old to tld))
    eq("only the add-on was downloaded (nothing at the top): every tile stays",
        LibraryIds.partsOf(tiles(Triple(tld, ep5, dir), Triple(old, wm, dir))), emptyMap<String, String>())
    eq("two bundles at the top: every tile stays",
        LibraryIds.partsOf(tiles(Triple("a", "$dir/A.app", dir), Triple("b", "$dir/B.app", dir), Triple("c", "$dir/x/C.app", dir))),
        emptyMap<String, String>())
    // 7 Days to Die from Steam: the game, its copy for Easy Anti-Cheat and a launcher side by side.
    val sd = "/sdcard/Games/7 Days to Die"
    fun of(app: String, native: Boolean = false, fits: Boolean = true, store: String = "steam:251570", folder: String = sd) =
        LibraryIds.Tile(app, "$folder/$app.app", folder, store, native, fits)
    eq("several programs of one download are one game", LibraryIds.partsOf(listOf(of("7dLauncher"), of("7DaysToDie_EAC"), of("7DaysToDie"))),
        mapOf("7dLauncher" to "7DaysToDie", "7DaysToDie_EAC" to "7DaysToDie"))
    eq("a launcher made for ARM is still no game", LibraryIds.partsOf(listOf(of("Launcher", native = true), of("Some Long Name"))), mapOf("Launcher" to "Some Long Name"))
    eq("the program for ARM before the one for Intel", LibraryIds.partsOf(listOf(of("ArmA3"), of("ArmA3 AS Native", native = true))), mapOf("ArmA3" to "ArmA3 AS Native"))
    eq("the one that can start", LibraryIds.partsOf(listOf(of("A", fits = false), of("Bigger"))), mapOf("A" to "Bigger"))
    eq("with one below them", LibraryIds.partsOf(listOf(of("A"), of("A Editor"), of("x/C"))), mapOf("A Editor" to "A", "x/C" to "A"))
    eq("a folder two downloads share: every tile stays", LibraryIds.partsOf(listOf(of("A"), of("B", store = "steam:7"))), emptyMap<String, String>())
    eq("names of tools", listOf("7dLauncher", "7DaysToDie_EAC", "Dedicated Server", "Crash Reporter", "Oceanhorn", "Beacon", "7DaysToDie").map { LibraryIds.isHelper("/g/$it.app/") },
        listOf(true, true, true, true, false, false, false))
    eq("games the player added (no installation folder) are never parts",
        LibraryIds.partsOf(tiles(Triple(tld, root, ""), Triple("$tld~episode5", ep5, ""))), emptyMap<String, String>())
    eq("one bundle in an installation: no parts", LibraryIds.partsOf(tiles(Triple(tld, root, dir))), emptyMap<String, String>())
    eq("two installations are judged apart",
        LibraryIds.partsOf(tiles(Triple(tld, root, dir), Triple(old, wm, dir), Triple("g", "/g/G.app", "/g"), Triple("h", "/g/sub/H.app", "/g"),
            Triple("solo", "/s/S.app", "/s"))),
        mapOf(old to tld, "h" to "g"))
}

fun runningGameNoticeTests() {
    // 0.2.26: the ongoing notification named Cyberpunk 2077 for every game (Frostpunk 2 was the report).
    // The notice's texts come from strings.xml (R.kt and str() generated by tools/launcher_strings.py).
    val en = "en"
    val ru = "ru"
    val uk = "uk"
    val zh = "zh"
    fun RunningGameNotice.text(name: String?, lang: String): String {
        stringsLanguage = lang
        return text(name).also { stringsLanguage = "en" }
    }
    eq("notice: title is the running game", RunningGameNotice.title("Frostpunk 2"), "Frostpunk 2")
    eq("notice: another game, its own title", RunningGameNotice.title("Lies of P"), "Lies of P")
    eq("notice: text names the app, not a game", RunningGameNotice.text("Frostpunk 2", en), "Running in Machlator")
    eq("notice: Russian text", RunningGameNotice.text("Frostpunk 2", ru), "Запущена в Machlator")
    eq("notice: Ukrainian text", RunningGameNotice.text("Frostpunk 2", uk), "Запущено в Machlator")
    eq("notice: Simplified Chinese text", RunningGameNotice.text("Frostpunk 2", zh), "正在 Machlator 中运行")
    eq("notice: unknown name, generic Ukrainian text", RunningGameNotice.text(null, uk), "Гру запущено")
    eq("notice: unknown name, generic Simplified Chinese text", RunningGameNotice.text(null, zh), "游戏正在运行")
    for (g in listOf("Frostpunk 2", "Stray", "Saleblazers", "", null)) {
        val all = RunningGameNotice.title(g) + " " + RunningGameNotice.text(g, en) + " " + RunningGameNotice.text(g, ru)
        check("notice: no other game named for <$g>", !all.contains("Cyberpunk"), all)
    }
    eq("notice: unknown name, app title", RunningGameNotice.title(""), "Machlator")
    eq("notice: null name, app title", RunningGameNotice.title(null), "Machlator")
    eq("notice: blank name, app title", RunningGameNotice.title("  \t\n "), "Machlator")
    eq("notice: unknown name, generic text", RunningGameNotice.text(" ", en), "A game is running")
    eq("notice: unknown name, generic Russian text", RunningGameNotice.text(null, ru), "Игра запущена")
    eq("notice: control characters and runs of spaces", RunningGameNotice.title(" Game\u0000\n  Name\t2 "), "Game Name 2")
    val long = "N".repeat(200)
    val cut = RunningGameNotice.title(long)
    eq("notice: long name capped", cut.length, RunningGameNotice.MAX_TITLE)
    check("notice: long name ends with an ellipsis", cut.endsWith("…"), cut)
    eq("notice: unicode name kept", RunningGameNotice.title("Киберпанк — «Ultimate» ✓"), "Киберпанк — «Ultimate» ✓")
}

fun appReleaseTests() {
    check("update: 0.3.10 after 0.3.9", AppRelease.newer("0.3.10", "0.3.9"))
    check("update: 0.4.0 after 0.3.99", AppRelease.newer("0.4.0", "0.3.99"))
    check("update: the same version is not newer", !AppRelease.newer("v0.3.10", "0.3.10"))
    check("update: an older release is not newer", !AppRelease.newer("0.3.10", "0.3.12"))
    check("update: not a version", !AppRelease.newer("nightly", "0.3.10") && !AppRelease.newer("0.3.11", "?"))
    val sha = "f4465e850ff64c273d4e1ba5ea6b8b1a996e1dbb5b543da7da602b9fa01eb892"
    val base = "https://github.com/K1rAQu/Machlator/releases/download/v0.3.10/"
    fun asset(name: String = "Machlator-0.3.10.apk", url: String = base + name, size: Long = 17471025, digest: String = "sha256:$sha") =
        AppRelease.Asset(name, url, size, digest)
    val r = AppRelease.of("v0.3.10", listOf(asset(name = "notes.txt"), asset()))
    eq("update: version", r?.version, "0.3.10")
    eq("update: checksum", r?.sha256, sha)
    eq("update: address", r?.url, base + "Machlator-0.3.10.apk")
    eq("update: page", r?.page, "https://github.com/K1rAQu/Machlator/releases/tag/v0.3.10")
    check("update: no APK", AppRelease.of("v0.3.10", emptyList()) == null)
    check("update: the APK of another version", AppRelease.of("v0.3.11", listOf(asset())) == null)
    check("update: no checksum", AppRelease.of("v0.3.10", listOf(asset(digest = ""))) == null)
    check("update: another site", AppRelease.of("v0.3.10", listOf(asset(url = "https://example.com/Machlator-0.3.10.apk"))) == null)
    check("update: plain http", AppRelease.of("v0.3.10", listOf(asset(url = "http://github.com/K1rAQu/Machlator/releases/download/v0.3.10/Machlator-0.3.10.apk"))) == null)
    check("update: absurd size", AppRelease.of("v0.3.10", listOf(asset(size = 1L shl 40))) == null)
    check("update: tag without a version", AppRelease.of("latest", listOf(asset())) == null)

    // A release with the APKs of the renamed builds: each copy takes its own, the app itself never one of theirs.
    val three = listOf(asset(name = "Machlator-0.3.10-ludashi.apk"), asset(name = "Machlator-0.3.10-pubg.apk"), asset())
    for ((pkg, variant) in AppRelease.VARIANTS)
        eq("variant: the APK of $pkg", AppRelease.of("v0.3.10", three, variant = variant)?.url, base + "Machlator-0.3.10$variant.apk")
    eq("variant: the app itself", AppRelease.of("v0.3.10", three)?.url, base + "Machlator-0.3.10.apk")
    check("variant: a release without its APK", AppRelease.of("v0.3.10", listOf(asset()), variant = "-pubg") == null)
    check("variant: a release with the renamed ones only", AppRelease.of("v0.3.10", three.take(2)) == null)

    // Channels: releases only, or test builds (pre-releases) too.
    fun listed(v: String, pre: Boolean = false, draft: Boolean = false, apk: Boolean = true) = AppRelease.Listed("v$v",
        if (apk) listOf(asset(name = "Machlator-$v.apk", url = "https://github.com/K1rAQu/Machlator/releases/download/v$v/Machlator-$v.apk")) else emptyList(),
        pre, draft, "2026-12-11T20:04:01Z", "**Fixes.** More.")
    // GitHub's order: newest made first, a pre-release above the release.
    val list = listOf(listed("0.3.25", pre = true), listed("0.3.23", pre = true), listed("0.3.21"), listed("0.3.20"))
    eq("channel: releases skip test builds", AppRelease.pick(list, false)?.version, "0.3.21")
    eq("channel: test builds take the newest", AppRelease.pick(list, true)?.version, "0.3.25")
    check("channel: the pick says it is a test build", AppRelease.pick(list, true)?.prerelease == true)
    eq("channel: a release newer than every test build wins",
        AppRelease.pick(listOf(listed("0.3.25", pre = true), listed("0.3.30")), true)?.version, "0.3.30")
    eq("channel: by version, not by list order", AppRelease.pick(listOf(listed("0.3.9"), listed("0.3.10")), false)?.version, "0.3.10")
    eq("channel: never a draft", AppRelease.pick(listOf(listed("0.3.26", draft = true), listed("0.3.25", pre = true)), true)?.version, "0.3.25")
    eq("channel: a test build without an APK is passed over",
        AppRelease.pick(listOf(listed("0.3.26", pre = true, apk = false), listed("0.3.25", pre = true)), true)?.version, "0.3.25")
    check("channel: nothing installable", AppRelease.pick(listOf(listed("0.3.25", pre = true)), false) == null)
    eq("channel: date kept", AppRelease.pick(list, true)?.published, "2026-12-11T20:04:01Z")

    // Notes: the first paragraph as plain text.
    eq("notes: first paragraph, no emphasis", AppRelease.summary("**A test build** for `Cyberpunk`.\nSecond line.\n\n## Fixes\n- one"),
        "A test build for Cyberpunk. Second line.")
    eq("notes: heading skipped, link text kept", AppRelease.summary("# Machlator 0.3.25\r\n\r\nSee [issue 6](https://github.com/x/y/issues/6) now."),
        "See issue 6 now.")
    eq("notes: empty", AppRelease.summary(""), "")
    val long = AppRelease.summary("word ".repeat(200))
    check("notes: cut at a word with an ellipsis", long.length <= 281 && long.endsWith("…") && !long.contains("wor…"))

    // What is new, as lines: the points for a player, without what is not about the launcher on a phone.
    val body = """
        |What this version is about, in a sentence.
        |
        |### Games
        |- **Lies of P**: starts faster. The shaders are [kept](https://x/y) now.
        |- **Control**
        |  - a point of a point
        |### Launcher
        |- **Store**: the stores turn
        |  like a `ring`
        |
        |A line of prose.
        |### Linux tool
        |- not for a phone
        |### Known problems
        |- nor this
        |### Three APKs
        |* nor that
        |### Runtime
        |* e.g. version 1.5 of it is here.
        """.trimMargin()
    eq("news: the points in their order", AppRelease.news(body),
        listOf("Lies of P: starts faster", "Control", "Store: the stores turn like a ring", "e.g. version 1.5 of it is here"))
    eq("news: Windows line ends", AppRelease.news(body.replace("\n", "\r\n")), AppRelease.news(body))
    eq("news: none", listOf("", "Only prose.", "### Thanks\n- all of you").map { AppRelease.news(it).size }, listOf(0, 0, 0))
    check("news: a long point is cut at a word", AppRelease.news("- " + "word ".repeat(60)).single().let { it.length <= 111 && it.endsWith("word…") })
}

// --- the ring of stores -------------------------------------------------------------------------------------------------

private fun carouselTests() {
    val m = CarouselMath
    eq("ring: a card in the centre, one at each side", (0..2).map { m.offset(it, 0f, 3) }, listOf(0f, 1f, -1f))
    eq("ring: the same after a whole turn either way", listOf(3f, -3f, 300f).map { p -> (0..2).map { m.offset(it, p, 3) + 0f } }.distinct(), listOf(listOf(0f, 1f, -1f)))
    eq("ring: who is in the centre", listOf(0f, 1f, 2f, 3f, -1f, 1.4f).map { m.centre(it, 3) }, listOf(0, 1, 2, 0, 2, 1))
    eq("ring: the shorter way round", listOf(m.nearest(2, 0f, 3), m.nearest(0, 2f, 3), m.nearest(1, 5f, 3)), listOf(-1f, 3f, 4f))
    // The card that leaves at one side comes up at the other: through the middle, behind the others, without a jump.
    var jump = 0f
    for (i in 0..2) for (k in 0 until 600) {
        val a = m.x(m.offset(i, k / 100f, 3))
        val b = m.x(m.offset(i, (k + 1) / 100f, 3))
        jump = maxOf(jump, kotlin.math.abs(a - b))
    }
    check("ring: no card jumps ($jump)", jump < 0.03f)
    check("ring: only the card in the centre shows its full face", m.full(0f) == 1f && m.full(1f) == 0f && m.short(0f) == 0f && m.short(1f) == 1f)
    eq("ring: a drag let go", listOf(m.settle(1f, 0.3f, 0f), m.settle(1f, -0.3f, 0f), m.settle(1f, 0.1f, 0f), m.settle(1f, 0.1f, 2f), m.settle(1f, -0.1f, 2f)),
        listOf(0f, 2f, 1f, 0f, 1f))
}

// --- the gamepad ---------------------------------------------------------------------------------------------------------

private fun padTests() {
    fun box(l: Int, t: Int, w: Int, h: Int, g: Int = 0) = PadGeometry.Box(l, t, l + w, t + h, g)
    fun next(at: Int, all: List<PadGeometry.Box>, dx: Int, dy: Int) = PadGeometry.next(at, all, dx, dy)

    // A page of the library: a button at the top right, the large card, then two rows of three covers.
    val page = listOf(box(900, 0, 80, 80), box(0, 100, 1000, 300)) + (0..5).map { box((it % 3) * 340, 440 + it / 3 * 400, 320, 380) }
    eq("pad: from the top button down to the card, on to the cover below it", listOf(next(0, page, 0, 1), next(1, page, 0, 1)), listOf(1, 3))
    eq("pad: along a row and not past its end", listOf(next(2, page, 1, 0), next(3, page, 1, 0), next(4, page, 1, 0)), listOf(3, 4, -1))
    eq("pad: down and up a column", listOf(next(4, page, 0, 1), next(7, page, 0, -1), next(7, page, 0, 1)), listOf(7, 4, -1))
    eq("pad: every cover is reached from the first by walking", generateSequence(setOf(0)) { s ->
        (s + s.flatMap { i -> listOf(next(i, page, 1, 0), next(i, page, -1, 0), next(i, page, 0, 1), next(i, page, 0, -1)) }.filter { it >= 0 }).takeIf { it != s }
    }.last().size, page.size)

    // Rows with buttons in them: up and down go by rows, the buttons are reached sideways.
    val rows = (0..2).flatMap { listOf(box(0, it * 100, 1000, 90), box(800, it * 100 + 20, 60, 50), box(900, it * 100 + 20, 60, 50)) }
    eq("pad: down goes to the next row", next(0, rows, 0, 1), 3)
    eq("pad: right goes into the row", listOf(next(0, rows, 1, 0), next(1, rows, 1, 0)), listOf(1, 2))
    eq("pad: down from a button to the same button", next(2, rows, 0, 1), 5)
    eq("pad: left out of the buttons", listOf(next(2, rows, -1, 0), next(1, rows, -1, 0)), listOf(1, 0))

    // A list at the side (group 1), the page beside it (2), a button under the list (0).
    val sides = listOf(box(0, 0, 300, 60, 1), box(0, 70, 300, 60, 1), box(320, 40, 600, 60, 2), box(320, 900, 600, 60, 2), box(0, 1000, 300, 80, 0))
    eq("pad: from the list to the page and back", listOf(next(0, sides, 1, 0), next(2, sides, -1, 0)), listOf(2, 1))
    eq("pad: a group is walked to its end first", listOf(next(0, sides, 0, 1), next(1, sides, 0, 1), next(2, sides, 0, 1)), listOf(1, 4, 3))
    eq("pad: down from the page not to the button beside it", next(3, sides, 0, 1), -1)
    eq("pad: nothing there", listOf(next(0, sides, 0, -1), next(9, sides, 1, 0), next(0, emptyList(), 1, 0)), listOf(-1, -1, -1))

    eq("pad: what stands where something stood", PadGeometry.nearest(box(340, 450, 320, 380), page), 3)
    eq("pad: nothing left", PadGeometry.nearest(box(0, 0, 1, 1), emptyList()), -1)

    fun scroll(top: Int, bottom: Int, at: Int) = PadGeometry.scrollTo(top, bottom, at, seen = 1000, most = 3000, margin = 30, start = 120)
    eq("pad: in sight already", scroll(500, 600, 300), 300)
    eq("pad: below, above, at the start, at the end", listOf(scroll(1500, 1600, 0), scroll(500, 600, 900), scroll(100, 200, 90), scroll(3900, 4000, 0)), listOf(630, 470, 0, 3000))
    eq("pad: taller than the screen, from its top", scroll(500, 1800, 0), 470)
    eq("pad: a page that does not scroll", PadGeometry.scrollTo(700, 800, 0, 1000, -200, 30, 120), 0)
}

// --- the files for the NPU ---------------------------------------------------------------------------------------------

/** An archive with the parts' names at the parts' places; the contents are not Qualcomm's, so the check must refuse them. */
private fun npuFilesTests() {
    eq("npu: the owner's kind of phone", NpuFiles.archOf("SM8735"), "73")
    eq("npu: 8 Gen 2, 8 Elite, 8 Elite Gen 5", listOf("SM8550", "SM8750-AC", "SM8850").map { NpuFiles.archOf(it) }, listOf("73", "79", "81"))
    eq("npu: no other chip", listOf("", "MT6991", "SM8475", "SM7675", "s5e9945").map { NpuFiles.archOf(it) }, listOf(null, null, null, null, null))
    for (arch in listOf("73", "75", "79", "81")) {
        val p = NpuFiles.parts(arch)
        eq("npu v$arch: seven files", p.size, 7)
        val sorted = p.sortedBy { it.offset }
        check("npu v$arch: no two overlap in the archive", sorted.zipWithNext().all { (a, b) -> a.offset + 30 + a.entry.length + a.packed <= b.offset })
        check("npu v$arch: the skel goes to adsp, the libraries to lib", p.all { it.target.startsWith("adsp/") == it.name.endsWith("Skel.so") && (it.name.endsWith(".so") || '/' !in it.target) })
    }
    val root = java.io.File(System.getProperty("java.io.tmpdir"), "mlr_npu_${System.nanoTime()}")
    val dir = java.io.File(root, "qnn")
    dir.mkdirs()
    java.io.File(dir, "old").writeText("kept")
    fun answer(name: String, body: ByteArray): java.io.InputStream {
        val packed = java.io.ByteArrayOutputStream()
        java.util.zip.DeflaterOutputStream(packed, java.util.zip.Deflater(9, true)).use { it.write(body) }
        val head = ByteArray(30)
        head[0] = 'P'.code.toByte(); head[1] = 'K'.code.toByte(); head[2] = 3; head[3] = 4; head[8] = 8
        head[26] = name.length.toByte(); head[28] = 5
        // Followed by the next entry, as in the archive: the reader must stop at the end of its own.
        return (head + name.toByteArray() + ByteArray(5) + packed.toByteArray() + ByteArray(300) { 7 }).inputStream()
    }
    fun attempt(source: NpuFiles.Source, cancelled: () -> Boolean = { false }) =
        runCatching { NpuFiles.install(dir, "75", source, cancelled) {} }.exceptionOrNull()?.message ?: "done"
    val first = NpuFiles.parts("75")[0]
    eq("npu: wrong contents are refused", attempt({ _, _ -> answer(first.entry, ByteArray(5000)) }), "${first.name}: damaged on the way")
    eq("npu: another file in its place", attempt({ _, _ -> answer("x", ByteArray(5000)) }), "${first.name}: not where it was")
    eq("npu: something that is no archive", attempt({ _, _ -> ByteArray(9000).inputStream() }), "${first.name}: not where it was")
    eq("npu: the connection ends early", attempt({ _, _ -> ByteArray(9).inputStream() }), "the answer ends too early")
    eq("npu: cancelled", attempt({ _, _ -> answer(first.entry, ByteArray(5000)) }, { true }), "cancelled")
    check("npu: after a failure the old folder is as it was", java.io.File(dir, "old").readText() == "kept" && root.list()!!.toList() == listOf("qnn"))
    check("npu: and does not count as installed", !NpuFiles.installed(dir, "75") && !NpuFiles.installed(dir, null))
    root.deleteRecursively()
}

private fun nfruFileTests() {
    val root = java.io.File(System.getProperty("java.io.tmpdir"), "mlr_nfru_${System.nanoTime()}")
    val body = ByteArray(NfruFile.BYTES.toInt()) { (it * 7).toByte() }
    val sum = java.security.MessageDigest.getInstance("SHA-256").digest(body).joinToString("") { "%02x".format(it) }
    fun attempt(from: ByteArray, sha: String? = sum, cancelled: () -> Boolean = { false }) = runCatching {
        if (sha != null) NfruFile.install(root, sha256 = sha, cancelled = cancelled, open = { from.inputStream() }) {}
        else NfruFile.install(root, cancelled = cancelled, open = { from.inputStream() }) {}
    }.exceptionOrNull()?.message ?: "done"
    eq("nfru: nothing there yet", listOf(NfruFile.installed(root).toString(), NfruFile.path(root)), listOf("false", ""))
    eq("nfru: only Arm's file is taken", attempt(body, null), "damaged on the way")
    eq("nfru: one that ends early", attempt(body.copyOf(body.size - 1)), "the answer ends too early")
    eq("nfru: a longer one", attempt(body + 1), "another file on the server")
    eq("nfru: cancelled", attempt(body, sum) { true }, "cancelled")
    check("nfru: nothing is left of all that", !NfruFile.installed(root) && java.io.File(root, "nfru").list()!!.isEmpty())
    var last = 0f
    NfruFile.install(root, sha256 = sum, cancelled = { false }, open = { body.inputStream() }) { last = it }
    check("nfru: the right one is there, whole", last == 1f && java.io.File(NfruFile.path(root)).readBytes().contentEquals(body))
    eq("nfru: a failure later leaves it", attempt(ByteArray(3)), "the answer ends too early")
    check("nfru: as it was", NfruFile.installed(root))
    NfruFile.delete(root)
    check("nfru: deleted", !NfruFile.installed(root) && NfruFile.path(root) == "")
    root.deleteRecursively()
}

/** An ELF header of [machine] and [text] after it: what a library of a set looks like to NpuPacks. */
private fun elf(machine: Int, text: String): ByteArray {
    val h = ByteArray(64)
    h[0] = 0x7F; h[1] = 'E'.code.toByte(); h[2] = 'L'.code.toByte(); h[3] = 'F'.code.toByte()
    h[18] = machine.toByte()
    return h + text.toByteArray()
}

private fun tarOf(files: Map<String, ByteArray>, longNames: Boolean = false): ByteArray {
    val out = java.io.ByteArrayOutputStream()
    fun entry(name: String, type: Char, body: ByteArray) {
        val h = ByteArray(512)
        name.toByteArray().take(100).toByteArray().copyInto(h, 0)
        "%011o".format(body.size).toByteArray().copyInto(h, 124)
        h[156] = type.code.toByte()
        "ustar".toByteArray().copyInto(h, 257)
        for (i in 148..155) h[i] = 32
        "%06o".format(h.sumOf { it.toInt() and 0xFF }).toByteArray().copyInto(h, 148)
        h[154] = 0
        out.write(h); out.write(body); out.write(ByteArray((512 - body.size % 512) % 512))
    }
    entry("pack/", '5', ByteArray(0))
    for ((name, body) in files) {
        if (longNames) entry("././@LongLink", 'L', (name + "\u0000").toByteArray())
        entry(if (longNames) "cut" else name, '0', body)
    }
    out.write(ByteArray(1024))
    return out.toByteArray()
}

private fun zipOf(files: Map<String, ByteArray>): ByteArray {
    val out = java.io.ByteArrayOutputStream()
    java.util.zip.ZipOutputStream(out).use { z ->
        for ((name, body) in files) { z.putNextEntry(java.util.zip.ZipEntry(name)); z.write(body); z.closeEntry() }
    }
    return out.toByteArray()
}

private fun httpsTests() {
    val said = mutableListOf<String>()
    Https.log = { said += it }
    fun broken(): javax.net.ssl.SSLContext = throw java.security.NoSuchAlgorithmException("Error constructing implementation",
        java.security.KeyStoreException("no store", java.io.IOException("too many open files")))
    check("https: the system's own context stays when it works",
        Https.check({ Https.ordinary() }, { error("not asked for") }, { error("not used") }) && said.isEmpty())
    var used: javax.net.ssl.SSLContext? = null
    check("https: an ordinary one takes the place of a broken one", Https.check(::broken, Https::ordinary) { used = it } && used != null)
    check("https: that makes connections", used?.socketFactory?.supportedCipherSuites?.isNotEmpty() == true)
    eq("https: the reason goes to the log", said.toList(), listOf(
        "https: the system's default TLS context cannot be made: java.security.NoSuchAlgorithmException: Error constructing implementation; " +
            "caused by java.security.KeyStoreException: no store; caused by java.io.IOException: too many open files",
        "https: an ordinary TLS context is used in its place"))
    check("https: neither can be made", !Https.check(::broken, ::broken) { error("not used") })
    check("https: a connection is opened", Https.ready && Https.open("https://localhost/").url.host == "localhost")
    Https.log = {}
}

/** An attempt to connect to a server that answers after [afterMs]; null = never, and [refuses] at once. */
private class FakeAttempt(val server: String?, private val afterMs: Long?, private val refuses: Boolean = false) : SteamCm.Attempt {
    private val from = System.nanoTime()
    @Volatile var closed = false
    override fun await(ms: Long): Boolean? {
        val end = System.nanoTime() + ms * 1_000_000L
        while (true) {
            if (closed || refuses) return false
            if (afterMs != null && System.nanoTime() - from >= afterMs * 1_000_000L) return true
            if (System.nanoTime() >= end) return null
            Thread.sleep(1)
        }
    }
    override fun close() { closed = true }
}

private fun steamOfflineTests() {
    val own = SteamOffline.OWN_ID
    val a = 76561197960265729L + 1000
    val b = a + 1
    val support = "home/Library/Application Support"
    val old = "$support/HelloGames/NMS/st_$own/save.hg"
    val accountSave = "$support/HelloGames/NMS/st_$a/save.hg"
    fun write(dir: java.io.File, files: List<String>) {
        for (f in files) java.io.File(dir, f).let { if (f.endsWith("/")) it.mkdirs() else { it.parentFile.mkdirs(); it.writeText("x") } }
    }
    // One game with these files in its data folder: what it is told by the starts after one another.
    fun starts(files: List<String>, vararg accounts: Long?): List<Long> {
        val dir = java.nio.file.Files.createTempDirectory("steamoffline").toFile()
        try {
            write(dir, files)
            return accounts.map { SteamOffline.steamId(dir, it) }
        } finally { dir.deleteRecursively() }
    }
    // Account a was used and noted, then an import replaced the saves in home with these files.
    fun imported(files: List<String>, vararg accounts: Long?): List<Long> {
        val dir = java.nio.file.Files.createTempDirectory("steamoffline").toFile()
        try {
            write(dir, listOf(accountSave))
            SteamOffline.steamId(dir, a)
            java.io.File(dir, "home").deleteRecursively()
            write(dir, files)
            return accounts.map { SteamOffline.steamId(dir, it) }
        } finally { dir.deleteRecursively() }
    }
    eq("steam offline: signed out", starts(emptyList(), null, null), listOf(own, own))
    eq("steam offline: the account's", starts(emptyList(), a), listOf(a))
    eq("steam offline: it stays after signing out", starts(emptyList(), a, null, a), listOf(a, a, a))
    eq("steam offline: another account's", starts(emptyList(), a, b, null), listOf(a, b, b))
    eq("steam offline: signed in later, nothing saved yet", starts(emptyList(), null, a, null), listOf(own, a, a))
    eq("steam offline: the saves of before are found", starts(listOf(old), a, null, a), listOf(own, own, own))
    eq("steam offline: also beside those of Steam mode", starts(listOf(old, "$support/HelloGames/NMS/st_$a/save.hg"), a), listOf(own))
    eq("steam offline: Steam mode's alone", starts(listOf("$support/SlayTheSpire2/steam/$a/profile1/saves/progress.save"), a), listOf(a))
    eq("steam offline: the account's number, or in hexadecimal",
        listOf("userdata/39734273/slot0.sav", "0110000102 5E4C01.sl2".replace(" ", ""), "saves/1100001025e4c01_1").map { starts(listOf("$support/Game/$it"), a).single() }, List(3) { own })
    eq("steam offline: what is no save", listOf("$support/Game/$own/", "$support/Game/shader_cache/$own/1.bin", "$support/Game/139734273.dat", "logs/$own.txt")
        .map { starts(listOf(it), a).single() }, List(4) { a })
    eq("steam offline: a damaged note", starts(listOf("steam_offline_id"), a, null), listOf(a, a))
    eq("steam offline: an import, signed in", imported(listOf(old), a), listOf(own))
    eq("steam offline: an import, signed out", imported(listOf(old), null), listOf(own))
    eq("steam offline: an import, another account signed in", imported(listOf(old), b), listOf(own))
    eq("steam offline: both save kinds with the account noted", imported(listOf(old, accountSave), a, null), listOf(a, a))

    fun named(vararg tags: String) = tags.map { SteamOffline.language(java.util.Locale.forLanguageTag(it)) }
    eq("steam offline: languages of the launcher", named(*L10N_TAGS), listOf("english", "schinese", "brazilian", "spanish", "ukrainian", "russian"))
    eq("steam offline: languages of phones", named("de-DE", "es-ES", "es-MX", "pt-PT", "zh-Hans-CN", "zh-Hant-TW", "zh-HK", "ko-KR", "id-ID", "nb-NO", "en-GB", "ka-GE"),
        listOf("german", "spanish", "latam", "portuguese", "schinese", "tchinese", "tchinese", "koreana", "indonesian", "norwegian", "english", "english"))
}

private fun steamCmTests() {
    val made = ArrayList<FakeAttempt>()
    var listsAsked = 0
    fun run(known: String? = null, near: List<String> = emptyList(), far: List<String> = emptyList(), totalMs: Long = 600,
            givenUp: () -> Boolean = { false }, how: (String?) -> FakeAttempt): String? {
        made.clear(); listsAsked = 0
        val found = SteamCm.connect({ s -> how(s).also { made += it } }, known, listOf({ listsAsked++; near }, { listsAsked++; far }), {},
            givenUp, totalMs, usualMs = 60, otherMs = 40)
        // Only the one that is used stays open.
        check("steam servers: the others are closed", made.all { it.closed == (it !== found?.attempt) })
        return found?.let { it.server ?: "usual" }
    }
    eq("steam servers: the usual one answers: no other is asked", run { FakeAttempt(it, 5) }, "usual")
    eq("steam servers: nor looked for", listsAsked to made.size, 0 to 1)
    eq("steam servers: the usual one is silent", run(near = listOf("a:443", "b:443")) { FakeAttempt(it, if (it == "b:443") 5 else null) }, "b:443")
    eq("steam servers: the usual one refuses", run(near = listOf("a:443")) { FakeAttempt(it, 5, refuses = it == null) }, "a:443")
    eq("steam servers: only the directory's list helps", run(far = listOf("far:443")) { FakeAttempt(it, if (it == "far:443") 5 else null) }, "far:443")
    eq("steam servers: a slow network has the whole time for the usual one", run(near = listOf("a:443", "b:443"), far = listOf("a:443", "c:443")) {
        FakeAttempt(it, if (it == null) 300 else null) }, "usual")
    eq("steam servers: none is tried twice", made.map { it.server }, made.map { it.server }.distinct())
    eq("steam servers: nothing answers", run(near = listOf("a:443"), totalMs = 200) { FakeAttempt(it, null) }, null)
    eq("steam servers: the one that is known comes first", run(known = "k:443") { FakeAttempt(it, 5) }, "k:443")
    eq("steam servers: and alone", made.size, 1)
    eq("steam servers: a known one that is silent now", run(known = "k:443", near = listOf("k:443")) { FakeAttempt(it, if (it == null) 5 else null) }, "usual")
    val from = System.nanoTime()
    eq("steam servers: a cancelled sign-in looks for no other", run(near = listOf("a:443"), totalMs = 20_000,
        givenUp = { System.nanoTime() - from > 20_000_000L }) { FakeAttempt(it, null) }, null)
    eq("steam servers: and is over at once", made.size to (System.nanoTime() - from < 5_000_000_000L), 1 to true)

    eq("steam servers: a server", SteamCm.hostPort("cmp1-hkg1.steamserver.net:443"), "cmp1-hkg1.steamserver.net" to 443)
    eq("steam servers: of the older kind", SteamCm.hostPort("${SteamCm.PLAIN}[2001:db8::1]:27017"), "2001:db8::1" to 27017)
    eq("steam servers: no server", listOf("host", ":443", "host:0", "host:x", "host:70000").map { SteamCm.hostPort(it) }, List(5) { null })
    check("steam servers: every one of ours is one", SteamCm.NEARBY.all { SteamCm.hostPort(it) != null })
    eq("steam servers: the directory's answer", SteamCm.parse("""{"response":{"serverlist":[
        {"endpoint":"a:27019","legacy_endpoint":"a:27019","type":"websockets","realm":"steamglobal"},
        {"endpoint":"1.2.3.4:27017","type":"netfilter","realm":"steamglobal"}, {"endpoint":"cn:443","type":"websockets","realm":"steamchina"},
        {"endpoint":"b:443","type":"websockets","realm":"steamglobal"}, {"endpoint":"b:443","type":"websockets"}, {"endpoint":"broken"}],"success":true}}"""),
        listOf("b:443", "a:27019", "${SteamCm.PLAIN}1.2.3.4:27017"))
    eq("steam servers: a page of something else", SteamCm.parse("<html>{}</html>"), emptyList<String>())
    eq("steam servers: those that answer, the quickest first, plain ones last",
        SteamCm.reachable(listOf("slow:443", "${SteamCm.PLAIN}old:27017", "dead:443", "quick:443", "never:443", "other:27019"), maxWaitMs = 700) { s, _ ->
            if (s == "never:443") try { Thread.sleep(5_000) } catch (_: InterruptedException) { return@reachable false }
            if (s == "slow:443") Thread.sleep(200)
            s != "dead:443"
        }, listOf("quick:443", "slow:443", "other:27019", "${SteamCm.PLAIN}old:27017"))

    val dir = java.nio.file.Files.createTempDirectory("steamcm").toFile()
    try {
        val f = java.io.File(dir, "steam/cm_server")
        val day = 24L * 3600 * 1000
        eq("steam servers: nothing kept", SteamCm.remembered(f, 0), null)
        SteamCm.remember(f, "a:443", now = day)
        eq("steam servers: kept", SteamCm.remembered(f, 2 * day), "a:443")
        SteamCm.remember(f, "a:443", now = 5 * day)
        eq("steam servers: for a week from the first time", listOf(7, 8, 9).map { SteamCm.remembered(f, it * day) }, listOf("a:443", null, null))
        eq("steam servers: not with a clock set back", SteamCm.remembered(f, 0), null)
        SteamCm.remember(f, "b:443", now = 9 * day)
        eq("steam servers: another takes its place", SteamCm.remembered(f, 9 * day), "b:443")
        SteamCm.remember(f, null)
        check("steam servers: forgotten", !f.exists() && dir.walk().none { it.name.endsWith(".tmp") })
        f.writeText("rubbish")
        eq("steam servers: a damaged file", SteamCm.remembered(f), null)

        val config = java.io.File(dir, "Steam/config/steamconsole.cfg")
        SteamCm.forceForClient(dir, "a:443")
        eq("steam servers: Valve's client is told", config.readText(), "cm_force_change a:443\n")
        SteamCm.forceForClient(dir, "${SteamCm.PLAIN}a:27017")
        check("steam servers: only of a web socket", !config.exists())
        SteamCm.forceForClient(dir, "a:443")
        SteamCm.forceForClient(dir, null)
        check("steam servers: and chooses by itself again", !config.exists())
        config.writeText("log_something 1\n")
        SteamCm.forceForClient(dir, "a:443")
        SteamCm.forceForClient(dir, null)
        eq("steam servers: a file with other commands stays", config.readText(), "log_something 1\n")
    } finally { dir.deleteRecursively() }

    val r = listOf("a:443", "b:443", "${SteamCm.PLAIN}c:27017")
    val f1 = SteamCm.nextAfterFailure(r, null, emptyList())
    eq("steam servers: after Valve's choice fails, the quickest web socket", f1.first, "a:443")
    val f2 = SteamCm.nextAfterFailure(r, f1.first, f1.second)
    eq("steam servers: after a forced server fails, back to Valve's own choice", f2.first, null)
    val f3 = SteamCm.nextAfterFailure(r, f2.first, f2.second)
    eq("steam servers: if Valve's choice fails too, a different forced one (not the one that just failed)", f3.first, "b:443")
    eq("steam servers: no web socket answers, nothing forced", SteamCm.nextAfterFailure(emptyList(), null, emptyList()).first, null)
}

/** When the Steam host goes by itself (SteamHostIdle.kt). */
private fun steamHostIdleTests() {
    val i = SteamHostIdle(600)
    check("steam host: the launcher on screen holds it", !i.over(0, false, true) && !i.over(5000, false, true))
    check("steam host: a game holds it", !i.over(9000, true, false))
    check("steam host: neither, its time runs from there", !i.over(9100, false, false) && !i.over(9699, false, false) && i.over(9700, false, false))
    check("steam host: back in time, it begins anew", !i.over(9800, false, true) && !i.over(9900, false, false) && !i.over(10400, false, false) && i.over(10500, false, false))
    val s = SteamHostIdle(600)
    s.swipedAway()
    check("steam host: swiped away, the game that closes is waited for", !s.over(0, true, false) && s.leaving)
    check("steam host: ... then it goes at once", s.over(3, false, false))
    val b = SteamHostIdle(600)
    b.swipedAway()
    check("steam host: swiped away and opened again: it stays", !b.over(0, false, true) && !b.leaving && !b.over(3, false, false) && b.over(603, false, false))
}

private fun npuPacksTests() {
    val files = java.io.File(System.getProperty("java.io.tmpdir"), "mlr_packs_${System.nanoTime()}").apply { mkdirs() }
    val arm = 183
    val dsp = 164
    fun set(vararg archs: String) = linkedMapOf(
        "lib/libQnnHtp.so" to elf(arm, "htp"), "lib/libQnnHtpPrepare.so" to elf(arm, "prepare"),
        "lib/libQnnSystem.so" to elf(arm, "system v2.48.40.260702112233_1 2.48.40")).apply {
        for (a in archs) {
            put("lib/libQnnHtpV${a}Stub.so", elf(arm, "stub $a"))
            put("adsp/libQnnHtpV${a}Skel.so", elf(dsp, "skel $a"))
        }
    }
    fun install(name: String, data: ByteArray, chip: String? = "73", cancelled: Boolean = false) =
        NpuPacks.install(files, name, data.inputStream(), data.size.toLong(), chip, { cancelled }) {}
    fun refusal(data: ByteArray, cancelled: Boolean = false) =
        (runCatching { install("x.tar", data, cancelled = cancelled) }.exceptionOrNull() as? NpuPacks.Refused)?.let { (it.why.name + " " + it.what).trim() } ?: "installed"
    fun zstd(d: ByteArray) = com.github.luben.zstd.Zstd.compress(d)
    fun gz(d: ByteArray) = java.io.ByteArrayOutputStream().also { o -> java.util.zip.GZIPOutputStream(o).use { it.write(d) } }.toByteArray()
    fun xz(d: ByteArray) = java.io.ByteArrayOutputStream().also { o -> org.tukaani.xz.XZOutputStream(o, org.tukaani.xz.LZMA2Options(1)).use { it.write(d) } }.toByteArray()
    fun sum(b: ByteArray) = java.security.MessageDigest.getInstance("SHA-256").digest(b).joinToString("") { "%02x".format(it) }

    check("packs: none at first", NpuPacks.list(files).isEmpty() && NpuPacks.active(files, "73") == null)
    val p = install("neuralscale-npu-v73.tzst", zstd(tarOf(set("73") + mapOf("LICENSES/LICENSE.pdf" to ByteArray(9), "other.bin" to ByteArray(700)))))
    eq("packs: its name", p.title, "QNN 2.48.40.260702 · Hexagon V73")
    eq("packs: the files are where the engine looks", p.dir.walkTopDown().filter { it.isFile }.map { it.relativeTo(p.dir).path.replace('\\', '/') }.toSet(),
        set("73").keys + setOf("LICENSES/LICENSE.pdf", "pack.txt"))
    check("packs: and whole", java.io.File(p.dir, "lib/libQnnHtp.so").readBytes().contentEquals(set("73").getValue("lib/libQnnHtp.so")))
    eq("packs: used without a choice on its chip", NpuPacks.active(files, "73")?.id, p.id)
    check("packs: not on another", NpuPacks.active(files, "79") == null && NpuPacks.active(files, null) == null)

    val both = set("79", "81") + mapOf("adsp/libQnnHtpV81.so" to elf(dsp, "more"), "adsp/libqnnhtpv81.cat" to ByteArray(5))
    eq("packs: of several, the chip's", install("two.tar.gz", gz(tarOf(both)), "79").let { q -> q.arch to java.io.File(q.dir, "adsp").list()!!.toList() }, "79" to listOf("libQnnHtpV79Skel.so"))
    eq("packs: else the newest, with all its files", install("two.tar.xz", xz(tarOf(both))).let { q -> q.arch to java.io.File(q.dir, "adsp").list()!!.toSet() },
        "81" to setOf("libQnnHtpV81Skel.so", "libQnnHtpV81.so", "libqnnhtpv81.cat"))
    eq("packs: three now", NpuPacks.list(files).size, 3)
    NpuPacks.choose(files, "file-2.48.40.260702-v81")
    eq("packs: the player's choice", NpuPacks.active(files, "73")?.arch, "81")
    check("packs: deleted", NpuPacks.delete(files, "file-2.48.40.260702-v81"))
    eq("packs: then the chip's again", NpuPacks.active(files, "73")?.arch, "73")
    eq("packs: the same one again takes its place", install("again.tar", tarOf(set("73"), longNames = true)).id to NpuPacks.list(files).size, p.id to 2)

    val sdk = LinkedHashMap<String, ByteArray>()
    for ((n, b) in set("73")) if (n.startsWith("lib/")) {
        sdk["sdk/lib/x86_64-linux-clang/" + n.substring(4)] = elf(62, "pc")
        sdk["sdk/lib/aarch64-oe-linux-gcc11.2/" + n.substring(4)] = elf(arm, "linux")
        sdk["sdk/lib/aarch64-android/" + n.substring(4)] = b
    } else sdk["sdk/lib/hexagon-v73/unsigned/" + n.substring(5)] = b
    check("packs: from a whole SDK, Android's", install("sdk.zip", zipOf(sdk)).let { String(java.io.File(it.dir, "lib/libQnnHtp.so").readBytes()).endsWith("htp") })
    val old = set("75").mapValues { (n, b) -> if (n.endsWith("System.so")) elf(arm, "no version") else b }
    eq("packs: the version from the file's name", install("qnn-runtime-2.31.0.aar", zipOf(old.mapKeys { "jni/arm64-v8a/" + it.key.substringAfter('/') })).title, "QNN 2.31.0 · Hexagon V75")

    val before = NpuPacks.list(files).map { it.id }
    eq("packs: no skel", refusal(tarOf(set("73") - "adsp/libQnnHtpV73Skel.so")), "MISSING libQnnHtpV73Skel.so")
    eq("packs: no compiler", refusal(tarOf(set("73") - "lib/libQnnHtpPrepare.so")), "MISSING libQnnHtpPrepare.so")
    eq("packs: a PC's library", refusal(tarOf(set("73") + mapOf("lib/libQnnHtp.so" to elf(62, "pc")))), "WRONG_FILE libQnnHtp.so")
    eq("packs: not an archive", refusal(ByteArray(5000) { 65 }), "NOT_ARCHIVE")
    eq("packs: an empty file", refusal(ByteArray(0)), "NOT_ARCHIVE")
    eq("packs: cut short", refusal(tarOf(set("73")).copyOf(2000)), "DAMAGED")
    for ((how, pack) in listOf("zstd" to ::zstd, "gz" to ::gz, "xz" to ::xz))
        eq("packs: cut short inside $how", refusal(pack(tarOf(set("73"))).let { it.copyOf(it.size / 2) }), "DAMAGED")
    eq("packs: cancelled", refusal(tarOf(set("73")), cancelled = true), "CANCELLED")
    val list = set("73").entries.joinToString(",", "{\"files\":{", "}}") { "\"${it.key}\":\"${sum(it.value)}\"" }
    eq("packs: the manifest's sums are right", refusal(tarOf(set("73") + mapOf("manifest.json" to list.toByteArray()))), "installed")
    eq("packs: and one is not", refusal(tarOf(set("73") + mapOf("manifest.json" to list.replace(sum(set("73").getValue("adsp/libQnnHtpV73Skel.so")), "0".repeat(64)).toByteArray()))), "DAMAGED libQnnHtpV73Skel.so")
    eq("packs: a path that leads out writes nothing there", install("out.tar", tarOf(set("73").mapKeys { "../../../" + it.key })).id, p.id)
    eq("packs: what was refused changed nothing", NpuPacks.list(files).map { it.id } to files.list()!!.toList(), before to listOf("npu"))
    java.io.File(p.dir, "lib/libQnnSystem.so").apply { setWritable(true); appendText("x") }
    check("packs: one with a changed file is not offered", NpuPacks.list(files).none { it.id == p.id })
    java.io.File(files, "qnn").mkdirs()
    java.io.File(files, "qnn/version").writeText("2.48.0 v73")
    NpuPacks.list(files)
    check("packs: what is left of the old folder goes", !java.io.File(files, "qnn").exists())
    files.deleteRecursively()
}

fun libraryOrderTests() {
    val steam = LibraryOrder.Source.STEAM
    fun item(id: String, name: String, source: LibraryOrder.Source = steam, ok: Boolean = true, size: Long = 0, played: Long = 0) =
        LibraryOrder.Item(id, name, source, ok, size, played)
    eq("order: a store's installation counts before the files' marks", LibraryOrder.source("gog", "Steam"), LibraryOrder.Source.GOG)
    eq("order: own files with Steam's marks", LibraryOrder.source("", "Steam"), steam)
    eq("order: a disk image of an App Store game", LibraryOrder.source("dmg", "App Store"), LibraryOrder.Source.FILES)
    eq("order: nothing known", LibraryOrder.source("", ""), LibraryOrder.Source.FILES)
    val a = item("a", "dredge", LibraryOrder.Source.EPIC, size = 2, played = 5)
    val b = item("b", "Control", ok = false, size = 40)
    val c = item("c", "Valheim", size = 1, played = 9)
    val d = item("d", "Abzu")
    val all = listOf(a, b, c, d)
    fun ids(filter: String = LibraryOrder.ALL, query: String = "", sort: LibraryOrder.Sort = LibraryOrder.Sort.RECENT) = LibraryOrder.pick(all, filter, query, sort).joinToString("") { it.id }
    eq("order: last started first, then by name", ids(), "cadb")
    eq("order: by name, whatever the case", ids(sort = LibraryOrder.Sort.NAME), "dbac")
    eq("order: by size, unknown ones last", ids(sort = LibraryOrder.Sort.SIZE), "bacd")
    eq("order: supported only", ids(LibraryOrder.SUPPORTED), "cad")
    eq("order: one store", ids("epic"), "a")
    eq("order: search", ids(query = " RED "), "a")
    eq("order: search within a filter", ids("epic", "Val"), "")
    eq("order: filters", LibraryOrder.filters(all), listOf("all", "supported", "steam", "epic"))
    eq("order: no filter that changes nothing", LibraryOrder.filters(listOf(c, d)), listOf("all"))
    eq("order: one game needs no filters", LibraryOrder.filters(listOf(c)), emptyList<String>())
    eq("order: the large card is the last started game", LibraryOrder.hero(all, "d")?.id, "c")
    eq("order: before any start the last opened one", LibraryOrder.hero(listOf(b, d), "b")?.id, "b")
    eq("order: else the first by name", LibraryOrder.hero(listOf(b, d), null)?.id, "d")
    eq("order: no games, no large card", LibraryOrder.hero(emptyList(), "b")?.id, null)
    eq("order: an unknown order is the usual one", LibraryOrder.sort("?"), LibraryOrder.Sort.RECENT)
}

fun gameOptionsTests() {
    // What stands under a title and what is behind "More".
    eq("option text: a short one stays whole", GameOption.split(" One. Two. "), "One. Two." to "")
    val long = "X".repeat(200)
    eq("option text: the first sentence of a long one", GameOption.split("The first sentence. $long"), "The first sentence." to long)
    eq("option text: a point inside a sentence", GameOption.split("Some games, e.g. so and so, use it. $long"), "Some games, e.g. so and so, use it." to long)
    eq("option text: a word is not a sentence", GameOption.split("Yes. The rest of it says why. $long"), "Yes. The rest of it says why." to long)
    eq("option text: no sentence short enough", GameOption.split("$long. End"), "" to "$long. End")

    var height = 720
    var hdr = false
    var fps = 61
    var typed = "-windowed"
    var visible = true
    val options = GameOptions(listOf(
        GameOption("height", "pic", "Size", "Render height", Control.Choice({ listOf("720p", "1080p (usual)") }, { 1 }, { if (height == 720) 0 else 1 },
            brief = { listOf("720p", "1080p")[it] }) { height = if (it == 0) 720 else 1080 }),
        GameOption("hdr", "pic", "Screen", "HDR output", Control.Toggle({ false }, { hdr }) { hdr = it }, about = { "Brighter lights" }, shown = { visible }),
        GameOption("fps", "spd", "Screen", "Frame limit", Control.Slider(0, 120, 5, 60, { "$it fps" }, { fps }) { fps = it }, about = { "Less heat at any height" }),
        GameOption("args", "lau", "Start", "Launch options", Control.Field("", 1, { typed }) { typed = it }),
        GameOption("go", "lau", "Start", "Compile now", Control.Action {}),
    ))
    val sections = listOf("pic" to "Picture", "spd" to "Speed", "lau" to "Start and store")
    fun ids(q: String) = options.find(q, sections).map { (name, list) -> name to list.map { it.id } }
    eq("options: groups in their order", options.groups("pic").map { it.first to it.second.map { o -> o.id } }, listOf("Size" to listOf("height"), "Screen" to listOf("hdr")))
    eq("options: changed ones; a slider between two steps and typed text are not", options.changed().map { it.id }, listOf("height"))
    eq("options: the row's short value", options.all[0].control.value(), "720p")
    hdr = true
    eq("options: changed in a section", listOf("pic", "spd").map { options.changedIn(it) }, listOf(2, 0))
    visible = false
    eq("options: what is not shown is not counted", options.changedIn("pic"), 1)
    eq("options: nor found", ids("hdr"), emptyList<Pair<String, List<String>>>())
    visible = true
    options.changed().forEach { it.control.reset() }
    eq("options: all back to the usual", listOf(height, hdr, fps, typed, options.changed().size), listOf(1080, false, 61, "-windowed", 0))
    eq("find: by a word of the title, of the text", ids("HEIGHT"), listOf("Picture" to listOf("height"), "Speed" to listOf("fps")))
    eq("find: every word has to be there", ids(" frame  heat "), listOf("Speed" to listOf("fps")))
    eq("find: by the section's name", ids("store"), listOf("Start and store" to listOf("args", "go")))
    eq("find: the title's match before the text's", GameOptions(listOf(
        GameOption("b", "pic", "", "Other", Control.Info, about = { "about sound" }), GameOption("a", "pic", "", "Sound", Control.Info)))
        .find("sound", sections).single().second.map { it.id }, listOf("a", "b"))
    eq("find: nothing typed", ids("  ").size, 0)
    // No usual value (-1, null): never counted as changed.
    eq("options: without a usual value", listOf(Control.Choice({ listOf("a") }, { -1 }, { 0 }) {}.changed, Control.Toggle({ null }, { true }) {}.changed), listOf(false, false))
}

/** What goes from a game's shader cache with a driver (DriverCaches.kt), on real files. */
private fun driverCachesTests() {
    val a = "a".repeat(32); val b = "b".repeat(32); val sys = "0".repeat(32)
    val key = "0123456789abcdef"
    val root = java.io.File(System.getProperty("java.io.tmpdir"), "mlr_driver_caches_${System.nanoTime()}")
    fun make(vararg names: String) { root.deleteRecursively(); for (n in names) java.io.File(root, n).apply { parentFile.mkdirs(); writeText("12345") } }
    fun left() = root.walkTopDown().filter { it.isFile }.map { it.relativeTo(root).path.replace('\\', '/') }.toSortedSet().toList()
    fun turnip(id: String, vararg ids: String) = DriverCaches.Owner(id, "libvulkan_freedreno.so", true, ids.toSet())
    val adreno = DriverCaches.Owner("adreno", "vulkan.adreno.so", false, setOf(b))
    val common = arrayOf("pso_library/index", "hot_pipelines.txt", "v7/translator.id", "v7/samplers.txt")
    val phone = arrayOf("v7/vk_pipeline_cache.$sys.bin", "v7/vk_pipeline_cache.$sys.warmed.v2.txt", "v7/fs_$key.spv", "v7/functions.$sys.k3.idx")
    val mine = arrayOf("driver_cache@T_26/mesa_shader_cache_db/part0/mesa_cache.db", "driver_cache@T_26@ir3-nouboopt/x", "v7/vk_pipeline_cache.${a}_q65536.ondisk.txt",
        "v7/vk_pipeline_cache.${a}_q65536.begun.txt", "v7/vk_pipeline_cache.${a}_q65536.bin.hot", "v7/vk_pipeline_cache_ir3-nouboopt.${a}_q65536.particles.pack",
        "v7/cs_${key}_q65536.spv", "v7/functions.${sys}_q65536.k3.idx")
    make(*common, *phone, *mine)
    val found = DriverCaches.find(root, turnip("T_26", a), emptyList())
    eq("driver caches: their size", found.bytes, 5L * mine.size)
    check("driver caches: all removed", found.remove())
    eq("driver caches: only its own went", left(), (common + phone).sorted())
    check("driver caches: a second time there is nothing", DriverCaches.find(root, turnip("T_26", a), emptyList()).nothing)

    // Another driver with the same abilities reads the same translated shaders; its pipelines name them.
    val other = arrayOf("driver_cache@T_27/y", "v7/vk_pipeline_cache.${b}_q65536.ondisk.txt")
    make(*common, *phone, *mine, *other)
    DriverCaches.find(root, turnip("T_26", a), listOf(turnip("T_27", b))).remove()
    eq("driver caches: what two drivers share stays", left(), (common + phone + other + arrayOf("v7/cs_${key}_q65536.spv", "v7/functions.${sys}_q65536.k3.idx")).sorted())
    // The phone's own driver builds from the variant without a name.
    make(*common, *phone, "v7/vk_pipeline_cache.$a.bin")
    DriverCaches.find(root, turnip("T_26", a), emptyList()).remove()
    eq("driver caches: the phone's driver keeps its shaders", left(), (common + phone).sorted())
    // Never run since the ids are noted: nothing is guessed, but the old common folder goes with the last Mesa driver.
    make(*common, "driver_cache/z", "driver_cache_ir3-x/z", "zink_cache/z", "v7/vk_pipeline_cache.${a}_q1.bin")
    check("driver caches: another Turnip still uses the old folder", DriverCaches.find(root, turnip("T_26"), listOf(turnip("T_27"))).nothing)
    DriverCaches.find(root, turnip("T_26"), listOf(adreno)).remove()
    eq("driver caches: the old common folder with the last of them", left(), (common + arrayOf("zink_cache/z", "v7/vk_pipeline_cache.${a}_q1.bin")).sorted())
    // The same package twice, a name that begins like another's.
    make("driver_cache@T/z", "driver_cache@T_2/z", "v7/vk_pipeline_cache.$a.bin")
    DriverCaches.find(root, turnip("T", a), listOf(turnip("T_2", a))).remove()
    eq("driver caches: installed twice", left(), listOf("driver_cache@T_2/z", "v7/vk_pipeline_cache.$a.bin"))
    make("zink_cache@adreno/z", "zink_cache/z")
    DriverCaches.find(root, adreno, emptyList()).remove()
    eq("driver caches: OpenGL games", left(), listOf("zink_cache/z"))
    // Shaders blamed for GPU faults are blamed on one driver.
    val list = java.io.File(root, "v7/gpu_faults.txt")
    fun faults() { make("v7/gpu_faults.txt"); list.writeText("fs:0123456789ab e3 d=libvulkan_freedreno.so draw 5\ncs:0123456789ab e3 d=system dispatch\n") }
    faults()
    DriverCaches.find(root, turnip("T"), listOf(adreno)).remove()
    eq("driver caches: its faults", list.readLines(), listOf("cs:0123456789ab e3 d=system dispatch"))
    faults()
    check("driver caches: another package with the same library", DriverCaches.find(root, turnip("T"), listOf(turnip("T_2"))).nothing)
    java.io.File(root, DriverCaches.IDS_FILE).writeText("$a\n\nnot an id\n$b\n")
    eq("driver caches: the noted ids", DriverCaches.idsIn(root), setOf(a, b))
    eq("driver caches: none noted", DriverCaches.idsIn(java.io.File(root, "none")), emptySet<String>())
    check("driver caches: no cache folder", DriverCaches.find(java.io.File(root, "none"), adreno, emptyList()).nothing)
    root.deleteRecursively()
}

/** A game's process on its way out, from what /proc says (GameClosing). */
private fun processEndTests() {
    fun stat(state: String, flags: Long, name: String = "Machlator:game") = "21473 ($name) $state 1628 1628 0 0 -1 $flags 52 0 0 0 1 2 0 0 20 0 97"
    fun status(shared: String, own: String = "0000000000000000") = "Name:\tMachlator:game\nState:\tS (sleeping)\nSigPnd:\t$own\nShdPnd:\t$shared\nSigBlk:\t0000000000000100\n"
    val none = status("0000000000000000")
    eq("process end: a running game", ProcessEnd.leaving(stat("S", 0x40404140), none), false)
    eq("process end: PF_EXITING", ProcessEnd.leaving(stat("D", 0x40404144), none), true)
    eq("process end: a zombie", ProcessEnd.leaving(stat("Z", 0x40404140), none), true)
    eq("process end: SIGKILL waits", ProcessEnd.leaving(stat("D", 0x40404140), status("0000000000000100")), true)
    eq("process end: SIGKILL waits for its first thread", ProcessEnd.leaving(stat("D", 0x40404140), status("0000000000000000", "0000000000000100")), true)
    eq("process end: another signal waits", ProcessEnd.leaving(stat("S", 0x40404140), status("0000000000004000")), false)
    eq("process end: brackets in the name", ProcessEnd.leaving(stat("S", 0x40404140, "a) Z (b"), none), false)
    eq("process end: nothing to read", ProcessEnd.leaving("", ""), false)
}

/** Did the phone restart while a game ran (PhoneRestart)? */
private fun runRecordTests() {
    val started = RunRecord.text(41, 5000L)
    eq("phone restart: cut by it", RunRecord.cutByRestart(started, 42, 0L), 5000L)
    eq("phone restart: an older game's end does not count", RunRecord.cutByRestart(started, 43, 4999L), 5000L)
    eq("phone restart: the game had ended before", RunRecord.cutByRestart(started, 42, 5001L), null)
    eq("phone restart: the phone runs on", RunRecord.cutByRestart(started, 41, 0L), null)
    eq("phone restart: reset to the factory state", RunRecord.cutByRestart(started, 2, 0L), null)
    eq("phone restart: no game yet", RunRecord.cutByRestart(null, 42, 0L), null)
    eq("phone restart: not a record", RunRecord.cutByRestart("41", 42, 0L), null)
    eq("phone restart: the phone does not count its starts", RunRecord.cutByRestart(RunRecord.text(0, 5000L), 0, 0L), null)
}

/** Games made by NxNative: found, set and made ready to start. The files are made up here. */
private fun nxNativeTests() {
    val root = java.nio.file.Files.createTempDirectory("nxnative").toFile()
    fun put(path: String, text: String) = java.io.File(root, path).apply { parentFile.mkdirs(); writeText(text) }
    fun game(title: String, state: String = "ready"): java.io.File {
        put("NxNative Games/${title}_build/nxnative-game.txt", "name=A game\nstate=$state\napp=$title.app\n")
        put("NxNative Games/${title}_build/$title.app/Contents/Info.plist", "x")
        put("NxNative Games/${title}_build/$title.app/Contents/MacOS/nxnative-game", "x")
        return java.io.File(root, "NxNative Games/${title}_build/$title.app")
    }
    val nx = java.io.File(root, "NxNative/NxNative.app")
    val a = game("01"); game("02", "unpacked"); put("NxNative Games/03_build/03.app/Contents/Info.plist", "x"); put("NxNative Games/unpack-log.txt", "x")
    val dir = NxNativeFiles.gamesDir(nx)!!
    eq("nxnative: the games that are ready", NxNativeFiles.games(dir).map { it.path }, listOf(a.path))
    eq("nxnative: no folder of games", NxNativeFiles.games(java.io.File(root, "none")), emptyList<java.io.File>())
    eq("nxnative: the game's folder", NxNativeFiles.folderOf(a)?.name, "01_build")
    eq("nxnative: another bundle has none", NxNativeFiles.folderOf(nx), null)

    eq("nxnative: no icon", NxNativeFiles.icon(a), null)
    put("NxNative Games/01_build/extract/v1/icon.jpg", "1").setLastModified(1000)
    put("NxNative Games/01_build/extract/v2/icon.jpg", "2")
    eq("nxnative: the newest unpacked icon", NxNativeFiles.icon(a)?.readText(), "2")
    put("NxNative Games/01_build/01.app/Contents/Resources/icon.jpg", "app")
    eq("nxnative: the app's own icon", NxNativeFiles.icon(a)?.readText(), "app")

    val env = put("NxNative Games/01_build/01.app/Contents/Resources/dm/env.txt",
        "DM_NVN_RUNTIME_LIBRARY=/old\n# NxNative settings\nDM_FPS_TARGET=30\nDM_GONE=1\n# NxNative settings end\n# mine\nDM_LANG=ru")
    val list = listOf("DM_FPS_TARGET\tchoice\tGame\t60\t\t\tFrame rate\t\t30=30 fps\t60=60 fps - default",
        "DM_RUMBLE\ttoggle\tControls\t1\t\t\tRumble\tA note\t1=on\t0=off",
        "DM_RUMBLE_GAIN\tchoice\tControls\t1\tDM_RUMBLE=1\t\tStrength\t\t0.5=50%\t1=100% - default",
        "DM_LANG\tchoice\tGame\ten-US\t\t\tLanguage\t\ten-US=English\tru=Russian", "damaged\ttoggle").joinToString("\n", "# 0.1.25\n", "\n")
    eq("nxnative: no list yet", NxNativeFiles.Settings(a, false).rows.size, 0)
    put("NxNative Games/01_build/01.app/Contents/Resources/dm/nxnative-settings.en.tsv", list)
    val s = NxNativeFiles.Settings(a, false)
    val (fps, rumble, gain, lang) = s.rows
    eq("nxnative: the settings", s.rows.map { it.name }, listOf("DM_FPS_TARGET", "DM_RUMBLE", "DM_RUMBLE_GAIN", "DM_LANG"))
    eq("nxnative: values", s.rows.map { s.value(it) }, listOf("30", "1", "1", "ru"))
    eq("nxnative: the player's own line counts", s.rows.map { s.fixed(it) }, listOf(false, false, false, true))
    eq("nxnative: what was changed", s.changed().map { it.name }, listOf("DM_FPS_TARGET"))
    check("nxnative: shown with its parent", s.shown(gain))
    check("nxnative: a choice is written", s.choose(rumble, "0"))
    check("nxnative: hidden with its parent", !s.shown(gain))
    eq("nxnative: env.txt", env.readText(), "# NxNative settings\nDM_FPS_TARGET=30\nDM_RUMBLE=0\n# NxNative settings end\nDM_NVN_RUNTIME_LIBRARY=/old\n# mine\nDM_LANG=ru\n")
    s.choose(fps, "60"); s.choose(rumble, "1")
    eq("nxnative: nothing chosen, no lines", env.readText(), "DM_NVN_RUNTIME_LIBRARY=/old\n# mine\nDM_LANG=ru\n")
    eq("nxnative: read again", NxNativeFiles.Settings(a, false).let { n -> n.rows.map { n.value(it) } }, listOf("60", "1", "1", "ru"))
    s.choose(fps, "30")

    var known: String? = null
    val host = java.io.File(a, "Contents/MacOS/dmhost")
    eq("nxnative: not installed", NxNativeFiles.ready(a, null, known) { known = it }, NxNativeFiles.Trouble.NO_NXNATIVE)
    eq("nxnative: installed without its engine", NxNativeFiles.ready(a, nx, known) { known = it }, NxNativeFiles.Trouble.NO_NXNATIVE)
    val engine = put("NxNative/NxNative.app/Contents/Resources/engine/dmhost", "engine 1".repeat(70000))
    eq("nxnative: ready", NxNativeFiles.ready(a, nx, known) { known = it }, null)
    check("nxnative: the engine is in the game", host.readText() == engine.readText())
    eq("nxnative: where NxNative is", NxNativeFiles.toldNxNative(a)?.path, nx.path)
    eq("nxnative: env.txt before the start", env.readText(), "DM_NVN_RUNTIME_LIBRARY=${java.io.File(nx, "Contents/Frameworks/libnxtranslate.dylib").path}\n" +
        "# NxNative settings\nDM_FPS_TARGET=30\n# NxNative settings end\n# mine\nDM_LANG=ru\n")
    var looked = false
    NxNativeFiles.ready(a, nx, known) { looked = true }
    check("nxnative: equal engines are not read again", !looked)
    engine.writeText("engine 2".repeat(70000)); engine.setLastModified(5000)
    NxNativeFiles.ready(a, nx, known) { known = it }
    check("nxnative: a new engine of the same size", host.readText() == engine.readText())
    check("nxnative: nothing half made stays", root.walk().none { it.name.endsWith(".part") })
    eq("nxnative: a picture", listOf(NxNativeFiles.isJpeg(byteArrayOf(-1, -40, -1, -32)), NxNativeFiles.isJpeg("icns".toByteArray())), listOf(true, false))
    root.deleteRecursively()
}

/** The tables of assets/l10n against the texts themselves, every name in every language. */
private fun textTableTests(folder: java.io.File) {
    val names = com.K1rAQu.Machlator.R.string::class.java.declaredFields.filter { it.type == Int::class.javaPrimitiveType }
    val counted = com.K1rAQu.Machlator.R.plurals::class.java.declaredFields.filter { it.type == Int::class.javaPrimitiveType }
    val before = stringsLanguage
    val files = folder.listFiles()!!.sorted()
    eq("text tables: languages", files.map { it.name }, listOf("en", "es", "pt-BR", "ru", "uk", "zh-CN").map { "$it.txt" })
    var broken = 0
    for (f in files) {
        val table = TextTable(f.readText())
        stringsLanguage = f.name.substring(0, 2)
        val other = names.filter { table.text(it.name) != str(it.getInt(null)) }.map { it.name }
        check("text table ${f.name}: ${names.size} texts", names.size > 500 && other.isEmpty(), "$other")
        eq("text table ${f.name}: says which language it is", table.text("language_tag"), f.name.removeSuffix(".txt"))
        check("text table ${f.name}: ${counted.size} counted texts", counted.isNotEmpty() && counted.all { table.counted(it.name, "few") != null })
        broken += names.count { '\n' in table.text(it.name)!! }
    }
    stringsLanguage = before
    check("text tables: texts of several lines are among them", broken > 0)
    val small = TextTable("a\tone\\ntwo\\\\n\\tthree\nb#one\t%1\$d file\nb#other\t%1\$d files\nno tab here\n")
    eq("text table: line breaks and backslashes", small.text("a"), "one\ntwo\\n\tthree")
    eq("text table: forms", listOf("one", "few", "other").map { small.counted("b", it) }, listOf("%1\$d file", "%1\$d files", "%1\$d files"))
    eq("text table: a name it does not have", listOf(small.text("c"), small.counted("c", "one")), listOf(null, null))
    eq("text table: names", small.names, setOf("a", "b#one", "b#other"))
}

/** A processor without ARMv8.1's atomic commands cannot run the library (CpuFeatures.kt). */
private fun oldProcessorTests() {
    fun info(vararg features: String) = features.withIndex().joinToString("") { (i, f) -> "processor\t: $i\nBogoMIPS\t: 38.40\nFeatures\t: $f\n\n" }
    val v80 = "fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid"
    val v82 = "fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics fphp asimdhp cpuid asimdrdm lrcpc dcpop asimddp"
    check("ARMv8.0 is too old", CpuFeatures.tooOld(info(v80, v80)))
    check("ARMv8.2 is not", !CpuFeatures.tooOld(info(v82, v82)))
    check("a word that only begins like it is not it", CpuFeatures.tooOld(info("$v80 atomics128")))
    check("one core without them", CpuFeatures.tooOld(info(v82, v80)))
    check("no list is no answer", !CpuFeatures.tooOld("") && !CpuFeatures.tooOld("processor\t: 0\nFeatures\t: \n"))
}

fun main(args: Array<String>) {
    textTableTests(java.io.File(args[0]))
    nxNativeTests()
    processEndTests()
    oldProcessorTests()
    runRecordTests()
    gameOptionsTests()
    driverCachesTests()
    npuFilesTests()
    nfruFileTests()
    httpsTests()
    steamCmTests()
    steamHostIdleTests()
    steamOfflineTests()
    npuPacksTests()
    launchOptionsTests()
    runtimeVarsTests()
    launchScriptTests()
    storeInstallsTests()
    libraryIdsTests()
    runningGameNoticeTests()
    appReleaseTests()
    carouselTests()
    padTests()
    libraryOrderTests()
    println("\n$checks checks, $failures failed")
    if (failures != 0) kotlin.system.exitProcess(1)
}
