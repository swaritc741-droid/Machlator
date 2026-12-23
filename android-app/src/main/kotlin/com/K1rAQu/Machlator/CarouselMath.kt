package com.K1rAQu.Machlator

import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * Where the cards of [StoreCarousel] lie. Android-free: the PC test (tests/test_library/run_launcher_logic_test.py) checks
 * it. The cards stand in a ring; "place" is the one in the centre as a number that runs on (3.0 is the first of three
 * again), and moves in fractions while the ring turns.
 */
object CarouselMath {
    /** How far card [i] of [n] is from the centre: 0 in it, 1 to the right, -1 to the left, never more than half the ring. */
    fun offset(i: Int, place: Float, n: Int): Float {
        var d = (i - place) % n
        if (d > n / 2f) d -= n
        if (d <= -n / 2f) d += n
        return d
    }

    /** The card in the centre at [place]. */
    fun centre(place: Float, n: Int): Int = Math.floorMod(place.roundToInt(), n)

    /** The place nearest to [place] at which card [i] stands in the centre: the shorter way round. */
    fun nearest(i: Int, place: Float, n: Int): Float = place + offset(i, place, n)

    /**
     * Horizontal distance of a card's centre from the middle, in units of the distance of the card beside it. A card past
     * its side place goes on behind the centre, so the one that leaves at the left comes up at the right without a jump.
     */
    fun x(offset: Float): Float {
        val a = abs(offset)
        val v = if (a <= 1f) a else (1f - (a - 1f) * 2f).coerceAtLeast(0f)
        return if (offset < 0) -v else v
    }

    fun scale(offset: Float): Float = 1f - 0.16f * abs(offset).coerceAtMost(1f) - 0.14f * (abs(offset) - 1f).coerceIn(0f, 0.5f)

    /** How dark a card is, 0..1. */
    fun shade(offset: Float): Float = 0.34f * abs(offset).coerceAtMost(1f)

    /** How much of the full face (name, account, button) shows; the short name takes its place at the sides. */
    fun full(offset: Float): Float = (1f - abs(offset) * 1.9f).coerceIn(0f, 1f)
    fun short(offset: Float): Float = ((abs(offset) - 0.5f) * 2f).coerceIn(0f, 1f)

    /**
     * Where a drag of [cards] cards' widths (positive = to the right, the card at the left comes in) let go at [speed]
     * (cards a second) ends: one card further at most, from [from].
     */
    fun settle(from: Float, cards: Float, speed: Float): Float = when {
        cards > 0.18f || (cards > 0.03f && speed > 1.2f) -> from - 1f
        cards < -0.18f || (cards < -0.03f && speed < -1.2f) -> from + 1f
        else -> from
    }
}
