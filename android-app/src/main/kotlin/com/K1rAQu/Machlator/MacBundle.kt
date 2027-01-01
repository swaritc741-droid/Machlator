package com.K1rAQu.Machlator

import java.io.ByteArrayOutputStream
import java.io.File
import java.io.RandomAccessFile
import java.util.zip.CRC32
import java.util.zip.Deflater

/**
 * What the launcher reads from a macOS game on disk: the .app bundle's Info.plist, its icon, the architecture of its
 * executable, the engine and the store. Everything here only reads files, and uses no Android classes: the same code
 * runs in the PC test (tests/test_library) over the real bundles.
 */

/**
 * A Windows game shipped for the Mac inside a wrapper that runs Windows code (eON by Virtual Programming,
 * TransGaming's Cider, Wine / CrossOver / Wineskin): a second check beside the Mach-O one, because such a bundle can
 * hold an arm64 executable (the wrapper itself) while the game's own code is x86 Windows code Machlator cannot run.
 *
 * Read from a list of paths only (a store's file list, a bundle on disk), relative to the game's folder.
 *
 * Signs, each counted once however many files show it; strong = 2, weak = 1; a wrapper needs 3 points with at least
 * one strong sign, so no single sign decides:
 *  - eON, seen in The Witcher 2 (Mac, 2024, an eON port: its executable is a universal x86_64 + arm64 Mach-O):
 *    Contents/Resources/eonJitArm64.cache and eonJitIntel64.cache (strong), witcher2.vpfs beside the .app - Virtual
 *    Programming's packed file system (strong), Contents/Frameworks/libxed.dylib and libxed-ild.dylib - Intel's x86
 *    instruction decoder, what a translator of x86 code needs (weak);
 *  - eON (older ports, not seen here): a folder named "eon" (strong);
 *  - Cider: cider.dylib or Cider.framework, a "transgaming" folder (strong, each);
 *  - Wine and the products built on it: wineserver / wine / wine64 / *-preloader, a drive_c folder, Wineskin or
 *    wswine.bundle (strong, each); a "CrossOver" folder (weak);
 *  - Windows code inside the .app: an .exe (weak), three or more .dll (weak).
 */
object WrapperCheck {
    class Found(val kind: String, val evidence: List<String>) {
        fun describe(): String = "$kind (" + evidence.joinToString("; ") + ")"

        /** See [translatesForArm]. */
        val translatesForArm: Boolean get() = translatesForArm(kind, evidence.joinToString("; "))
    }

    /**
     * Whether the wrapper brings its own translator of x86 code to arm64: then nothing of the game needs Rosetta, and
     * with an arm64 executable the game may be tried. Newer eON ports do (The Witcher and The Witcher 2, read
     * 2026-12-19): eonJitArm64.cache is the code eON made for arm64 processors. [evidence] is [Found.evidence] as
     * text, the way the stores keep it.
     */
    fun translatesForArm(kind: String, evidence: String): Boolean =
        kind == "eON" && evidence.contains("eonjitarm64", ignoreCase = true)

    private class Sign(val id: String, val kind: String, val strong: Boolean)

    private val EON_JIT = Regex("^eonjit.*\\.cache$")
    private val WINE_BINARIES = setOf("wineserver", "wine", "wine64", "wine-preloader", "wine64-preloader")

    private fun signOf(path: String): Sign? {
        val parts = path.replace('\\', '/').split('/').filter { it.isNotEmpty() }
        if (parts.isEmpty()) return null
        val name = parts.last().lowercase()
        if (name.startsWith("._")) return null  // an archiver's resource-fork shadow (__MACOSX), not a file of the game
        val dirs = parts.dropLast(1).map { it.lowercase() }
        val inApp = dirs.any { it.endsWith(".app") }
        return when {
            EON_JIT.matches(name) -> Sign("eon-jit", "eON", true)
            name.endsWith(".vpfs") -> Sign("vpfs", "eON", true)
            "eon" in dirs -> Sign("eon-dir", "eON", true)
            name == "libxed.dylib" || name == "libxed-ild.dylib" -> Sign("xed", "eON", false)
            name == "cider.dylib" || dirs.any { it == "cider.framework" } -> Sign("cider", "Cider", true)
            dirs.any { it.contains("transgaming") } || name.contains("transgaming") -> Sign("transgaming", "Cider", true)
            name in WINE_BINARIES -> Sign("wine-bin", "Wine", true)
            "drive_c" in dirs || name == "drive_c" -> Sign("drive_c", "Wine", true)
            dirs.any { it.contains("wineskin") || it == "wswine.bundle" } || name.startsWith("wineskin") -> Sign("wineskin", "Wine", true)
            dirs.any { it.contains("crossover") } -> Sign("crossover", "Wine", false)
            inApp && name.endsWith(".exe") -> Sign("exe", "", false)
            inApp && name.endsWith(".dll") -> Sign("dll", "", false)
            else -> null
        }
    }

    /** The wrapper the files show, or null. [paths] are relative to the game's folder (folders may be listed too). */
    fun check(paths: Iterable<String>): Found? {
        val seen = LinkedHashMap<String, MutableList<String>>()
        val kinds = HashMap<String, Sign>()
        for (p in paths) {
            val s = signOf(p) ?: continue
            kinds[s.id] = s
            val list = seen.getOrPut(s.id) { ArrayList() }
            if (list.size < 3) list += p
            else if (s.id == "dll") list += p  // the count of .dll matters
        }
        val dlls = seen["dll"]?.size ?: 0
        if (dlls in 1..2) { seen.remove("dll"); kinds.remove("dll") }
        var points = 0
        var strong = false
        for (s in kinds.values) { points += if (s.strong) 2 else 1; strong = strong || s.strong }
        if (points < 3 || !strong) return null
        val kind = kinds.values.filter { it.strong }.groupingBy { it.kind }.eachCount().maxByOrNull { it.value }?.key ?: "?"
        val evidence = seen.map { (id, files) ->
            if (id == "dll") "${files.size} .dll, e.g. ${files.first()}" else files.take(if (id == "eon-jit") 4 else 2).joinToString(", ")
        }
        return Found(kind, evidence)
    }

    /**
     * The files of a game on disk: everything inside [app] (at most [limit] entries) and the files right beside it in
     * [dataRoot] (where eON keeps its .vpfs), as paths relative to [dataRoot].
     */
    fun checkOnDisk(app: File, dataRoot: File, limit: Int = 6000): Found? {
        val out = ArrayList<String>()
        dataRoot.listFiles()?.forEach { if (!it.name.startsWith(".")) out += it.name }
        val base = app.name
        fun walk(dir: File, rel: String, depth: Int) {
            if (out.size > limit || depth > 8) return
            val children = dir.listFiles() ?: return
            for (c in children) {
                if (out.size > limit) return
                val r = "$rel/${c.name}"
                out += r
                if (c.isDirectory) walk(c, r, depth + 1)
            }
        }
        walk(app, base, 0)
        return check(out)
    }

    /** Why such a bundle cannot run, in English like every [MacBundle.problem]. */
    fun problemText(found: Found): String =
        "a Windows game in a ${found.kind} wrapper (eON, Cider or Wine): Machlator will not run it. Signs: ${found.evidence.joinToString("; ")}"
}

/** The best PNG of an .icns file. */
object Icns {
    /** An icon picture inside an .icns: a complete PNG file and its size in pixels. */
    class Picture(val png: ByteArray, val width: Int, val height: Int)

    private val PNG_SIGNATURE = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A)

    /**
     * An .icns is "icns" + total length, then chunks of type (4 chars) + length (big-endian, header included) + data.
     * The modern types (ic07 128, ic08 256, ic09 512, ic10 1024, ic11 32@2x, ic12 64@2x, ic13 256@2x, ic14 512@2x) hold
     * a PNG file as it is. The older types (is32, il32, ih32, it32: packed RGB with the mask beside it, and ic04, ic05:
     * packed ARGB) are unpacked into a PNG when they are larger than any PNG in the file ([packedPicture]); JPEG 2000
     * payloads are skipped. A file that is a PNG itself, whatever its name, is taken as it is.
     * Returns the largest PNG whose longer side is at most [maxSide], or the smallest one when all are larger; null
     * when the file has no picture that can be read.
     */
    fun bestPng(icns: ByteArray, maxSide: Int = 512): Picture? {
        if (icns.size >= 24 && PNG_SIGNATURE.indices.all { icns[it] == PNG_SIGNATURE[it] }) {
            return Picture(icns, be32(icns, 16), be32(icns, 20))
        }
        if (!isIcns(icns)) return null
        var best: Picture? = null
        var off = 8
        while (off + 8 <= icns.size) {
            val len = be32(icns, off + 4)
            if (len < 8 || off.toLong() + len > icns.size) break
            val body = off + 8
            val bodyLen = len - 8
            // PNG: signature, then the IHDR chunk (length, "IHDR", width, height).
            if (bodyLen >= 24 && PNG_SIGNATURE.indices.all { icns[body + it] == PNG_SIGNATURE[it] }) {
                val w = be32(icns, body + 16)
                val h = be32(icns, body + 20)
                if (w in 1..8192 && h in 1..8192) {
                    val side = maxOf(w, h)
                    val cur = best
                    val curSide = cur?.let { maxOf(it.width, it.height) } ?: 0
                    val better = when {
                        cur == null -> true
                        side <= maxSide -> curSide > maxSide || side > curSide
                        else -> curSide > maxSide && side < curSide
                    }
                    if (better) best = Picture(icns.copyOfRange(body, body + bodyLen), w, h)
                }
            }
            off += len
        }
        val packed = runCatching { packedPicture(icns, maxSide) }.getOrNull()
        val cur = best
        return if (packed != null && (cur == null || packed.width > maxOf(cur.width, cur.height))) packed else cur
    }

    /** The chunk types of an .icns and their sizes, for the log of an icon that could not be read. */
    fun describe(icns: ByteArray): String = if (!isIcns(icns)) "not an .icns file (${icns.size} bytes)"
        else chunks(icns).entries.joinToString(" ") { "${it.key}:${it.value.second}" }.ifEmpty { "no pictures" }

    private fun isIcns(b: ByteArray): Boolean = b.size >= 16 && b[0] == 'i'.code.toByte() && b[1] == 'c'.code.toByte() &&
        b[2] == 'n'.code.toByte() && b[3] == 's'.code.toByte()

    /** Every chunk by its type: where its data starts and how long it is. */
    private fun chunks(icns: ByteArray): Map<String, Pair<Int, Int>> {
        val out = LinkedHashMap<String, Pair<Int, Int>>()
        var off = 8
        while (off + 8 <= icns.size) {
            val len = be32(icns, off + 4)
            if (len < 8 || off.toLong() + len > icns.size) break
            out[String(icns, off, 4, Charsets.ISO_8859_1)] = Pair(off + 8, len - 8)
            off += len
        }
        return out
    }

    private class Packed(val type: String, val side: Int, val mask: String?, val skip: Int)

    // Largest first. it32 starts with four zero bytes; the ARGB types with the word "ARGB".
    private val PACKED = listOf(Packed("it32", 128, "t8mk", 4), Packed("ih32", 48, "h8mk", 0), Packed("il32", 32, "l8mk", 0),
        Packed("ic05", 32, null, 4), Packed("is32", 16, "s8mk", 0), Packed("ic04", 16, null, 4))

    /** The largest picture of the pre-PNG types (Mac OS X up to 10.6, and games packed with old tools) as a PNG. */
    private fun packedPicture(icns: ByteArray, maxSide: Int): Picture? {
        val all = chunks(icns)
        for (p in PACKED) {
            if (p.side > maxSide) continue
            val (at, len) = all[p.type] ?: continue
            if (len <= p.skip) continue
            val n = p.side * p.side
            val argb = p.mask == null
            if (argb && String(icns, at, 4, Charsets.ISO_8859_1) != "ARGB") continue
            val planes = unpack(icns, at + p.skip, at + len, n * if (argb) 4 else 3) ?: continue
            val mask = p.mask?.let { all[it] }?.takeIf { it.second >= n }
            val rgba = ByteArray(n * 4)
            for (i in 0 until n) {
                val first = if (argb) n else 0
                rgba[i * 4] = planes[first + i]
                rgba[i * 4 + 1] = planes[first + n + i]
                rgba[i * 4 + 2] = planes[first + 2 * n + i]
                rgba[i * 4 + 3] = if (argb) planes[i] else if (mask != null) icns[mask.first + i] else 0xFF.toByte()
            }
            return Picture(png(rgba, p.side), p.side, p.side)
        }
        return null
    }

    /** Icon run-length packing: below 0x80 that many bytes + 1 as they are, else the next byte (value - 0x80 + 3) times. */
    private fun unpack(b: ByteArray, from: Int, to: Int, size: Int): ByteArray? {
        val out = ByteArray(size)
        var i = from
        var o = 0
        while (o < size) {
            if (i >= to) return null
            val c = b[i++].toInt() and 0xFF
            if (c < 0x80) {
                val n = minOf(c + 1, size - o)
                if (i + n > to) return null
                b.copyInto(out, o, i, i + n)
                i += c + 1
                o += n
            } else {
                if (i >= to) return null
                val n = minOf(c - 0x80 + 3, size - o)
                out.fill(b[i++], o, o + n)
                o += n
            }
        }
        return out
    }

    private fun png(rgba: ByteArray, side: Int): ByteArray {
        val rows = ByteArray(side * (side * 4 + 1))  // every row starts with its filter, 0 = none
        for (y in 0 until side) rgba.copyInto(rows, y * (side * 4 + 1) + 1, y * side * 4, (y + 1) * side * 4)
        val deflater = Deflater()
        deflater.setInput(rows)
        deflater.finish()
        val packed = ByteArrayOutputStream()
        val buf = ByteArray(8192)
        while (!deflater.finished()) packed.write(buf, 0, deflater.deflate(buf))
        deflater.end()
        val out = ByteArrayOutputStream()
        fun int(v: Int) = byteArrayOf((v ushr 24).toByte(), (v ushr 16).toByte(), (v ushr 8).toByte(), v.toByte())
        fun chunk(type: String, data: ByteArray) {
            val body = type.toByteArray(Charsets.ISO_8859_1) + data
            out.write(int(data.size))
            out.write(body)
            out.write(int(CRC32().apply { update(body) }.value.toInt()))
        }
        out.write(PNG_SIGNATURE)
        chunk("IHDR", int(side) + int(side) + byteArrayOf(8, 6, 0, 0, 0))  // 8 bits, RGBA
        chunk("IDAT", packed.toByteArray())
        chunk("IEND", ByteArray(0))
        return out.toByteArray()
    }

    private fun be32(b: ByteArray, o: Int): Int =
        ((b[o].toInt() and 0xFF) shl 24) or ((b[o + 1].toInt() and 0xFF) shl 16) or
            ((b[o + 2].toInt() and 0xFF) shl 8) or (b[o + 3].toInt() and 0xFF)
}

/** The CPU architectures of a Mach-O executable (thin or universal). */
object MachO {
    const val CPU_ARM64 = 0x0100000C
    const val CPU_X86_64 = 0x01000007

    /** Programs built only for Intel Macs may run too, their code translated (IntelGames.kt sets it from the player's switch). */
    @Volatile
    var intelRuns = false

    /** [cpuTypes] is empty when the file is not a Mach-O executable or a universal binary. */
    class Info(val cpuTypes: List<Int>, val universal: Boolean) {
        val isMachO: Boolean get() = cpuTypes.isNotEmpty()
        val hasArm64: Boolean get() = CPU_ARM64 in cpuTypes
        val hasX86_64: Boolean get() = CPU_X86_64 in cpuTypes

        /** Which of its code runs here: arm64 before all; x86_64 only where that is switched on; null for none. */
        val runs: Int? get() = if (hasArm64) CPU_ARM64 else if (hasX86_64 && intelRuns) CPU_X86_64 else null

        fun describe(): String = when {
            !isMachO -> "not a Mach-O executable"
            else -> cpuTypes.joinToString(" + ") { cpuName(it) } + if (universal) " (universal)" else ""
        }
    }

    fun cpuName(cpu: Int): String = when (cpu) {
        CPU_ARM64 -> "arm64"
        CPU_X86_64 -> "x86_64"
        7 -> "i386"
        12 -> "arm"
        18 -> "ppc"
        0x0200000C -> "arm64_32"
        else -> "cpu 0x%x".format(cpu)
    }

    /**
     * Thin 64-bit file: magic 0xFEEDFACF (little-endian on disk), then the CPU type; a 32-bit one has 0xFEEDFACE, and
     * a PowerPC one the same number big-endian (old games: up to 0.3.97 they counted as "not a program", so their
     * player was not told that the game is for another processor). Universal file: magic 0xCAFEBABE
     * (32-bit slice table) or 0xCAFEBABF (64-bit), big-endian, a slice count and one record per slice starting with its
     * CPU type. Java class files share 0xCAFEBABE: there the "slice count" is a class file version (45 and up), so a
     * count above 30 is not taken for a universal binary.
     */
    fun probe(file: File): Info {
        val head = ByteArray(4096)
        val n = try {
            RandomAccessFile(file, "r").use { it.read(head) }
        } catch (_: Exception) {
            -1
        }
        return probe(head, n)
    }

    fun probe(head: ByteArray, length: Int): Info {
        if (length < 8) return Info(emptyList(), false)
        val be = be32(head, 0)
        val le = Integer.reverseBytes(be)
        if (le == 0xFEEDFACF.toInt() || le == 0xFEEDFACE.toInt()) return Info(listOf(Integer.reverseBytes(be32(head, 4))), false)
        if (be == 0xFEEDFACE.toInt()) return Info(listOf(be32(head, 4)), false)
        if (be == 0xCAFEBABE.toInt() || be == 0xCAFEBABF.toInt()) {
            val count = be32(head, 4)
            val record = if (be == 0xCAFEBABF.toInt()) 32 else 20
            if (count !in 1..30) return Info(emptyList(), false)
            val cpus = ArrayList<Int>()
            for (i in 0 until count) {
                val o = 8 + i * record
                if (o + 4 > length) break
                cpus += be32(head, o)
            }
            return Info(cpus, true)
        }
        return Info(emptyList(), false)
    }

    const val MH_EXECUTE = 2

    /**
     * The Mach-O file type (MH_EXECUTE, MH_DYLIB ...) of [file]'s code that runs here ([Info.runs]): the thin file's
     * header, or the header of a universal file's slice; null when there is no such code or it cannot be read.
     */
    fun fileType(file: File): Int? = try {
        RandomAccessFile(file, "r").use { f ->
            val sliceAt = sliceThatRuns(f) ?: return null
            val h = ByteArray(16)
            f.seek(sliceAt)
            if (f.read(h) < 16 || Integer.reverseBytes(be32(h, 0)) != 0xFEEDFACF.toInt()) return null
            Integer.reverseBytes(be32(h, 12))
        }
    } catch (_: Exception) {
        null
    }

    /** Where [f]'s code that runs here begins: 0 in a thin file; null when it has none. */
    private fun sliceThatRuns(f: RandomAccessFile): Long? {
        val head = ByteArray(4096)
        val n = f.read(head)
        val info = probe(head, n)
        val cpu = info.runs ?: return null
        if (!info.universal) return 0L
        val wide = be32(head, 0) == 0xCAFEBABF.toInt()
        val record = if (wide) 32 else 20
        val i = info.cpuTypes.indexOf(cpu)
        val o = 8 + i * record + 8  // cputype, cpusubtype, then the slice's offset
        return if (wide) (be32(head, o).toLong() shl 32) or (be32(head, o + 4).toLong() and 0xFFFFFFFFL)
        else be32(head, o).toLong() and 0xFFFFFFFFL
    }

    private const val LC_SYMTAB = 2
    private const val LC_CHAINED_FIXUPS = 0x80000034.toInt()
    private val LC_DYLIBS = intArrayOf(0xC, 0x80000018.toInt(), 0x8000001F.toInt())  // needed, weak, re-exported

    /** Load commands and tables of names larger than this are not read. */
    private const val MAX_COMMANDS = 1 shl 20
    private const val MAX_NAMES = 1L shl 27

    /**
     * Whether [file]'s code that runs here is linked with a library whose path holds [library] and names a symbol that begins
     * with [symbol]. The load commands are read; the names (the chained fixups' or the symbol table's) only when the
     * library is among them.
     */
    fun imports(file: File, library: String, symbol: String): Boolean = try {
        RandomAccessFile(file, "r").use { f ->
            val at = sliceThatRuns(f) ?: return false
            f.seek(at)
            val h = ByteArray(32).also { f.readFully(it) }
            fun le(b: ByteArray, o: Int) = Integer.reverseBytes(be32(b, o))
            val size = le(h, 20)
            if (le(h, 0) != 0xFEEDFACF.toInt() || size !in 8..MAX_COMMANDS) return false
            val c = ByteArray(size).also { f.readFully(it) }
            var linked = false
            val names = ArrayList<Pair<Long, Long>>()  // offset in the slice, bytes
            var o = 0
            while (o + 8 <= size) {
                val cmd = le(c, o)
                val len = le(c, o + 4)
                if (len < 8 || len > size - o) return false
                fun u32(k: Int) = le(c, o + k).toLong() and 0xFFFFFFFFL
                when {
                    cmd in LC_DYLIBS && len > 12 && le(c, o + 8) in 12 until len -> {
                        val s = le(c, o + 8)
                        linked = linked || String(c, o + s, len - s, Charsets.ISO_8859_1).substringBefore('\u0000').contains(library)
                    }
                    cmd == LC_CHAINED_FIXUPS && len >= 16 -> names += u32(8) to u32(12)
                    cmd == LC_SYMTAB && len >= 24 -> names += u32(16) to u32(20)
                }
                o += len
            }
            linked && names.any { (from, bytes) -> holds(f, at + from, minOf(bytes, MAX_NAMES), "\u0000_$symbol".toByteArray(Charsets.ISO_8859_1)) }
        }
    } catch (_: Exception) {
        false
    }

    /**
     * Whether the code of [file] that runs here is encrypted, so that nothing here can run it: a copy protection whose key is
     * given to the program from outside (Metro 2033 Redux from Steam: it crashed at its first instruction). Such bytes look
     * like noise, 7.5 bits of each 8 and more; the code of 67 programs and libraries of games has 6.8 at the most. Read
     * where the program begins and in the middle, both must be so: a program that opens itself begins with plain code.
     */
    fun isEncrypted(file: File): Boolean = try {
        RandomAccessFile(file, "r").use { f ->
            val at = sliceThatRuns(f) ?: return false
            f.seek(at)
            val h = ByteArray(32).also { f.readFully(it) }
            fun le(b: ByteArray, o: Int) = Integer.reverseBytes(be32(b, o))
            val size = le(h, 20)
            if (le(h, 0) != 0xFEEDFACF.toInt() || size !in 8..MAX_COMMANDS) return false
            val c = ByteArray(size).also { f.readFully(it) }
            var entry = -1L
            var text = -1L
            var textSize = 0L
            var o = 0
            while (o + 8 <= size) {
                val len = le(c, o + 4)
                if (len < 8 || len > size - o) return false
                when (le(c, o)) {
                    LC_MAIN -> if (len >= 24) entry = le(c, o + 8).toLong() and 0xFFFFFFFFL
                    LC_SEGMENT_64 -> if (len >= 72) for (i in 0 until le(c, o + 64)) {
                        val s = o + 72 + i * 80
                        if (s + 80 > o + len) break
                        if (String(c, s, 16, Charsets.ISO_8859_1).trimEnd('\u0000') != "__text") continue
                        textSize = (le(c, s + 40).toLong() and 0xFFFFFFFFL) or (le(c, s + 44).toLong() shl 32)
                        text = le(c, s + 48).toLong() and 0xFFFFFFFFL
                    }
                }
                o += len
            }
            if (text < 0 || textSize < (1L shl 20) || entry !in text until text + textSize) return false
            noise(f, at + minOf(entry, text + textSize - NOISE_SAMPLE)) && noise(f, at + text + textSize / 2)
        }
    } catch (_: Exception) {
        false
    }

    private const val LC_SEGMENT_64 = 0x19
    private const val LC_MAIN = 0x80000028.toInt()
    private const val NOISE_SAMPLE = 1 shl 16

    private fun noise(f: RandomAccessFile, at: Long): Boolean {
        val b = ByteArray(NOISE_SAMPLE)
        f.seek(at)
        f.readFully(b)
        val count = IntArray(256)
        for (v in b) count[v.toInt() and 0xFF]++
        var bits = 0.0
        for (n in count) if (n != 0) {
            val p = n.toDouble() / b.size
            bits -= p * (Math.log(p) / Math.log(2.0))
        }
        return bits > 7.2
    }

    /** Whether [what] stands in the [bytes] bytes of [f] from [at]. */
    private fun holds(f: RandomAccessFile, at: Long, bytes: Long, what: ByteArray): Boolean {
        val b = ByteArray(1 shl 18)
        f.seek(at)
        var left = bytes
        var have = 0
        while (left > 0) {
            val n = f.read(b, have, minOf(left, (b.size - have).toLong()).toInt())
            if (n <= 0) return false
            left -= n
            have += n
            for (i in 0..have - what.size) {
                if (b[i + 1] == what[1] && b[i + 2] == what[2] && what.indices.all { b[i + it] == what[it] }) return true
            }
            val keep = minOf(have, what.size - 1)  // a name cut by the end of this piece
            System.arraycopy(b, have - keep, b, 0, keep)
            have = keep
        }
        return false
    }

    private fun be32(b: ByteArray, o: Int): Int =
        ((b[o].toInt() and 0xFF) shl 24) or ((b[o + 1].toInt() and 0xFF) shl 16) or
            ((b[o + 2].toInt() and 0xFF) shl 8) or (b[o + 3].toInt() and 0xFF)
}

/** One game found on disk. Paths are absolute; [problem] says why the bundle cannot be used, when it cannot. */
class MacBundle(
    val appDir: File,
    /** CFBundleIdentifier; for a bundle without one, "noid." + the .app's name (so it still has a stable key). */
    val bundleId: String,
    /**
     * CFBundleDisplayName; else CFBundleName unless it only repeats the executable's name (Stray: both are
     * "Stray-Mac-Shipping", a build target, not a title); else the .app's name without the extension.
     */
    val name: String,
    val version: String,
    val executable: File?,
    val arch: MachO.Info,
    val iconFile: File?,
    val engine: String,
    val store: String,
    /** Where the game looks for its files: the folder that holds the .app (Cyberpunk keeps archive/ there). */
    val dataRoot: File,
    val problem: String?,
    /** Set when the files show a Windows game in a wrapper ([WrapperCheck]); [problem] then says so, unless it may run. */
    val wrapper: WrapperCheck.Found? = null,
    /** The bundle's launch script as read ([LaunchScript]) when the game is started through one; null otherwise. */
    val launch: LaunchScript.Parsed? = null,
    /** [problem] in Russian, for the launcher's Russian interface; null where only the English text exists. */
    val problemRu: String? = null,
    /** [problem] in Ukrainian, the same way. */
    val problemUk: String? = null,
)

object MacBundles {
    const val MAX_DEPTH = 4

    /**
     * Every *.app with Contents/Info.plist under [root], at most [maxDepth] levels below it ([root] itself may be the
     * .app). A bundle's own contents are not searched (a game's files are never listed), hidden folders and Android's
     * own folders are skipped. [cancelled] is polled between folders.
     */
    fun scan(root: File, maxDepth: Int = MAX_DEPTH, cancelled: () -> Boolean = { false }): List<MacBundle> {
        val out = ArrayList<MacBundle>()
        fun walk(dir: File, depth: Int) {
            if (cancelled()) return
            if (isAppDir(dir)) {
                inspect(dir)?.let { out += it }
                return
            }
            if (depth >= maxDepth) return
            val children = dir.listFiles() ?: return
            for (c in children.sortedBy { it.name.lowercase() }) {
                if (!c.isDirectory || c.name.startsWith(".")) continue
                if (depth == 0 && c.name.equals("Android", ignoreCase = true)) continue
                walk(c, depth + 1)
            }
        }
        walk(root, 0)
        return out
    }

    fun isAppDir(dir: File): Boolean =
        dir.isDirectory && dir.name.endsWith(".app", ignoreCase = true) && infoPlist(dir) != null

    private fun infoPlist(app: File): File? = child(child(app, "Contents"), "Info.plist")?.takeIf { it.isFile }

    /**
     * A file or folder of [dir] by name, the exact spelling first and then any case: the game was made for a
     * case-insensitive file system, and part of the phones' storage is case-sensitive.
     */
    fun child(dir: File?, name: String): File? {
        if (dir == null) return null
        val exact = File(dir, name)
        if (exact.exists()) return exact
        return dir.listFiles()?.firstOrNull { it.name.equals(name, ignoreCase = true) }
    }

    /**
     * Something of a bundle that can be started: [main] is the one Info.plist names; [helper] marks what looks like a
     * tool of the game rather than the game (a crash reporter, an updater), by its name. [app]: the .app it belongs to when
     * that is another one, beside the game's ([GameLibrary.programsBeside]).
     */
    class LaunchTarget(val file: File, val name: String, val main: Boolean, val helper: Boolean, val app: String = "")

    private val HELPER_WORDS = listOf("crash", "report", "updat", "helper", "uninstall", "install", "setup", "diagnos", "bootstrap")

    /**
     * What of [app] can be started here: the arm64 executables in Contents/MacOS, and the executables of bundles
     * nested in it (Contents/MacOS, Helpers, Resources, Frameworks, SharedSupport). The one Info.plist names comes
     * first, tools last. One entry (or none) means there is nothing to choose.
     */
    fun launchTargets(app: File, knownMain: File? = null): List<LaunchTarget> {
        val contents = child(app, "Contents") ?: return emptyList()
        // [knownMain]: the bundle's main executable when the caller already has it (the library's entry). Without it
        // the bundle is inspected again, which for an Unreal game reads the whole executable for its engine version
        // (about a second for 200 MiB): the game's page did that on the UI thread each time it opened, up to 0.3.49.
        val mainExe = (knownMain?.takeIf { it.isFile } ?: inspect(app)?.executable)?.absoluteFile
        // A launcher that only starts the game's executable (exec) is not offered: the executable is, directly.
        val guideLauncher = (gameGuideLauncher(app) ?: stubLauncher(app))?.absoluteFile
        // A game NxNative made: its program and the engine beside it are one thing to start.
        if (mainExe?.name == "nxnative-game") return listOf(LaunchTarget(mainExe, mainExe.name, main = true, helper = false))
        val out = LinkedHashMap<String, LaunchTarget>()
        fun add(f: File, name: String) {
            if (!f.isFile || out.containsKey(f.absolutePath) || f.absoluteFile == guideLauncher) return
            // Programs only: Contents/MacOS also holds libraries (Civilization VI: libtbb.dylib, GameCore_XP2.dll).
            if (f.absoluteFile == mainExe) {
                if (runCatching { MachO.probe(f).runs }.getOrNull() == null) return
            } else if (runCatching { MachO.fileType(f) }.getOrNull() != MachO.MH_EXECUTE) return
            val lower = name.lowercase()
            out[f.absolutePath] = LaunchTarget(f.absoluteFile, name, f.absoluteFile == mainExe, HELPER_WORDS.any { lower.contains(it) })
        }
        // The game's executable may lie in a folder the search below does not know (Valheim: Contents/Game/valheim.app).
        mainExe?.let { add(it, it.name) }
        child(contents, "MacOS")?.listFiles()?.sortedBy { it.name.lowercase() }?.forEach { if (it.isFile && !it.name.startsWith(".")) add(it, it.name) }
        for (dirName in listOf("MacOS", "Helpers", "Resources", "Frameworks", "SharedSupport")) {
            child(contents, dirName)?.listFiles()?.sortedBy { it.name.lowercase() }?.forEach { nested ->
                if (isAppDir(nested)) inspect(nested)?.let { b -> b.executable?.let { add(it, b.name) } }
            }
        }
        return out.values.sortedWith(compareBy({ !it.main }, { it.helper }, { it.name.lowercase() }))
    }

    /**
     * Aspyr's "Game Guide" launcher (Civilization VI 1.4.6, 2026-12-10): CFBundleExecutable (Civ6_Exe) is a launcher
     * window from a nib; its Play button (-[AppDelegate finishLaunch]) execv()s the executable Info.plist names under
     * GameGuide - SteamDefaultPlayExecutable for the Steam build, AppStorePlayExecutable otherwise - with the launcher's
     * own arguments, argv[0] replaced. Machlator is the launcher here, so that executable is the game's: the bundle-
     * relative path ("/Contents/MacOS/Civ6_Exe_Child"), when it exists and has arm64 code; null for any other bundle.
     */
    private fun gameGuidePlayExecutable(app: File, plist: Map<String, Any?>): File? {
        val guide = plist["GameGuide"] as? Map<*, *> ?: return null
        return listOf("SteamDefaultPlayExecutable", "AppStorePlayExecutable").asSequence()
            .mapNotNull { (guide[it] as? String)?.trim()?.takeIf { s -> s.isNotEmpty() } }
            .mapNotNull { rel ->
                rel.split('/').filter { it.isNotEmpty() && it != "." }
                    .fold(app as File?) { dir, part -> if (part == "..") null else child(dir, part) }
            }
            .firstOrNull { it.isFile && MachO.probe(it).runs != null }
    }

    /** The executable Info.plist names (CFBundleExecutable) when [app] has a Game Guide launcher that is not the game. */
    fun gameGuideLauncher(app: File): File? {
        val plist = infoPlist(app)?.let { runCatching { Plist.parseDict(it.readBytes()) }.getOrNull() } ?: return null
        if (gameGuidePlayExecutable(app, plist) == null) return null
        val name = (plist["CFBundleExecutable"] as? String)?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        return child(child(child(app, "Contents"), "MacOS"), name)?.takeIf { it.isFile }
    }

    /** A program that does nothing but start another one is small (Valheim's: 81 KiB); a game's executable is not read. */
    private const val STUB_MAX_BYTES = 1L shl 20

    /** An import that starts a program, as the symbol table spells it. */
    private val STARTS_PROGRAM = Regex("\u0000_(?:execl|execle|execlp|execv|execve|execvp|posix_spawn|posix_spawnp)\u0000")

    /** "<...>X.app/Contents/MacOS/<name>" at the end of a C string; the name may be a format ("%s"). */
    private val APP_PROGRAM = Regex("([^/\u0000]+\\.app)/Contents/MacOS/([^/\u0000]+)\u0000", RegexOption.IGNORE_CASE)

    /**
     * A launcher in front of the game (Valheim on Steam, log 2026-12-10): CFBundleExecutable (Contents/MacOS/load, 81 KiB)
     * only clears the quarantine flags of Contents/Game and execl()s Contents/Game/valheim.app/Contents/MacOS/Valheim.
     * Returns that program: [launcher] is small, imports a call that starts programs and holds the path of one that
     * exists in a bundle nested in [app]; null for anything else. Tools (a crash reporter) do not count. A launcher
     * this does not see through still works: the runtime carries the exec out (game_runner.cpp).
     */
    private fun startedProgram(app: File, launcher: File): File? {
        if (launcher.length() !in 1L..STUB_MAX_BYTES || MachO.fileType(launcher) != MachO.MH_EXECUTE) return null
        val text = runCatching { String(launcher.readBytes(), Charsets.ISO_8859_1) }.getOrNull() ?: return null
        if (!STARTS_PROGRAM.containsMatchIn(text)) return null
        val named = APP_PROGRAM.findAll(text).map { it.groupValues[1] to it.groupValues[2] }.distinct().toList()
        if (named.isEmpty()) return null
        val nested = nestedApps(app)
        for ((appName, exeName) in named) {
            val inner = nested.firstOrNull { appName.equals(it.name, ignoreCase = true) } ?: continue
            val exe = if ('%' in exeName) inspect(inner)?.executable
                else child(child(child(inner, "Contents"), "MacOS"), exeName)?.takeIf { it.isFile }
            if (exe != null && HELPER_WORDS.none { exe.name.lowercase().contains(it) }) return exe
        }
        return null
    }

    /** SwiftUI.App.main(), as a program whose main() is SwiftUI's imports it. */
    private const val SWIFTUI_MAIN = "\$s7SwiftUI3AppPAAE4main"

    /**
     * A Mac program with a SwiftUI window instead of a game (Jacob Mod Manager, issue 158): its main() is a call into
     * SwiftUI, which only Apple has, so it ended with a crash a moment after the start. Not said of an app with another
     * program to start (a game packed by nxnative: its shell is SwiftUI, the game's program stands beside it).
     */
    private fun isSwiftUiProgram(app: File, exe: File): Boolean =
        MachO.imports(exe, "/SwiftUI.framework/", SWIFTUI_MAIN) && launchTargets(app, exe).none { !it.main }

    /** The bundles inside [app], one or two folders below Contents (Contents/Game/valheim.app); their own are not searched. */
    private fun nestedApps(app: File): List<File> {
        val out = ArrayList<File>()
        fun walk(dir: File, depth: Int) {
            for (c in dir.listFiles()?.sortedBy { it.name.lowercase() } ?: return) {
                if (!c.isDirectory || c.name.startsWith(".")) continue
                if (isAppDir(c)) out += c else if (depth < 2) walk(c, depth + 1)
            }
        }
        child(app, "Contents")?.let { walk(it, 0) }
        return out
    }

    /** The executable Info.plist names when it only starts the game, a program of a bundle nested in [app]. */
    private fun stubLauncher(app: File): File? {
        val plist = infoPlist(app)?.let { runCatching { Plist.parseDict(it.readBytes()) }.getOrNull() } ?: return null
        val name = (plist["CFBundleExecutable"] as? String)?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        val launcher = child(child(child(app, "Contents"), "MacOS"), name)?.takeIf { it.isFile } ?: return null
        return launcher.takeIf { startedProgram(app, it) != null }
    }

    /** Reads one bundle. Null only when [app] has no readable Info.plist dictionary at all. */
    fun inspect(app: File): MacBundle? {
        val plistFile = infoPlist(app) ?: return null
        val plist = try {
            Plist.parseDict(plistFile.readBytes())
        } catch (_: Exception) {
            return null
        }
        fun str(key: String): String? = (plist[key] as? String)?.trim()?.takeIf { it.isNotEmpty() }

        val appName = app.name.let { if (it.length > 4) it.dropLast(4) else it }
        val contents = child(app, "Contents")
        val exeName = str("CFBundleExecutable")
        val named = exeName?.let { child(child(contents, "MacOS"), it) }?.takeIf { it.isFile }
        // A launch script (CFBundleExecutable = Launch.sh, or a launcher.sh where Info.plist names no executable that
        // exists): read as data (LaunchScript), its start line names the real executable.
        val script = when {
            named != null && LaunchScript.isScript(named) -> named
            named == null -> sequenceOf(child(contents, "MacOS"), contents, app).filterNotNull()
                .flatMap { d -> LaunchScript.NAMES.asSequence().mapNotNull { child(d, it)?.takeIf { f -> f.isFile } } }.firstOrNull()
            else -> null
        }
        val launch = script?.let { runCatching { LaunchScript.parse(it) }.getOrNull() }
        val scriptExe = launch?.executable?.let { File(it) }?.let { e -> e.takeIf { it.isFile } ?: e.parentFile?.let { p -> child(p, e.name) }?.takeIf { it.isFile } }
        val guidePlay = if (script == null) gameGuidePlayExecutable(app, plist) else null
        val started = if (script == null && guidePlay == null && named != null) startedProgram(app, named) else null
        val exe = if (script != null) scriptExe else guidePlay ?: started ?: named
        // The bundle that holds the game: the engine and the store show in its files, not in the launcher's around it.
        val gameApp = started?.parentFile?.parentFile?.parentFile
        val gameContents = if (gameApp != null) child(gameApp, "Contents") else contents
        val gameInfo = if (gameApp == null) str("CFBundleGetInfoString") else infoPlist(gameApp)
            ?.let { runCatching { Plist.parseDict(it.readBytes()) }.getOrNull() }?.get("CFBundleGetInfoString") as? String
        val arch = exe?.let { MachO.probe(it) } ?: MachO.Info(emptyList(), false)
        val resources = child(contents, "Resources")
        // The icon Info.plist names; else the .icns of the game's folder that is called like the game, or the largest.
        val icon = str("CFBundleIconFile")?.let { n ->
            child(resources, n)?.takeIf { it.isFile } ?: child(resources, "$n.icns")?.takeIf { it.isFile }
        } ?: run {
            val all = listOfNotNull(resources, child(gameContents, "Resources")).distinct()
                .flatMap { it.listFiles()?.toList().orEmpty() }
                .filter { it.isFile && !it.name.startsWith(".") && it.name.endsWith(".icns", ignoreCase = true) }
            all.firstOrNull { it.name.dropLast(5).equals(appName, ignoreCase = true) } ?: all.maxByOrNull { it.length() }
        }
        val dataRoot = app.absoluteFile.parentFile ?: app
        // The second check beside the executable's: an arm64 executable may be a wrapper running Windows code.
        val wrapper = runCatching { WrapperCheck.checkOnDisk(app, dataRoot) }.getOrNull()
        val shownExe = exe?.name ?: exeName
        // English (the log, the tests) and Russian (the launcher's other language) side by side: this file knows no
        // interface language, the screen picks one. The wrapper's Russian text is the library entry's (shownProblem).
        val (problem, problemRu, problemUk) = when {
            script != null && launch == null -> Triple("the launch script ${script.name} could not be read",
                "скрипт запуска ${script.name} не удалось прочитать",
                "скрипт запуску ${script.name} не вдалося прочитати")
            script != null && launch?.executable == null -> Triple("the launch script ${script.name} starts no executable that could be found",
                "скрипт запуска ${script.name} не запускает ни одного исполняемого файла, который удалось найти",
                "скрипт запуску ${script.name} не запускає жодного виконуваного файлу, який вдалося знайти")
            script != null && exe == null -> Triple("the launch script ${script.name} starts ${launch?.executable?.substringAfterLast('/')}, which is missing",
                "скрипт запуска ${script.name} запускает ${launch?.executable?.substringAfterLast('/')}, но этого файла нет",
                "скрипт запуску ${script.name} запускає ${launch?.executable?.substringAfterLast('/')}, але цього файлу немає")
            exeName == null && script == null -> Triple("Info.plist names no executable (CFBundleExecutable)",
                "в Info.plist не указан исполняемый файл (CFBundleExecutable)",
                "в Info.plist не вказано виконуваний файл (CFBundleExecutable)")
            exe == null -> Triple("the executable Contents/MacOS/$exeName is missing",
                "нет исполняемого файла Contents/MacOS/$exeName",
                "немає виконуваного файлу Contents/MacOS/$exeName")
            !arch.isMachO -> Triple("$shownExe is not a Mach-O executable", "$shownExe — не исполняемый файл Mach-O",
                "$shownExe — не виконуваний файл Mach-O")
            arch.runs == null -> Triple("the executable${if (script != null) " $shownExe (started by ${script.name})" else ""} is ${arch.describe()} only: an Apple Silicon (arm64) build is needed",
                "исполняемый файл${if (script != null) " $shownExe (его запускает ${script.name})" else ""} собран только под ${arch.describe()}: нужна сборка для Apple Silicon (arm64)",
                "виконуваний файл${if (script != null) " $shownExe (його запускає ${script.name})" else ""} зібрано лише під ${arch.describe()}: потрібна збірка для Apple Silicon (arm64)")
            wrapper != null && !wrapper.translatesForArm -> Triple(WrapperCheck.problemText(wrapper), null, null)
            MachO.isEncrypted(exe) -> Triple("$shownExe is encrypted: this game's copy protection keeps its code closed, so it cannot be started here",
                "код программы $shownExe зашифрован: так устроена защита этой игры от копирования, поэтому запустить её здесь нельзя",
                "код програми $shownExe зашифровано: так влаштований захист цієї гри від копіювання, тому запустити її тут не можна")
            isSwiftUiProgram(app, exe) -> Triple("this is a Mac program with a window made by SwiftUI, not a game: SwiftUI is a part of macOS that Machlator does not have, so there is nothing to show. If it starts or installs a game, add that game's own .app",
                "это программа для Mac с окном на SwiftUI, а не игра: SwiftUI — часть macOS, которой в Machlator нет, поэтому показать её окно нельзя. Если она запускает или устанавливает игру, добавьте .app самой игры",
                "це програма для Mac з вікном на SwiftUI, а не гра: SwiftUI — частина macOS, якої в Machlator немає, тому показати її вікно неможливо. Якщо вона запускає або встановлює гру, додайте .app самої гри")
            else -> Triple(null, null, null)
        }
        return MacBundle(
            appDir = app.absoluteFile,
            bundleId = str("CFBundleIdentifier") ?: "noid.$appName",
            name = str("CFBundleDisplayName") ?: str("CFBundleName")?.takeIf { it != exeName } ?: appName,
            version = str("CFBundleShortVersionString") ?: str("CFBundleVersion") ?: "",
            executable = exe,
            arch = arch,
            iconFile = icon,
            engine = detectEngine(app, gameContents, dataRoot, exe, gameInfo),
            store = detectStore(contents, dataRoot, str("CFBundleIdentifier") ?: "").ifEmpty {
                if (gameApp != null) detectStore(gameContents, dataRoot, "") else ""
            },
            dataRoot = dataRoot,
            problem = problem,
            wrapper = wrapper,
            launch = launch?.takeIf { exe != null },
            problemRu = problemRu,
            problemUk = problemUk,
        )
    }

    /**
     * UE4: Contents/UE4/ (Lies of P, Stray); the version from the branch name in the executable. REDengine: archive/,
     * engine/ and r6/ next to the .app (Cyberpunk 2077). Unity: Contents/Frameworks/UnityPlayer.dylib or
     * Contents/Resources/Data/globalgamemanagers (Disco Elysium); see [unityEngine]. "" when none is recognised.
     */
    private fun detectEngine(app: File, contents: File?, dataRoot: File, exe: File?, infoString: String?): String {
        if (child(contents, "UE4")?.isDirectory == true) {
            val v = exe?.let { ueVersion(it) }
            return if (v != null) "UE $v" else "UE4"
        }
        if (child(contents, "UE")?.isDirectory == true) return "UE5"
        if (listOf("archive", "engine", "r6").all { child(dataRoot, it)?.isDirectory == true }) return "REDengine 4"
        unityEngine(contents, infoString)?.let { return it }
        return ""
    }

    /**
     * "Unity 2020.3.12f1 (IL2CPP)" for a Unity player bundle, null for anything else. The version comes from
     * CFBundleGetInfoString ("Unity Player version 2020.3.12f1 (b3b2c6512326). ..."), which Unity writes into every Mac
     * player's Info.plist. The scripting backend: IL2CPP when Contents/Frameworks/GameAssembly.dylib is there (the C#
     * code is compiled ahead of time), Mono when Contents/Resources/Data/Managed is (C# compiled at run time).
     */
    fun unityEngine(contents: File?, infoString: String?): String? {
        val frameworks = child(contents, "Frameworks")
        val data = child(child(contents, "Resources"), "Data")
        val player = child(frameworks, "UnityPlayer.dylib")?.isFile == true
        val ggm = child(data, "globalgamemanagers")?.isFile == true
        if (!player && !ggm) return null
        val version = infoString?.let { Regex("Unity Player version (\\d+\\.\\d+\\.\\d+[a-z]\\d+)").find(it) }
            ?.groupValues?.get(1)
        val backend = when {
            child(frameworks, "GameAssembly.dylib")?.isFile == true -> "IL2CPP"
            child(data, "Managed")?.isDirectory == true -> "Mono"
            else -> null
        }
        return buildString {
            append("Unity")
            if (version != null) append(' ').append(version)
            if (backend != null) append(" (").append(backend).append(')')
        }
    }

    /**
     * The engine version of an Unreal game from its executable: the branch name "UE4+Release-4.27" (Stray: UTF-16) or
     * the build path ".../UE4/Release-4.27/Engine/Source/..." (Lies of P: ASCII). The file is read once in 1 MiB
     * blocks (a 200 MiB executable takes about a second on a phone); null when no such string is found.
     */
    fun ueVersion(exe: File): String? = try {
        RandomAccessFile(exe, "r").use { ueVersionIn(it) }
    } catch (_: Exception) {
        null
    }

    private fun ueVersionIn(f: RandomAccessFile): String? {
        val block = ByteArray(1 shl 20)
        val keep = 64  // bytes carried over to the next block: a string across the border is still found whole
        val needle = "Release-".toByteArray(Charsets.US_ASCII)
        val version = Regex("^(\\d\\.\\d{1,2})")
        var carry = 0
        while (true) {
            val n = f.read(block, carry, block.size - carry)
            if (n <= 0) return null
            val len = carry + n
            for (wide in intArrayOf(1, 2)) {
                var i = indexOf(block, len, needle, wide, 0)
                while (i >= 0) {
                    val before = readChars(block, len, i - 4 * wide, 4, wide)
                    val after = readChars(block, len, i + needle.size * wide, 6, wide)
                    val m = version.find(after)
                    if (m != null && before in UE_PREFIXES) return m.groupValues[1]
                    i = indexOf(block, len, needle, wide, i + wide)
                }
            }
            if (len <= keep) return null
            System.arraycopy(block, len - keep, block, 0, keep)
            carry = keep
        }
    }

    private val UE_PREFIXES = setOf("UE4+", "UE4/", "UE5+", "UE5/")

    /** [needle] in [hay] as ASCII ([wide] 1) or UTF-16LE ([wide] 2), from [from]; -1 when absent. */
    private fun indexOf(hay: ByteArray, len: Int, needle: ByteArray, wide: Int, from: Int): Int {
        val last = len - needle.size * wide
        var i = from
        outer@ while (i <= last) {
            for (k in needle.indices) {
                if (hay[i + k * wide] != needle[k] || (wide == 2 && hay[i + k * 2 + 1] != 0.toByte())) {
                    i++
                    continue@outer
                }
            }
            return i
        }
        return -1
    }

    /** [count] characters at [at], ASCII or UTF-16LE; '?' for anything that is not printable ASCII or lies outside. */
    private fun readChars(hay: ByteArray, len: Int, at: Int, count: Int, wide: Int): String {
        val sb = StringBuilder()
        for (k in 0 until count) {
            val o = at + k * wide
            if (o < 0 || o + wide > len) {
                sb.append('?')
                continue
            }
            val c = hay[o].toInt() and 0xFF
            sb.append(if ((wide == 2 && hay[o + 1] != 0.toByte()) || c < 0x20 || c > 0x7E) '?' else c.toChar())
        }
        return sb.toString()
    }

    /**
     * GOG: goggame-*.info next to the .app or GOG Galaxy's library among the bundle's frameworks (Cyberpunk 2077:
     * libGalaxy.dylib), or a bundle id ending in ".gog". Steam: steam_appid.txt or the Steam API library (Lies of P:
     * libsteam_api.dylib). App Store: Contents/_MASReceipt. "" when none of them is there (Stray).
     */
    private fun detectStore(contents: File?, dataRoot: File, bundleId: String): String {
        val frameworks = (child(contents, "Frameworks")?.listFiles()?.map { it.name.lowercase() }.orEmpty()) +
            (child(contents, "MacOS")?.listFiles()?.map { it.name.lowercase() }.orEmpty())
        val beside = dataRoot.listFiles()?.map { it.name.lowercase() }.orEmpty()
        return when {
            child(contents, "_MASReceipt") != null -> "App Store"
            beside.any { it.startsWith("goggame-") && it.endsWith(".info") } ||
                frameworks.any { it.startsWith("libgalaxy") } || bundleId.endsWith(".gog") -> "GOG"
            beside.contains("steam_appid.txt") || frameworks.any { it.startsWith("libsteam_api") } -> "Steam"
            else -> ""
        }
    }
}
