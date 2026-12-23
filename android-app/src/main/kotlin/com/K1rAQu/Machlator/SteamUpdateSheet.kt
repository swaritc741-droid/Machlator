package com.K1rAQu.Machlator

import android.app.Activity
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import java.text.DateFormat
import java.util.Date

/** The questions about newer versions from Steam: of a game that is about to start, and of Valve's client for Android. */
class SteamUpdateSheet(private val activity: Activity, private val ui: UiKit) {
    companion object {
        /** "Version of 12 December 2026"; "" when Steam does not say when it came out. */
        fun version(u: SteamUpdates.Update): String =
            if (u.at <= 0) "" else str(R.string.version_of_day, DateFormat.getDateInstance(DateFormat.LONG, java.util.Locale.forLanguageTag(L10n.language)).format(Date(u.at)))
    }

    private fun dp(v: Int) = (v * activity.resources.displayMetrics.density).toInt()

    /** The game was about to start: [play] goes on with that, [update] updates it instead. Closed any other way, it does neither. */
    fun ask(u: SteamUpdates.Update, play: () -> Unit, update: () -> Unit) = Sheet.open(activity) { bottom ->
        gameCard(u, bottom, play = { Sheet.close(); play() }, skip = {
            SteamUpdates.skip(activity, u)
            Sheet.close()
            play()
        }, update = { Sheet.close(); update() })
    }

    /** Valve has a newer client than the one downloaded; asked once ([SteamRuntime.toOffer]). */
    fun askClient(p: SteamRuntimePackage.Package, update: () -> Unit) {
        SteamRuntime.offered = p.version
        Sheet.open(activity) { bottom -> clientCard(p.version, p.size, SteamRuntime.installedVersion(activity) ?: "", bottom, later = {
            SteamRuntime.putOff(activity, p.version)
            Sheet.close()
            Toast.makeText(activity, str(R.string.a_dot_will_remind, str(R.string.settings)), Toast.LENGTH_SHORT).show()
        }, update = { Sheet.close(); update() }) }
    }

    private fun column(title: String) = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(22), dp(22), dp(22), dp(12))
        addView(TextView(activity).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = 21f
            typeface = Ui.BOLD
        })
    }

    private fun quiet(text: String, run: () -> Unit) = ui.ghost(text, Ui.TEXT) { run() }.apply { textSize = 15f; minHeight = dp(54) }

    fun gameCard(u: SteamUpdates.Update, bottom: Int, play: () -> Unit, skip: () -> Unit, update: () -> Unit): View {
        val col = column(str(R.string.update_available))
        col.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(Covers.small(activity, u.name, GameIcons.get(activity, u.gameId), null, dp(56), dp(15).toFloat()), LinearLayout.LayoutParams(dp(56), dp(56)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), 0, 0, 0)
                addView(TextView(activity).apply {
                    text = u.name
                    setTextColor(Ui.TEXT)
                    textSize = 16.5f
                    typeface = Ui.MEDIUM
                    maxLines = 2
                    ellipsize = android.text.TextUtils.TruncateAt.END
                })
                version(u).let { if (it.isNotEmpty()) addView(ui.body(it, Ui.MUTED, 13.5f).apply { setPadding(0, dp(1), 0, 0) }) }
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        }, ui.full(col, 14))
        col.addView(ui.body(str(R.string.only_what_changed_is_downloaded), Ui.MUTED, 14f).apply { setPadding(0, dp(12), 0, 0) })
        col.addView(ui.row(quiet(str(R.string.play), play), ui.primary(str(R.string.update_now)) { update() }), ui.full(col, 16))
        col.addView(TextView(activity).apply {
            text = str(R.string.do_not_offer_this_version)
            setTextColor(Ui.MUTED)
            textSize = 13.5f
            gravity = Gravity.CENTER
            minimumHeight = dp(46)
            ui.tappable(this, 14f)
            ui.once(this) { skip() }
        }, ui.full(col, 4))
        return Sheet.frame(activity, col, bottom)
    }

    fun clientCard(version: String, size: Long, installed: String, bottom: Int, later: () -> Unit, update: () -> Unit): View {
        val col = column(str(R.string.update_the_steam_client)).apply { setPadding(dp(22), dp(22), dp(22), dp(18)) }
        col.addView(ui.body(str(R.string.steam_client_offer, version, sizeText(size), installed), Ui.MUTED, 14f))
        col.addView(ui.row(quiet(str(R.string.not_now), later), ui.primary(str(R.string.update_now)) { update() }), ui.full(col, 16))
        return Sheet.frame(activity, col, bottom)
    }
}
