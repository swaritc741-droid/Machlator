package com.K1rAQu.Machlator

/**
 * When the Steam host ends by itself (SteamHostService). Valve's client stays signed in between two games, so that the second
 * does not wait for it; without an end it would go on for ever, with its notification and its connection to Steam, long after
 * the player went on to something else.
 *
 * It ends [afterMs] after the last game and the last look at the launcher; at once when the app was swiped away. A game that is
 * still closing then is waited for: its saves go to Steam Cloud through this host.
 */
class SteamHostIdle(private val afterMs: Long) {
    private var since = -1L

    /** The app was swiped away and has not been opened since. */
    var leaving = false; private set

    fun swipedAway() { leaving = true }

    /** True: nothing needs the host any more. Asked again and again; [now] in milliseconds. */
    fun over(now: Long, gameRuns: Boolean, launcherOnScreen: Boolean): Boolean {
        if (launcherOnScreen) leaving = false
        if (gameRuns || launcherOnScreen) { since = -1L; return false }
        if (since < 0) since = now
        return leaving || now - since >= afterMs
    }
}
