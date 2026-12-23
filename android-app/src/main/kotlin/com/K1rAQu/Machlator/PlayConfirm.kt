package com.K1rAQu.Machlator

import android.app.Activity
import android.app.Dialog
import android.content.Intent
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import java.io.File
import java.util.Properties

/**
 * The "Play" button on a library card (0.1.58): a press there is easy to make by accident, so it asks first, showing the
 * game and how it will start (driver, MetalFX upscaler, engine). "Play" opens the game's page with
 * [MainActivity.EXTRA_AUTOSTART]: the start goes through the page's own checks, exactly as its own button does, and
 * the page itself stays out of sight unless the start stops on it (user, 2026-12-10).
 * The page's own "Start" button does not ask.
 */
class PlayConfirm(
    private val activity: Activity,
    private val ui: UiKit,
    /**
     * Called when "Play" is pressed, with the start itself: the screen shows the start's picture first and then runs
     * it (the game's page is built on the UI thread and would otherwise freeze this screen as it is for a second).
     */
    private val beforeStart: ((GameEntry, start: () -> Unit) -> Unit)? = null,
) {
    private companion object {
        /**
         * The window that is open (the launcher's UI thread only): a card's button makes a new PlayConfirm per press.
         * Weak, and compared with its screen: a window lost with its screen (a rotation) must not block the next one.
         */
        var open: java.lang.ref.WeakReference<Dialog>? = null
    }

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    fun show(e: GameEntry) {
        // One game at a time: with a game's process alive there is nothing to ask about. One that is still closing is
        // waited for (GameClosing), and the question comes when it is gone.
        if (GameClosing.holdsUp(activity, ui) { if (!activity.isFinishing && !activity.isDestroyed) show(e) }) return
        // The window is on screen once however often the round button was pressed.
        open?.get()?.let { d -> if (d.ownerActivity === activity && d.isShowing) return }
        SteamUpdates.lookAt(activity, e)  // the answer is there by the time "Play" is pressed (MainActivity.steamAnswered)
        var started = false
        val body = ui.panel()
        val dialog = Dialog(activity)
        dialog.setOwnerActivity(activity)
        open = java.lang.ref.WeakReference(dialog)
        dialog.setOnDismissListener { open = null }
        body.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(icon(e), LinearLayout.LayoutParams(dp(64), dp(64)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), 0, 0, 0)
                addView(TextView(activity).apply {
                    text = e.name
                    setTextColor(Ui.TEXT)
                    textSize = 18f
                    typeface = Ui.MEDIUM
                    maxLines = 2
                    ellipsize = android.text.TextUtils.TruncateAt.END
                })
                addView(TextView(activity).apply {
                    text = str(R.string.start_the_game)
                    setTextColor(Ui.MUTED)
                    textSize = 13f
                    setPadding(0, dp(2), 0, 0)
                })
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        })
        body.addView(ui.body(howItStarts(e), Ui.MUTED, 13f).apply { setPadding(0, dp(14), 0, 0) })
        if (e.problem.isNotEmpty()) {
            body.addView(ui.body(e.shownProblem(), Ui.WARN, 13f).apply { setPadding(0, dp(8), 0, 0) })
        }
        if (StoreJob.active != null) {
            body.addView(ui.body(str(R.string.downloads_pause_while_the_game_runs), Ui.DIM, 12.5f)
                .apply { setPadding(0, dp(8), 0, 0) })
        }
        body.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(ui.ghost(str(R.string.cancel), Ui.MUTED) { dialog.dismiss() },
                LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            addView(ui.primary(str(R.string.play)) {
                // Once: the window takes a moment to go, and a second press in that moment started the game again.
                if (started) return@primary
                started = true
                dialog.dismiss()
                val start = {
                    activity.startActivity(Intent(activity, MainActivity::class.java)
                        .putExtra(MainActivity.EXTRA_GAME_ID, e.id)
                        .putExtra(MainActivity.EXTRA_AUTOSTART, true))
                    // The game's page is not shown on the way (it starts the game unseen): no slide in of an empty screen.
                    // The call that Android 14 deprecated is the one that acts on a start made just now, on every version.
                    @Suppress("DEPRECATION")
                    activity.overridePendingTransition(0, 0)
                }
                if (beforeStart != null) beforeStart.invoke(e, start) else start()
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { leftMargin = dp(10) })
        }, ui.full(View(activity), 18))
        dialog.apply {
            requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
            setContentView(FrameLayout(activity).apply {
                setPadding(dp(16), dp(16), dp(16), dp(16))
                addView(body, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            })
            window?.apply {
                setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
                setGravity(Gravity.CENTER)
                PadNav.watch(this, activity)
            }
            WindowWidths.fit(activity, this, 460)
            setCanceledOnTouchOutside(true)  // outside and Back = Cancel
            show()
        }
    }

    /** "Driver: System · Upscaler: FSR 3.1 · Unreal Engine 4.27", read from the game's own settings without selecting it. */
    private fun howItStarts(e: GameEntry): String {
        val prefs = activity.getSharedPreferences(GameLibrary.prefsName(e.id), android.content.Context.MODE_PRIVATE)
        val driverId = prefs.getString(LogStorage.KEY_VK_DRIVER, DriverStore.SYSTEM_ID) ?: DriverStore.SYSTEM_ID
        val driver = if (driverId == DriverStore.SYSTEM_ID) str(R.string.system_2)
                     else DriverStore.find(activity, driverId)?.name ?: str(R.string.system_2)
        val upscaler = runCatching {
            val p = Properties()
            val f = File(GameLibrary.gameDir(activity, e.id), "live_settings.properties")
            if (f.isFile) f.inputStream().use { p.load(it) }
            p.getProperty("mtlfx_upscaler")?.trim()?.toIntOrNull()
        }.getOrNull()
        val upLabel = MtlfxUpscaler.label(MtlfxUpscaler.inUse(MtlfxUpscaler.stored(upscaler)))
        // Only for a game that has run its MetalFX upscaler (MetalFxProbe): for any other game the choice does nothing,
        // and its page hides it too.
        val hasUpscaler = MetalFxProbe.hasRun(GameLibrary.dataDir(activity, e.id))
        return listOf(
            str(R.string.driver_2) + driver,
            if (hasUpscaler) str(R.string.metalfx_upscaler) + upLabel else "",
            e.engine,
        ).filter { it.isNotEmpty() }.joinToString(" · ")
    }

    private fun icon(e: GameEntry): View {
        val bmp = GameIcons.get(activity, e.id)
        return FrameLayout(activity).apply {
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(14).toFloat())
            if (bmp != null) addView(ImageView(activity).apply {
                setImageBitmap(bmp)
                scaleType = ImageView.ScaleType.FIT_CENTER
                setPadding(dp(6), dp(6), dp(6), dp(6))
            }) else addView(TextView(activity).apply {
                text = e.name.trim().take(1).uppercase()
                setTextColor(Ui.ACCENT)
                textSize = 26f
                typeface = Ui.BOLD
                gravity = Gravity.CENTER
            }, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        }
    }
}
