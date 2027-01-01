// a compressed chunk's stored length is checked against the compressed-chunk cap before it is allocated.
// Int.MAX_VALUE bytes are not a sane stored length for a chunk whose unpacked length is capped at 256 MiB. Run by
// tests/test_dmg/run_dmg_stored_limit_test.py; the chunks are made here, no disk image is needed.

import com.K1rAQu.Machlator.ChunkReader
import com.K1rAQu.Machlator.DmgChunkLimits
import com.K1rAQu.Machlator.DmgFormatException
import com.K1rAQu.Machlator.DmgImage
import com.K1rAQu.Machlator.ImageSource
import java.io.ByteArrayOutputStream
import java.io.EOFException
import java.util.zip.DeflaterOutputStream
import kotlin.system.exitProcess

private var failures = 0
private var checks = 0

private fun check(what: String, ok: Boolean, detail: String = "") {
    checks++
    if (ok) println("ok   $what") else { failures++; println("FAIL $what ${if (detail.isNotEmpty()) "-- $detail" else ""}") }
}

private class Bytes(private val data: ByteArray) : ImageSource {
    override val way = "bytes"
    override fun length(): Long = data.size.toLong()
    override fun read(at: Long, buf: ByteArray, off: Int, len: Int) {
        if (at < 0 || len < 0 || at + len > data.size) throw EOFException()
        System.arraycopy(data, at.toInt(), buf, off, len)
    }
    override fun close() = Unit
}

private fun readFailure(c: DmgImage.Chunk, data: ByteArray = ByteArray(0)): Throwable? =
    runCatching { ChunkReader(Bytes(data), listOf(c)).read(0, ByteArray(1), 0, 1) }.exceptionOrNull()

private fun zlib(bytes: ByteArray): ByteArray {
    val out = ByteArrayOutputStream()
    DeflaterOutputStream(out).use { it.write(bytes) }
    return out.toByteArray()
}

fun main() {
    // 259 MiB is already past 256 MiB plus the small overhead a codec may add to incompressible bytes. The chunk
    // unpacks to only one sector, so no real compressor can have made that length; it must be refused before the
    // stored bytes are allocated.
    val tooLong = 259L * 1024 * 1024
    val direct = DmgChunkLimits.compressedProblem(1, tooLong, DmgImage.SECTOR)
    check("the size decision refuses the oversized stored length",
        direct?.contains("stored in") == true && direct.contains("too large"),
        "got ${direct ?: "accepted"}")
    check("the size decision allows its own bound",
        DmgChunkLimits.compressedProblem(1, DmgChunkLimits.MAX_STORED_COMPRESSED_CHUNK, DmgImage.SECTOR) == null,
        "the bound itself was refused")
    check("the size decision refuses one byte past its own bound",
        DmgChunkLimits.compressedProblem(1, DmgChunkLimits.MAX_STORED_COMPRESSED_CHUNK + 1, DmgImage.SECTOR) != null,
        "one byte past the bound was accepted")
    val e = readFailure(DmgImage.Chunk(DmgImage.CHUNK_ZLIB, 0, 1, 0, tooLong))
    check("a stored length above the compressed-chunk cap is a format error before allocation",
        e is DmgFormatException && e.message?.contains("stored in") == true && e.message?.contains("too large") == true,
        "got ${e?.javaClass?.name ?: "no error"}: ${e?.message ?: "the chunk was read"}")

    val plain = ByteArray(DmgImage.SECTOR.toInt()) { it.toByte() }
    val packed = zlib(plain)
    val got = ByteArray(plain.size)
    val good = runCatching {
        ChunkReader(Bytes(packed), listOf(DmgImage.Chunk(DmgImage.CHUNK_ZLIB, 0, 1, 0, packed.size.toLong()))).read(0, got, 0, got.size)
    }
    check("an ordinary zlib chunk still unpacks", good.isSuccess && got.contentEquals(plain), good.exceptionOrNull()?.toString() ?: "bytes differ")

    println(if (failures == 0) "dmg stored limit: OK ($checks)" else "dmg stored limit: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
