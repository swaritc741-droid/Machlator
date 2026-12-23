package com.K1rAQu.Machlator

import kotlin.math.abs

/** How the HUD looks and where it stands ([HudPlace]); opacity and size in percent. */
data class HudLook(
    val on: Boolean = true,
    val items: Set<HudItem> = HudItem.USUAL,
    /** Everything in one line, instead of a row for each subject. */
    val line: Boolean = true,
    val x: Int = 0,
    val y: Int = 0,
    val opacity: Int = 100,
    val scale: Int = 100,
    /** The dark card behind the figures; without it they have an outline. */
    val background: Boolean = true,
    /** A finger does not move it: touches go through to the game. */
    val locked: Boolean = true,
    val pipelines: Boolean = false,
    /** The shader warm-up run, which has no picture to cover: everything there is, and the last lines of the log. */
    val log: Boolean = false,
)

/**
 * The HUD's place: a share (0..[FULL]) of the room the screen has left beside the card, across and down. So the whole card
 * is on the screen whatever its size, its text and the shape of the screen. No Android here (tests/test_overlay).
 */
object HudPlace {
    const val FULL = 1000
    const val SCALE_MIN = 60
    const val SCALE_MAX = 200

    /** A card let go this close to an edge, or to the middle, goes there. */
    private const val SNAP = 35

    /** The six places of builds up to 0.5.55 (stored as 0..5: left, centre, right along the top, then along the bottom). */
    fun ofCorner(pos: Int): Pair<Int, Int> = (pos.coerceIn(0, 5) % 3) * (FULL / 2) to (if (pos >= 3) FULL else 0)

    private fun room(size: Int, card: Int, margin: Int): Int = (size - card - 2 * margin).coerceAtLeast(0)

    /** Where a [card] of that length starts on a screen [size] long. */
    fun at(share: Int, size: Int, card: Int, margin: Int): Int = margin + (room(size, card, margin) * share.coerceIn(0, FULL) + FULL / 2) / FULL

    /** The share of a card that starts at [at]. */
    fun share(at: Int, size: Int, card: Int, margin: Int): Int {
        val room = room(size, card, margin)
        return if (room == 0) 0 else (((at - margin).toLong() * FULL + room / 2) / room).toInt().coerceIn(0, FULL)
    }

    /** The share a card let go at [share] takes. [middle]: the middle draws it too. */
    fun settle(share: Int, middle: Boolean): Int = when {
        share <= SNAP -> 0
        share >= FULL - SNAP -> FULL
        middle && abs(share - FULL / 2) <= SNAP -> FULL / 2
        else -> share
    }

    /** [at], or the nearest place beside the panel that covers the screen between [from] and [to], one of them its edge. */
    fun clear(at: Int, size: Int, card: Int, margin: Int, from: Int, to: Int): Int {
        if (to <= from || at + card + margin <= from || at - margin >= to) return at
        return (if (from <= 0) to + margin else from - margin - card).coerceIn(0, (size - card).coerceAtLeast(0))
    }

    /**
     * The upper left corner of a window [w] x [h] that belongs to the card at ([left], [top], [right], [bottom]): under it,
     * else over it, else beside it; inside the screen in any case.
     */
    fun beside(left: Int, top: Int, right: Int, bottom: Int, w: Int, h: Int, screenW: Int, screenH: Int, margin: Int, gap: Int): Pair<Int, Int> {
        fun inside(v: Int, long: Int, size: Int) = v.coerceIn(margin, (size - margin - long).coerceAtLeast(margin))
        val x = inside((left + right - w) / 2, w, screenW)
        if (bottom + gap + h <= screenH - margin) return x to bottom + gap
        if (top - gap - h >= margin) return x to top - gap - h
        val y = inside((top + bottom - h) / 2, h, screenH)
        return inside(if (right + gap + w <= screenW - margin) right + gap else left - gap - w, w, screenW) to y
    }

    /** Where the window goes, and where the card goes for as long as it is open. */
    class Apart(val x: Int, val y: Int, val cardX: Int, val cardY: Int)

    /**
     * [beside] for a card [cw] x [ch] at ([left], [top]). Where the window would lie on the card, the card moves out from
     * under it: across when both fit side by side, else up or down.
     */
    fun apart(left: Int, top: Int, cw: Int, ch: Int, w: Int, h: Int, screenW: Int, screenH: Int, margin: Int, gap: Int): Apart {
        val (x, y) = beside(left, top, left + cw, top + ch, w, h, screenW, screenH, margin, gap)
        if (x >= left + cw || x + w <= left || y >= top + ch || y + h <= top) return Apart(x, y, left, top)
        if (cw + gap + w + 2 * margin <= screenW) {
            val right = left + cw / 2 >= screenW / 2
            val at = if (right) margin else screenW - margin - w
            return Apart(at, y, if (right) maxOf(left, at + w + gap) else minOf(left, at - gap - cw), top)
        }
        if (ch + gap + h + 2 * margin <= screenH) {
            val low = top + ch / 2 >= screenH / 2
            val at = if (low) margin else screenH - margin - h
            return Apart(x, at, left, if (low) maxOf(top, at + h + gap) else minOf(top, at - gap - ch))
        }
        return Apart(x, y, left, top)
    }
}
