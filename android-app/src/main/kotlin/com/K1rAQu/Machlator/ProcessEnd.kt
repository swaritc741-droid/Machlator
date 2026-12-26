package com.K1rAQu.Machlator

/** What /proc says of a process on its way out, without Android classes so that a PC test can run it. */
object ProcessEnd {
    private const val PF_EXITING = 0x4L
    private const val SIGKILL_BIT = 1L shl 8

    /**
     * [stat] and [status] of /proc/<pid>: a zombie or dead, its first thread already leaving (PF_EXITING), or SIGKILL
     * waiting for it. The name in stat stands in brackets and may hold spaces and brackets of its own.
     */
    fun leaving(stat: String, status: String): Boolean {
        val rest = stat.substringAfterLast(')', "").trim().split(' ')
        if (rest.firstOrNull() in setOf("Z", "X", "x")) return true
        val flags = rest.getOrNull(6)?.toLongOrNull() ?: 0L
        if (flags and PF_EXITING != 0L) return true
        return status.lineSequence().filter { it.startsWith("SigPnd:") || it.startsWith("ShdPnd:") }
            .any { (it.substringAfter(':').trim().toULongOrNull(16)?.toLong() ?: 0L) and SIGKILL_BIT != 0L }
    }
}
