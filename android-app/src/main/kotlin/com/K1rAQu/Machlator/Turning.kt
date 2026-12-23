package com.K1rAQu.Machlator

import android.app.Activity
import android.app.Dialog
import android.content.res.Configuration
import android.view.ViewGroup
import java.lang.ref.WeakReference

/**
 * A launcher screen stays the same screen when the phone is turned: only the pages under its windows are laid out anew, so
 * whatever is open over them (a question, a list, a sign-in, an installation being prepared) stays open with what was typed
 * and ticked in it. Up to 0.5.67 Android made the whole screen again and every window on it was gone.
 */
data class WindowShape(val orientation: Int, val width: Int, val height: Int, val smallest: Int) {
    companion object {
        fun of(c: Configuration) = WindowShape(c.orientation, c.screenWidthDp, c.screenHeightDp, c.smallestScreenWidthDp)
    }
}

/** A launcher screen whose pages may have been made anew under a list that is still open ([DropDown]). */
interface TurnedScreen {
    /** Something was chosen in a window opened from a page that is gone: the page there is now shows it. */
    fun chosenAfterTurn()
}

/** The launcher's own windows with a width of their own: as wide as the screen allows, also after a turn. */
object WindowWidths {
    private class Entry(val activity: WeakReference<Activity>, val dialog: WeakReference<Dialog>, val maxDp: Int)
    private val entries = ArrayList<Entry>()

    /** [dialog] is at most [maxDp] wide and never wider than the screen. */
    fun fit(activity: Activity, dialog: Dialog, maxDp: Int) {
        entries.removeAll { it.dialog.get() == null || it.activity.get() == null }
        entries += Entry(WeakReference(activity), WeakReference(dialog), maxDp)
        size(activity, dialog, maxDp)
    }

    fun turned(activity: Activity) {
        for (e in entries) {
            val d = e.dialog.get() ?: continue
            if (e.activity.get() === activity && d.isShowing) size(activity, d, e.maxDp)
        }
    }

    private fun size(activity: Activity, dialog: Dialog, maxDp: Int) {
        val m = activity.resources.displayMetrics
        dialog.window?.setLayout(minOf(m.widthPixels, (maxDp * m.density).toInt()), ViewGroup.LayoutParams.WRAP_CONTENT)
    }
}
