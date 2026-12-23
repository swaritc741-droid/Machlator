package com.K1rAQu.Machlator

import kotlin.math.abs

/** Where the ring of the launcher goes when the player pushes a direction on a gamepad ([PadNav]). Android-free: tested. */
object PadGeometry {
    /** A thing that can be pressed. [group]: the scrolling page, the list at the side... it stands in. */
    class Box(val left: Int, val top: Int, val right: Int, val bottom: Int, val group: Int = 0) {
        val midX: Float get() = (left + right) / 2f
        val midY: Float get() = (top + bottom) / 2f
        fun holds(b: Box): Boolean = b !== this && b.left >= left && b.right <= right && b.top >= top && b.bottom <= bottom
    }

    /** What lies less than this further along counts as beside, not beyond. */
    private const val LEAST = 6f

    /**
     * Index in [all] of the box to go to from box [at] towards ([dx], [dy]), one of which is 0; -1 = nothing lies there.
     * Its own group comes first: a page is walked to its end before the ring leaves it, up and down only to something
     * that lies straight above or below.
     */
    fun next(at: Int, all: List<Box>, dx: Int, dy: Int): Int {
        val from = all.getOrNull(at) ?: return -1
        var best = -1
        var bestScore = Float.MAX_VALUE
        for (own in listOf(true, false)) {
            for ((i, b) in all.withIndex()) {
                if (i == at || (b.group == from.group) != own) continue
                // A button inside a row is reached sideways; up and down go from row to row.
                if (dy != 0 && from.holds(b)) continue
                val along = if (dx != 0) (b.midX - from.midX) * dx else (b.midY - from.midY) * dy
                if (along < LEAST) continue
                val gap = if (dx != 0) gap(from.top, from.bottom, b.top, b.bottom) else gap(from.left, from.right, b.left, b.right)
                if (!own && dy != 0 && gap > 0) continue
                val beside = if (dx != 0) abs(b.midY - from.midY) else abs(b.midX - from.midX)
                // Sideways the row one is in, not the nearest thing of another row.
                if (own && dx != 0 && gap > 0) continue
                val score = along + gap * 2.2f + beside * 0.25f
                if (score < bestScore) { bestScore = score; best = i }
            }
            if (best >= 0) return best
        }
        return -1
    }

    private fun gap(a0: Int, a1: Int, b0: Int, b1: Int): Int = maxOf(0, b0 - a1, a0 - b1)

    /** Index of the box nearest to where one stood, -1 = there is none. */
    fun nearest(was: Box, all: List<Box>): Int {
        var best = -1
        var bestScore = Float.MAX_VALUE
        for ((i, b) in all.withIndex()) {
            val score = abs(b.midX - was.midX) + abs(b.midY - was.midY) * 1.5f + abs(b.left - was.left) * 0.5f
            if (score < bestScore) { bestScore = score; best = i }
        }
        return best
    }

    /**
     * How far a page scrolls to have a box in sight: [top]..[bottom] in the page's own measure, [seen] of it on screen
     * from [at] on, at most [most]. [margin]: the room to keep around it. The start of the page comes with its first things.
     */
    fun scrollTo(top: Int, bottom: Int, at: Int, seen: Int, most: Int, margin: Int, start: Int): Int {
        val to = when {
            top < start -> 0
            top - margin < at || bottom - top + 2 * margin > seen -> top - margin
            bottom + margin > at + seen -> bottom + margin - seen
            else -> at
        }
        return to.coerceIn(0, maxOf(0, most))
    }
}
