// files an archive may carry under excluded names (caches, credentials) are not written, but their unpacked bytes
// still count toward MAX_TOTAL. Otherwise a small zip whose entries unpack past the cap is accepted because those entries
// are skipped. Run by tests/test_library/run_save_archive_limit_test.py.
//
// The zip is generated as bytes: 64 stored entries of 1 GiB of zeros and one of 1 byte, all under Library/Caches. Stored
// entries keep the test small and quick; SaveArchive still has to count every uncompressed byte it passes over.

import com.K1rAQu.Machlator.SaveArchive
import java.io.File
import java.io.InputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.CRC32
import kotlin.system.exitProcess

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private fun header(name: String, size: Long, crc: Long): ByteArray {
    val n = name.toByteArray(Charsets.UTF_8)
    val b = ByteBuffer.allocate(30 + n.size).order(ByteOrder.LITTLE_ENDIAN)
    b.putInt(0x04034b50)  // local file header
    b.putShort(20)        // version needed
    b.putShort(0)         // no data descriptor: sizes and CRC are here
    b.putShort(0)         // stored
    b.putShort(0)
    b.putShort(0)
    b.putInt(crc.toInt())
    b.putInt(size.toInt())
    b.putInt(size.toInt())
    b.putShort(n.size.toShort())
    b.putShort(0)
    b.put(n)
    return b.array()
}

private class Part(val header: ByteArray, val bytes: ByteArray?, val zeros: Long)

private class GeneratedZip(private val parts: List<Part>) : InputStream() {
    private var part = 0
    private var at = 0L

    override fun read(): Int {
        val one = ByteArray(1)
        return if (read(one, 0, 1) < 0) -1 else one[0].toInt() and 0xff
    }

    override fun read(buf: ByteArray, off: Int, len: Int): Int {
        if (len == 0) return 0
        while (part < parts.size) {
            val p = parts[part]
            if (at < p.header.size) {
                val n = minOf(len.toLong(), p.header.size - at).toInt()
                System.arraycopy(p.header, at.toInt(), buf, off, n)
                at += n
                return n
            }
            val dataAt = at - p.header.size
            val dataLen = p.bytes?.size?.toLong() ?: p.zeros
            if (dataAt < dataLen) {
                val n = minOf(len.toLong(), dataLen - dataAt).toInt()
                if (p.bytes != null) System.arraycopy(p.bytes, dataAt.toInt(), buf, off, n)
                else java.util.Arrays.fill(buf, off, off + n, 0)
                at += n
                return n
            }
            part++
            at = 0
        }
        return -1
    }
}

private fun crc(bytes: ByteArray): Long = CRC32().also { it.update(bytes) }.value

private fun emptyManifest(): ByteArray =
    SaveArchive.manifestJson(SaveArchive.Manifest("com.x", "", "", "", "", emptyList())).toByteArray(Charsets.UTF_8)

private fun bombArchive(): InputStream {
    val gib = 1L shl 30
    // CRC-32 of 1 GiB / 1 byte of zeros (stored entries are checked when they are read or skipped).
    val parts = (0 until 64).map {
        Part(header("home/Library/Caches/bomb$it.bin", gib, 0x5b64c2b0), null, gib)
    }.toMutableList()
    parts += Part(header("home/Library/Caches/bomb-last.bin", 1, 0xd202ef8d), null, 1)
    val manifest = emptyManifest()
    parts += Part(header(SaveArchive.MANIFEST, manifest.size.toLong(), crc(manifest)), manifest, 0)
    return GeneratedZip(parts)
}

private fun smallArchive(): InputStream {
    val cache = byteArrayOf(1, 2, 3)
    val manifest = emptyManifest()
    return GeneratedZip(listOf(
        Part(header("home/Library/Caches/cache.bin", cache.size.toLong(), crc(cache)), cache, 0),
        Part(header(SaveArchive.MANIFEST, manifest.size.toLong(), crc(manifest)), manifest, 0)))
}

fun main(args: Array<String>) {
    val staging = File(args.getOrElse(0) { "staging" })
    val r = runCatching { SaveArchive.unpack(bombArchive(), staging) }
    val e = r.exceptionOrNull()
    check("excluded entries count toward the archive's total size",
        e is SaveArchive.BadArchive && e.message == "archive too large",
        "got ${e?.javaClass?.name ?: "accepted"}: ${e?.message ?: "the archive unpacked"}")

    val smallStaging = File(staging.path + "-small")
    val small = runCatching { SaveArchive.unpack(smallArchive(), smallStaging) }
    check("an excluded entry under the cap is still not written",
        small.isSuccess && !File(smallStaging, "Library/Caches/cache.bin").exists(),
        small.exceptionOrNull()?.toString() ?: "the cache file is there")

    println(if (failures == 0) "save archive limit: OK ($checks)" else "save archive limit: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
