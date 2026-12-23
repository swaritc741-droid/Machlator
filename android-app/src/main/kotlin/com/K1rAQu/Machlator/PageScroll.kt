package com.K1rAQu.Machlator

import android.content.Context
import android.widget.ScrollView

/**
 * A page of the launcher: it scrolls, and keeps room at its end ([setPadding]) for what lies over the foot of the screen. The
 * system's ScrollView forgets that room when it decides whether a finger that came down on a card may scroll: a page that ends
 * under the bar of destinations, but not below the screen, stood still with its last card half hidden (user, 2026-12-22).
 */
class PageScroll(context: Context) : ScrollView(context) {
    init {
        isFillViewport = true
        isVerticalScrollBarEnabled = false
        clipToPadding = false
    }

    /** What of the page is in sight: without the room at its end. */
    override fun computeVerticalScrollExtent(): Int = height - paddingBottom
}
