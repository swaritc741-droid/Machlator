// PC test of the launcher's Steam downloader (android-app/.../SteamDownload.kt) on content Steam gives to anyone:
// the depots of "Steamworks SDK Redist" (app 1007), signed on without an account. No game and no account is involved.
//
//  1. the macOS depot: chosen by the plan, and refused, because a session without an account has no right to it;
//  2. the larger Linux depot: stopped in the middle, the journal's last line torn and a part of a written file
//     overwritten (as a crash would leave them), continued; the result compared, file by file, with Steam's SHA-1 list
//     by this test's own reading of the files.
//
// Argument: <empty folder to work in>

import com.K1rAQu.Machlator.SteamDownload
import com.K1rAQu.Machlator.SteamSession
import com.K1rAQu.Machlator.StoreDownload
import java.io.File
import java.io.RandomAccessFile
import java.security.MessageDigest
import kotlin.system.exitProcess

fun main(args: Array<String>) {
    // The library keeps threads alive: whatever happens, the process must end.
    try { test(args) } catch (e: Throwable) { e.printStackTrace(); exitProcess(1) }
}

/**
 * The parts of the test of a killed process (run_steam_test.py "kill" starts them as separate processes):
 *  phase1 - downloads until the process is killed from outside;
 *  phase2 - a new process: the journal the killed one left is read, only what it does not name is downloaded;
 *  phase3 - the journal is deleted: the files in the folder are looked at and nothing is downloaded again.
 */
fun killTest(args: Array<String>) {
    var failures = 0
    fun check(what: String, ok: Boolean, detail: String = "") {
        println((if (ok) "ok    " else "FAIL  ") + what + if (detail.isNotEmpty()) "  ($detail)" else "")
        if (!ok) failures++
    }
    val work = File(args[0])
    val lines = ArrayList<String>()
    val log = { s: String -> println(s); synchronized(lines) { lines += s }; Unit }
    val s = SteamSession(log = log)
    if (!s.connect() || s.logOnAnonymous() != "OK") { println("FAIL  no anonymous session"); exitProcess(1) }
    val game = s.describe(listOf(1007)).single()
    val servers = s.contentServers()
    val steam = SteamDownload(s, log).plan(game, File(work, "linux"), File(work, "linux.journal"), servers, only = listOf(game.depots.first { it.os == "linux" }))
    val plan = steam.plan
    val dl = StoreDownload(steam, log)
    val chunks = plan.files.sumOf { it.chunks.size }
    fun sha1(f: File): ByteArray {
        val md = MessageDigest.getInstance("SHA-1")
        f.inputStream().use { input -> val b = ByteArray(1 shl 20); while (true) { val n = input.read(b); if (n <= 0) break; md.update(b, 0, n) } }
        return md.digest()
    }
    fun bad() = plan.files.count { f -> File(plan.dest, f.path).let { !(it.isFile && it.length() == f.size && (f.size == 0L || sha1(it).contentEquals(f.hash))) } }
    fun toDownload(): Int = synchronized(lines) { lines.lastOrNull { it.contains("chunks to download") } }?.let { Regex("(\\d+) chunks to download").find(it)?.groupValues?.get(1)?.toInt() } ?: 0
    when (args[1]) {
        "phase1" -> {
            println("phase1: downloading $chunks chunks, one at a time, until killed")
            dl.run(plan, 1, { _, _, _ -> }, { false })
            println("FAIL  phase1 ran to the end: it was not killed in time")
            exitProcess(1)
        }
        "phase2" -> {
            val kept = dl.readJournal(plan).chunks.size
            check("the killed process left a journal with a part of the chunks", kept in 1 until chunks, "$kept of $chunks")
            check("the download finishes in a new process", dl.run(plan, 4, { _, _, _ -> }, { false }) == StoreDownload.Outcome.DONE)
            check("only what the journal did not name was downloaded", toDownload() == chunks - kept, "${toDownload()} downloaded, ${chunks - kept} expected")
            check("every file matches Steam's SHA-1", bad() == 0)
        }
        "phase3" -> {
            check("the journal is gone", !File(File(work, "linux.journal"), "journal.txt").exists())
            synchronized(lines) { lines.clear() }
            check("a run without the journal ends well", dl.run(plan, 4, { _, _, _ -> }, { false }) == StoreDownload.Outcome.DONE)
            val adopted = synchronized(lines) { lines.firstOrNull { it.contains("were already there") } }
            check("the files in the folder were taken over", adopted?.contains("$chunks chunks") == true, adopted ?: "no such line")
            check("nothing was downloaded again", synchronized(lines) { lines.none { it.contains("chunks to download") } })
            check("every file matches Steam's SHA-1", bad() == 0)
        }
    }
    s.close()
    println(if (failures == 0) "steam ${args[1]}: OK" else "steam ${args[1]}: FAILED $failures")
    exitProcess(if (failures == 0) 0 else 1)
}

fun test(args: Array<String>) {
    if (args.size > 1) { killTest(args); return }
    var failures = 0
    fun check(what: String, ok: Boolean, detail: String = "") {
        println((if (ok) "ok    " else "FAIL  ") + what + if (detail.isNotEmpty()) "  ($detail)" else "")
        if (!ok) failures++
    }
    val work = File(args[0])
    val s = SteamSession { println(it) }
    if (!s.connect() || s.logOnAnonymous() != "OK") { println("FAIL  no anonymous session"); exitProcess(1) }
    val game = s.describe(listOf(1007)).single()
    val servers = s.contentServers()
    check("content servers", servers.isNotEmpty(), "${servers.size}")
    val dl = SteamDownload(s) { println(it) }

    fun sha1(f: File): ByteArray {
        val md = MessageDigest.getInstance("SHA-1")
        f.inputStream().use { input -> val b = ByteArray(1 shl 20); while (true) { val n = input.read(b); if (n <= 0) break; md.update(b, 0, n) } }
        return md.digest()
    }
    fun compare(plan: StoreDownload.Plan): Int = plan.files.count { f ->
        val file = File(plan.dest, f.path)
        !(file.isFile && file.length() == f.size && (f.size == 0L || sha1(file).contentEquals(f.hash)))
    }

    // 1. The macOS depot, as the launcher would take it.
    val (macDepots, left) = SteamDownload.depotsOf(game)
    println("macOS depots: ${macDepots.map { it.depot.id }}, left out: $left")
    check("one macOS depot is chosen", macDepots.size == 1 && macDepots[0].depot.os == "macos")
    // An anonymous session has no right to the macOS depot: the plan must say so and take nothing.
    val refused = runCatching { dl.plan(game, File(work, "mac"), File(work, "mac.journal"), servers) }.exceptionOrNull()
    check("a depot the session has no right to is refused", refused?.message?.contains("not owned") == true, refused.toString())
    check("... and nothing was written for it", !File(work, "mac").exists())
    // 2. A larger depot with a stop and damage in the middle.
    val linux = game.depots.first { it.os == "linux" }
    val steam = dl.plan(game, File(work, "linux"), File(work, "linux.journal"), servers, only = listOf(linux))
    val plan = steam.plan
    // Stopped by the chunks that came, not by the progress: that is told every two seconds, and on a fast line the whole
    // depot is there before (2026-12-24).
    val third = plan.files.sumOf { it.chunks.size } / 3
    val came = java.util.concurrent.atomic.AtomicInteger()
    val counted = object : StoreDownload.Source by steam {
        override fun fetch(item: StoreDownload.Item, chunk: StoreDownload.Chunk, server: Int, dest: ByteArray): Int =
            steam.fetch(item, chunk, server, dest).also { came.incrementAndGet() }
    }
    val dl2 = StoreDownload(counted) { println(it) }
    println("linux plan: ${plan.files.size} files, ${plan.bytes} bytes, ${plan.files.sumOf { it.chunks.size }} chunks")
    val first = dl2.run(plan, 4, { _, _, _ -> }, { came.get() >= third })
    check("the download stops when asked", first == StoreDownload.Outcome.PAUSED, "$first after ${came.get()} chunks")
    val journal = dl2.readJournal(plan)
    val left1 = dl2.remaining(plan, journal)
    check("the journal holds a part", left1 in 1 until plan.bytes, "$left1 left")
    // A crash: the journal's last line torn, and one chunk the journal counts as written overwritten with zeros.
    val jf = File(File(work, "linux.journal"), "journal.txt")
    val text = jf.readText()
    jf.writeText(text.dropLast(3))
    val victim = journal.chunks.first()
    val fi = (victim ushr 32).toInt()
    val ci = (victim and 0xFFFFFFFFL).toInt()
    val c = plan.files[fi].chunks[ci]
    RandomAccessFile(File(plan.dest, plan.files[fi].path), "rw").use { it.seek(c.offset); it.write(ByteArray(c.size)) }
    println("damaged: chunk $ci of ${plan.files[fi].path}")
    check("the torn journal is still read", dl2.remaining(plan) in left1..plan.bytes)
    val second = dl2.run(plan, 4, { _, _, _ -> }, { false })
    check("the download finishes after the stop", second == StoreDownload.Outcome.DONE)
    val bad = compare(plan)
    check("every file matches Steam's SHA-1 (the damaged chunk was fetched again)", bad == 0, "$bad of ${plan.files.size} differ")
    check("the journal names every chunk after the damage and the torn line", dl2.remaining(plan) == 0L, "${dl2.remaining(plan)} bytes")
    check("a third run has nothing to do", dl2.run(plan, 4, { _, _, _ -> }, { false }) == StoreDownload.Outcome.DONE && dl2.remaining(plan) == 0L)
    // A download's record whose folder holds an installed game must never take the game with it.
    val games = File(work, "Games")
    val witcher = File(games, "The Witcher 2").absolutePath
    val installed = listOf(File(witcher, "The Witcher 2.app").absolutePath)
    check("a folder that holds an installed game is recognised", StoreDownload.holdsInstalled(witcher, installed) && StoreDownload.holdsInstalled("$witcher/", installed))
    check("... a neighbour with a longer name is not", !StoreDownload.holdsInstalled(File(games, "The Witcher").absolutePath, installed) &&
        !StoreDownload.holdsInstalled(File(games, "The Witcher 2 Demo").absolutePath, installed))
    check("... nor an empty library", !StoreDownload.holdsInstalled(witcher, emptyList()))
    check("a path that leaves the folder is refused", StoreDownload.cleanPath("..\\x") == null && StoreDownload.cleanPath("/etc/x") == null &&
        StoreDownload.cleanPath("C:\\x") == null && StoreDownload.cleanPath("a\\b/c") == "a/b/c")
    s.close()
    println(if (failures == 0) "steam download: OK" else "steam download: FAILED $failures")
    exitProcess(if (failures == 0) 0 else 1)
}