package com.K1rAQu.Machlator

import java.io.File

/**
 * What a Vulkan driver package has left in the games' shader caches (user, 2026-12-22: it goes when the driver is removed).
 * The caches of the other drivers and of the phone's own stay, and so does pso_library: that is the record of what a game
 * draws, which every driver builds its pipelines from. No Android here (tests/test_library/run_launcher_logic_test.py).
 *
 * In a game's shader_cache:
 *  - driver_cache@<package>, zink_cache@<package> (a tag may follow after another '@'): what the driver itself keeps;
 *  - v<N>/vk_pipeline_cache*.<driver's id><variant>.*: the pipelines made with it and the lists of them. The id is known
 *    from the run (the runtime notes it in the package's folder, [IDS_FILE]);
 *  - v<N>/<stage>_<key><variant>.spv, functions.*<variant>.k*.idx: translated shaders. One variant serves every driver with the same
 *    abilities, so they go only when no pipelines of another driver name that variant.
 */
object DriverCaches {
    const val IDS_FILE = "mlr_cache_ids.txt"

    class Owner(val id: String, val library: String, val mesa: Boolean, /** pipelineCacheUUIDs it has run with. */ val ids: Set<String>)

    private val ID = Regex("[0-9a-f]{32}")
    private const val VARIANT = "((?:_[a-z]\\d+)*)"
    private val PIPELINES = Regex("vk_pipeline_cache[^.]*\\.([0-9a-f]{32})$VARIANT\\..+")
    private val SHADER = Regex("[a-z]+_[0-9a-f]{16}$VARIANT\\.spv")
    private val INDEX = Regex("functions\\.[0-9a-f]{32}$VARIANT\\.k\\d+\\.idx")
    private val VERSION = Regex("v\\d+")
    private const val FAULTS = "gpu_faults.txt"

    fun idsIn(driverDir: File): Set<String> =
        runCatching { File(driverDir, IDS_FILE).readLines() }.getOrDefault(emptyList()).map { it.trim() }.filter { ID.matches(it) }.toSet()

    /** Files and folders to remove, and the lists of blamed shaders to take [library]'s lines out of. */
    class Found(val files: List<File>, private val faults: List<File>, private val library: String) {
        val bytes: Long by lazy { files.sumOf { f -> f.walkTopDown().filter { it.isFile }.sumOf { it.length() } } }
        val nothing: Boolean get() = files.isEmpty() && faults.isEmpty()

        fun remove(): Boolean {
            for (f in faults) runCatching {
                val left = f.readLines().filterNot { blames(it, library) }
                if (left.isEmpty()) f.delete() else f.writeText(left.joinToString("\n", postfix = "\n"))
            }
            // Every one is tried, also after one that could not be removed.
            return files.map { it.deleteRecursively() }.all { it }
        }
    }

    private fun blames(line: String, library: String) = line.trim().split(' ').any { it == "d=$library" }

    /** What [gone] has left in [cache], a game's shader_cache; [others]: the packages that stay. */
    fun find(cache: File, gone: Owner, others: List<Owner>): Found {
        val out = ArrayList<File>()
        val faults = ArrayList<File>()
        val lastMesa = gone.mesa && others.none { it.mesa }
        for (f in cache.listFiles().orEmpty()) {
            val name = f.name
            val own = listOf("driver_cache@", "zink_cache@").any { p -> name.startsWith(p) && name.removePrefix(p).substringBefore('@') == gone.id }
            // Up to 0.5.58 one folder for every Mesa driver: theirs together, so it goes with the last of them.
            if (own || (lastMesa && (name == "driver_cache" || name.startsWith("driver_cache_ir3-")))) out += f
        }
        // The same package installed twice has the same id.
        val mine = gone.ids - others.flatMap { it.ids }.toSet()
        val libraryStays = others.any { it.library == gone.library }
        for (dir in cache.listFiles { f -> f.isDirectory && VERSION.matches(f.name) }.orEmpty()) {
            val files = dir.listFiles().orEmpty()
            val myVariants = HashSet<String>()
            val otherVariants = HashSet<String>()
            for (f in files) {
                val m = PIPELINES.matchEntire(f.name) ?: continue
                if (m.groupValues[1] in mine) { out += f; myVariants += m.groupValues[2] } else otherVariants += m.groupValues[2]
            }
            val free = myVariants - otherVariants
            if (free.isNotEmpty()) for (f in files) {
                val variant = (SHADER.matchEntire(f.name) ?: INDEX.matchEntire(f.name))?.groupValues?.get(1) ?: continue
                if (variant in free) out += f
            }
            if (!libraryStays && gone.library.isNotEmpty()) File(dir, FAULTS).takeIf { l -> l.isFile && runCatching { l.readLines() }.getOrDefault(emptyList()).any { blames(it, gone.library) } }
                ?.let { faults += it }
        }
        return Found(out, faults, gone.library)
    }
}
