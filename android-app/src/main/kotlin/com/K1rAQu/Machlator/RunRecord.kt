package com.K1rAQu.Machlator

/** What is kept of a game's start: the phone's start number and the time. Without Android classes (tests/test_library). */
object RunRecord {
    fun text(boot: Int, at: Long): String = "$boot $at"

    /**
     * When the game of the record [text] started, if the phone restarted while it ran; else null. [boot]: the phone's start
     * number now. A game that ended by itself, was closed or killed left the time of that: [endedAt], 0 for none.
     */
    fun cutByRestart(text: String?, boot: Int, endedAt: Long): Long? {
        val parts = text.orEmpty().trim().split(' ')
        val then = parts.getOrNull(0)?.toIntOrNull() ?: return null
        val at = parts.getOrNull(1)?.toLongOrNull() ?: return null
        return at.takeIf { then > 0 && boot > then && endedAt < at }
    }
}
