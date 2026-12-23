// PC test of an installation over an installed version (DmgInstaller.kt, Plan.replace): the installed one stays whole until
// the new one is complete, wherever the update is stopped or cancelled; with room for one version only it goes after the
// image has been checked. Run by tests/test_dmg/run_dmg_test.py.
//
// Arguments: <folder with the samples of udif_images.py> <empty work folder> [<image of a version> <image of the next one>]
// The real images are only read (what uses an image up works on a copy).

import com.K1rAQu.Machlator.DmgImage
import com.K1rAQu.Machlator.DmgInstaller
import com.K1rAQu.Machlator.DmgInstaller.Replace
import com.K1rAQu.Machlator.MacBundles
import java.io.File
import java.io.RandomAccessFile
import java.security.MessageDigest
import kotlin.system.exitProcess

private class Cut : RuntimeException("simulated stop")

private var failures = 0
private fun check(what: String, ok: Boolean, detail: Any? = null) {
    println((if (ok) "ok    " else "FAIL  ") + what + (detail?.let { "  ($it)" } ?: ""))
    if (!ok) failures++
}

/** Every file under [dir] with the hash of its contents, and every folder. */
private fun tree(dir: File): Map<String, String> = dir.walkTopDown().filter { it != dir }.associate { f ->
    f.relativeTo(dir).invariantSeparatorsPath to if (f.isDirectory) "folder" else
        MessageDigest.getInstance("SHA-256").digest(f.readBytes()).joinToString("") { "%02x".format(it) }
}

private val quiet = { _: Long, _: Long -> }
private const val MIB = 1L shl 20

private fun madeUp(samples: File, work: File) {
    val image = File(samples, "mixed.dmg")
    val raw = File(samples, "mixed.raw").readBytes()
    val part = DmgImage(image).use { it.mainPartition() }
    val imageBefore = tree(image.parentFile)[image.name]
    var n = 0

    /** An installed version in a folder of its own, and the plan of an update over it. */
    class Case(replace: Replace = Replace.AFTER) {
        val dir = File(work, "case${++n}")
        val dest = File(dir, "Game/Made.app")
        val journal = File(dir, "journal")
        val plan = DmgInstaller.Plan(image, image.length(), dest, true, part.chunks,
            listOf(DmgInstaller.PlanFile("Contents/a.bin", MIB, false), DmgInstaller.PlanFile("Contents/g.bin", 7 * MIB / 2, false)),
            listOf(DmgInstaller.Piece(0, MIB, 0, 0), DmgInstaller.Piece(5 * MIB / 2, 7 * MIB / 2, 1, 0)), listOf("Contents"), 0, part.crc32,
            replace = replace)
        init {
            File(dest, "Contents/mods").mkdirs()
            File(dest, "Contents/a.bin").writeText("the old version")
            File(dest, "Contents/mods/added.txt").writeText("by the player")
            File(dir, "Game/logs").mkdirs()
            File(dir, "Game/logs/game.log").writeText("beside the game")
        }
        val old = tree(dest)
        fun installer() = DmgInstaller(journal).apply { step = 200_000 }
        fun oldThere() = tree(dest) == old
        fun newThere() = File(dest, "Contents/a.bin").readBytes().contentEquals(raw.copyOfRange(0, MIB.toInt())) &&
            File(dest, "Contents/g.bin").readBytes().contentEquals(raw.copyOfRange((5 * MIB / 2).toInt(), (6 * MIB).toInt())) &&
            tree(dest).keys == setOf("Contents", "Contents/a.bin", "Contents/g.bin")
        /** Nothing of the update is left beside the game. */
        fun clean() = File(dir, "Game").list().orEmpty().toSet() == setOf("Made.app", "logs") && installer().pending() == null &&
            File(dir, "Game/logs/game.log").readText() == "beside the game"
    }

    val a = Case()
    check("a taken folder is refused without the word for an update",
        runCatching { a.installer().run(Case(Replace.NONE).plan, quiet) { false } }.exceptionOrNull()?.message?.contains("already exists") == true)
    a.plan.into.mkdirs(); File(a.plan.into, "stale.txt").writeText("of an update whose journal was lost")
    var k = 0
    check("an update pauses", a.installer().run(a.plan, quiet) { ++k > 2 } == DmgInstaller.Outcome.PAUSED)
    val back = a.installer().pending()
    check("... its journal says what it is", back != null && back.replace == Replace.AFTER && back.forward && back.dest == a.dest && back.into.name == "Made.app.new")
    check("... the installed version is untouched", a.oldThere())
    check("... the new one is no game yet", !MacBundles.isAppDir(a.plan.into) && MacBundles.scan(a.dir).none { it.appDir == a.plan.into })
    // Complete, while the installed version is being played.
    var asked = 0
    val w = a.installer(); w.inUse = { true }
    val phases = HashSet<Int>()
    check("the game being played is not replaced", w.run(back!!, { _, _ -> phases += w.phase }) { w.phase == DmgInstaller.PHASE_WAIT && ++asked > 1 } ==
        DmgInstaller.Outcome.PAUSED && a.oldThere() && DmgInstaller.PHASE_WAIT in phases)
    // Stopped with the old one aside and the new one not in place.
    val b = a.installer(); b.betweenRenames = { throw Cut() }
    check("stopped between the renames", runCatching { b.run(b.pending()!!, quiet) { false } }.exceptionOrNull() is Cut && !a.dest.exists() && a.plan.aside.isDirectory)
    val c = a.installer()
    check("... the next run puts the new version in place", c.run(c.pending()!!, quiet) { false } == DmgInstaller.Outcome.DONE && a.newThere() && a.clean() && c.oldLeft == null,
        File(a.dir, "Game").list()?.joinToString())

    val d = Case()
    k = 0
    d.installer().run(d.plan, quiet) { ++k > 2 }
    d.installer().abandon()
    check("cancelled while it is unpacked: the installed version stays", d.oldThere() && d.clean())

    val e = Case()
    val we = e.installer(); we.inUse = { true }
    we.run(e.plan, quiet) { we.phase == DmgInstaller.PHASE_WAIT }
    check("complete and waiting", e.installer().readState().finished && e.plan.into.isDirectory)
    e.installer().abandon()
    check("cancelled while it waits for the game: the installed version stays", e.oldThere() && e.clean())

    val f = Case()
    val bf = f.installer(); bf.betweenRenames = { throw Cut() }
    runCatching { bf.run(f.plan, quiet) { false } }
    f.installer().abandon()
    check("cancelled between the renames: the new version is there, nothing is lost", f.newThere() && f.clean())

    val g = Case()
    g.dest.deleteRecursively()
    check("the installed version was deleted meanwhile", g.installer().run(g.plan, quiet) { false } == DmgInstaller.Outcome.DONE && g.newThere() && g.clean())

    if (System.getProperty("os.name").startsWith("Windows")) {
        // Windows does not rename a folder with an open file in it: a rename that fails.
        val h = Case()
        val r = RandomAccessFile(File(h.dest, "Contents/a.bin"), "r").use { runCatching { h.installer().run(h.plan, quiet) { false } }.exceptionOrNull() }
        check("a rename that fails leaves the installed version", r?.message?.contains("the installed version stays") == true && h.oldThere(), r?.message)
        check("... and can be tried again", h.installer().run(h.installer().pending()!!, quiet) { false } == DmgInstaller.Outcome.DONE && h.newThere() && h.clean())
    }
    check("the image was only read", tree(image.parentFile)[image.name] == imageBefore)
}

private fun real(first: File, second: File, work: File) {
    fun installer(name: String) = DmgInstaller(File(work, "journal_$name"))
    val found = listOf(first, second).map { i -> installer("look").bundlesIn(i).single() }
    println("      ${found.joinToString(" -> ") { "${it.name} ${it.version} (${it.bundleId}, ${it.fileSystem}, ${it.files} files, ${it.bytes} bytes, sealed ${it.sealed})" }}")
    // Each version unpacked into an empty place: what the updates are compared with.
    val whole = listOf(first, second).mapIndexed { i, image ->
        val at = File(work, "whole$i")
        val p = installer("whole$i")
        check("version ${found[i].version} installs", p.run(p.plan(image, found[i].volumePath, at, true), quiet) { false } == DmgInstaller.Outcome.DONE)
        File(at, found[i].name).also {
            val b = MacBundles.inspect(it)
            check("... and is what the image was said to hold", b != null && b.version == found[i].version && b.bundleId == found[i].bundleId, "${b?.bundleId} ${b?.version}")
        }
    }
    val trees = whole.map { tree(it) }
    check("the versions differ", trees[0] != trees[1] && found[0].bundleId == found[1].bundleId)

    fun installed(name: String): File = File(work, "$name/${found[0].name}").also { whole[0].copyRecursively(it) }
    fun left(dest: File) = dest.parentFile.list().orEmpty().toList()

    for (replace in listOf(Replace.AFTER, Replace.BEFORE)) for (keep in listOf(true, false)) {
        val what = "update ${replace.word}, the image ${if (keep) "kept" else "used up"}"
        val name = "${replace.word}_$keep"
        val dest = installed(name)
        val image = File(work, "$name.dmg").also { second.copyTo(it) }
        val i = installer(name)
        val p = i.plan(image, found[1].volumePath, dest.parentFile, keep, replace)
        i.step = 500_000
        var during: Boolean? = null
        i.afterState = { if (during == null) { during = tree(dest) == trees[0]; throw Cut() } }
        check("$what: stopped at its first step", runCatching { i.run(p, quiet) { false } }.exceptionOrNull() is Cut)
        check("$what: the installed version is ${if (replace == Replace.AFTER) "there" else "gone"} by then",
            during == (replace == Replace.AFTER) && dest.exists() == (replace == Replace.AFTER))
        val j = installer(name)
        check("$what: goes on to the end", j.run(j.pending()!!, quiet) { false } == DmgInstaller.Outcome.DONE)
        check("$what: every file is the new version's", tree(dest) == trees[1])
        check("$what: nothing is left over", left(dest) == listOf(dest.name) && image.exists() == keep && installer(name).pending() == null, left(dest))
    }

    // Room for one version, and a damaged image: found out before the installed version goes, also with the image kept.
    val dest = installed("damaged")
    val bad = File(work, "damaged.dmg").also { second.copyTo(it) }
    val d = installer("damaged")
    val plan = d.plan(bad, found[1].volumePath, dest.parentFile, true, Replace.BEFORE)
    val hit = plan.chunks.filter { DmgImage.isStored(it.type) }.maxBy { it.length }
    RandomAccessFile(bad, "rw").use { r ->
        r.seek(hit.offset + hit.length / 2); val b = r.read()
        r.seek(hit.offset + hit.length / 2); r.write(b xor 0x55)
    }
    val e = runCatching { d.run(plan, quiet) { false } }.exceptionOrNull()
    check("a damaged image is refused before the installed version goes", e != null && tree(dest) == trees[0], e?.message?.take(140))
    d.abandon()
    check("... and cancelling leaves it", tree(dest) == trees[0] && left(dest) == listOf(dest.name) && bad.exists())
}

fun main(args: Array<String>) {
    val work = File(args[1])
    madeUp(File(args[0]), work)
    if (args.size >= 4) real(File(args[2]), File(args[3]), File(work, "real"))
    println(if (failures == 0) "update: OK" else "update: FAILED $failures")
    exitProcess(if (failures == 0) 0 else 1)
}
