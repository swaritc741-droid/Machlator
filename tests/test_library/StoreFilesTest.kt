// PC test of how the store downloader (android-app/.../StoreDownload.kt) lays files on a disk, with a made-up store and
// no network: files grow with their data and are never given their full length ahead of it (a USB drive would fill it
// with zeros), a pause is honoured before the first chunk, a paused download goes on where it was, and data that is
// gone is downloaded again. Run by tests/test_library/run_store_files_test.py <empty folder>.

import com.K1rAQu.Machlator.SteamBuild
import com.K1rAQu.Machlator.StoreDownload
import com.K1rAQu.Machlator.StoreListing
import java.io.File
import java.io.RandomAccessFile
import java.security.MessageDigest
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

private const val CHUNK = 64 * 1024
private var failures = 0
private fun check(what: String, ok: Boolean, detail: Any? = null) {
    println((if (ok) "ok    " else "FAIL  ") + what + (detail?.let { "  ($it)" } ?: ""))
    if (!ok) failures++
}

private fun data(file: Int, chunk: Int, size: Int) = ByteArray(size).also { java.util.Random(file * 100_003L + chunk).nextBytes(it) }
private fun sha(vararg parts: ByteArray) = MessageDigest.getInstance("SHA-1").let { m -> parts.forEach { m.update(it) }; m.digest() }

private class Shop : StoreDownload.Source {
    override val hashAlgorithm = "SHA-1"
    override val servers = 4
    val fetched = AtomicInteger()
    /** The first asking of this (file, chunk) fails: it comes later than the ones behind it. */
    var late: Pair<Int, Int>? = null
    var onFetch: () -> Unit = {}
    override fun serverName(server: Int) = "server $server"
    override fun fetch(item: StoreDownload.Item, chunk: StoreDownload.Chunk, server: Int, dest: ByteArray): Int {
        @Suppress("UNCHECKED_CAST") val at = chunk.ref as Pair<Int, Int>
        onFetch()
        if (at == late) { late = null; throw java.net.SocketTimeoutException("late on purpose") }
        data(at.first, at.second, chunk.size).copyInto(dest)
        fetched.incrementAndGet()
        return chunk.size
    }
}

private fun plan(work: File): StoreDownload.Plan {
    val sizes = listOf(40 * CHUNK + 1234, 0, 5, 60 * CHUNK, CHUNK)
    val files = sizes.mapIndexed { fi, size ->
        val parts = (0 until (size + CHUNK - 1) / CHUNK).map { data(fi, it, minOf(CHUNK, size - it * CHUNK)) }
        StoreDownload.Item("d$fi/f$fi.bin", size.toLong(), if (size == 0) ByteArray(0) else sha(*parts.toTypedArray()), "g",
            parts.mapIndexed { ci, b -> StoreDownload.Chunk(sha(b), ci.toLong() * CHUNK, b.size, fi to ci) }, false)
    }
    return StoreDownload.layOut("Test", File(work, "game"), File(work, "journal"), files, listOf("empty"), emptyList(), emptyList(), "v1")
}

private fun complete(p: StoreDownload.Plan) = p.files.all { f ->
    File(p.dest, f.path).let { it.isFile && it.length() == f.size && (f.size == 0L || sha(it.readBytes()).contentEquals(f.hash)) }
}

/** A store of small files given whole; [failing] times it answers 503 before it gives [failOn]. */
private class Shelf(val files: Map<String, ByteArray>, val failOn: String = "", var failing: Int = 0) : StoreDownload.Source {
    override val hashAlgorithm = "SHA-1"
    override val servers = 3
    val asked = ArrayList<String>()
    override fun serverName(server: Int) = "server $server"
    override fun fetch(item: StoreDownload.Item, chunk: StoreDownload.Chunk, server: Int, dest: ByteArray): Int {
        asked += item.path
        if (item.path == failOn && failing-- > 0) throw java.io.IOException("Response status code does not indicate success: 503 ()")
        return files.getValue(item.path).also { it.copyInto(dest) }.size
    }
    fun look(leftOut: List<String> = emptyList(), launch: List<String> = emptyList()): StoreDownload.Look {
        val items = files.map { (path, b) ->
            StoreDownload.Item(path, b.size.toLong(), sha(b), "g", if (b.isEmpty()) emptyList() else listOf(StoreDownload.Chunk(sha(b), 0, b.size, null)),
                "/MacOS/" in path && !path.endsWith(".dylib"))
        }
        val plan = StoreDownload.layOut("Look", File("look"), File("look.journal"), items, emptyList(), emptyList(), leftOut, "v1")
        plan.launchApps = launch.map { it to "" }
        return StoreDownload(this).look(plan)
    }
}

private fun le32(v: Int) = byteArrayOf(v.toByte(), (v ushr 8).toByte(), (v ushr 16).toByte(), (v ushr 24).toByte())
private fun program(magic: Long, cpu: Int, size: Int = 20_000) = (le32(magic.toInt()) + le32(cpu)).copyOf(size)
private fun plist(exe: String) = ("<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>CFBundleExecutable</key><string>$exe</string></dict></plist>").toByteArray()

/** The look at a game before its download: the processor of what it really starts, and never a result out of a failed request. */
private fun lookTests() {
    val arm = program(0xFEEDFACF, 0x0100000C); val intel = program(0xFEEDFACF, 0x01000007); val old = program(0xFEEDFACE, 7)
    fun game(app: String, exe: String, b: ByteArray) = mapOf("$app/Contents/Info.plist" to plist(exe), "$app/Contents/MacOS/$exe" to b)

    check("an arm64 game", Shelf(game("G.app", "G", arm)).look().let { it.result == StoreListing.ARM64 && it.exe?.path == "G.app/Contents/MacOS/G" })
    check("an Intel game", Shelf(game("G.app", "G", intel)).look().result == StoreListing.INTEL_ONLY)
    check("a 32-bit game is an Intel one", Shelf(game("G.app", "G", old)).look().let { it.result == StoreListing.INTEL_ONLY && it.exe?.info?.describe() == "i386" })

    // 503 for Info.plist (2026-12-06, RoboCop: Rogue City): asked again; when it stays, an error and not "no executable".
    check("a server that fails twice is asked again", Shelf(game("G.app", "G", arm), "G.app/Contents/Info.plist", 2).look().result == StoreListing.ARM64)
    val dead = runCatching { Shelf(game("G.app", "G", arm), "G.app/Contents/Info.plist", 99).look() }
    check("a server that keeps failing is an error, not a result", dead.exceptionOrNull()?.message?.contains("503") == true, dead.getOrNull()?.describe())

    // Launch scripts: the program they start counts.
    val script = "#!/bin/bash\ncd \"$(dirname \"$0\")\"\nexport DYLD_LIBRARY_PATH=.\n./Engine \"$@\"\n".toByteArray()
    val scripted = game("S.app", "run.sh", script) + mapOf("S.app/Contents/MacOS/Engine" to arm, "S.app/Contents/MacOS/Tool" to program(0xFEEDFACF, 0x01000007, 90_000))
    check("a launch script is followed", Shelf(scripted).look().let { it.result == StoreListing.ARM64 && it.exe?.path == "S.app/Contents/MacOS/Engine" })
    val vague = game("S.app", "S", "#!/bin/sh\n\$WHERE/x\n".toByteArray()) + mapOf("S.app/Contents/MacOS/S.bin.osx" to intel, "S.app/Contents/MacOS/libfmod.dylib" to arm)
    check("a script that says nothing: the program beside it", Shelf(vague).look().let { it.result == StoreListing.INTEL_ONLY && it.exe?.path == "S.app/Contents/MacOS/S.bin.osx" })
    val lone = Shelf(game("S.app", "S", "#!/bin/sh\nmono game.exe\n".toByteArray())).look()
    check("a script with no program at all is not judged", lone.result == StoreListing.NOTHING && "not a program for the Mac" in lone.reason, lone.describe())

    // Several bundles; names in another case than Info.plist's.
    val two = game("A.app", "A", intel) + game("Bin/Game.app", "Game", arm)
    check("one arm64 bundle of two is enough", Shelf(two).look().let { it.result == StoreListing.ARM64 && it.exe?.path == "Bin/Game.app/Contents/MacOS/Game" })
    check("the store's launch option is looked at first", Shelf(two).let { s -> s.look(launch = listOf("bin/game.app")).result == StoreListing.ARM64 && s.asked.none { it.startsWith("A.app") } })
    check("an arm64 tool does not make an Intel game one", Shelf(game("G.app", "G", intel) + game("Game Updater.app", "U", arm)).look().result == StoreListing.INTEL_ONLY)
    check("names in another case", Shelf(mapOf("G.app/contents/info.plist" to plist("GAME"), "G.app/contents/macos/Game" to arm)).look().result == StoreListing.ARM64)

    // Arma 3 from Steam: an old port in a wrapper, the native program beside it, both offered by the store.
    val wrapped = game("Old.app", "Old", arm) + listOf("Old.app/Contents/Resources/eonJitIntel64.cache", "Old.app/Contents/Resources/x.vpfs", "Old.app/Contents/Frameworks/libxed.dylib").associateWith { arm }
    val both = wrapped + game("Old AS Native.app", "Native", arm)
    val options = listOf("Old.app", "Old AS Native.app")
    check("a wrapped program alone", Shelf(wrapped).look().let { it.result == StoreListing.ARM64 && it.wrapper?.kind == "eON" })
    check("the native program beside a wrapped one", Shelf(both).look(launch = options).let { it.exe?.path == "Old AS Native.app/Contents/MacOS/Native" && it.wrapper == null }, Shelf(both).look(launch = options).describe())
    check("... an Intel one is no better", Shelf(wrapped + game("Old AS Native.app", "Native", intel)).look(launch = options).let { it.exe?.path == "Old.app/Contents/MacOS/Old" && it.wrapper?.kind == "eON" })
    check("... and one the store does not start does not count", Shelf(both).look(launch = listOf("Old.app")).let { it.exe?.path == "Old.app/Contents/MacOS/Old" && it.wrapper?.kind == "eON" })
    check("the wrapper's files beside the programs count for each", Shelf(both + mapOf("game.vpfs" to arm, "libxed.dylib" to arm)).look(launch = options).wrapper?.kind == "eON")

    // Names that differ only in case are one file, on a Mac's disk as on the phone's.
    fun item(path: String, b: ByteArray, group: String = "g") = StoreDownload.Item(path, b.size.toLong(), sha(b), group, listOf(StoreDownload.Chunk(sha(b), 0, b.size, null)), false)
    fun laid(vararg items: StoreDownload.Item) = StoreDownload.layOut("Case", File("case"), File("case.journal"), items.toList(), emptyList(), emptyList(), listOf("7: add-on"), "v1")
    val a = byteArrayOf(1, 2, 3); val b = byteArrayOf(4, 5)
    val alike = laid(item("Dta/languagelist.bin", a), item("x", b), item("Dta/languageList.bin", a))
    check("two names of the same file: the first", alike.files.map { it.path } == listOf("Dta/languagelist.bin", "x") && alike.bytes == 5L, alike.files.map { it.path })
    check("... and it is noted", alike.leftOut.size == 2 && "Dta/languageList.bin" in alike.leftOut[1] && "the same file" in alike.leftOut[1], alike.leftOut)
    val differ = laid(item("Base/a.pk3", a, "1"), item("x", b), item("base/a.pk3", b, "2"))
    check("two files under one name: the last, in the first one's place", differ.files.map { it.path + it.group } == listOf("base/a.pk32", "xg") && "3 bytes, 2 taken" in differ.leftOut[1], differ.leftOut)
    check("other names stay as they are", laid(item("b", a), item("a", a), item("c", b)).let { p -> p.files.map { it.path } == listOf("b", "a", "c") && p.leftOut == listOf("7: add-on") })

    // Nothing to run, and why.
    val bare = Shelf(mapOf("hl2_osx" to intel)).look(listOf("5: no public manifest", "6: Steam gave no key (not owned)"))
    check("no .app", bare.result == StoreListing.NOTHING && bare.reason == StoreListing.REASON_NO_APP + "; 6: Steam gave no key (not owned)", bare.reason)
    check("the online services are noted", Shelf(game("G.app", "G", arm) + ("G.app/Contents/Frameworks/libEOSSDK-Mac-Shipping.dylib" to arm)).look().notes == StoreListing.EOS)
}

/** What is kept of an installed Steam game: is there an update, and what of the old version goes ([SteamBuild]). */
private fun buildTests(root: File) {
    val file = File(root, "builds/steam_10.txt")
    val depots = linkedMapOf(11 to 100L, 12 to 200L)
    SteamBuild("/games/Ten", depots, setOf(13), listOf("G.app/Contents/Info.plist", "G.app/Contents/Data/a.pak", "G.app/Contents/Data/Old/b.pak", "x y.txt")).write(file)
    val b = SteamBuild.read(file)!!
    check("the record is read as it was written", b.dest == "/games/Ten" && b.depots == depots && b.refused == setOf(13) && b.files.size == 4 && b.files[3] == "x y.txt")
    fun now(vararg d: Triple<Int, Long, Boolean>) = d.map { SteamBuild.Now(it.first, it.second, it.third) }
    check("the same versions: no update", !b.outdated(now(Triple(11, 100L, true), Triple(12, 200L, true))))
    check("another version of a depot: an update", b.outdated(now(Triple(11, 100L, true), Triple(12, 201L, true))))
    check("another version of an installed add-on: an update", b.outdated(now(Triple(11, 100L, true), Triple(12, 201L, false))))
    check("a depot Steam gave no key for says nothing", !b.outdated(now(Triple(11, 100L, true), Triple(13, 999L, true))))
    check("a new part of the game itself: an update", b.outdated(now(Triple(11, 100L, true), Triple(14, 1L, true))))
    check("an add-on that is not installed: no update", !b.outdated(now(Triple(11, 100L, true), Triple(15, 1L, false))))
    check("a depot that is gone: no update", !b.outdated(now(Triple(11, 100L, true))))
    check("what is gone", b.gone(listOf("G.app/Contents/Info.plist", "G.app/Contents/data/A.pak", "G.app/Contents/Data/c.pak", "x y.txt")) == listOf("G.app/Contents/Data/Old/b.pak"),
        b.gone(listOf("G.app/Contents/Info.plist", "G.app/Contents/data/A.pak", "x y.txt")))
    check("a folder that became a copy keeps its files", b.gone(listOf("G.app/Contents/Info.plist", "G.app/Contents/Data", "x y.txt")).isEmpty())
    file.writeText(file.readText().dropLast(5))
    check("a torn record counts for nothing", SteamBuild.read(file) == null)
    check("no record", SteamBuild.read(File(root, "builds/none.txt")) == null)
    check("the depots of a download", SteamBuild.depotsOf("steam 10 11:100,12:200") == depots, SteamBuild.depotsOf("steam 10 11:100,12:200"))
    check("a download without depots", SteamBuild.depotsOf("steam 10 ").isEmpty())

    // An installation without a record: are its files those of the version the store has now?
    val dest = File(root, "ten")
    val info = "version 2".toByteArray(); val program = ByteArray(5000) { 7 }; val pak = ByteArray(9000) { 1 }
    fun item(p: String, d: ByteArray) = StoreDownload.Item(p, d.size.toLong(), sha(d), "11", emptyList(), false)
    val items = listOf(item("G.app/Contents/Info.plist", info), item("G.app/Contents/MacOS/G", program), item("G.app/Contents/Data/a.pak", pak))
    fun put(p: String, d: ByteArray) = File(dest, p).apply { parentFile.mkdirs() }.writeBytes(d)
    put("G.app/Contents/Info.plist", info); put("G.app/Contents/MacOS/G", program); put("G.app/Contents/Data/a.pak", pak)
    fun holds() = SteamBuild.holds(dest, items) { sha(it.readBytes()) }
    check("the version of now is known by its files", holds())
    put("G.app/Contents/Info.plist", "version 1".toByteArray())
    check("another Info.plist of the same size: another version", !holds())
    put("G.app/Contents/Info.plist", info); put("G.app/Contents/Data/a.pak", ByteArray(8999))
    check("another size of a file: another version", !holds())
    File(dest, "G.app/Contents/Data/a.pak").delete()
    check("a missing file: another version", !holds())
}

fun main(args: Array<String>) {
    val root = File(args[0])
    lookTests()
    buildTests(File(args[0], "build_records"))
    val quiet = { _: Long, _: Long, _: Int -> }

    // A pause asked before the first chunk: nothing is fetched, no file takes room.
    run {
        val p = plan(File(root, "a")); val shop = Shop()
        val out = StoreDownload(shop).run(p, 8, quiet, { true })
        check("a pause at 0% is honoured", out == StoreDownload.Outcome.PAUSED && shop.fetched.get() == 0, out)
        check("... and no file was made at its full length", p.files.none { File(p.dest, it.path).length() > 0 })
    }

    val work = File(root, "b")
    val p = plan(work)
    val chunks = p.files.sumOf { it.chunks.size }
    // Stopped in the middle: files hold their data and little more.
    val shop = Shop()
    var stop = false
    val most = AtomicLong()
    shop.onFetch = {
        val onDisk = p.files.sumOf { File(p.dest, it.path).length() }
        val got = (shop.fetched.get() + 1L) * CHUNK
        most.accumulateAndGet(onDisk - got) { a, b -> maxOf(a, b) }
        if (shop.fetched.get() >= 30) stop = true
    }
    val first = StoreDownload(shop).run(p, 8, quiet, { stop })
    val kept = StoreDownload(shop).readJournal(p).chunks.size
    check("the download pauses in the middle", first == StoreDownload.Outcome.PAUSED && kept in 1 until chunks, "$kept of $chunks")
    check("files are not longer than what was fetched, but for the chunks under way", most.get() <= 8L * CHUNK, "${most.get() / CHUNK} chunks ahead")
    check("an unfinished file is shorter than it will be", p.files.any { f -> File(p.dest, f.path).let { it.isFile && it.length() < f.size } })

    // Continued, a chunk coming late: only what is missing is fetched, everything matches.
    val shop2 = Shop().apply { late = 3 to 20 }
    check("it goes on to the end", StoreDownload(shop2).run(p, 8, quiet, { false }) == StoreDownload.Outcome.DONE && shop2.late == null)
    check("only the missing chunks were fetched", shop2.fetched.get() == chunks - kept, "${shop2.fetched.get()} of ${chunks - kept}")
    check("every file matches", complete(p))
    check("the empty file and folder are there", File(p.dest, "d1/f1.bin").isFile && File(p.dest, "empty").isDirectory)

    // Data that is gone while the journal knows it: a file deleted, one cut short, one too long (cut back, its data is there).
    File(p.dest, "d4/f4.bin").delete()
    RandomAccessFile(File(p.dest, "d0/f0.bin"), "rw").use { it.setLength(10L * CHUNK + 7) }
    RandomAccessFile(File(p.dest, "d2/f2.bin"), "rw").use { it.setLength(999) }
    val shop3 = Shop()
    check("after files were spoiled it ends well", StoreDownload(shop3).run(p, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(p))
    check("only the lost chunks were fetched", shop3.fetched.get() == 1 + 31, shop3.fetched.get())

    // The journal lost, a file unfinished: what is there is taken over.
    File(work, "journal").deleteRecursively()
    RandomAccessFile(File(p.dest, "d3/f3.bin"), "rw").use { it.setLength(50L * CHUNK) }
    val shop4 = Shop()
    check("without its journal it ends well", StoreDownload(shop4).run(p, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(p))
    check("... and takes over an unfinished file", shop4.fetched.get() == 10, shop4.fetched.get())

    // What 0.3.15 left: every file at its full length, zeros, the journal knowing nothing of them.
    val q = plan(File(root, "c"))
    for (f in q.files) File(q.dest, f.path).let { it.parentFile.mkdirs(); RandomAccessFile(it, "rw").use { r -> r.setLength(f.size) } }
    check("files left at full length and empty are filled", StoreDownload(Shop()).run(q, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(q))

    // A removable drive (a USB drive, a memory card), slower than the network: what is fetched never runs far ahead of
    // what is forced to the drive and recorded, so a pause or a cancel has little to wait for. Without that hold the
    // made-up store, which answers at once, would have the whole game fetched before the first force.
    run {
        val u = plan(File(root, "u")); val shopU = Shop()
        val all = u.files.sumOf { it.chunks.size }
        val journalU = File(File(root, "u"), "journal/journal.txt")
        val ahead = AtomicLong()
        shopU.onFetch = {
            val recorded = if (journalU.isFile) journalU.readLines().count { it.startsWith("c\t") } else 0
            ahead.accumulateAndGet((shopU.fetched.get() - recorded).toLong()) { a, b -> maxOf(a, b) }
        }
        val downU = StoreDownload(shopU).apply { removableDrive = true; unsyncedMax = 8L * CHUNK }
        check("a download to a removable drive ends well", downU.run(u, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(u))
        // 8 chunks may wait for the force, one more crosses the line, 8 workers each hold one, and a force is under way.
        check("... and never fetches far ahead of what the drive holds", ahead.get() <= 8 + 1 + 8 + 8 && all > 100, "${ahead.get()} of $all chunks ahead at most")

        // Paused in the middle: little is left to force, so the pause comes at once, and it goes on from there.
        val v = plan(File(root, "v")); val shopV = Shop()
        var stopV = false
        shopV.onFetch = { if (shopV.fetched.get() >= 30) stopV = true }
        val downV = StoreDownload(shopV).apply { removableDrive = true; unsyncedMax = 8L * CHUNK }
        val t0 = System.nanoTime()
        val outV = downV.run(v, 8, quiet, { stopV })
        val ms = (System.nanoTime() - t0) / 1_000_000
        check("a download to a removable drive pauses in the middle", outV == StoreDownload.Outcome.PAUSED && shopV.fetched.get() < all, "${shopV.fetched.get()} of $all fetched, $ms ms")
        val shopW = Shop()
        check("... and goes on to the end", StoreDownload(shopW).apply { removableDrive = true }.run(v, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(v))
    }

    // A file the drive will not open for writing (on the phone: "open failed: EIO" for one damaged entry of an NTFS
    // drive; here a folder standing where the file belongs): it is removed, made anew and downloaded again, and the
    // download ends. When it cannot be removed (the folder holds something), the run ends saying which file it was.
    run {
        val x = plan(File(root, "x"))
        check("a download to check the repair of a file ends well", StoreDownload(Shop()).run(x, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(x))
        val broken = File(x.dest, "d3/f3.bin")
        broken.delete(); broken.mkdirs()
        val shopX = Shop()
        val lines = ArrayList<String>()
        val outX = runCatching { StoreDownload(shopX) { synchronized(lines) { lines += it } }.run(x, 8, quiet, { false }) }
        check("a file that cannot be opened is removed and downloaded again", outX.getOrNull() == StoreDownload.Outcome.DONE && complete(x), outX.exceptionOrNull() ?: shopX.fetched.get())
        // The chunks the 8 workers held when the file would not open were fetched for nothing and are fetched again.
        val own = x.files[3].chunks.size
        check("... only that file", shopX.fetched.get() in own..own + 8, "${shopX.fetched.get()} for $own chunks")
        check("... and the log says what was found and done", lines.any { it.contains("cannot be written") } && lines.any { it.contains("made anew") })

        // One that cannot be removed (the folder holds something) is moved aside, and the file downloaded again.
        broken.delete(); broken.mkdirs(); File(broken, "in the way").writeText("x")
        val downY = StoreDownload(Shop())
        val outY = runCatching { downY.run(x, 8, quiet, { false }) }
        val asideY = File(x.dest, StoreDownload.ASIDE_DIR).list().orEmpty()
        check("one that cannot be removed is moved aside and downloaded again", outY.getOrNull() == StoreDownload.Outcome.DONE && complete(x) &&
            downY.setAside == 1 && asideY.size == 1, outY.exceptionOrNull() ?: asideY.toList())
    }

    // The entry of the user's drive: it can be neither opened, removed, moved nor made anew under its name, while the
    // rest of its folder is fine. The folder is set aside with it; the other files keep their paths and their data.
    run {
        fun sameFolder(work: File): StoreDownload.Plan {
            val p0 = plan(work)
            val files = p0.files.mapIndexed { fi, f -> StoreDownload.Item("d/f$fi.bin", f.size, f.hash, f.group, f.chunks, false) }
            return StoreDownload.layOut("Test", File(work, "game"), File(work, "journal"), files, listOf("empty"), emptyList(), emptyList(), "v1")
        }
        val z = sameFolder(File(root, "z"))
        check("a download into one folder ends well", StoreDownload(Shop()).run(z, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(z))
        val stuck = File(z.dest, "d/f3.bin")
        val folder = stuck.parentFile
        // Unfinished, as on the drive: there is something left to write into it.
        RandomAccessFile(stuck, "rw").use { it.setLength(10L * CHUNK) }
        // The entry is refused until its folder has been moved away (the new folder of the same name is sound).
        var damaged = true
        val refuse: (String, File) -> java.io.IOException? = { op, f ->
            if (op == "rename" && f == folder) damaged = false
            if (damaged && f == stuck) java.io.IOException("$op failed: EIO (I/O error)") else null
        }
        val shopZ = Shop()
        val linesZ = ArrayList<String>()
        val downZ = StoreDownload(shopZ) { synchronized(linesZ) { linesZ += it } }.apply { fault = refuse }
        val outZ = runCatching { downZ.run(z, 8, quiet, { false }) }
        val ownZ = z.files[3].chunks.size
        check("a file the drive refuses in every way is downloaded again in a folder made anew", outZ.getOrNull() == StoreDownload.Outcome.DONE && complete(z),
            outZ.exceptionOrNull() ?: linesZ.lastOrNull())
        check("... only that file, the others kept where they were", shopZ.fetched.get() in ownZ..ownZ + 8 && downZ.setAside == 1, "${shopZ.fetched.get()} fetched for $ownZ chunks")
        check("... and the refused entry lies aside, out of the game's folder", File(z.dest, StoreDownload.ASIDE_DIR).list().orEmpty().size == 1 &&
            !File(z.dest, "d" + StoreDownload.NEW_SUFFIX).exists())

        // A drive that refuses the folder's move as well: the folder is put back as it was, and the run says which file.
        val w = sameFolder(File(root, "w"))
        check("a second download into one folder ends well", StoreDownload(Shop()).run(w, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(w))
        val stuckW = File(w.dest, "d/f3.bin")
        RandomAccessFile(stuckW, "rw").use { it.setLength(10L * CHUNK) }
        val downW = StoreDownload(Shop()).apply { fault = { op, f -> if (f == stuckW || (op == "rename" && f == stuckW.parentFile)) java.io.IOException("$op failed: EIO (I/O error)") else null } }
        val outW = runCatching { downW.run(w, 8, quiet, { false }) }
        check("when nothing can be done the run ends with the file's name", outW.exceptionOrNull()?.message?.contains("d/f3.bin could not be written") == true, outW.exceptionOrNull() ?: outW.getOrNull())
        val othersW = w.files.filterIndexed { i, _ -> i != 3 }.all { f -> File(w.dest, f.path).let { it.isFile && it.length() == f.size } }
        check("... and its folder is as it was", othersW && stuckW.length() == 10L * CHUNK && !File(w.dest, "d" + StoreDownload.NEW_SUFFIX).exists())
    }

    // A store that gives no digest of a file's pieces (Epic: slices of shared chunks, only the whole file has a checksum)
    // and a drive that does not give back what was written to it (user's log, 2026-12-13: a USB SSD, nearly every
    // megabyte of a 10 GB game, twice). The journal keeps the CRC-32 of what was written, so the check names the pieces
    // that differ: a few are fetched again, alone; many end the run after the first check, saying it is the drive.
    run {
        fun noIds(work: File): StoreDownload.Plan {
            val files = plan(work).files.map { f ->
                StoreDownload.Item(f.path, f.size, f.hash, f.group, f.chunks.map { c -> StoreDownload.Chunk(ByteArray(0), c.offset, c.size, c.ref) }, false)
            }
            return StoreDownload.layOut("Test", File(work, "game"), File(work, "journal"), files, listOf("empty"), emptyList(), emptyList(), "v1")
        }
        // What a drive that changes data does to chunk ci of file fi: its first byte is another one (the same each time).
        fun spoil(p: StoreDownload.Plan, fi: Int, ci: Int) {
            val c = p.files[fi].chunks[ci]
            RandomAccessFile(File(p.dest, p.files[fi].path), "rw").use { it.seek(c.offset); it.write(data(fi, ci, c.size)[0].toInt() xor 0x5A) }
        }
        fun written(done: Long, total: Long, phase: Int) = phase == StoreDownload.PHASE_DOWNLOAD && done == total

        val e = noIds(File(root, "e")); val shopE = Shop()
        val all = e.files.sumOf { it.chunks.size }
        check("a download without digests of the pieces ends well", StoreDownload(shopE).run(e, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(e))
        val withCrc = File(File(root, "e"), "journal/journal.txt").readLines().count { it.startsWith("c\t") && it.split('\t').size == 4 }
        check("... and the journal keeps what was written of every piece", withCrc == all, "$withCrc of $all")
        check("... which a later look at the journal reads", StoreDownload(Shop()).readJournal(e).let { it.written.size == all && it.chunks.size == all })

        val g = noIds(File(root, "g")); val shopG = Shop()
        val linesG = ArrayList<String>()
        var spoiledG = false
        val outG = runCatching {
            StoreDownload(shopG) { synchronized(linesG) { linesG += it } }.run(g, 8, { d, t, ph -> if (written(d, t, ph) && !spoiledG) { spoiledG = true; spoil(g, 3, 20) } }, { false })
        }
        check("a piece the drive gives back changed is fetched again, alone", outG.getOrNull() == StoreDownload.Outcome.DONE && complete(g) && shopG.fetched.get() == all + 1,
            outG.exceptionOrNull() ?: "${shopG.fetched.get()} fetched for $all pieces")
        check("... and the log says what was found", linesG.any { it.contains("chunk 20") && it.contains("is not what was written") && it.contains("the same wrong bytes") } &&
            linesG.any { it.contains("1 chunks in 1 files are not what was written") }, linesG.lastOrNull())

        val h = noIds(File(root, "h")); val shopH = Shop()
        val outH = runCatching {
            StoreDownload(shopH).run(h, 8, { d, t, ph -> if (written(d, t, ph)) for (fi in listOf(0, 3)) for (ci in h.files[fi].chunks.indices) spoil(h, fi, ci) }, { false })
        }
        check("a drive that changes most of what is written ends the run after the first check",
            outH.exceptionOrNull()?.message?.let { it.contains(StoreDownload.DRIVE_UNRELIABLE) && it.contains("check 1 of 2") } == true && shopH.fetched.get() == all,
            outH.exceptionOrNull() ?: outH.getOrNull())

        val k = noIds(File(root, "k")); val shopK = Shop()
        val outK = runCatching { StoreDownload(shopK).run(k, 8, { d, t, ph -> if (written(d, t, ph)) { spoil(k, 0, 5); spoil(k, 3, 7) } }, { false }) }
        check("one that changes the same pieces again ends it after the second, as the drive's fault",
            outK.exceptionOrNull()?.message?.let { it.contains(StoreDownload.DRIVE_UNRELIABLE) && it.contains("check 2 of 2") } == true && shopK.fetched.get() == all + 2,
            outK.exceptionOrNull() ?: "${outK.getOrNull()}, ${shopK.fetched.get()} fetched")
        // Continued once the drive is sound: only those pieces are fetched.
        val shopK2 = Shop()
        check("... and after that a continue fetches only those pieces", StoreDownload(shopK2).run(k, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(k) && shopK2.fetched.get() == 2,
            shopK2.fetched.get())

        // A store with digests of its chunks (Steam): the same drive, the same answer.
        val s = plan(File(root, "s")); val shopS = Shop()
        val outS = runCatching { StoreDownload(shopS).run(s, 8, { d, t, ph -> if (written(d, t, ph)) for (ci in s.files[3].chunks.indices) spoil(s, 3, ci) }, { false }) }
        check("with digests of the chunks the same drive ends the run the same way",
            outS.exceptionOrNull()?.message?.contains(StoreDownload.DRIVE_UNRELIABLE) == true && shopS.fetched.get() == all, outS.exceptionOrNull() ?: outS.getOrNull())
    }

    // Another version of the game in the folder, no journal (an installed game repaired): what is the same stays, also in
    // a file that is longer there; the room asked for is not that of data written over old data.
    File(work, "journal").deleteRecursively()
    RandomAccessFile(File(p.dest, "d3/f3.bin"), "rw").use { it.seek(59L * CHUNK); it.write(ByteArray(3 * CHUNK) { 7 }) }
    RandomAccessFile(File(p.dest, "d0/f0.bin"), "rw").use { it.seek(2L * CHUNK); it.write(ByteArray(CHUNK) { 7 }) }
    val shop5 = Shop(); val down5 = StoreDownload(shop5)
    val before = File(p.dest, "d3/f3.bin").length()
    val (_, journal5) = down5.adoptExisting(p)
    check("a look at another version's files changes none of them", File(p.dest, "d3/f3.bin").length() == before && before > p.files[3].size)
    check("... and finds what differs", down5.remaining(p, journal5) == 2L * CHUNK, down5.remaining(p, journal5))
    check("... for which no new room is asked", down5.roomNeeded(p, journal5) == StoreDownload.MARGIN, down5.roomNeeded(p, journal5))
    check("it is repaired", down5.run(p, 8, quiet, { false }) == StoreDownload.Outcome.DONE && complete(p))
    check("... with only the differing chunks fetched", shop5.fetched.get() == 2, shop5.fetched.get())

    println(if (failures == 0) "store files: OK" else "store files: FAILED $failures")
    kotlin.system.exitProcess(if (failures == 0) 0 else 1)
}
