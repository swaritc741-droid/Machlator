package com.K1rAQu.Machlator

import java.io.File

/**
 * Whether the phone's processor knows the commands that the runtime and every Mac game for Apple Silicon are made of. The
 * games are built for the M1 and use ARMv8.1's atomic commands (LSE) throughout, and so is libmachlator.so: on an ARMv8.0
 * processor (Cortex-A53 / A73: Snapdragon 680 and 685) the launcher itself closed with SIGILL as soon as it had a game to show
 * (issues 146, 162 and 242). [LibraryActivity] and [MainActivity] ask here before anything loads the library.
 */
object CpuFeatures {
    /** The kernel's word for LSE in the "Features" lines of /proc/cpuinfo. */
    private const val ATOMICS = "atomics"

    /** True only when [cpuinfo] lists features and the atomic commands are not among them: no list is no answer. */
    fun tooOld(cpuinfo: String): Boolean {
        val lists = cpuinfo.lineSequence().filter { it.startsWith("Features") && ':' in it }
            .map { it.substringAfter(':').trim().split(' ', '\t') }.filter { it.first().isNotEmpty() }.toList()
        return lists.isNotEmpty() && lists.any { ATOMICS !in it }
    }

    val tooOld: Boolean by lazy { runCatching { tooOld(File("/proc/cpuinfo").readText()) }.getOrDefault(false) }
}
