package com.K1rAQu.Machlator

/**
 * Unpacks bzip2 streams: the chunks of a disk image made with hdiutil's format UDBZ (issue 168). Written from the published
 * description of the format: blocks of up to 900 000 bytes, each a Burrows-Wheeler transform, moved to front, its zeros
 * counted, in Huffman codes of up to six tables; a CRC for each block and one over them. No code of bzip2 is used. No
 * Android classes here (tests/test_dmg). One object unpacks one stream at a time and keeps its arrays for the next.
 */
class Bzip2 {
    class FormatException(message: String) : Exception(message)

    private var src = ByteArray(0)
    private var pos = 0
    private var end = 0
    private var buffer = 0L
    private var held = 0      // bits in the buffer
    private var padding = 0   // of these, bits behind the end of the data

    private var text = IntArray(0)  // a block: its bytes, then for each the place of the next one above them
    private val fast = Array(6) { IntArray(1 shl FAST) }  // the next FAST bits -> symbol * 32 + length; 0 = a longer code
    private val firstCode = Array(6) { IntArray(MAX_CODE + 1) }
    private val codesOf = Array(6) { IntArray(MAX_CODE + 1) }
    private val firstSymbol = Array(6) { IntArray(MAX_CODE + 1) }
    private val symbols = Array(6) { IntArray(MAX_SYMBOLS) }
    private val selectors = ByteArray(1 shl 15)

    private fun fill(n: Int) {
        while (held < n) {
            if (pos < end) buffer = (buffer shl 8) or (src[pos++].toLong() and 0xFF)
            else {
                buffer = buffer shl 8
                padding += 8
            }
            held += 8
        }
    }

    private fun drop(n: Int) {
        held -= n
        if (held < padding) throw FormatException("the data ends in the middle of a stream")
    }

    private fun bits(n: Int): Int {
        fill(n)
        val v = ((buffer ushr (held - n)) and ((1L shl n) - 1)).toInt()
        drop(n)
        return v
    }

    /** Unpacks the streams in [length] bytes of [data] from [from] into [out]; returns how many bytes they gave. */
    fun decode(data: ByteArray, from: Int, length: Int, out: ByteArray): Int {
        src = data
        pos = from
        end = from + length
        buffer = 0
        held = 0
        padding = 0
        try {
            var n = 0
            do n = stream(out, n) while (n < out.size && pos < end)
            return n
        } finally {
            src = ByteArray(0)
        }
    }

    private fun stream(out: ByteArray, at: Int): Int {
        if (bits(24) != 0x425A68) throw FormatException("not a bzip2 stream")  // "BZh"
        val level = bits(8) - '0'.code
        if (level !in 1..9) throw FormatException("a block size of $level")
        val largest = level * 100_000
        if (text.size < largest) text = IntArray(largest)
        var n = at
        var combined = 0
        while (true) {
            val magic = (bits(24).toLong() shl 24) or bits(24).toLong()
            if (magic == 0x177245385090L) break
            if (magic != 0x314159265359L) throw FormatException("neither a block nor the end of the stream")
            val want = bits(32)
            val before = n
            n = block(largest, out, n)
            if (crc(out, before, n) != want) throw FormatException("a block's checksum does not match")
            combined = combined.rotateLeft(1) xor want
        }
        if (bits(32) != combined) throw FormatException("the stream's checksum does not match")
        drop(held % 8)  // the next stream begins at a byte
        // Whole bytes read ahead go back.
        pos -= (held - padding) / 8
        held = 0
        padding = 0
        return n
    }

    private fun makeTable(t: Int, lengths: ByteArray, count: Int) {
        val of = codesOf[t]
        of.fill(0)
        for (i in 0 until count) of[lengths[i].toInt()]++
        val table = fast[t]
        table.fill(0)
        var code = 0
        var at = 0
        for (l in 1..MAX_CODE) {
            firstCode[t][l] = code
            firstSymbol[t][l] = at
            for (i in 0 until count) {
                if (lengths[i].toInt() != l) continue
                symbols[t][at++] = i
                if (l <= FAST) {
                    val low = code shl (FAST - l)
                    // Lengths that are no code (too many short ones) would run past the table.
                    if (low >= table.size) throw FormatException("a Huffman table that is none")
                    table.fill(i * 32 + l, low, low + (1 shl (FAST - l)))
                }
                code++
            }
            code = code shl 1
        }
    }

    private fun symbol(t: Int): Int {
        fill(MAX_CODE)
        val ahead = ((buffer ushr (held - MAX_CODE)) and ((1L shl MAX_CODE) - 1)).toInt()
        val quick = fast[t][ahead ushr (MAX_CODE - FAST)]
        if (quick != 0) {
            drop(quick and 31)
            return quick ushr 5
        }
        for (l in FAST + 1..MAX_CODE) {
            val i = (ahead ushr (MAX_CODE - l)) - firstCode[t][l]
            if (i >= 0 && i < codesOf[t][l]) {
                drop(l)
                return symbols[t][firstSymbol[t][l] + i]
            }
        }
        throw FormatException("a code that is in no table")
    }

    /** One block after its checksum: its bytes go to [out] from [at] on; returns the place behind the last. */
    private fun block(largest: Int, out: ByteArray, at: Int): Int {
        if (bits(1) != 0) throw FormatException("a \"randomised\" block (written only before 1999)")
        val origin = bits(24)
        val front = IntArray(256)
        var used = 0
        val rows = bits(16)
        for (r in 0 until 16) {
            if (rows ushr (15 - r) and 1 == 0) continue
            val row = bits(16)
            for (c in 0 until 16) if (row ushr (15 - c) and 1 != 0) front[used++] = r * 16 + c
        }
        val alphabet = used + 2
        val tables = bits(3)
        val groups = bits(15)
        if (used == 0 || tables !in 2..6 || groups == 0) throw FormatException("a block without bytes or tables")
        val order = IntArray(6) { it }
        for (g in 0 until groups) {
            var j = 0
            while (bits(1) != 0) if (++j >= tables) throw FormatException("a table that is not there")
            val t = order[j]
            for (k in j downTo 1) order[k] = order[k - 1]
            order[0] = t
            selectors[g] = t.toByte()
        }
        val lengths = ByteArray(MAX_SYMBOLS)
        for (t in 0 until tables) {
            var l = bits(5)
            for (i in 0 until alphabet) {
                while (true) {
                    if (l !in 1..MAX_CODE) throw FormatException("a code of $l bits")
                    if (bits(1) == 0) break
                    if (bits(1) == 0) l++ else l--
                }
                lengths[i] = l.toByte()
            }
            makeTable(t, lengths, alphabet)
        }

        val text = text
        val count = IntArray(256)
        var n = 0
        var run = 0
        var unit = 1
        var group = 0
        var left = 0
        var t = 0
        while (true) {
            if (left == 0) {
                if (group >= groups) throw FormatException("more codes than their tables are named for")
                t = selectors[group++].toInt()
                left = 50
            }
            left--
            val s = symbol(t)
            if (s <= 1) {  // the digits of a run's length: base 2 with the digits 1 and 2
                if (unit > 1 shl 21) throw FormatException("a run longer than a block")
                run += unit shl s
                unit = unit shl 1
                continue
            }
            if (run != 0) {
                if (run > largest - n) throw FormatException("a run longer than its block")
                text.fill(front[0], n, n + run)
                count[front[0]] += run
                n += run
                run = 0
            }
            unit = 1
            if (s == alphabet - 1) break
            val b = front[s - 1]
            System.arraycopy(front, 0, front, 1, s - 1)
            front[0] = b
            if (n >= largest) throw FormatException("more bytes than a block has")
            text[n++] = b
            count[b]++
        }
        if (origin >= n) throw FormatException("a block that begins behind its end")

        // The transform undone: each entry gets the place of the byte that follows it.
        var sum = 0
        for (c in 0 until 256) {
            val k = count[c]
            count[c] = sum
            sum += k
        }
        for (i in 0 until n) {
            val p = count[text[i] and 0xFF]++
            text[p] = text[p] or (i shl 8)
        }
        var next = text[origin] ushr 8
        var o = at
        var same = 0
        var last = -1
        for (i in 0 until n) {
            val e = text[next]
            next = e ushr 8
            val b = e and 0xFF
            if (same == 4) {  // behind four equal bytes: how many more there are
                if (b > out.size - o) throw tooLong(out)
                out.fill(last.toByte(), o, o + b)
                o += b
                same = 0
                last = -1
                continue
            }
            same = if (b == last) same + 1 else 1
            last = b
            if (o >= out.size) throw tooLong(out)
            out[o++] = b.toByte()
        }
        return o
    }

    private fun tooLong(out: ByteArray) = FormatException("more than the ${out.size} bytes there should be")

    private companion object {
        const val FAST = 10
        const val MAX_CODE = 20
        const val MAX_SYMBOLS = 258

        /** CRC-32 with the polynomial 0x04C11DB7, the highest bit first (java.util.zip.CRC32 goes the other way). */
        val CRC = IntArray(256) { i ->
            var c = i shl 24
            repeat(8) { c = if (c < 0) (c shl 1) xor 0x04C11DB7 else c shl 1 }
            c
        }

        fun crc(b: ByteArray, from: Int, to: Int): Int {
            var c = -1
            for (i in from until to) c = (c shl 8) xor CRC[(c ushr 24) xor (b[i].toInt() and 0xFF)]
            return c.inv()
        }
    }
}
