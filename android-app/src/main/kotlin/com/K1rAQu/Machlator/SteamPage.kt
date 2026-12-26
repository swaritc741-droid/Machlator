package com.K1rAQu.Machlator

import android.app.Activity
import android.os.Handler
import android.os.Looper
import android.view.View
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast

/**
 * Settings, Steam: Steam for games (Valve's client for Android and the host signed in with it), the online status, where
 * Steam's files come from, and which games the stores' lists hold. Up to 0.5.54 a window of the Store tab.
 */
class SteamPage(private val activity: Activity, private val ui: UiKit, /** Opens the window the account is signed in to. */ private val signIn: () -> Unit) {
    fun summary(): String = when {
        !SteamHost.signedIn(activity) -> str(R.string.signed_out)
        SteamRuntime.newer(activity) != null -> str(R.string.update_available)
        SteamHost.alive(activity) -> SteamHost.describe(activity)
        else -> SteamHost.persona(activity).label
    }

    fun fill(col: LinearLayout) {
        col.addView(ui.section(str(R.string.steam_for_games), first = true))
        val steam = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        col.addView(steam, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        follow(steam)

        // One switch for both ways and every game (owner, 2026-12-25; two debug switches of each game before).
        col.addView(ui.section(str(R.string.saves)))
        col.addView(ui.rows(ui.toggle(str(R.string.steam_cloud_sync), str(R.string.steam_cloud_sync_note), SteamStore.syncsSaves(activity)) {
            SteamStore.setSyncsSaves(activity, it)
        }.first), ui.panelLp())

        col.addView(ui.section(str(R.string.account_and_downloads)))
        // What friends see while Steam for games (the host) is signed in; a change applies at once when it is.
        val personas = SteamHost.PERSONAS
        val status = ui.choice(str(R.string.online_status), str(R.string.friends_see_it_while_steam_for), personas.map { it.label },
            personas.indexOfFirst { it.state == SteamHost.personaState(activity) }.coerceAtLeast(0), usual = 0) { i ->
            SteamHost.setPersonaState(activity, personas[i].state)
        }.first
        col.addView(ui.rows(status, region()), ui.panelLp())

        col.addView(ui.section(str(R.string.game_updates)))
        val updates = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        col.addView(updates, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        updatesBox = updates
        updatesShown = ""
        fillUpdates()

        col.addView(ui.section(str(R.string.store_2)))
        // The same choice as the line under the stores' lists (user, 2026-12-15).
        col.addView(ui.rows(ui.toggle(str(R.string.all_games_for_mac), str(R.string.with_all_games_shown_those_that), SteamStore.showAll(activity)) {
            SteamStore.setShowAll(activity, it)
        }.first), ui.panelLp())
    }

    /**
     * The download region: the cell id asked for with the list of content servers. The regions and their names are Steam's
     * own list (the one its desktop client offers, read from app 7's description: [SteamRegions]); until it was read once,
     * the regions Steam's server lists named so far are shown by number.
     */
    private fun region(): View {
        val logon = SteamStore.logonRegion(activity)
        val named = SteamRegions.sortedIn(SteamStore.namedRegions(activity), L10n.language)
        val nameOf = named.associate { it.cell to it.nameIn(L10n.language) }
        fun label(cell: Int) = nameOf[cell] ?: str(R.string.region, cell)
        val chosen = SteamStore.region(activity)
        val cells = arrayListOf(0) + if (named.isNotEmpty()) named.map { it.cell } else SteamStore.regions(activity).map { it.cell }
        // A region chosen earlier keeps showing as chosen, also when Steam's list no longer has it.
        val all = if (chosen != 0 && chosen !in cells) cells + chosen else cells
        val options = all.map { c ->
            if (c == 0) str(R.string.automatic) + if (logon != 0) " (${label(logon)})" else ""
            else label(c) + if (c == logon) str(R.string.steam_s_choice) else ""
        }
        return ui.choice(str(R.string.download_region), str(R.string.steam_serves_files_from_servers_in), options, all.indexOf(chosen).coerceAtLeast(0), usual = 0) { i ->
            SteamStore.setRegion(activity, all[i])
        }.first
    }

    private var updatesBox: LinearLayout? = null
    private var updatesShown = ""

    /** Whether a game is looked at before it starts, and what is known of all of them now. */
    private fun fillUpdates() {
        val box = updatesBox ?: return
        val value = SteamUpdates.state(activity)
        if (value == updatesShown && box.childCount > 0) return
        updatesShown = value
        box.removeAllViews()
        box.addView(ui.rows(
            ui.toggle(str(R.string.look_before_a_game_starts), str(R.string.look_before_a_game_starts_note), SteamUpdates.asksBeforeStart(activity)) { SteamUpdates.setAsksBeforeStart(activity, it) }.first,
            ui.action(str(R.string.check_the_games_now), value, onClick = if (!SteamHost.signedIn(activity) || SteamUpdates.checking) null else ({ SteamUpdates.check(activity); fillUpdates() })),
        ), ui.panelLp())
    }

    private var shown = ""
    private var stage: TextView? = null
    private var bar: WorkBar? = null

    /**
     * The card of Steam for games follows its state (a download, the host signing in) while it is on the screen. The page may be
     * on it already: LauncherSettings.refresh fills it again in place (the player is back from Steam's own app), and a listener
     * added then hears of no attaching. Up to 0.5.86 such a page stood still: the client was downloaded without a sign of it.
     */
    private fun follow(box: LinearLayout) {
        shown = ""
        val hand = Handler(Looper.getMainLooper())
        val tick = object : Runnable { override fun run() { fillSteam(box); fillUpdates(); hand.postDelayed(this, 1000L) } }
        val changed: () -> Unit = { activity.runOnUiThread { if (box.isAttachedToWindow) fillSteam(box) } }
        fun begin() {
            SteamRuntime.onChange = changed
            hand.removeCallbacks(tick)
            hand.post(tick)
        }
        box.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) = begin()
            override fun onViewDetachedFromWindow(v: View) {
                hand.removeCallbacks(tick)
                if (SteamRuntime.onChange === changed) SteamRuntime.onChange = null
            }
        })
        fillSteam(box)
        if (box.isAttachedToWindow) begin()
        if (SteamHost.signedIn(activity) && SteamRuntime.available == null && SteamRuntime.busy == null) SteamRuntime.check(activity)
    }

    private fun fillSteam(box: LinearLayout) {
        val installed = SteamRuntime.installedVersion(activity)
        val newer = SteamRuntime.newer(activity)?.version
        val busy = SteamRuntime.busy
        val signedIn = SteamHost.signedIn(activity)
        val alive = installed != null && SteamHost.alive(activity)
        val share = SteamRuntime.progress
        val downloading = busy != null && SteamRuntime.downloading
        val line = when {
            busy != null -> busy + if (share > 0f && share < 1f) " ${(share * 100).toInt()}%" else ""
            installed != null -> str(R.string.steam_client_installed, installed) + (newer?.let { str(R.string.update_available_2, it) } ?: "")
            else -> str(R.string.steam_client_not_downloaded)
        }
        val error = SteamRuntime.lastError
        val host = if (installed != null) str(R.string.steam_host) + SteamHost.describe(activity) else ""
        // While it downloads the card stays as it is and only the numbers in it move.
        val now = listOf(if (downloading) "download ${share > 0f}" else line, host, "$error", "$signedIn$alive${busy != null}").joinToString("\n")
        if (now == shown) {
            stage?.text = line
            bar?.share = share
            return
        }
        shown = now
        stage = null
        bar = null
        box.removeAllViews()
        val rows = ArrayList<View>()
        rows += if (downloading) download(line, share)
            else ui.action(str(R.string.valve_client), listOf(line, host).filter { it.isNotEmpty() }.joinToString("\n"), onClick = null)
        if (busy == null && !signedIn) rows += ui.action(str(R.string.sign_in_to_steam), "", color = Ui.ACCENT) { signIn() }
        if (busy == null && signedIn) {
            if (installed == null) rows += ui.action(str(R.string.download_the_steam_client_from_valve), "", color = Ui.ACCENT) { SteamRuntime.download(activity) }
            else if (newer != null) rows += ui.action(str(R.string.update_the_steam_client), "", color = Ui.ACCENT) { SteamRuntime.download(activity) }
            else rows += ui.action(str(R.string.check_for_an_update), "") { SteamRuntime.check(activity) }
            if (installed != null) {
                rows += if (alive) ui.action(str(R.string.stop_the_steam_host), "") { SteamHost.stop(activity) }
                    else ui.action(str(R.string.start_the_steam_host_sign_in), "") {
                        SteamHost.start(activity, 0, null)?.let { Toast.makeText(activity, it, Toast.LENGTH_LONG).show() }
                    }
                rows += ui.action(str(R.string.remove_the_steam_client), "", color = Ui.DANGER) { SteamRuntime.remove(activity) }
            }
        }
        // The host signs in when the app starts (SteamHost.startWithApp), unless switched off here (user, 2026-12-10).
        rows += ui.toggle(str(R.string.sign_in_to_steam_when_the), str(R.string.with_the_steam_client_downloaded_a), SteamHost.autoSignIn(activity)) { on ->
            SteamHost.setAutoSignIn(activity, on)
            if (on) SteamHost.startWithApp(activity)
        }.first
        if (error != null) box.addView(ui.body(str(R.string.error) + error, Ui.DANGER, 13f).apply { setPadding(ui.px(4), 0, ui.px(4), ui.px(8)) })
        box.addView(ui.rows(*rows.toTypedArray()), ui.panelLp())
        box.addView(ui.note(str(R.string.games_that_use_steamworks_achievements_friends)))
    }

    /** The row of the client while it downloads: what is being done and how far it is (a sliding block before the first number). */
    private fun download(line: String, share: Float): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(0, ui.px(12), 0, ui.px(16))
        addView(TextView(activity).apply {
            text = str(R.string.valve_client)
            setTextColor(Ui.TEXT)
            textSize = 15.5f
            typeface = Ui.MEDIUM
        })
        stage = ui.body(line, Ui.MUTED, 13f).apply { setPadding(0, ui.px(2), 0, 0) }
        addView(stage)
        val moving = if (share > 0f) WorkBar(activity, Ui.ACCENT).also { it.share = share; bar = it } else BusyBar(activity)
        addView(moving, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, ui.px(8)).apply { topMargin = ui.px(12) })
    }
}
