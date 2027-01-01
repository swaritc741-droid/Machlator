package com.K1rAQu.Machlator

import com.github.luben.zstd.ZstdIOException
import com.github.luben.zstd.ZstdInputStream
import org.tukaani.xz.XZIOException
import org.tukaani.xz.XZInputStream
import java.io.BufferedInputStream
import java.io.EOFException
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.security.MessageDigest
import java.util.zip.GZIPInputStream
import java.util.zip.ZipException
import java.util.zip.ZipInputStream

/**
 * The sets of Qualcomm's QNN libraries on this phone, for FSR 4 Lite on the NPU: those [NpuFiles] downloaded and those
 * the player installed from a file. Each has a folder of its own, npu/[Pack.id] (lib/ and adsp/ as fsr4_qnn.c reads them,
 * cache/ with the network it compiled with that set), and one of them is in use.
 *
 * A file may be a .tar (plain, .zst / .tzst, .gz, .xz) or a .zip / .aar. The libraries are found by their names, in
 * whatever folder of the archive; nothing is ever written under a path the archive gives.
 *
 * Android-free: tests/test_library runs it on a PC.
 */
object NpuPacks {
    /** [arch]: the Hexagon version the set is for ("73"); [version] is "" when nothing tells it; [source]: the file's name. */
    class Pack(val dir: File, val version: String, val arch: String, val source: String, val size: Long) {
        val id: String get() = dir.name
        val downloaded: Boolean get() = source.isEmpty()
        val title: String get() = "QNN" + (if (version.isEmpty()) "" else " $version") + " · Hexagon V$arch"
    }

    enum class Why { NOT_ARCHIVE, MISSING, WRONG_FILE, DAMAGED, TOO_BIG, CANCELLED }

    /** Why a file was not installed; [what]: the library it is about. The screen has the words (Components). */
    class Refused(val why: Why, val what: String = "") : IOException("$why $what".trim())

    private const val INFO = "pack.txt"
    private const val CHOSEN = "chosen"
    private const val MAX_FILE = 512L shl 20
    private const val MAX_DOCUMENT = 8L shl 20

    fun root(files: File): File = File(files, "npu")

    /** Every whole set, the newest version first. */
    fun list(files: File): List<Pack> {
        adoptOld(files)
        return root(files).listFiles { f -> f.isDirectory && !f.name.startsWith(".") }.orEmpty().mapNotNull { read(it) }
            .sortedWith(compareByDescending<Pack> { it.version }.thenBy { it.arch }.thenBy { it.id })
    }

    /** The set FSR 4 Lite uses: the player's choice; without one, a set made for this chip's NPU ([chip], null = unknown). */
    fun active(files: File, chip: String?): Pack? {
        val all = list(files)
        val chosen = runCatching { File(root(files), CHOSEN).readText() }.getOrDefault("")
        return all.firstOrNull { it.id == chosen } ?: all.firstOrNull { it.arch == chip }
    }

    fun choose(files: File, id: String) {
        root(files).mkdirs()
        File(root(files), CHOSEN).writeText(id)
    }

    fun delete(files: File, id: String): Boolean =
        list(files).firstOrNull { it.id == id }?.dir?.deleteRecursively() ?: false

    /** Where the set downloaded for [arch] goes. */
    fun downloadDir(files: File, arch: String): File = File(root(files), "qualcomm-${NpuFiles.VERSION}-v$arch")

    /** Writes what the folder holds into it; a set without this, or with a file of another size, does not count as one. */
    fun describe(dir: File, version: String, arch: String, source: String) {
        val text = StringBuilder("version\t$version\narch\t$arch\nsource\t${source.replace(Regex("[\\t\\r\\n]"), " ")}\n")
        for (f in dir.walkTopDown().filter { it.isFile && it.name != INFO }.sortedBy { it.path })
            text.append("file\t${f.length()}\t${f.relativeTo(dir).path.replace('\\', '/')}\n")
        File(dir, INFO).writeText(text.toString())
    }

    private fun read(dir: File): Pack? = runCatching {
        val rows = File(dir, INFO).readLines().map { it.split('\t') }
        fun value(key: String) = rows.first { it[0] == key }[1]
        val content = rows.filter { it[0] == "file" }
        if (content.isEmpty() || content.any { File(dir, it[2]).length() != it[1].toLong() }) return null
        Pack(dir, value("version"), value("arch"), value("source"), content.sumOf { it[1].toLong() })
    }.getOrNull()

    /** Up to 0.5.4 there was one set, in a folder of its own; it becomes one of the sets. */
    private fun adoptOld(files: File) {
        val old = File(files, "qnn")
        if (!old.isDirectory) return
        val arch = runCatching { File(old, "version").readText().substringAfterLast(" v") }.getOrDefault("")
        val to = downloadDir(files, arch)
        if (NpuFiles.known(arch) && NpuFiles.installed(old, arch) && !to.exists()) {
            root(files).mkdirs()
            runCatching {
                File(old, "cache").deleteRecursively()
                describe(old, NpuFiles.VERSION, arch, "")
            }
            if (old.renameTo(to)) return
        }
        old.deleteRecursively()
    }

    // ---- From a file ----

    private val HOST = setOf("libQnnHtp.so", "libQnnHtpPrepare.so", "libQnnSystem.so")
    private val STUB = Regex("libQnnHtpV(\\d\\d)Stub\\.so")
    private val DSP = Regex("libQnnHtpV(\\d\\d)(Skel)?\\.so|libqnnhtpv(\\d\\d)\\.cat")
    private val DOCUMENT = Regex("(?i)[\\w .-]*(license|notice)[\\w .-]*")
    private val OTHER_SYSTEM = Regex("x86|windows|ubuntu|-oe-|-gcc|armeabi")

    private class Found(val file: File, val rank: Int, val sha256: String)

    /**
     * Installs a set from [input] ([name]: the file's name, [total]: its size or 0) and returns it. Of an archive for
     * several NPUs the files of this phone's ([chip]) are kept, or the newest when it has none for it. On a worker
     * thread; until everything is right nothing of what was installed changes. Throws [Refused] or an IOException.
     */
    fun install(files: File, name: String, input: InputStream, total: Long, chip: String?, cancelled: () -> Boolean,
                progress: (Float) -> Unit): Pack {
        val tmp = File(root(files), ".new")
        tmp.deleteRecursively()
        if (!tmp.mkdirs()) throw IOException("cannot make ${tmp.path}")
        try {
            val found = HashMap<String, Found>()
            val wrong = HashSet<String>()
            var manifest = ""
            entries(Counted(input, cancelled) { if (total > 0) progress((it.toFloat() / total).coerceAtMost(1f)) }) { path, data ->
                val base = path.substringAfterLast('/')
                val host = base in HOST || STUB.matches(base)
                val place = when {
                    host -> "lib/$base"
                    DSP.matches(base) -> "adsp/$base"
                    base == "manifest.json" -> {
                        manifest = data.limited(base, MAX_DOCUMENT).toString(Charsets.UTF_8)
                        return@entries
                    }
                    DOCUMENT.matches(base) -> {
                        val out = File(tmp, "LICENSES/${base.trim()}")
                        if (!out.exists()) {
                            val text = data.limited(base, MAX_DOCUMENT)
                            out.parentFile!!.mkdirs()
                            out.writeBytes(text)
                        }
                        return@entries
                    }
                    else -> return@entries
                }
                // Qualcomm's whole SDK has the same names for Android, Linux and Windows.
                val folder = path.lowercase().substringBeforeLast('/', "")
                val rank = when {
                    !host -> 1
                    "android" in folder || "arm64-v8a" in folder -> 2
                    OTHER_SYSTEM.containsMatchIn(folder) -> return@entries
                    else -> 1
                }
                if ((found[base]?.rank ?: 0) >= rank) return@entries
                val out = File(tmp, "$place.part")
                out.parentFile!!.mkdirs()
                val sha = save(data, out, base)
                if (!base.endsWith(".cat") && !isElf(out, if (host) ELF_AARCH64 else ELF_HEXAGON)) {
                    wrong += base
                    out.delete()
                    return@entries
                }
                val to = File(tmp, place)
                to.delete()
                if (!out.renameTo(to)) throw IOException("cannot rename ${out.name}")
                found[base] = Found(to, rank, sha)
            }

            fun need(file: String) {
                if (file !in found) throw Refused(if (file in wrong) Why.WRONG_FILE else Why.MISSING, file)
            }
            HOST.forEach { need(it) }
            val stubs = found.keys.mapNotNull { STUB.matchEntire(it)?.groupValues?.get(1) }.toSet()
            val whole = stubs.filter { "libQnnHtpV${it}Skel.so" in found }
            val arch = whole.firstOrNull { it == chip } ?: whole.maxOrNull() ?: run {
                val some = stubs.maxOrNull() ?: found.keys.firstNotNullOfOrNull { DSP.matchEntire(it)?.groupValues?.get(1)?.ifEmpty { null } } ?: chip ?: "73"
                need("libQnnHtpV${some}Stub.so")
                need("libQnnHtpV${some}Skel.so")
                throw Refused(Why.MISSING, "libQnnHtpV${some}Skel.so")
            }
            for ((base, f) in found.entries.toList()) {
                val of = (STUB.matchEntire(base) ?: DSP.matchEntire(base))?.groupValues?.drop(1)?.firstOrNull { it.length == 2 }
                if (of != null && of != arch) {
                    f.file.delete()
                    found.remove(base)
                }
            }
            // A manifest may list the files with their SHA-256, in whatever form: a file it names must have one of them.
            val sums = Regex("(?i)\\b[0-9a-f]{64}\\b").findAll(manifest).map { it.value.lowercase() }.toSet()
            if (sums.isNotEmpty()) for ((base, f) in found)
                if (Regex("[\"/\\\\]${Regex.escape(base)}\"").containsMatchIn(manifest) && f.sha256 !in sums) throw Refused(Why.DAMAGED, base)

            val version = versionOf(found.getValue("libQnnSystem.so").file) ?: versionOf(found.getValue("libQnnHtp.so").file)
                ?: Regex("(?<![\\d.])2\\.\\d{1,3}\\.\\d{1,3}(\\.\\d{6,12})?(?![\\d])").find(name)?.value ?: ""
            found.values.forEach { it.file.setReadOnly() }
            describe(tmp, version, arch, name.ifBlank { "file" })
            val id = "file-" + version.ifEmpty { name.substringBefore(".t").replace(Regex("[^A-Za-z0-9._-]+"), "_").trim('_', '.').take(40) } + "-v$arch"
            val to = File(root(files), id)
            to.deleteRecursively()
            if (!tmp.renameTo(to)) throw IOException("cannot rename ${tmp.name}")
            return read(to) ?: throw IOException("cannot read ${to.name}")
        } catch (e: IOException) {
            // What the unpackers say of an archive that is cut short or has wrong bytes.
            throw if (e is ZstdIOException || e is XZIOException || e is ZipException || e is EOFException) Refused(Why.DAMAGED) else e
        } finally {
            tmp.deleteRecursively()
        }
    }

    /** The build Qualcomm writes into its libraries ("v2.48.40.260702..."), null when it is not there. */
    private fun versionOf(lib: File): String? =
        Regex("(?<![\\d.])2\\.\\d{1,3}\\.\\d{1,3}\\.\\d{6}(?!\\.)").find(String(lib.readBytes(), Charsets.ISO_8859_1))?.value

    private const val ELF_AARCH64 = 183
    private const val ELF_HEXAGON = 164

    private fun isElf(f: File, machine: Int): Boolean {
        val h = ByteArray(20)
        f.inputStream().use { if (it.fill(h) != h.size) return false }
        return h[0] == 0x7F.toByte() && h[1] == 'E'.code.toByte() && h[2] == 'L'.code.toByte() && h[3] == 'F'.code.toByte() &&
            ((h[18].toInt() and 0xFF) or ((h[19].toInt() and 0xFF) shl 8)) == machine
    }

    private fun save(data: InputStream, out: File, name: String): String {
        val sha = MessageDigest.getInstance("SHA-256")
        var size = 0L
        out.outputStream().use { o ->
            val buf = ByteArray(1 shl 16)
            while (true) {
                val n = data.read(buf)
                if (n < 0) break
                size += n
                if (size > MAX_FILE) throw Refused(Why.TOO_BIG, name)
                sha.update(buf, 0, n)
                o.write(buf, 0, n)
            }
        }
        return sha.digest().joinToString("") { "%02x".format(it) }
    }

    // ---- Archives ----

    /** The file as it is read: how far, and whether the player gave up meanwhile. */
    private class Counted(private val from: InputStream, private val cancelled: () -> Boolean, private val at: (Long) -> Unit) : InputStream() {
        private var count = 0L
        override fun read(): Int {
            val b = ByteArray(1)
            return if (read(b, 0, 1) < 0) -1 else b[0].toInt() and 0xFF
        }
        override fun read(b: ByteArray, off: Int, len: Int): Int {
            if (cancelled()) throw Refused(Why.CANCELLED)
            val n = from.read(b, off, len)
            if (n > 0) {
                count += n
                at(count)
            }
            return n
        }
        override fun close() = from.close()
    }

    /** Calls [each] with every file of the archive; what it is, the first bytes tell, not the name. */
    fun entries(raw: InputStream, each: (String, InputStream) -> Unit) {
        val input = BufferedInputStream(raw, 1 shl 16)
        input.mark(16)
        val h = ByteArray(6)
        val n = input.fill(h)
        input.reset()
        fun starts(vararg b: Int) = n >= b.size && b.indices.all { h[it] == b[it].toByte() }
        when {
            starts('P'.code, 'K'.code, 3, 4) -> ZipInputStream(input).use { zip ->
                while (true) {
                    val e = zip.nextEntry ?: break
                    if (!e.isDirectory) each(e.name.replace('\\', '/'), zip)
                }
            }
            starts(0x28, 0xB5, 0x2F, 0xFD) -> tar(ZstdInputStream(input), each)
            starts(0x1F, 0x8B) -> tar(GZIPInputStream(input, 1 shl 16), each)
            starts(0xFD, '7'.code, 'z'.code, 'X'.code, 'Z'.code, 0) -> tar(XZInputStream(input, 256 shl 10), each)
            else -> tar(input, each)
        }
    }

    private fun tar(from: InputStream, each: (String, InputStream) -> Unit) = from.use { input ->
        val h = ByteArray(512)
        var first = true
        var longName: String? = null
        while (true) {
            val n = input.fill(h)
            if (n == 0 && !first) break
            if (n == h.size && !first && h.all { it == 0.toByte() }) break
            if (n != h.size || !headerSumIsRight(h)) throw Refused(if (first) Why.NOT_ARCHIVE else Why.DAMAGED)
            first = false
            val size = number(h, 124, 12)
            if (size < 0) throw Refused(Why.DAMAGED)
            val data = Part(input, size)
            when (h[156].toInt().toChar()) {
                'L' -> longName = data.limited("tar", 1 shl 16).toString(Charsets.UTF_8).trimEnd('\u0000')
                'x' -> paxPath(data.limited("tar", 1 shl 20))?.let { longName = it }
                '0', '\u0000', '7' -> {
                    val prefix = if (text(h, 257, 5) == "ustar") text(h, 345, 155) else ""
                    val path = longName ?: if (prefix.isEmpty()) text(h, 0, 100) else prefix + "/" + text(h, 0, 100)
                    longName = null
                    each(path, data)
                }
                else -> longName = null
            }
            val buf = ByteArray(1 shl 16)
            while (data.read(buf) >= 0) Unit
            val padding = ((512 - size % 512) % 512).toInt()
            if (input.fill(ByteArray(padding)) != padding) throw Refused(Why.DAMAGED)
        }
    }

    /** The data of one file of a tar; a file that ends before it should is a damaged archive. */
    private class Part(private val from: InputStream, private var left: Long) : InputStream() {
        override fun read(): Int {
            val b = ByteArray(1)
            return if (read(b, 0, 1) < 0) -1 else b[0].toInt() and 0xFF
        }
        override fun read(b: ByteArray, off: Int, len: Int): Int {
            if (left <= 0) return -1
            if (len == 0) return 0
            val n = from.read(b, off, minOf(len.toLong(), left).toInt())
            if (n < 0) throw Refused(Why.DAMAGED)
            left -= n
            return n
        }
    }

    private fun headerSumIsRight(h: ByteArray): Boolean {
        var sum = 0L
        for (i in h.indices) sum += if (i in 148..155) 32 else h[i].toLong() and 0xFF
        return sum == number(h, 148, 8)
    }

    /** A number of a tar header: octal digits, or binary with the top bit set; -1 = neither. */
    private fun number(h: ByteArray, at: Int, len: Int): Long {
        if (h[at].toInt() and 0x80 != 0) {
            var v = 0L
            for (i in at + len - 8 until at + len) v = (v shl 8) or (h[i].toLong() and 0xFF)
            return v
        }
        val digits = text(h, at, len).trim()
        return if (digits.isEmpty()) 0 else digits.toLongOrNull(8) ?: -1
    }

    private fun text(h: ByteArray, at: Int, len: Int): String {
        var end = at
        while (end < at + len && h[end] != 0.toByte()) end++
        return String(h, at, end - at, Charsets.UTF_8)
    }

    /** "path" of a pax header: records "length key=value\n". */
    private fun paxPath(records: ByteArray): String? {
        var at = 0
        while (at < records.size) {
            val space = (at until records.size).firstOrNull { records[it] == ' '.code.toByte() } ?: return null
            val len = String(records, at, space - at, Charsets.US_ASCII).toIntOrNull() ?: return null
            if (len <= space - at || at + len > records.size) return null
            val record = String(records, space + 1, at + len - space - 1, Charsets.UTF_8).trimEnd('\n')
            if (record.startsWith("path=")) return record.substring(5)
            at += len
        }
        return null
    }

    private fun InputStream.limited(name: String, most: Number): ByteArray {
        val out = java.io.ByteArrayOutputStream()
        val buf = ByteArray(1 shl 13)
        while (true) {
            val n = read(buf)
            if (n < 0) return out.toByteArray()
            out.write(buf, 0, n)
            if (out.size() > most.toLong()) throw Refused(Why.TOO_BIG, name)
        }
    }

    /** Reads until [b] is full or the data ends; how much there was. */
    private fun InputStream.fill(b: ByteArray): Int {
        var at = 0
        while (at < b.size) {
            val n = read(b, at, b.size - at)
            if (n < 0) break
            at += n
        }
        return at
    }
}
