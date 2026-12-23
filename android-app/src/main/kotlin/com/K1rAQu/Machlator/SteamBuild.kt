package com.K1rAQu.Machlator

import java.io.File

/**
 * What the launcher installed of a Steam game: its depots with the file list (manifest) each was at, and the files. Kept
 * when the installation is done ([SteamUpdates]); the comparison with what Steam has now says whether there is an update.
 * No Android here (tests/test_library/run_store_files_test.py).
 */
class SteamBuild(
    /** The game's folder. */
    val dest: String,
    /** Depot id -> manifest id. */
    val depots: Map<Int, Long>,
    /** Depots Steam gave no key for (parts the account does not own): their changes are no update of this game. */
    val refused: Set<Int> = emptySet(),
    /** Paths inside [dest]; empty when they are not known (a game installed before 0.5.57). */
    val files: List<String> = emptyList(),
) {
    /** One of the depots a download would take now. [own]: the game itself, not an add-on or a language pack. */
    class Now(val id: Int, val manifest: Long, val own: Boolean)

    /** Steam has another version of something that is installed, or a new part of the game itself. */
    fun outdated(now: List<Now>): Boolean = now.any { d ->
        if (d.id in refused) false else depots[d.id].let { if (it == null) d.own else it != d.manifest }
    }

    /**
     * Files of this installation the new one ([now]: its files and the copies made for its links) no longer has. The phone's
     * storage does not tell "Data" from "data", so a file whose name only changed its case is not among them; nor is one in a
     * folder that is a copy now.
     */
    fun gone(now: Collection<String>): List<String> {
        val there = now.mapTo(HashSet()) { it.lowercase() }
        return files.filter { p ->
            var at = p.lowercase()
            while (at.isNotEmpty() && at !in there) at = at.substringBeforeLast('/', "")
            at.isEmpty()
        }
    }

    fun write(f: File) {
        f.parentFile?.mkdirs()
        val tmp = File(f.path + ".tmp")
        tmp.bufferedWriter().use { w ->
            w.write("$MAGIC\n")
            w.write("p\t$dest\n")
            for ((id, m) in depots) w.write("d\t$id\t$m\n")
            for (id in refused) w.write("r\t$id\n")
            for (p in files) if ('\n' !in p) w.write("f\t$p\n")
            w.write("end\n")
        }
        if (!tmp.renameTo(f)) { f.delete(); tmp.renameTo(f) }
    }

    companion object {
        private const val MAGIC = "machlator-steam-build 1"

        /** Null when there is none, or not a whole one. */
        fun read(f: File): SteamBuild? = runCatching {
            if (!f.isFile) return null
            val lines = f.readLines()
            if (lines.firstOrNull() != MAGIC || lines.lastOrNull() != "end") return null
            var dest = ""
            val depots = LinkedHashMap<Int, Long>()
            val refused = LinkedHashSet<Int>()
            val files = ArrayList<String>()
            for (l in lines) when {
                l.startsWith("f\t") -> files += l.substring(2)
                l.startsWith("d\t") -> l.split('\t').let { depots[it[1].toInt()] = it[2].toLong() }
                l.startsWith("r\t") -> refused += l.substring(2).toInt()
                l.startsWith("p\t") -> dest = l.substring(2)
            }
            SteamBuild(dest, depots, refused, files)
        }.getOrNull()

        /** The depots of a download as [StoreDownload.Plan.content] names them: "steam 1332010 1332011:77,1332012:78". */
        fun depotsOf(content: String): Map<Int, Long> = content.substringAfterLast(' ').split(',').mapNotNull { e ->
            val id = e.substringBefore(':').toIntOrNull() ?: return@mapNotNull null
            id to (e.substringAfter(':', "").toLongOrNull() ?: return@mapNotNull null)
        }.toMap()

        /**
         * Whether [dest] holds just these files, told without reading them all: every one is there with its size, and the
         * small ones every version changes (each bundle's Info.plist, its programs) have the right checksum. [sha1]: the
         * checksums are SHA-1, as Steam's are.
         */
        fun holds(dest: File, files: List<StoreDownload.Item>, sha1: (File) -> ByteArray): Boolean {
            for (f in files) if (File(dest, f.path).let { !it.isFile || it.length() != f.size }) return false
            return files.filter { f ->
                f.hash.isNotEmpty() && f.size in 1..CHECKED_MAX && (f.path.endsWith("/Contents/Info.plist") || "/Contents/MacOS/" in f.path)
            }.all { f -> sha1(File(dest, f.path)).contentEquals(f.hash) }
        }

        private const val CHECKED_MAX = 256L shl 20
    }
}
