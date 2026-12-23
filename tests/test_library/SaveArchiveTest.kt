// PC test of SaveArchive (save export / import, 2026-12-08): the exclusion rules, the zip-slip check, the manifest,
// a full export -> unpack -> replace round trip, damaged and hostile archives, and the backup rotation. Also SavesTree
// (the Files-app provider): document id -> path, hidden entries, escapes out of HOME, deletion that keeps hidden files.
// Run by tests/test_library/run_save_archive_test.py. All files are made here; no game's files are used.

import com.K1rAQu.Machlator.SaveArchive
import com.K1rAQu.Machlator.SavesTree
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.Date
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private fun <T> eq(what: String, got: T, want: T) = check(what, got == want, "got <$got>, want <$want>")

private fun write(root: File, rel: String, text: String) {
    val f = File(root, rel)
    f.parentFile.mkdirs()
    f.writeText(text)
}

private val INFO = SaveArchive.Info("com.example.game", "Example: Game", "1.2", "0.2.24")

fun ruleTests() {
    val ue = "Library/Application Support/Epic/Pal/Saved/SaveGames/0/ABC/Level.sav"
    check("UE save kept", !SaveArchive.isExcluded(ue))
    check("UE config kept", !SaveArchive.isExcluded("Library/Application Support/Epic/Pal/Saved/Config/Mac/GameUserSettings.ini"))
    check("UE logs excluded", SaveArchive.isExcluded("Library/Application Support/Epic/Pal/Saved/Logs/Pal.log"))
    check("UE crashes excluded", SaveArchive.isExcluded("Library/Application Support/Epic/Pal/Saved/Crashes/x/y.dmp"))
    check("Unity data kept", !SaveArchive.isExcluded("Library/Application Support/Airstrafe/Saleblazers/save1.dat"))
    check("Unity prefs kept", !SaveArchive.isExcluded("Library/Preferences/com.Airstrafe-Interactive.Saleblazers.plist"))
    check("Caches excluded", SaveArchive.isExcluded("Library/Caches/com.example/data.db"))
    check("keychain excluded", SaveArchive.isExcluded("Library/Keychains/machlator-keychain.bin"))
    check("token file excluded", SaveArchive.isExcluded("Library/Application Support/Epic/EOS/refresh_token.json"))
    check("cookies excluded", SaveArchive.isExcluded("Library/Cookies/Cookies.binarycookies"))
    check("shader cache excluded", SaveArchive.isExcluded("Library/Application Support/Game/ShaderCache_v2/a.bin"))
    check("tmp excluded", SaveArchive.isExcluded("tmp/x"))
    check("Documents kept", !SaveArchive.isExcluded("Documents/My Games/save.dat"))
    check("case-insensitive", SaveArchive.isExcluded("Library/CACHES/x"))
    check("a save named 'logs.sav' is kept", !SaveArchive.isExcluded("Documents/logs.sav"))

    eq("safe plain", SaveArchive.safeRelative("home/Documents/a.sav"), "Documents/a.sav")
    eq("no prefix", SaveArchive.safeRelative("Documents/a.sav"), null)
    eq("dotdot", SaveArchive.safeRelative("home/../evil"), null)
    eq("inner dotdot", SaveArchive.safeRelative("home/a/../../evil"), null)
    eq("absolute", SaveArchive.safeRelative("home//etc/passwd"), null)
    eq("backslash", SaveArchive.safeRelative("home/..\\evil"), null)
    eq("drive", SaveArchive.safeRelative("home/C:/evil"), null)
    eq("dot", SaveArchive.safeRelative("home/./a"), null)
    eq("empty", SaveArchive.safeRelative("home/"), null)

    val name = SaveArchive.defaultName("Lies of P: Overture", Date(0))
    check("default name shape", Regex("Lies_of_P_Overture_saves_\\d{8}_\\d{4}\\.zip").matches(name), name)
}

fun manifestTests() {
    val m = SaveArchive.Manifest("com.x", "T \"q\" \\ n\u0001", "1", "0.2.24", "2026-12-08T10:00:00",
        listOf(SaveArchive.FileEntry("a/b c.sav", 12, "0".repeat(64)), SaveArchive.FileEntry("Ünï/д.sav", 0, "f".repeat(64))))
    val back = SaveArchive.parseManifest(SaveArchive.manifestJson(m))
    eq("manifest round trip", back, m)
    eq("not ours", SaveArchive.parseManifest("{\"bundleId\": \"x\"}"), null)
    val empty = m.copy(files = emptyList())
    eq("empty file list", SaveArchive.parseManifest(SaveArchive.manifestJson(empty)), empty)
}

private fun zipOf(vararg entries: Pair<String, ByteArray>): ByteArray {
    val bo = ByteArrayOutputStream()
    ZipOutputStream(bo).use { z -> for ((n, b) in entries) { z.putNextEntry(ZipEntry(n)); z.write(b); z.closeEntry() } }
    return bo.toByteArray()
}

fun roundTripTests(work: File) {
    val home = File(work, "home")
    write(home, "Library/Application Support/Epic/G/Saved/SaveGames/slot1.sav", "SAVE-1")
    write(home, "Library/Application Support/Epic/G/Saved/Config/Mac/Game.ini", "[x]\ny=1")
    write(home, "Library/Application Support/Epic/G/Saved/Logs/G.log", "log")
    write(home, "Library/Keychains/machlator-keychain.bin", "SECRET")
    write(home, "Library/Preferences/com.example.game.plist", "<plist/>")
    val bo = ByteArrayOutputStream()
    val man = SaveArchive.export(home, bo, INFO)
    eq("export: 3 save files", man.files.map { it.rel }.sorted(), listOf(
        "Library/Application Support/Epic/G/Saved/Config/Mac/Game.ini",
        "Library/Application Support/Epic/G/Saved/SaveGames/slot1.sav",
        "Library/Preferences/com.example.game.plist"))
    val zipBytes = bo.toByteArray()
    check("keychain not in zip", !String(zipBytes, Charsets.ISO_8859_1).contains("SECRET"))

    // Restore into a home that has other saves, a cache and the keychain: saves replaced, the rest kept.
    val home2 = File(work, "home2")
    write(home2, "Library/Application Support/Epic/G/Saved/SaveGames/slot9.sav", "OTHER")
    write(home2, "Library/Caches/c.bin", "cache")
    write(home2, "Library/Keychains/machlator-keychain.bin", "MINE")
    val staging = File(work, "staging")
    val m2 = SaveArchive.unpack(ByteArrayInputStream(zipBytes), staging)
    eq("unpack bundle id", m2.bundleId, "com.example.game")
    eq("replace count", SaveArchive.replaceSaves(home2, staging), 3)
    eq("slot1 restored", File(home2, "Library/Application Support/Epic/G/Saved/SaveGames/slot1.sav").readText(), "SAVE-1")
    check("slot9 gone (replaced)", !File(home2, "Library/Application Support/Epic/G/Saved/SaveGames/slot9.sav").exists())
    eq("cache kept", File(home2, "Library/Caches/c.bin").readText(), "cache")
    eq("keychain kept", File(home2, "Library/Keychains/machlator-keychain.bin").readText(), "MINE")
    check("staging removed", !staging.exists())

    // Hostile and damaged archives.
    fun bad(what: String, bytes: ByteArray) {
        val r = runCatching { SaveArchive.unpack(ByteArrayInputStream(bytes), File(work, "staging_bad")) }
        check(what, r.exceptionOrNull() is SaveArchive.BadArchive, r.exceptionOrNull()?.toString() ?: "accepted")
    }
    val manifest = SaveArchive.manifestJson(SaveArchive.Manifest("com.x", "", "", "", "",
        listOf(SaveArchive.FileEntry("a.sav", 1, "0".repeat(64))))).toByteArray()
    bad("zip slip ..", zipOf("home/../../evil.txt" to "x".toByteArray(), "manifest.json" to manifest))
    bad("zip slip absolute", zipOf("/etc/evil" to "x".toByteArray(), "manifest.json" to manifest))
    bad("no manifest", zipOf("home/a.sav" to "x".toByteArray()))
    bad("checksum wrong", zipOf("home/a.sav" to "x".toByteArray(), "manifest.json" to manifest))
    bad("missing file", zipOf("manifest.json" to manifest))
    check("nothing escaped", !File(work, "evil.txt").exists() && !File(work.parentFile, "evil.txt").exists())
    // A file the manifest does not list.
    val okMan = SaveArchive.manifestJson(SaveArchive.Manifest("com.x", "", "", "", "", emptyList())).toByteArray()
    bad("unlisted file", zipOf("home/extra.sav" to "x".toByteArray(), "manifest.json" to okMan))
}

fun backupTests(work: File) {
    val home = File(work, "bhome")
    write(home, "Documents/s.sav", "1")
    val dir = File(work, "backups")
    eq("empty home: no backup", SaveArchive.backup(File(work, "nothing"), dir, INFO), null)
    for (i in 0 until 5) SaveArchive.backup(home, dir, INFO, Date(1_700_000_000_000L + i * 1000L))
    val list = SaveArchive.backups(dir)
    eq("3 backups kept", list.size, 3)
    check("newest first", list.map { it.name } == list.map { it.name }.sortedDescending())
}

// SavesTree: the document ids of the Files-app provider (SavesDocumentsProvider).
fun treeTests(work: File) {
    val games = File(work, "games")
    val key = "com.example.game"
    val home = SavesTree.homeOf(games, key)
    write(home, "Library/Application Support/Game/save1.sav", "s1")
    write(home, "Library/Keychains/machlator-keychain.bin", "k")
    write(home, "Library/Caches/c.db", "c")
    write(home, "Documents/refresh_token.json", "t")
    write(home, "Documents/notes.txt", "n")
    write(games, "other.game/data/home/x.sav", "x")
    write(games, "$key/data/settings.json", "outside home")

    val g = SavesTree.resolve(games, key)
    check("game folder resolves", g != null && g.isGameFolder && g.file == home)
    eq("root is not a node", SavesTree.resolve(games, SavesTree.ROOT_ID), null)
    val s = SavesTree.resolve(games, "$key/Library/Application Support/Game/save1.sav")
    check("save resolves", s?.file?.readText() == "s1")
    eq("save id round trip", s?.id, "$key/Library/Application Support/Game/save1.sav")
    eq("dotdot out of home", SavesTree.resolve(games, "$key/../settings.json"), null)
    eq("dotdot to other game", SavesTree.resolve(games, "$key/../../other.game/data/home/x.sav"), null)
    eq("key dotdot", SavesTree.resolve(games, "../x"), null)
    eq("key with separator char", SavesTree.resolve(games, "a\\b"), null)
    eq("empty segment", SavesTree.resolve(games, "$key//x"), null)
    eq("trailing slash", SavesTree.resolve(games, "$key/"), null)
    eq("dot segment", SavesTree.resolve(games, "$key/./Documents"), null)
    eq("NUL", SavesTree.resolve(games, "$key/a\u0000b"), null)
    eq("keychain hidden", SavesTree.resolve(games, "$key/Library/Keychains/machlator-keychain.bin"), null)
    eq("keychain folder hidden", SavesTree.resolve(games, "$key/Library/Keychains"), null)
    eq("caches hidden", SavesTree.resolve(games, "$key/Library/Caches"), null)
    eq("token file hidden", SavesTree.resolve(games, "$key/Documents/refresh_token.json"), null)
    check("new file may be resolved", SavesTree.resolve(games, "$key/Documents/new.sav") != null)

    val lib = SavesTree.resolve(games, "$key/Library")!!
    eq("Library children (hidden left out)", SavesTree.children(lib).map { it.file.name }, listOf("Application Support"))
    eq("Documents children", SavesTree.children(SavesTree.resolve(games, "$key/Documents")!!).map { it.file.name },
        listOf("notes.txt"))
    check("Library holds hidden entries", SavesTree.containsHidden(lib))
    check("Application Support holds none", !SavesTree.containsHidden(SavesTree.resolve(games, "$key/Library/Application Support")!!))

    eq("parent of file", SavesTree.parentId("$key/Documents/notes.txt"), "$key/Documents")
    eq("parent of game", SavesTree.parentId(key), SavesTree.ROOT_ID)
    eq("child of root", SavesTree.childId(SavesTree.ROOT_ID, key), key)
    check("isChild", SavesTree.isChild(key, "$key/Documents/notes.txt") && !SavesTree.isChild(key, "${key}x/a") &&
        SavesTree.isChild(SavesTree.ROOT_ID, key))
    check("bad names", listOf("", ".", "..", "a/b", "a\\b", "a\u0000").none { SavesTree.validName(it) })
    eq("free name", SavesTree.freeName(File(home, "Documents"), "notes.txt"), "notes (1).txt")

    // Deleting Library: the save goes, the keychain and the cache stay, Library stays (not empty).
    check("delete Library reports kept", !SavesTree.deleteVisible(lib))
    check("save deleted", !File(home, "Library/Application Support/Game/save1.sav").exists())
    check("keychain kept", File(home, "Library/Keychains/machlator-keychain.bin").isFile)
    check("cache kept", File(home, "Library/Caches/c.db").isFile)
    check("game folder not deleted", !SavesTree.deleteVisible(g!!) && home.isDirectory)

    // A link inside HOME pointing out of it is refused (skipped where links cannot be made, e.g. Windows without rights).
    val out = File(work, "outside").apply { mkdirs() }
    File(out, "secret.txt").writeText("x")
    val link = File(home, "Documents/escape")
    val made = runCatching { java.nio.file.Files.createSymbolicLink(link.toPath(), out.toPath()) }.isSuccess
    if (made) {
        eq("link itself refused", SavesTree.resolve(games, "$key/Documents/escape"), null)
        eq("through link refused", SavesTree.resolve(games, "$key/Documents/escape/secret.txt"), null)
        check("link not listed", SavesTree.children(SavesTree.resolve(games, "$key/Documents")!!).none { it.file.name == "escape" })
    } else {
        println("skip link checks (cannot make a symbolic link here)")
    }
}

/** A game deleted with its saves kept: the caches in its home go, everything else stays. */
fun cacheTests(work: File) {
    val home = File(work, "home")
    val kept = listOf("Library/Application Support/Epic/Pal/Saved/SaveGames/0/Level.sav", "Library/Preferences/com.example.plist",
        "Documents/logs.sav", "Library/Keychains/k.bin", "Library/Cookies/c.bin", "Library/Saved Application State/a/s.data")
    val gone = listOf("Library/Caches/com.example/data.db", "Library/Application Support/Epic/Pal/Saved/Logs/Pal.log",
        "Library/Application Support/Game/ShaderCache_v2/a.bin", "Library/Application Support/Game/deep/PipelineCache/b/c.bin", "tmp/x")
    (kept + gone).forEach { write(home, it, "x") }
    val outside = File(work, "outside")
    write(outside, "Caches/own.bin", "x")
    val linked = runCatching { java.nio.file.Files.createSymbolicLink(File(home, "Documents/link").toPath(), outside.toPath()) }.isSuccess
    val folders = SaveArchive.cacheFolders(home)
    eq("cache folders", folders.map { it.relativeTo(home).path.replace('\\', '/') }.sorted(), listOf("Library/Application Support/Epic/Pal/Saved/Logs",
        "Library/Application Support/Game/ShaderCache_v2", "Library/Application Support/Game/deep/PipelineCache", "Library/Caches", "tmp"))
    folders.forEach { SaveArchive.deleteTree(it) }
    check("saves and sign-ins stay", kept.all { File(home, it).isFile })
    check("caches are gone", gone.none { File(home, it).exists() })
    check("nothing outside was touched", File(outside, "Caches/own.bin").isFile)
    check("the home still holds files", SaveArchive.holdsFiles(home))
    val bare = File(work, "bare").apply { File(this, "Library/Preferences").mkdirs() }
    check("folders alone are no saves", !SaveArchive.holdsFiles(bare) && !SaveArchive.holdsFiles(File(work, "none")))
    if (!linked) println("skip the link's part (cannot make a symbolic link here)")
}

fun main(args: Array<String>) {
    val work = File(args.getOrElse(0) { "save_archive_work" })
    SaveArchive.deleteTree(work)
    work.mkdirs()
    ruleTests()
    manifestTests()
    roundTripTests(work)
    backupTests(work)
    treeTests(File(work, "tree"))
    cacheTests(File(work, "caches"))
    println("$checks checks, $failures failed")
    if (failures != 0) System.exit(1)
}
