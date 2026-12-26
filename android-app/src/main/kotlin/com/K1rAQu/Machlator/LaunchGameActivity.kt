package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Intent
import android.os.Bundle

/**
 * The way in for other apps (Beacon and other frontends): starts the game of the library named by [EXTRA_GAME_ID].
 *
 *   am start -n com.K1rAQu.Machlator/com.K1rAQu.Machlator.LaunchGameActivity -e game_id <GameEntry.id>
 *
 * It shows nothing itself. The start goes through [MainActivity] with EXTRA_AUTOSTART, as the library's "Play" does, with
 * all of that page's checks. Only the id is passed on: MainActivity stays closed to other apps, because it also takes
 * the arguments and folders of [Relaunch]. Without an id, or with one that is not in the library, the library opens.
 */
class LaunchGameActivity : Activity() {
    companion object {
        const val EXTRA_GAME_ID = "game_id"
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // Frontends read the id from a text file: a line break at its end is not part of it.
        val id = intent.getStringExtra(EXTRA_GAME_ID)?.trim().orEmpty()
        startActivity(
            if (id.isEmpty()) Intent(this, LibraryActivity::class.java)
            else Intent(this, MainActivity::class.java)
                .putExtra(MainActivity.EXTRA_GAME_ID, id)
                .putExtra(MainActivity.EXTRA_AUTOSTART, true))
        finish()
    }
}
