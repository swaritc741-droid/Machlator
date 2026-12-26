package com.K1rAQu.Machlator

import java.io.File
import java.io.IOException
import java.io.InputStream
import java.util.zip.CRC32
import java.util.zip.Inflater
import java.util.zip.InflaterInputStream

/**
 * Qualcomm's QNN runtime, with which FSR 4 Lite runs its network on the phone's NPU (runtime/graphics/fsr4lite). The app
 * does not carry it and may not: the player downloads it here, from Maven Central, where Qualcomm publishes it under its
 * own licence. The package is an archive of 65 MB; only the parts this phone needs are fetched (HTTP ranges), each
 * checked against the size and the CRC-32 written below.
 *
 * Android-free: tests/test_library runs it on a PC.
 */
object NpuFiles {
    const val VERSION = "2.48.0"
    const val LICENSE_NAME = "Qualcomm AI Hub Model License"
    const val PAGE = "https://central.sonatype.com/artifact/com.qualcomm.qti/qnn-runtime/$VERSION"
    const val URL_AAR = "https://repo1.maven.org/maven2/com/qualcomm/qti/qnn-runtime/$VERSION/qnn-runtime-$VERSION.aar"
    private const val AAR_BYTES = 68_393_877L

    /** An entry of the archive: where its local header starts, its sizes there and unpacked, its CRC-32, its place here. */
    class Part(val name: String, val target: String, val offset: Long, val packed: Long, val size: Long, val crc: Long) {
        val entry: String get() = if (name.endsWith(".so")) "jni/arm64-v8a/$name" else name
    }

    private val common = listOf(
        Part("libQnnHtp.so", "lib/libQnnHtp.so", 4676273, 1435634, 3760632, 0x482fb0d2),
        Part("libQnnHtpPrepare.so", "lib/libQnnHtpPrepare.so", 6111963, 34498275, 87913936, 0x5f7d2499),
        Part("libQnnSystem.so", "lib/libQnnSystem.so", 66744142, 1493914, 4053176, 0x0c0e7014),
        Part("NOTICE.txt", "NOTICE.txt", 68238280, 17316, 130445, 0x4eacf927),
        Part("LICENSE.pdf", "LICENSE.pdf", 68255664, 136043, 147577, 0x9c76433f),
    )
    private fun chip(arch: String, skelAt: Long, skelPacked: Long, skel: Long, skelCrc: Long,
                     stubAt: Long, stubPacked: Long, stub: Long, stubCrc: Long) = listOf(
        Part("libQnnHtpV${arch}Skel.so", "adsp/libQnnHtpV${arch}Skel.so", skelAt, skelPacked, skel, skelCrc),
        Part("libQnnHtpV${arch}Stub.so", "lib/libQnnHtpV${arch}Stub.so", stubAt, stubPacked, stub, stubCrc),
    )
    private val byArch = mapOf(
        "73" to chip("73", 48529638, 4159044, 17668312, 0x00459892, 52688745, 276381, 754752, 0xc8b504e7),
        "75" to chip("75", 52965189, 4177943, 17672332, 0x73268c29, 57143195, 276370, 754752, 0x7992fbc6),
        "79" to chip("79", 57419628, 4198671, 17453312, 0x64660681, 61618362, 276372, 754752, 0x7c253a2f),
        "81" to chip("81", 61894797, 4564804, 18563512, 0x840ec575, 66459664, 284415, 778120, 0xa4025fb2),
    )

    /**
     * The version of the chip's NPU (Hexagon) by [android.os.Build.SOC_MODEL], null = none that FSR 4 Lite runs on. The same
     * list as htp_arch() in runtime/third_party/fsr4lite/fsr4_qnn.c: every Snapdragon since the 8 Gen 2.
     */
    fun archOf(socModel: String): String? = when (socModel.uppercase().take(6)) {
        "SM8550", "QCS855", "SM8635", "SM8735" -> "73"
        "SM8650" -> "75"
        "SM8750", "CQ8725" -> "79"
        "SM8845", "SM8850" -> "81"
        else -> null
    }

    /** The versions there are files for. */
    val archs: List<String> get() = byArch.keys.toList()
    fun known(arch: String): Boolean = arch in byArch

    fun parts(arch: String): List<Part> = common + byArch.getValue(arch)
    fun downloadBytes(arch: String): Long = parts(arch).sumOf { it.packed }
    fun diskBytes(arch: String): Long = parts(arch).sumOf { it.size }

    /** Everything is there, whole. */
    fun installed(dir: File, arch: String?): Boolean =
        arch != null && runCatching { File(dir, "version").readText() == "$VERSION v$arch" }.getOrDefault(false) &&
            parts(arch).all { File(dir, it.target).length() == it.size }

    /** A connection's answer to "bytes [from]..[to]": the test gives its own. */
    fun interface Source {
        fun open(from: Long, to: Long): InputStream
    }

    class Http(private val url: String = URL_AAR) : Source {
        override fun open(from: Long, to: Long): InputStream {
            val c = Https.open(url)
            c.connectTimeout = 15000
            c.readTimeout = 30000
            c.setRequestProperty("Range", "bytes=$from-$to")
            c.setRequestProperty("Accept-Encoding", "identity")
            val code = c.responseCode
            if (code != 206) {
                c.disconnect()
                throw IOException("HTTP $code")
            }
            val range = c.getHeaderField("Content-Range") ?: ""
            if (range.isNotEmpty() && !range.endsWith("/$AAR_BYTES")) {
                c.disconnect()
                throw IOException("another file on the server ($range)")
            }
            return c.inputStream
        }
    }

    /**
     * Downloads and unpacks the files into a folder beside [dir] and puts it in [dir]'s place when all of them are right;
     * until then, and after a failure, what was in [dir] stays. On a worker thread; [progress] gets 0..1, [cancelled] is
     * asked between blocks; [finish] gets the whole folder before it takes its place.
     */
    fun install(dir: File, arch: String, source: Source, cancelled: () -> Boolean, finish: (File) -> Unit = {}, progress: (Float) -> Unit) {
        val tmp = File(dir.path + ".new")
        tmp.deleteRecursively()
        try {
            val all = parts(arch)
            val total = all.sumOf { it.packed }.toFloat()
            var before = 0L
            for (p in all) {
                unpack(p, File(tmp, p.target), source, cancelled) { progress((before + it) / total) }
                before += p.packed
            }
            File(tmp, "version").writeText("$VERSION v$arch")
            finish(tmp)
            dir.deleteRecursively()
            if (!tmp.renameTo(dir)) throw IOException("cannot rename ${tmp.name}")
        } finally {
            tmp.deleteRecursively()
        }
    }

    private fun unpack(p: Part, out: File, source: Source, cancelled: () -> Boolean, done: (Long) -> Unit) {
        out.parentFile!!.mkdirs()
        val name = p.entry.toByteArray()
        // A local header is 30 bytes, the name and an extra field whose length only the header itself tells.
        source.open(p.offset, p.offset + 30 + name.size + 4096 + p.packed).use { raw ->
            val head = raw.exactly(30)
            fun u16(at: Int) = (head[at].toInt() and 0xFF) or ((head[at + 1].toInt() and 0xFF) shl 8)
            if (u16(0) != 0x4B50 || u16(2) != 0x0403 || u16(8) != 8 || u16(26) != name.size) throw IOException("${p.name}: not where it was")
            if (!raw.exactly(name.size).contentEquals(name)) throw IOException("${p.name}: another file in its place")
            raw.exactly(u16(28))
            val crc = CRC32()
            var size = 0L
            val inflater = Inflater(true)
            try {
                val input = InflaterInputStream(raw, inflater, 1 shl 16)
                out.outputStream().use { o ->
                    val buf = ByteArray(1 shl 16)
                    while (true) {
                        if (cancelled()) throw IOException("cancelled")
                        val n = input.read(buf)
                        if (n < 0) break
                        size += n
                        if (size > p.size) throw IOException("${p.name}: too long")
                        crc.update(buf, 0, n)
                        o.write(buf, 0, n)
                        done(inflater.bytesRead.coerceAtMost(p.packed))
                    }
                }
            } finally {
                inflater.end()
            }
            if (size != p.size || crc.value != p.crc) throw IOException("${p.name}: damaged on the way")
        }
        out.setReadOnly()
    }

    private fun InputStream.exactly(n: Int): ByteArray {
        val b = ByteArray(n)
        var at = 0
        while (at < n) {
            val r = read(b, at, n - at)
            if (r < 0) throw IOException("the answer ends too early")
            at += r
        }
        return b
    }
}
