// PC test of the installer with the image kept (DmgInstaller.kt, Plan.keepImage): the image is worked through from its
// start, so that the game's files grow with their data (the file systems of USB drives fill a file with zeros up to a
// write far behind its end), and it is left as it was. Also the words for errors (DmgTrouble.kt).
// Run by tests/test_dmg/run_dmg_test.py.
//
// Arguments: <folder with the samples of udif_images.py> <empty work folder> [<real image, only read>]

import com.K1rAQu.Machlator.ChunkReader
import com.K1rAQu.Machlator.DmgImage
import com.K1rAQu.Machlator.DmgInstaller
import com.K1rAQu.Machlator.DmgTrouble
import com.K1rAQu.Machlator.FileSource
import com.K1rAQu.Machlator.ImageCheck
import com.K1rAQu.Machlator.ImageFs
import com.K1rAQu.Machlator.ImageSource
import com.K1rAQu.Machlator.ManySources
import java.io.File
import java.io.IOException
import java.io.RandomAccessFile
import kotlin.system.exitProcess

private class Halt : RuntimeException("simulated stop")

private var failures = 0
private fun check(what: String, ok: Boolean, detail: Any? = null) {
    println((if (ok) "ok    " else "FAIL  ") + what + (detail?.let { "  ($it)" } ?: ""))
    if (!ok) failures++
}

private fun troubles() {
    fun eq(m: String, want: DmgTrouble) = check("\"$m\" is $want", DmgTrouble.of(m) == want, DmgTrouble.of(m).takeIf { it != want })
    eq("IOException: read failed: EIO (I/O error)", DmgTrouble.DRIVE)
    eq("IOException: write failed: ENOSPC (No space left on device)", DmgTrouble.ROOM)
    eq("IOException: write failed: EFBIG (File too large)", DmgTrouble.FILE_TOO_LARGE)
    eq("FileNotFoundException: /storage/X/a.dmg: open failed: ENOENT (No such file or directory)", DmgTrouble.GONE)
    eq("InstallException: the image /storage/X/a.dmg is gone", DmgTrouble.GONE)
    eq("IOException: read failed: ENOTCONN (Transport endpoint is not connected)", DmgTrouble.GONE)
    eq("FileNotFoundException: a: open failed: EACCES (Permission denied)", DmgTrouble.REFUSED)
    eq("InstallException: cannot create /storage/X/Games/G.app", DmgTrouble.REFUSED)
    eq("DmgFormatException: no UDIF trailer: not a .dmg disk image, or the file is cut short", DmgTrouble.CUT_SHORT)
    eq("DmgFormatException: the image is encrypted (it asks for a password on a Mac): not supported", DmgTrouble.ENCRYPTED)
    eq("DmgFormatException: the image is packed with ADC: not supported yet (zlib, bzip2, LZFSE, LZMA and unpacked images are)", DmgTrouble.UNSUPPORTED)
    eq("DmgFormatException: a zlib chunk is damaged: invalid distance (12 bytes at byte 5 of the image)", DmgTrouble.DAMAGED)
    eq("DmgFormatException: an LZFSE chunk could not be unpacked: bad block", DmgTrouble.DAMAGED)
    eq("DmgFormatException: APFS: object map at block 7 fails its checksum (damaged image, or misread)", DmgTrouble.DAMAGED)
    eq("InstallException: the image does not match its own checksum: it is damaged", DmgTrouble.DAMAGED)
    eq("IllegalStateException: something else", DmgTrouble.OTHER)
    check("an error without a text", DmgTrouble.of(java.io.EOFException()) == DmgTrouble.DAMAGED)
    check("the cause counts", DmgTrouble.of(IllegalStateException("stopped", IOException("write failed: EIO (I/O error)"))) == DmgTrouble.DRIVE)
    check("out of memory", DmgTrouble.of(RuntimeException(OutOfMemoryError())) == DmgTrouble.MEMORY)
}

/**
 * Installs [plan] with the image kept, stopped three ways and continued by a new installer each time; [want] gives
 * [len] bytes of file i from [at] on.
 */
private fun install(what: String, plan: DmgInstaller.Plan, journal: File, stepBytes: Long, want: (Int, Long, ByteArray, Int) -> Unit) {
    val size = plan.image.length(); val time = plan.image.lastModified()
    fun made() = DmgInstaller(journal).apply { step = stepBytes }
    fun sizes() = plan.files.map { File(plan.dest, it.path).length() }
    fun ahead() = sizes().withIndex().filter { (i, n) -> n > plan.files[i].size }.map { plan.files[it.index].path }
    val seen = ArrayList<Long>()
    val note = { d: Long, _: Long -> seen += d; Unit }

    check("$what: worked through from the start", plan.keepImage && plan.forward)
    // 1) Paused after two steps.
    var n = 0
    val a = made()
    check("$what: pauses", a.run(plan, note) { ++n > 2 } == DmgInstaller.Outcome.PAUSED)
    val p = a.imageProgress(a.pending()!!)
    check("$what: ... and knows how far it is", p.first in 1 until p.second, "${p.first} of ${p.second}")
    val whole = sizes().withIndex().count { (i, s) -> s == plan.files[i].size && s > 0 }
    check("$what: ... with files that grow, none at its full size ahead of its data", whole < plan.files.count { it.size > 0 } && ahead().isEmpty(),
        "$whole of ${plan.files.size} files are whole")
    // 2) Stopped after a step's data, before its state; 3) right after the state.
    val b = made(); b.afterCopy = { throw Halt() }
    val before = b.readState().watermark
    check("$what: stopped before the state", runCatching { b.run(b.pending()!!, note) { false } }.exceptionOrNull() is Halt && b.readState().watermark == before)
    val c = made(); c.afterState = { throw Halt() }
    check("$what: stopped after the state", runCatching { c.run(c.pending()!!, note) { false } }.exceptionOrNull() is Halt && c.readState().watermark > before)
    // 4) To the end.
    val d = made()
    check("$what: ends well", d.run(d.pending()!!, note) { false } == DmgInstaller.Outcome.DONE)
    check("$what: the progress never goes back", seen.zipWithNext().all { (x, y) -> y >= x } && seen.last() == p.second)
    check("$what: the image is as it was", plan.image.length() == size && plan.image.lastModified() == time)
    check("$what: the journal is gone", d.pending() == null)
    var wrong = 0; var bytes = 0L
    val x = ByteArray(4 shl 20); val y = ByteArray(4 shl 20)
    for ((i, f) in plan.files.withIndex()) {
        val out = File(plan.dest, f.path)
        if (out.length() != f.size) { wrong++; println("      ${f.path}: ${out.length()} bytes instead of ${f.size}"); continue }
        if (f.packed) continue
        RandomAccessFile(out, "r").use { r ->
            var at = 0L
            while (at < f.size) {
                val len = minOf(x.size.toLong(), f.size - at).toInt()
                r.readFully(x, 0, len); want(i, at, y, len)
                if (!java.util.Arrays.equals(x, 0, len, y, 0, len)) { wrong++; println("      ${f.path} differs near $at"); break }
                at += len; bytes += len
            }
        }
    }
    check("$what: every file matches, every byte", wrong == 0, "${plan.files.size} files, ${bytes shr 20} MiB")
}

/** A made-up game laid over the chunks of every kind in mixed.dmg: pieces that cross chunks, out of order, holes and tails of zeros. */
private fun madeUp(samples: File, work: File) {
    val image = File(samples, "mixed.dmg"); val raw = File(samples, "mixed.raw").readBytes()
    val mib = 1L shl 20
    class F(val path: String, val size: Long, vararg val pieces: Triple<Long, Long, Long>)  // (on the volume, length, in the file)
    val files = listOf(
        F("Contents/a.bin", 700_001, Triple(100, 700_001, 0)),
        F("Contents/zeros_behind.bin", 900_000, Triple(mib - 5000, 900_000, 0)),             // 5000 bytes of an LZMA chunk, then a zero chunk
        F("Contents/only_zeros.bin", 70_000, Triple(mib + 900_000, 70_000, 0)),
        F("Contents/raw.bin", 500_000, Triple(2 * mib + 777, 500_000, 0)),                    // a chunk stored as it is
        F("Contents/two.bin", 600_000, Triple(4 * mib + 10_000, 200_000, 400_000), Triple(3 * mib, 400_000, 0)),
        F("Contents/hole.bin", 3 * mib, Triple(5 * mib, 4096, 2 * mib)),                       // nothing stored before and behind its piece
        F("Contents/empty.bin", 0),
        F("Contents/far.bin", 2 * mib, Triple(raw.size - 2 * mib, 2 * mib, 0)),
    )
    val pieces = files.flatMapIndexed { i, f -> f.pieces.map { (v, n, o) -> DmgInstaller.Piece(v, n, i, o) } }.sortedBy { it.vol }
    val part = DmgImage(image).use { it.mainPartition() }
    val plan = DmgInstaller.Plan(image, image.length(), File(work, "made/Made.app"), true, part.chunks,
        files.map { DmgInstaller.PlanFile(it.path, it.size, false) }, pieces, listOf("Contents"), 0, part.crc32)
    install("made up", plan, File(work, "journal_made"), 200_000) { i, at, buf, len ->
        java.util.Arrays.fill(buf, 0, len, 0)
        for ((v, n, o) in files[i].pieces) {
            val lo = maxOf(at, o); val hi = minOf(at + len, o + n)
            if (lo < hi) System.arraycopy(raw, (v + lo - o).toInt(), buf, (lo - at).toInt(), (hi - lo).toInt())
        }
    }
    // A chunk that is damaged says where in the image it lies.
    val bad = runCatching { DmgImage(File(samples, "bad_flipped_bit.dmg")).use { d -> d.read(d.mainPartition(), 0, ByteArray(512), 0, 512) } }.exceptionOrNull()
    check("a damaged chunk names its place", bad?.message?.contains("at byte 0 of the image") == true && DmgTrouble.of(bad) == DmgTrouble.DAMAGED, bad?.message)
    // A zlib chunk whose bytes unpack to the right length and the wrong contents: its own checksum tells.
    val z = ByteArray(1 shl 16) { (it * 7 xor (it shr 5)).toByte() }
    val packed = java.io.ByteArrayOutputStream().also { o -> java.util.zip.DeflaterOutputStream(o, java.util.zip.Deflater(0)).use { it.write(z) } }.toByteArray()
    packed[packed.size / 2] = (packed[packed.size / 2].toInt() xor 1).toByte()
    val zf = File(work, "zlib.bin").apply { writeBytes(packed) }
    val zr = runCatching { FileSource(zf).use { ChunkReader(it, listOf(DmgImage.Chunk(DmgImage.CHUNK_ZLIB, 0, (z.size / 512).toLong(), 0, packed.size.toLong()))).read(0, ByteArray(512), 0, 512) } }
    check("a zlib chunk with one wrong byte is refused", zr.exceptionOrNull()?.let { DmgTrouble.of(it) } == DmgTrouble.DAMAGED, zr.exceptionOrNull()?.message)
    // A drive that fails a read now and then, and one that fails for good.
    class Flaky(var failing: Int) : FileSource(image, "flaky") {
        override fun read(at: Long, buf: ByteArray, off: Int, len: Int) {
            if (failing > 0) { failing--; throw IOException("read failed: EIO (I/O error)") }
            super.read(at, buf, off, len)
        }
    }
    val got = ByteArray(4096)
    Flaky(3).use { ChunkReader(it, part.chunks).read(2 * mib + 512, got, 0, 4096) }
    check("a read that fails three times is tried again", got.contentEquals(raw.copyOfRange((2 * mib + 512).toInt(), (2 * mib + 512 + 4096).toInt())))
    val dead = runCatching { Flaky(99).use { ChunkReader(it, part.chunks).read(2 * mib, got, 0, 4096) } }.exceptionOrNull()
    check("a drive that keeps failing is told as the drive's error", dead != null && DmgTrouble.of(dead) == DmgTrouble.DRIVE, dead?.message)
    // A way of reading that gives one wrong byte in every half MiB without saying so (the player's SSD, 2026-12-13).
    class Wrong : FileSource(image, "wrong") {
        override fun read(at: Long, buf: ByteArray, off: Int, len: Int) {
            super.read(at, buf, off, len)
            var p = (at + (1 shl 19) - 1) / (1 shl 19) * (1 shl 19) + 1000
            while (p < at + len) { if (p >= at && p < 3_000_000) { val i = off + (p - at).toInt(); buf[i] = (buf[i].toInt() xor 0x40).toByte() }; p += 1 shl 19 }
        }
    }
    val look = listOf<ImageSource>(Wrong(), FileSource(image)).map { w -> w.use { ImageCheck.look(image, it) } }
    check("a way that gives wrong bytes is found out", !look[0].sound && look[0].bad > 0 && look[1].sound && ImageCheck.differ(look), look[0].describe())
    check("... and the other is taken", ImageCheck.order(look) == listOf(1, 0) && ImageCheck.order(listOf(look[1], look[1])) == listOf(0, 1), look[1].describe())
    val gone = FileSource(image).use { f -> ImageCheck.look(image, object : ImageSource by f { override fun read(at: Long, buf: ByteArray, off: Int, len: Int) = throw IOException("read failed: ENODEV (No such device)") }) }
    check("a way that fails is told and comes last", "ENODEV" in gone.error.orEmpty() && ImageCheck.order(listOf(gone, look[1])) == listOf(1, 0), gone.error)
    // Installed though the first way is the wrong one: the chunks that do not unpack are read by the other.
    val notes = ArrayList<String>()
    val packedOnly = DmgInstaller.Plan(image, image.length(), File(work, "ways/Made.app"), true, part.chunks, listOf(DmgInstaller.PlanFile("a.bin", mib, false),
        DmgInstaller.PlanFile("g.bin", 7 * mib / 2, false)), listOf(DmgInstaller.Piece(0, mib, 0, 0), DmgInstaller.Piece(5 * mib / 2, 7 * mib / 2, 1, 0)), emptyList(), 0, part.crc32)
    val ways = DmgInstaller(File(work, "journal_ways")) { ManySources(listOf(Wrong(), FileSource(image))) { notes += it } }
    check("an image read wrong in one way is installed by the other", ways.run(packedOnly, { _, _ -> }) { false } == DmgInstaller.Outcome.DONE &&
        File(packedOnly.dest, "a.bin").readBytes().contentEquals(raw.copyOfRange(0, mib.toInt())) &&
        File(packedOnly.dest, "g.bin").readBytes().contentEquals(raw.copyOfRange((5 * mib / 2).toInt(), (6 * mib).toInt())) && notes.isNotEmpty(), notes.firstOrNull())
    // An installation begun by an older version with the image kept goes on from the end, as it was begun.
    val old = DmgInstaller.Plan(image, image.length(), File(work, "old/Made.app"), true, part.chunks, plan.files, pieces, listOf("Contents"), 0, part.crc32, forward = false)
    val j = File(work, "journal_old")
    var n = 0
    DmgInstaller(j).apply { step = 200_000 }.run(old, { _, _ -> }) { ++n > 2 }
    val back = DmgInstaller(j).pending()
    check("an older version's installation keeps its order", back != null && !back.forward)
    check("... and ends well", DmgInstaller(j).run(back!!, { _, _ -> }) { false } == DmgInstaller.Outcome.DONE &&
        plan.files.all { f -> File(old.dest, f.path).readBytes().contentEquals(File(plan.dest, f.path).readBytes()) })
}

fun main(args: Array<String>) {
    troubles()
    val work = File(args[1])
    madeUp(File(args[0]), work)
    for (real in args.drop(2).map { File(it) }) DmgImage(real).use { d ->
        val part = d.mainPartition()
        val fs = ImageFs.open { pos, buf, off, len -> d.read(part, pos, buf, off, len) }
        val inst = DmgInstaller(File(work, "journal_real"))
        val plan = inst.plan(real, inst.bundlesIn(real).maxBy { it.bytes }.volumePath, File(work, "real"), keepImage = true)
        val byFile = plan.pieces.groupBy { it.file }
        val t = System.nanoTime()
        install(real.name, plan, File(work, "journal_real"), DmgInstaller.STEP) { i, at, buf, len ->
            java.util.Arrays.fill(buf, 0, len, 0)
            for (x in byFile[i].orEmpty()) {
                val lo = maxOf(at, x.fileOff); val hi = minOf(at + len, x.fileOff + x.len)
                if (lo < hi) d.read(part, x.vol + lo - x.fileOff, buf, (lo - at).toInt(), (hi - lo).toInt())
            }
        }
        println("${real.name}: ${fs.kind}, ${(System.nanoTime() - t) / 1_000_000_000} s")
        File(work, "real").deleteRecursively()
    }
    println(if (failures == 0) "kept image: OK" else "kept image: FAILED $failures")
    exitProcess(if (failures == 0) 0 else 1)
}