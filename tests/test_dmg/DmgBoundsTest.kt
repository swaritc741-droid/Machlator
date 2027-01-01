// a compressed chunk whose sector count overflows when it is turned into bytes, or whose length in the image is
// negative or too large for a byte array, is damage in the image: DmgFormatException, never NegativeArraySizeException.
// Run by tests/test_dmg/run_dmg_bounds_test.py; the chunks are made here, no disk image is needed.

import com.K1rAQu.Machlator.ChunkReader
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

private fun expectFormat(what: String, c: DmgImage.Chunk, data: ByteArray = ByteArray(0)) {
    val e = readFailure(c, data)
    check(what, e is DmgFormatException, "got ${e?.javaClass?.name ?: "no error"}: ${e?.message ?: "the chunk was read"}")
}

private fun zlib(bytes: ByteArray): ByteArray {
    val out = ByteArrayOutputStream()
    DeflaterOutputStream(out).use { it.write(bytes) }
    return out.toByteArray()
}

fun main() {
    // (1L shl 54) * 512 is Long.MIN_VALUE; the rest makes its low 32 bits negative too, the row that gave
    // NegativeArraySizeException instead of a format error.
    val overflow = (1L shl 54) + (1L shl 22)
    expectFormat("a sector count that overflows is a format error",
        DmgImage.Chunk(DmgImage.CHUNK_ZLIB, 0, overflow, 0, 1), byteArrayOf(0))
    expectFormat("a negative stored length is a format error",
        DmgImage.Chunk(DmgImage.CHUNK_ZLIB, 0, 1, 0, -1))
    expectFormat("a stored length above a byte array is a format error",
        DmgImage.Chunk(DmgImage.CHUNK_ZLIB, 0, 1, 0, Int.MAX_VALUE + 1L))

    val plain = ByteArray(DmgImage.SECTOR.toInt()) { it.toByte() }
    val packed = zlib(plain)
    val got = ByteArray(plain.size)
    val good = runCatching {
        ChunkReader(Bytes(packed), listOf(DmgImage.Chunk(DmgImage.CHUNK_ZLIB, 0, 1, 0, packed.size.toLong()))).read(0, got, 0, got.size)
    }
    check("an ordinary zlib chunk still unpacks", good.isSuccess && got.contentEquals(plain), good.exceptionOrNull()?.toString() ?: "bytes differ")

    println(if (failures == 0) "dmg chunk bounds: OK ($checks)" else "dmg chunk bounds: FAILED ($failures/$checks)")
    if (failures != 0) exitProcess(1)
}
