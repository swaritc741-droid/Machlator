package com.K1rAQu.Machlator

import java.io.File

/**
 * The clock of the graphics chip for the HUD, from the kernel's files. Many phones let no app read them (13 of 76 players'
 * logs had a clock, 2026-12-27); on an Adreno 8xx the game's runtime then measures it by itself, on the others the HUD does
 * not offer it ([offered]). No Android here (tests/test_overlay).
 */
class GpuClock(private val root: File = File("/")) {
    private val kgsl = File(root, "sys/class/kgsl/kgsl-3d0")

    /** Files with the clock of this moment, in Hz, kHz or MHz: Adreno's, Samsung's, and the common ones by the chip's name. */
    private val now: List<File> by lazy {
        val common = File(root, "sys/class/devfreq").listFiles().orEmpty()
            .filter { d -> listOf("kgsl", "mali", "gpu").any { it in d.name.lowercase() } }.sortedBy { it.name }.map { File(it, "cur_freq") }
        (listOf(File(kgsl, "clock_mhz"), File(kgsl, "gpuclk"), File(kgsl, "devfreq/cur_freq"), File(root, "sys/kernel/gpu/gpu_clock")) + common)
            .filter { numbers(it).size == 1 }
    }

    /** The clocks of the chip's levels, MHz; how long it worked at each is in gpu_clock_stats. */
    private val levels: List<Long> by lazy { numbers(File(kgsl, "freq_table_mhz")) }
    private var worked = emptyList<Long>()

    val readable: Boolean by lazy { now.isNotEmpty() }

    /** Whether the HUD can have it: read here, or measured by the runtime (metal_runtime_gpu_clock.inl). */
    val offered: Boolean by lazy {
        readable || File(root, "dev/kgsl-3d0").exists() &&
            runCatching { File(kgsl, "gpu_model").readText() }.getOrDefault("").let { it.isBlank() || ADRENO_8XX.containsMatchIn(it) }
    }

    /**
     * MHz, null when it is not known: the mean while the chip worked since the look before. A phone without those books
     * gives the clock of this moment, which between two frames may be the lowest one.
     */
    fun look(): Int? {
        if (levels.isNotEmpty()) {
            val before = worked
            worked = numbers(File(kgsl, "gpu_clock_stats"))
            mean(before, worked, levels)?.let { return it }
        }
        return now.firstNotNullOfOrNull { f -> numbers(f).singleOrNull()?.let { mhz(it) } }
    }

    companion object {
        /** This phone's. */
        val phone by lazy { GpuClock() }

        private fun numbers(f: File): List<Long> =
            runCatching { NUMBER.findAll(f.readText()).mapNotNull { it.value.toLongOrNull() }.toList() }.getOrDefault(emptyList())

        private val NUMBER = Regex("[0-9]+")
        private val ADRENO_8XX = Regex("Adreno *8[0-9]{2}")

        /** Null for what no graphics chip runs at (0: it sleeps). */
        fun mhz(v: Long): Int? = when {
            v >= 10_000_000L -> v / 1_000_000L
            v >= 10_000L -> v / 1_000L
            else -> v
        }.takeIf { it in 20L..5_000L }?.toInt()

        /** From the times at each level before and now; null when it did not work, or the kernel began to count anew. */
        fun mean(before: List<Long>, now: List<Long>, levels: List<Long>): Int? {
            if (now.size != levels.size || before.size != now.size) return null
            var time = 0.0
            var cycles = 0.0
            for (i in now.indices) {
                val t = (now[i] - before[i]).toDouble()
                if (t < 0) return null
                time += t
                cycles += t * levels[i]
            }
            return if (time > 0) (cycles / time + 0.5).toInt() else null
        }
    }
}
