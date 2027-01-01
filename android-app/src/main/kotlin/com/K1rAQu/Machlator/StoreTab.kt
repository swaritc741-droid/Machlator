package com.K1rAQu.Machlator

import android.animation.ObjectAnimator
import android.animation.ValueAnimator
import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.content.res.ColorStateList
import android.view.Gravity
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.TextView
import java.io.File
import java.util.Locale

/**
 * The launcher's Store tab: the stores as a ring of cards ([StoreCarousel]) with the account on the one in the centre, and
 * under it that account's games that have a Mac build, with a search. Signing in is a window of its own ([SignInUi]). The
 * state itself lives in [SteamStore], [GogStore] and [EpicStore], so the page can be built anew at any moment (a rotation,
 * a return to the launcher) and shows the same thing; what differs between the three is one [Shop] each.
 */
class StoreTab(
    private val activity: Activity,
    private val ui: UiKit,
    private val body: LinearLayout,
    /** Opens the system's folder picker and hands the chosen folder (as a path) to the callback. */
    private val pickFolder: (onPicked: (File) -> Unit) -> Unit,
    /** Shows the Downloads tab. */
    private val openDownloads: () -> Unit,
    /** Shows the settings of the Steam account. */
    private val openSteamSettings: () -> Unit,
) {
    /** A game of an account's list. [state]: null for a game that is not one for the Mac. */
    private class Entry(val id: String, val name: String, val state: StoreListing.State?, val declaredArm: Boolean, val wrapper: () -> String?,
                        val notes: () -> String, val pictures: () -> List<String>, val sub: () -> String,
                        val install: () -> Unit, /** What can be done with the installed game, null = nothing. */ val manage: () -> (() -> Unit)?)

    /** [tag]: how the store is called in the names of its games' folders. */
    private abstract class Shop(val key: String, val name: String, val short: String, val tag: String, val top: Int, val foot: Int,
                                val signInText: Int, val readingText: Int, val manageIcon: Icon, val manageText: Int) {
        abstract val signedIn: Boolean
        abstract val refreshing: Boolean
        abstract val updatedAt: Long
        abstract val account: String?
        abstract val error: String?
        abstract val checking: Boolean
        abstract val checked: Pair<Int, Int>
        abstract fun log(): String
        abstract fun refresh()
        abstract fun signOut()
        abstract fun games(): List<Entry>
    }

    private val steam = object : Shop("steam", "Steam", "Steam", "Steam", 0xFF2F7FB5.toInt(), 0xFF173A5E.toInt(),
        R.string.sign_in_to_steam, R.string.reading_the_list_of_your_games, Icon.COMPONENTS, R.string.installed_add_ons_and_language) {
        override val signedIn get() = SteamStore.auth == SteamStore.Auth.SIGNED_IN
        override val refreshing get() = SteamStore.refreshing
        override val updatedAt get() = SteamStore.updatedAt
        override val account get() = SteamStore.account
        override val error get() = SteamStore.error
        override val checking get() = SteamStore.archRunning
        override val checked get() = SteamStore.archDone to SteamStore.archTotal
        override fun log() = SteamStore.recentLog()
        override fun refresh() = SteamStore.refresh(activity)
        override fun signOut() = SteamStore.signOut(activity)
        override fun games() = SteamStore.games.map { g ->
            Entry(g.appId.toString(), g.name, SteamStore.stateOf(g), SteamStore.declaredArm(g), { SteamStore.wrapperOf(g) }, { SteamStore.notesOf(g) },
                { listOfNotNull(Covers.steamTall(g.appId.toString()), g.pictureUrl) },
                {
                    val addOns = SteamStore.addOnsOf(g).size
                    listOfNotNull(if (g.macBytes > 0) gb(g.macBytes) else null, if (addOns > 0) plural(R.plurals.count_add_ons, addOns) else null).joinToString(" · ")
                },
                install = { chooseParts(g, null) },
                manage = { if (SteamStore.addOnsOf(g).isNotEmpty() || SteamStore.languagesOf(g).isNotEmpty()) ({ chooseParts(g, null) }) else null })
        }
    }

    private val gog = object : Shop("gog", "GOG", "GOG", "GOG", 0xFF9A4CC4.toInt(), 0xFF43206B.toInt(),
        R.string.sign_in_to_gog, R.string.reading_the_list_of_your_games_2, Icon.REFRESH, R.string.installed_check_and_repair_the_files) {
        override val signedIn get() = GogStore.auth == GogStore.Auth.SIGNED_IN
        override val refreshing get() = GogStore.refreshing
        override val updatedAt get() = GogStore.updatedAt
        override val account get() = GogStore.account
        override val error get() = GogStore.error
        override val checking get() = GogStore.archRunning
        override val checked get() = GogStore.archDone to GogStore.archTotal
        override fun log() = GogStore.recentLog()
        override fun refresh() = GogStore.refresh(activity)
        override fun signOut() { GogStore.signOut(activity); forgetPages() }
        override fun games() = GogStore.games.map { g ->
            Entry(g.id, g.title, GogStore.stateOf(g), false, { GogStore.wrapperOf(g) }, { GogStore.notesOf(g) }, { listOfNotNull(g.pictureUrl) }, { "" },
                install = { askInstallGog(g, null) }, manage = { { repairGog(g) } })
        }
    }

    private val epic = object : Shop("epic", "Epic Games", "Epic", "Epic", 0xFF686B76.toInt(), 0xFF26272C.toInt(),
        R.string.sign_in_to_epic_games, R.string.reading_the_list_of_your_games_3, Icon.CHECK, R.string.installed_5) {
        override val signedIn get() = EpicStore.auth == EpicStore.Auth.SIGNED_IN
        override val refreshing get() = EpicStore.refreshing
        override val updatedAt get() = EpicStore.updatedAt
        override val account get() = EpicStore.account
        override val error get() = EpicStore.error
        override val checking get() = EpicStore.archRunning
        override val checked get() = EpicStore.archDone to EpicStore.archTotal
        override fun log() = EpicStore.recentLog()
        override fun refresh() = EpicStore.refresh(activity)
        override fun signOut() { EpicStore.signOut(activity); forgetPages() }
        override fun games() = EpicStore.games.map { g ->
            Entry(g.appName, g.title, EpicStore.stateOf(g), false, { EpicStore.wrapperOf(g) }, { epicNotes(EpicStore.notesOf(g)) }, { g.pictureUrls }, { "" },
                install = { askInstallEpic(g, null) }, manage = { null })
        }
    }

    private val shops = listOf(steam, gog, epic)  // by STEAM, GOG, EPIC
    private val shop: Shop get() = shops[store]

    /** The stores' pages remember who signed in: forgotten too, so that another account can sign in. */
    private fun forgetPages() { runCatching { android.webkit.CookieManager.getInstance().removeAllCookies(null) } }

    private val signIn = SignInUi(activity, ui)
    private var preparing = ""  // the game (store and id) whose file lists are being read for the install dialog

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private fun gb(bytes: Long): String = String.format(Locale.US, "%.1f", bytes / (1024.0 * 1024 * 1024)) + str(R.string.gb)
    private fun mb(bytes: Long): String = String.format(Locale.US, "%.1f", bytes / (1024.0 * 1024)) + str(R.string.mb_2)
    private fun full(top: Int = 8) = ui.full(View(activity), top)
    private val match = ViewGroup.LayoutParams.MATCH_PARENT
    private val wrap = ViewGroup.LayoutParams.WRAP_CONTENT

    /** Called when the tab is shown and whenever the screen comes back. */
    fun attach() {
        SteamStore.load(activity)
        GogStore.load(activity)
        EpicStore.load(activity)
        val redraw = { activity.runOnUiThread { if (!activity.isFinishing && !activity.isDestroyed) render() } }
        val archRedraw = { activity.runOnUiThread { if (!activity.isFinishing && !activity.isDestroyed) { renderRows(); renderCheckLine() } } }
        SteamStore.onChange = redraw
        SteamStore.onArch = archRedraw
        GogStore.onChange = redraw
        GogStore.onArch = archRedraw
        EpicStore.onChange = redraw
        EpicStore.onArch = archRedraw
        render()
        // Which games run here is read from their files in the background, once a run of the app and after each
        // reading of the list (what was read is kept by file list, so this is quick when nothing changed).
        if (!checkStarted) {
            checkStarted = true
            if (SteamStore.outdated) SteamStore.refresh(activity)
            else if (SteamStore.updatedAt != 0L) SteamStore.checkProcessors(activity)
            if (GogStore.outdated) GogStore.refresh(activity)
            else if (GogStore.updatedAt != 0L) GogStore.checkProcessors(activity)
            if (EpicStore.updatedAt != 0L) EpicStore.checkProcessors(activity)
        }
    }

    fun detach() {
        SteamStore.onChange = null
        SteamStore.onArch = null
        GogStore.onChange = null
        GogStore.onArch = null
        EpicStore.onChange = null
        EpicStore.onArch = null
        // A preparation does not outlive its window: it is cancelled (its thread ends at the next step).
        prepCancel?.invoke()
    }

    /** The phone was turned: the page is laid out anew; the store, what is typed and every open window stay. */
    fun turned() {
        keepRows = rowsBuilt
        spin?.cancel()
        spin = null
        body.removeAllViews()
        contentIs = ""
        signIn.turned()
        render()
    }

    /** The screen is gone: the sign-in window goes with it. */
    fun destroy() = signIn.destroy()

    // ---------------------------------------------------------------- the page

    private var carousel: StoreCarousel? = null
    private var refresh: View? = null
    private var spin: ObjectAnimator? = null
    private val troubleHost = column()
    private val content = column()
    private var contentIs = ""

    private fun column() = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }

    /** Steam in the centre and its sign-in window over it. */
    fun signInToSteam() {
        store = STEAM
        render()
        if (!steam.signedIn) signIn.open(STEAM)
    }

    /** The next store of the ring ([by] 1: the one at the right), for the gamepad's triggers. */
    fun turn(by: Int) { carousel?.turn(by) }

    /** The page has a search: the store is signed in to. */
    val canSearch: Boolean get() = searchField?.isAttachedToWindow == true

    /** Puts the cursor into the search. False when the page has none (signed out). */
    fun openSearch(): Boolean {
        val f = searchField?.takeIf { it.isAttachedToWindow } ?: return false
        f.requestFocus()
        activity.getSystemService(InputMethodManager::class.java)?.showSoftInput(f, 0)
        return true
    }

    /** Leaves the search, emptying it. False when there is nothing to leave. */
    fun back(): Boolean {
        if (query.isEmpty()) return false
        searchField?.setText("")
        searchField?.clearFocus()
        return true
    }

    private fun build() {
        // The cards at the sides run on to the edge of the page.
        var v: ViewGroup? = body
        while (v != null && v !is ScrollView) {
            v.clipChildren = false
            v.clipToPadding = false
            v = v.parent as? ViewGroup
        }
        body.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(44)
            addView(ui.screenTitle(str(R.string.store), "", compact = ui.landscape), LinearLayout.LayoutParams(0, wrap, 1f))
            refresh = ui.iconButton(Icon.REFRESH, Ui.TEXT) { if (!shop.refreshing) shop.refresh() }.apply { contentDescription = str(R.string.read_the_list_again) }
            addView(refresh, LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) })
        })
        carousel = StoreCarousel(activity, RING.map { i -> shops[i].let { StoreCarousel.Store(it.name, it.short, it.top, it.foot) } }, RING.indexOf(store), ui,
            onSelect = { i, dir -> store = RING[i]; render(dir) }, onCentre = { accountTouched() })
        body.addView(carousel, LinearLayout.LayoutParams(match, wrap).apply { topMargin = dp(if (ui.landscape) 8 else 14); bottomMargin = dp(14) })
        body.addView(troubleHost, LinearLayout.LayoutParams(match, wrap))
        body.addView(content, LinearLayout.LayoutParams(match, wrap))
        // The list grows as it is scrolled: an account may have thousands of games.
        scroller()?.setOnScrollChangeListener { _, _, _, _, _ -> moreRows() }
    }

    private fun scroller(): ScrollView? {
        var v = body.parent
        while (v is ViewGroup) {
            if (v is ScrollView) return v
            v = v.parent
        }
        return null
    }

    /** What is shown follows the stores' state. [from]: another store was chosen, its games come in from that side. */
    fun render(from: Int = 0) {
        if (body.childCount == 0) build()
        carousel?.let { c -> if (RING[c.current] != store) c.turnTo(RING.indexOf(store), quiet = true) }
        signIn.update()
        val s = shop
        refresh?.let { r ->
            r.visibility = if (s.signedIn) View.VISIBLE else View.INVISIBLE
            if (s.signedIn && s.refreshing) {
                if (spin == null) spin = ObjectAnimator.ofFloat(r, "rotation", 0f, 360f).apply {
                    duration = 1100
                    repeatCount = ValueAnimator.INFINITE
                    interpolator = android.view.animation.LinearInterpolator()
                    start()
                }
            } else {
                spin?.cancel()
                spin = null
                r.rotation = 0f
            }
        }
        troubleHost.removeAllViews()
        // What went wrong with a sign-in stands in its window.
        if (!signIn.isOpen) s.error?.let { troubleHost.addView(errorCard(it, s.name) { s.log() }, ui.panelLp()) }
        val now = "$store:${s.signedIn}:${s.updatedAt != 0L}:${s.refreshing && s.updatedAt == 0L}"
        if (now != contentIs) {
            contentIs = now
            fillContent(s)
            if (from != 0) {
                content.animate().cancel()
                content.alpha = 0f
                content.translationX = dp(44f * from)
                content.animate().alpha(1f).translationX(0f).setStartDelay(60L).setDuration(320L).setInterpolator(Motion.EASE).start()
            }
        }
        renderCheckLine()
        renderRows()
        faces()
    }

    private fun dp(v: Float): Float = v * activity.resources.displayMetrics.density

    /** What the cards of the ring say. */
    private fun faces() = RING.forEachIndexed { place, i ->
        val s = shops[i]
        val who = s.account ?: s.name
        carousel?.say(place, when {
            !s.signedIn -> str(R.string.signed_out)
            s.refreshing -> who + str(R.string.reading_the_list)
            s.updatedAt == 0L -> who
            else -> who + " · " + plural(R.plurals.count_games, counted(s))
        }, if (s.signedIn) "" else str(R.string.sign_in_2))
    }

    /** How many games the list of [s] holds without a search. */
    private fun counted(s: Shop): Int {
        val all = SteamStore.showAll(activity)
        return s.games().count { g -> g.state != null && StoreListing.shown(g.state, all, g.declaredArm) }
    }

    /** The card in the centre was touched: the account, or signing in to it. */
    private fun accountTouched() {
        val s = shop
        if (!s.signedIn) { signIn.open(store); return }
        val items = ArrayList<Sheet.Item>()
        if (s === steam) items += Sheet.Item(Icon.SETTINGS, str(R.string.steam_settings), str(R.string.steam_settings_note)) { openSteamSettings() }
        items += Sheet.Item(Icon.LOGOUT, str(R.string.sign_out_account), str(R.string.downloaded_games_stay), danger = true) {
            AlertDialog.Builder(activity)
                .setTitle(str(R.string.sign_out_of, s.name))
                .setMessage(str(R.string.the_key_of_this_device_and))
                .setPositiveButton(str(R.string.sign_out)) { _, _ -> s.signOut() }
                .setNegativeButton(str(R.string.cancel), null).show()
        }
        Sheet.show(activity, s.account ?: s.name, items)
    }

    private fun errorCard(text: String, title: String, details: () -> String): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.DANGER_SOFT, 0, 0f, dp(18f))
        setPadding(dp(16), dp(12), dp(16), dp(12))
        addView(TextView(activity).apply {
            this.text = str(R.string.that_did_not_work)
            setTextColor(Ui.DANGER)
            textSize = 15f
            typeface = Ui.MEDIUM
        })
        addView(ui.body(text, Ui.TEXT, 13f).apply { setTextIsSelectable(true) })
        addView(TextView(activity).apply {
            this.text = str(R.string.details_2)
            setTextColor(Ui.ACCENT)
            textSize = 13.5f
            typeface = Ui.MEDIUM
            setPadding(0, dp(8), dp(16), dp(4))
            setOnClickListener { AlertDialog.Builder(activity).setTitle(title).setMessage(details().ifEmpty { "-" }).setPositiveButton(str(android.R.string.ok), null).show() }
        }, LinearLayout.LayoutParams(wrap, wrap))
    }

    private var searchField: EditText? = null
    private var checkLine: TextView? = null
    private var listHost: LinearLayout? = null

    /** What is under the ring: a word on signing in, that the list is being read, or the search and the list. */
    private fun fillContent(s: Shop) {
        content.removeAllViews()
        searchField = null
        checkLine = null
        listHost = null
        listed = emptyList()
        rowsShown = ""
        if (!s.signedIn) {
            content.addView(quietCard(str(s.signInText), str(R.string.your_games_will_be_here), busy = false))
            return
        }
        if (s.updatedAt == 0L) {
            if (!s.refreshing && s.error == null) s.refresh()
            content.addView(quietCard("", if (s.refreshing) str(s.readingText) else str(R.string.the_list_has_not_been_read), busy = s.refreshing))
            return
        }
        val (bar, field) = ui.search(str(R.string.search_by_name), query) { q -> if (q != query) { query = q; renderRows() } }
        searchField = field
        content.addView(bar, LinearLayout.LayoutParams(match, dp(48)))
        checkLine = ui.body("", Ui.MUTED, 12.5f).apply { setPadding(dp(4), dp(8), dp(4), 0) }
        content.addView(checkLine)
        listHost = column()
        content.addView(listHost, LinearLayout.LayoutParams(match, wrap).apply { topMargin = dp(12) })
    }

    private fun quietCard(title: String, text: String, busy: Boolean): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22f))
        setPadding(dp(24), dp(28), dp(24), dp(28))
        if (busy) addView(ProgressBar(activity).apply {
            isIndeterminate = true
            indeterminateTintList = ColorStateList.valueOf(Ui.ACCENT)
        }, LinearLayout.LayoutParams(dp(34), dp(34)).apply { bottomMargin = dp(12) })
        if (title.isNotEmpty()) addView(TextView(activity).apply {
            this.text = title
            setTextColor(Ui.TEXT)
            textSize = 18f
            typeface = Ui.BOLD
            gravity = Gravity.CENTER
        })
        addView(ui.body(text, Ui.MUTED, 14f).apply { gravity = Gravity.CENTER })
    }

    /**
     * The games are looked at in the background (each game's file list and the start of its executable) and join the
     * short list when they turn out to fit. While that look runs, one quiet line says how far it is. Up to 0.2.94 this
     * place held two lines of counts and three buttons: the player asked for the list alone (2026-12-10).
     */
    private fun renderCheckLine() {
        val line = checkLine ?: return
        val (done, total) = shop.checked
        line.visibility = if (shop.checking) View.VISIBLE else View.GONE
        if (shop.checking) line.text = str(R.string.looking_for_games_that_run_here, done, total)
    }

    // ---------------------------------------------------------------- the list

    /** What an empty list says: the look is still running, nothing was found for the search, or there is nothing to show. */
    private fun emptyText(running: Boolean): String = when {
        query.isNotBlank() -> str(R.string.nothing_found_for, query)
        running -> str(R.string.no_game_found_yet)
        SteamStore.showAll(activity) -> str(R.string.the_account_has_no_games_for)
        else -> str(R.string.the_account_has_no_games_with)
    }

    /**
     * The library's installations as the store tabs see them, after giving the [store]'s earlier ones (from before
     * 0.2.17) their store id ([GameLibrary.migrateStoreAppIds]; [candidates]: the store's games, id and folder).
     */
    private fun installedRecs(store: String, candidates: List<Pair<String, String>>): List<StoreInstalls.Rec> = runCatching {
        GameLibrary.storeRecs(GameLibrary.migrateStoreAppIds(activity, store, candidates))
    }.getOrDefault(emptyList())

    /** A row to be: the game and how it stands with it on this phone. */
    private class Line(val game: Entry, val state: StoreListing.State, val mine: Boolean, val here: Boolean)

    private var listed: List<Line> = emptyList()
    private var rowsShown = ""
    private var listCard: LinearLayout? = null
    private var rowsBuilt = 0
    /** After a turn of the phone: how many rows there were, so that the place on the page is there again. */
    private var keepRows = 0
    private var footer: View? = null
    private val columns: Int get() = if (ui.landscape && activity.resources.configuration.smallestScreenWidthDp >= 600) 2 else 1

    /**
     * The list ([StoreListing]): the short one (the default; user, 2026-12-10: what can run here) leaves out the games
     * known not to run, the long one ([SteamStore.showAll]) holds every Mac game, those that run first. A game that could
     * not be checked is in both. Built anew only when something in it changed.
     */
    private fun renderRows() {
        val host = listHost ?: return
        val s = shop
        val all = SteamStore.showAll(activity)
        val games = s.games().filter { it.state != null }
        val q = query.trim().lowercase()
        val found = games.filter { q.isEmpty() || it.name.lowercase().contains(q) }
        val picked = found.filter { StoreListing.shown(it.state!!, all, it.declaredArm) }.let { l -> if (all) l.sortedBy { StoreListing.rank(it.state!!) } else l }
        val hidden = found.count { it.state != StoreListing.State.CHECKING && !StoreListing.shown(it.state!!, all, it.declaredArm) }
        val installDir = DmgInstallUi.defaultInstallDir(activity)
        val folders = games.associate { it.id to StoreJob.folderFor(installDir, it.name, "${s.tag} ${it.id}").absolutePath }
        val installed = installedRecs(s.key, folders.toList())
        // Installed by this store only: the same game installed from another store is not this tab's (StoreInstalls).
        val lines = picked.map { Line(it, it.state!!, StoreJob.find(s.key, it.id) != null, StoreInstalls.isInstalled(installed, s.key, it.id, folders.getValue(it.id))) }
        val now = buildString {
            append(s.key).append(all).append(hidden).append(preparing).append(s.checking && lines.isEmpty()).append(if (lines.isEmpty()) query else "")
            for (l in lines) append('\n').append(l.game.id).append(l.game.name).append(l.state).append(l.mine).append(l.here).append(if (l.state == StoreListing.State.CHECKING) s.checking else "")
        }
        if (now == rowsShown) return
        rowsShown = now
        // As many rows as there were stay there, so that the page does not jump under the finger.
        val keep = if (rowsBuilt > 0 && listCard?.parent === host) rowsBuilt else keepRows
        keepRows = 0
        host.removeAllViews()
        listed = lines
        rowsBuilt = 0
        footer = null
        if (lines.isEmpty()) {
            listCard = null
            host.addView(ui.body(emptyText(s.checking), Ui.MUTED, 14f).apply {
                gravity = Gravity.CENTER
                setPadding(dp(16), dp(28), dp(16), dp(28))
            })
        } else {
            listCard = column().apply {
                background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22f))
                setPadding(dp(14), dp(4), dp(14), dp(4))
            }
            host.addView(listCard, LinearLayout.LayoutParams(match, wrap))
            addRows(maxOf(keep, ROWS_AT_ONCE))
        }
        // How many Mac games the list leaves out, with the touch that shows them, and back.
        if (all || hidden > 0) host.addView(ui.ghost(if (all) str(R.string.show_only_games_that_run_here)
            else str(R.string.show) + plural(R.plurals.count_more_mac_games_not_running, hidden), Ui.MUTED) {
            SteamStore.setShowAll(activity, !all)
            render()
        }, full(12))
        host.post { moreRows() }
    }

    /** Adds rows while the end of those there is near the lower edge of the screen. */
    private fun moreRows() {
        val card = listCard ?: return
        val scroll = scroller() ?: return
        if (rowsBuilt >= listed.size || !card.isShown || card.height == 0) return
        val at = IntArray(2)
        card.getLocationInWindow(at)
        if (at[1] + card.height < scroll.height * 2) addRows(rowsBuilt + ROWS_AT_ONCE)
    }

    private fun addRows(upTo: Int) {
        val card = listCard ?: return
        while (rowsBuilt < minOf(upTo, listed.size)) {
            if (rowsBuilt > 0) card.addView(View(activity).apply { setBackgroundColor(Ui.LINE) },
                LinearLayout.LayoutParams(match, dp(1).coerceAtLeast(1)).apply { leftMargin = if (columns == 1) dp(66) else 0 })
            if (columns == 1) {
                card.addView(row(listed[rowsBuilt++]), LinearLayout.LayoutParams(match, wrap))
                continue
            }
            card.addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                for (c in 0 until columns) {
                    val l = listed.getOrNull(rowsBuilt)
                    if (l != null) rowsBuilt++
                    addView(if (l != null) row(l) else View(activity), LinearLayout.LayoutParams(0, wrap, 1f).apply { if (c > 0) leftMargin = dp(28) })
                }
            }, LinearLayout.LayoutParams(match, wrap))
        }
    }

    /**
     * A game of the list: its picture, name, a quiet line, what speaks against it and what can be done with it. One that
     * will not run is greyed; its button reads its files anew and says what was found (user, 2026-12-15), nothing is
     * downloaded before the player says so there.
     */
    private fun row(l: Line): View {
        val g = l.game
        val s = shop
        val hopeless = StoreListing.hopeless(l.state)
        val key = "${s.key}_${g.id}"
        val texts = column()
        texts.addView(TextView(activity).apply {
            text = g.name
            setTextColor(if (hopeless) Ui.MUTED else Ui.TEXT)
            textSize = 15.5f
            typeface = Ui.MEDIUM
            maxLines = 2
            ellipsize = android.text.TextUtils.TruncateAt.END
        })
        g.sub().let { if (it.isNotEmpty()) texts.addView(ui.body(it, Ui.MUTED, 12.5f).apply { setPadding(0, dp(1), 0, 0) }) }
        for ((text, color) in marksOf(l.state, s.name, g.wrapper(), g.notes(), s.checking))
            texts.addView(ui.body(text, color, 12.5f).apply { setPadding(0, dp(2), 0, 0) })
        val manage = if (l.here) g.manage() else null
        val action: View = when {
            l.mine -> ui.iconButton(Icon.DOWNLOAD, Ui.ACCENT) { openDownloads() }.apply {
                background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(22f))
                ui.tappable(this, 22f, Ui.ACCENT)
                contentDescription = str(R.string.in_downloads)
            }
            manage != null -> ui.iconButton(s.manageIcon, Ui.OK) { manage() }.apply {
                background = RoundDrawable(Ui.alpha(Ui.OK, 0x26), 0, 0f, dp(22f))
                ui.tappable(this, 22f, Ui.OK)
                contentDescription = str(s.manageText)
            }
            l.here -> ui.iconButton(Icon.CHECK, Ui.OK, filled = false) {}.apply {
                isClickable = false
                contentDescription = str(R.string.installed_5)
            }
            else -> installButton(hopeless) { g.install() }.apply {
                isEnabled = preparing.isEmpty()
                alpha = if (preparing.isEmpty() || preparing == key) 1f else 0.4f
            }
        }
        return LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(9), 0, dp(9))
            minimumHeight = dp(70)
            addView(Covers.small(activity, g.name, null, key to g.pictures(), dp(52), dp(13f)).apply { if (hopeless) alpha = 0.5f },
                LinearLayout.LayoutParams(dp(52), dp(52)).apply { rightMargin = dp(14) })
            addView(texts, LinearLayout.LayoutParams(0, wrap, 1f))
            addView(action, LinearLayout.LayoutParams(if (action is TextView) wrap else dp(44), if (action is TextView) dp(40) else dp(44)).apply { leftMargin = dp(10) })
        }
    }

    /** "Install" as a word; on a narrow screen, where it would leave no room for the game's name, as an icon. */
    private fun installButton(hopeless: Boolean, run: () -> Unit): View {
        val word = str(if (hopeless) R.string.check else R.string.install_2)
        if (activity.resources.configuration.screenWidthDp < 360) return ui.iconButton(if (hopeless) Icon.SEARCH else Icon.DOWNLOAD, if (hopeless) Ui.MUTED else Ui.ACCENT) { run() }
            .apply { contentDescription = word }
        return ui.ghost(word, if (hopeless) Ui.MUTED else Ui.ACCENT) { run() }.apply {
            textSize = 14f
            minWidth = 0
            minimumWidth = 0
            setPadding(dp(14), 0, dp(14), 0)
        }
    }

    /** What is said under a game's name of how it stands here, and its colour; null when nothing speaks against it. */
    private fun mark(state: StoreListing.State, shop: String, wrapper: String?, checking: Boolean): Pair<String, Int>? = when (state) {
        StoreListing.State.ARM, StoreListing.State.DECLARED -> null
        StoreListing.State.EON -> str(R.string.eon_a_windows_game_with_its) to Ui.WARN
        StoreListing.State.TRANSLATED -> str(R.string.intel_store_mark) to Ui.WARN
        StoreListing.State.INTEL -> str(R.string.intel_only_needs_rosetta_will_not) to Ui.DANGER
        StoreListing.State.WRAPPER -> wrapperMark(wrapper ?: "Wine") to Ui.DANGER
        StoreListing.State.CONFLICT -> str(R.string.the_publisher_says_apple_silicon_the) to Ui.WARN
        StoreListing.State.UNREAD -> str(R.string.could_not_be_checked_did_not, shop) to Ui.WARN
        StoreListing.State.UNCLEAR -> str(R.string.which_processor_it_is_for_could) to Ui.WARN
        StoreListing.State.NOT_OWNED -> str(R.string.the_account_has_no_licence_for) to Ui.DANGER
        StoreListing.State.NO_FILES -> str(R.string.gives_no_mac_files_of_this, shop) to Ui.DANGER
        StoreListing.State.NO_APP -> str(R.string.there_is_no_mac_app_app) to Ui.DANGER
        StoreListing.State.CHECKING -> (if (checking) str(R.string.being_checked)
            else str(R.string.not_checked_yet_installing_checks_it)) to Ui.DIM
    }

    /** What may stand in the way of the online play of a game that runs ([StoreListing.notes]); "" for nothing. */
    private fun onlineNote(notes: String): String {
        val names = notes.split(',').mapNotNull {
            when (it) {
                StoreListing.EOS -> "Epic Online Services"
                StoreListing.EAC -> "Easy Anti-Cheat"
                StoreListing.BATTLEYE -> "BattlEye"
                else -> null
            }
        }
        if (names.isEmpty()) return ""
        return str(R.string.uses_online_play_may_not_work, names.joinToString(listComma()))
    }

    /** A game's lines beside its state: the mark, and for a game that may run what its online services mean here. */
    private fun marksOf(state: StoreListing.State, shop: String, wrapper: String?, notes: String, checking: Boolean): List<Pair<String, Int>> =
        listOfNotNull(mark(state, shop, wrapper, checking),
            onlineNote(notes).takeIf { it.isNotEmpty() && !StoreListing.hopeless(state) }?.let { it to Ui.WARN })

    // ---------------------------------------------------------------- installing

    /** The reasons an installation cannot be prepared, in words for the player; what is not known is shown as it is. */
    private fun plain(why: String?): String = when {
        why == null -> "?"
        why.contains("no macOS depot") || why.contains("no files to download") && why.contains("no public manifest") ->
            str(R.string.the_store_has_no_files_of)
        why.contains("Steam did not answer about") -> str(R.string.steam_did_not_answer_in_time) + "\n\n$why"
        why.contains("not owned") -> str(R.string.the_account_has_no_licence_for_2)
        why.contains("GOG has no Mac build") || why.contains("no public Mac build") ->
            str(R.string.gog_has_no_mac_build_of)
        why.contains("Epic has no Mac build") -> str(R.string.epic_has_no_mac_build_of)
        why.contains("old JSON form") -> str(R.string.this_game_s_mac_build_is) + "\n\n$why"
        else -> why
    }

    private fun folderUsable(parent: File): Boolean {
        val why = DmgInstallUi.folderProblem(parent) ?: return true
        AlertDialog.Builder(activity).setTitle(str(R.string.this_folder_cannot_be_used))
            .setMessage("${parent.absolutePath}: $why").setPositiveButton(str(android.R.string.ok), null).show()
        return false
    }

    // ---------------------------------------------------------------- the preparation window

    /** Cancels the preparation whose window is open (also when the tab goes away); null when none is. */
    private var prepCancel: (() -> Unit)? = null

    private fun stageText(p: StorePrep): String = when (p.stage) {
        StorePrep.Stage.CONNECT -> str(R.string.connecting_to_the_store)
        StorePrep.Stage.FILE_LISTS -> str(R.string.getting_the_list_of_files) +
            if (p.total > 1) str(R.string.of_parts, p.done, p.total) else ""
        StorePrep.Stage.PROCESSOR -> str(R.string.checking_whether_there_is_an_arm64)
        StorePrep.Stage.EXISTING -> if (p.total > 0) str(R.string.checking_already_downloaded_files_of_2, p.done, p.total) else str(R.string.checking_already_downloaded_files)
        StorePrep.Stage.ROOM -> str(R.string.calculating_the_space_needed)
    }

    /**
     * The window over the screen while a download is prepared: a spinner, the game, the stage in words with its
     * numbers, and Cancel. Nothing behind it can be touched; a touch outside does nothing; Back is Cancel. Cancel
     * stops the preparation at its next step (the journal keeps whatever was found of the files already there).
     */
    private fun prepWindow(name: String, prep: StorePrep, onCancel: () -> Unit): Dialog {
        val body = ui.panel()
        body.addView(ui.header("", name))
        val text = ui.body("", Ui.TEXT, 14f)
        body.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(ProgressBar(activity).apply {
                isIndeterminate = true
                indeterminateTintList = ColorStateList.valueOf(Ui.ACCENT)
            }, LinearLayout.LayoutParams(dp(28), dp(28)))
            addView(text, LinearLayout.LayoutParams(0, wrap, 1f).apply { leftMargin = dp(14) })
        }, full(4))
        body.addView(ui.ghost(str(R.string.cancel), Ui.TEXT) { onCancel() }, full(16))
        val dialog = ui.dialog(activity, body, cancelable = false)
        dialog.setOnKeyListener { _, code, e ->
            if (code == KeyEvent.KEYCODE_BACK) { if (e.action == KeyEvent.ACTION_UP) onCancel(); true } else false
        }
        val posted = java.util.concurrent.atomic.AtomicBoolean(false)
        fun update() { text.text = stageText(prep) }
        // The stages report from worker threads, the check of files once a file: one redraw waits at a time.
        prep.onChange = {
            if (posted.compareAndSet(false, true)) activity.runOnUiThread { posted.set(false); if (dialog.isShowing) update() }
        }
        update()
        dialog.show()
        return dialog
    }

    /**
     * Prepares a download behind the preparation window: [run] starts the store's preparation with the [StorePrep]
     * and a callback; the window closes when it ends (then [prepared] shows the install dialog or why there is none, with
     * [instead] under it), or at once on Cancel. A second preparation is not started while one runs.
     */
    private fun withPrepWindow(key: String, name: String, logTag: String, instead: (() -> Unit) -> View? = { null }, run: (StorePrep, (Boolean, String?, () -> Unit) -> Unit) -> Unit) {
        if (preparing.isNotEmpty()) return
        preparing = key
        renderRows()
        val prep = StorePrep { StoreLog.i(logTag, it) }
        var dialog: Dialog? = null
        val cancel = {
            if (!prep.cancelled) {
                StoreLog.i(logTag, "prepare: $name: Cancel pressed")
                prep.cancel()
            }
            prepCancel = null
            dialog?.dismiss()
            preparing = ""
            if (!activity.isFinishing && !activity.isDestroyed) { renderRows() }
        }
        prepCancel = cancel
        dialog = prepWindow(name, prep) { cancel() }
        run(prep) { ok, why, show ->
            activity.runOnUiThread {
                if (prep.cancelled) return@runOnUiThread
                prepCancel = null
                runCatching { dialog.dismiss() }
                prepared(ok, why, instead, show)
            }
        }
    }

    /**
     * What a store's "prepare" gives back, on the main thread: the install dialog, or why there is none. [instead]: a row
     * for what may be tried in its place (another branch of the game); what it gets closes the window.
     */
    private fun prepared(ok: Boolean, why: String?, instead: (() -> Unit) -> View?, show: () -> Unit) {
        activity.runOnUiThread {
            preparing = ""
            if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
            renderRows()
            if (ok) { show(); return@runOnUiThread }
            var window: AlertDialog? = null
            val b = AlertDialog.Builder(activity).setTitle(str(R.string.cannot_be_installed)).setMessage(plain(why)).setPositiveButton(str(android.R.string.ok), null)
            instead { window?.dismiss() }?.let { row ->
                b.setView(LinearLayout(activity).apply {
                    orientation = LinearLayout.VERTICAL
                    setPadding(dp(22), dp(6), dp(22), 0)
                    addView(row, LinearLayout.LayoutParams(match, wrap))
                })
            }
            window = b.show()
        }
    }

    /** Steam's name of the phone's language, for a language pack; none for English, which the game itself is. */
    private fun systemLanguage(): String = SteamOffline.language(Locale.getDefault()).takeIf { it != "english" } ?: ""

    /**
     * Before a game with add-ons or language packs is installed: which of them to take. The choice is kept for the
     * game; the same window, opened for an installed game, downloads what was added to it.
     */
    private fun chooseParts(game: SteamSession.Game, into: File?) {
        val addOns = SteamStore.addOnsOf(game)
        val languages = SteamStore.languagesOf(game)
        if (addOns.isEmpty() && languages.isEmpty()) { askInstall(game, into); return }
        val saved = activity.getSharedPreferences("machlator_steam", android.content.Context.MODE_PRIVATE).contains("choice_${game.appId}")
        val before = SteamStore.choiceFor(activity, game)
        val picked = HashSet<Int>(if (saved) before.addOns.map { it.appId } else addOns.filter { it.second > 0 }.map { it.first.appId })
        var language = if (saved) before.language else systemLanguage().takeIf { it in languages } ?: ""
        val content = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(6), dp(22), 0)
        }
        // Every add-on the account owns, by name, with its tick (user, 2026-12-10; up to 0.2.94 only add-ons with files
        // of their own had one, the rest were a line of names). One with files of its own is downloaded when ticked.
        // One without is part of the game's files and is unlocked by owning it: its tick is set and cannot be taken off.
        if (addOns.isNotEmpty()) {
            content.addView(ui.label(str(R.string.add_ons), top = 4))
            for ((a, bytes) in addOns.sortedBy { it.first.name.lowercase() }) {
                if (bytes > 0) {
                    content.addView(ui.check(a.name, gb(bytes), a.appId in picked) { on -> if (on) picked += a.appId else picked -= a.appId })
                } else {
                    content.addView(ui.check(a.name, str(R.string.in_the_game_s_own_files), true) {}.apply {
                        isEnabled = false
                        alpha = 0.6f
                    })
                }
            }
        }
        if (languages.isNotEmpty()) {
            val options = listOf(str(R.string.english_only)) + languages
            content.addView(ui.choice(str(R.string.language_pack), "", options, (languages.indexOf(language) + 1).coerceAtLeast(0)) { i -> language = if (i == 0) "" else languages[i - 1] }.first)
        }
        val changes = addOns.any { it.second > 0 } || languages.isNotEmpty()
        val b = AlertDialog.Builder(activity)
            .setTitle(game.name)
            .setView(android.widget.ScrollView(activity).apply { addView(content) })
        if (changes) {
            b.setNegativeButton(str(R.string.cancel), null)
            b.setPositiveButton(str(R.string.next)) { _, _ ->
                SteamStore.saveChoice(activity, game, SteamDownload.Choice(addOns.map { it.first }.filter { it.appId in picked }, language))
                askInstall(game, into)
            }
        } else {
            // Nothing to choose: for a game not installed yet the window is one step of the installation, for an
            // installed one it only shows what the game has.
            if (installedHere(game)) b.setPositiveButton(str(R.string.close), null)
            else {
                b.setNegativeButton(str(R.string.cancel), null)
                b.setPositiveButton(str(R.string.next)) { _, _ -> askInstall(game, into) }
            }
        }
        b.show()
    }

    private fun installedHere(game: SteamSession.Game): Boolean {
        val installDir = DmgInstallUi.defaultInstallDir(activity)
        val installed = installedRecs("steam", SteamStore.games.map { it.appId.toString() to StoreJob.folderFor(installDir, it.name, "Steam ${it.appId}").absolutePath })
        return StoreInstalls.isInstalled(installed, "steam", game.appId.toString(), StoreJob.folderFor(installDir, game.name, "Steam ${game.appId}").absolutePath)
    }

    /**
     * The add-ons and language window of an installed Steam game, asked for from the game's own page (the Steam tab
     * is shown under it). Says why when it cannot be shown.
     */
    fun openParts(appId: Int) {
        store = STEAM
        render()
        val game = SteamStore.games.firstOrNull { it.appId == appId }
        val why = when {
            SteamStore.auth != SteamStore.Auth.SIGNED_IN -> str(R.string.sign_in_to_steam_first)
            game == null -> str(R.string.steam_s_list_does_not_have)
            SteamStore.addOnsOf(game).isEmpty() && SteamStore.languagesOf(game).isEmpty() ->
                str(R.string.the_account_has_no_add_ons)
            else -> null
        }
        if (why != null) {
            android.widget.Toast.makeText(activity, why, android.widget.Toast.LENGTH_LONG).show()
            return
        }
        if (game != null) chooseParts(game, null)
    }

    /** Reads the game's file lists, looks at its executable, then asks before anything is downloaded. */
    private fun askInstall(game: SteamSession.Game, into: File?, branch: String = SteamStore.branchOf(activity, game.appId)) {
        val folderGame = FolderGames.ofSteam(game.appId)
        // One that belongs to another game goes beside it.
        val parent = into ?: StoreJob.installedParent(activity, "steam", game.appId.toString())
            ?: folderGame?.let { StoreJob.installedParent(activity, "steam", it.baseSteamId.toString()) } ?: DmgInstallUi.defaultInstallDir(activity)
        if (preparing.isNotEmpty() || !folderUsable(parent)) return
        if (SteamStore.mustBeAdded(game)) { askToAdd(game) { askInstall(game, into, branch) }; return }
        // The network first (its question, if any), then the preparation window: never two windows at once.
        StoreNet.gate(activity, game.name, go = {
            // The branch can be changed whatever the look at this one says: another may be the one that runs here.
            val another = { close: () -> Unit -> branchRow(game, branch) { b -> close(); askInstall(game, into, b) } }
            withPrepWindow("steam_${game.appId}", game.name, "MLR_STEAM", another) { prep, done ->
                SteamStore.prepare(activity, game, parent, prep, branch) { p, why ->
                    done(p != null, why) {
                        confirmInstall(game.name, p!!.plan, p.exe, p.wrapper, p.room, p.free, p.remaining,
                            if (folderGame != null) folderGameNote(folderGame, p.plan.dest) else "",
                            start = { SteamStore.start(activity, p) }, another = { askInstall(game, it, branch) }, more = another)
                    }
                }
            }
        }, waitForWifi = {
            SteamStore.setBranch(activity, game.appId, branch)
            StoreJob.enqueueWaiting(activity, "steam", game.appId.toString(), game.name, StoreJob.destFor(activity, "steam", game.appId.toString(), parent, game.name, "Steam ${game.appId}"))
            renderRows()
        })
    }

    /** A free game that is not on the account yet: added to it only when the player says so here. */
    private fun askToAdd(game: SteamSession.Game, then: () -> Unit) {
        AlertDialog.Builder(activity).setTitle(game.name)
            .setMessage(str(R.string.free_game_to_account, game.name))
            .setNegativeButton(str(R.string.cancel), null)
            .setPositiveButton(str(R.string.free_game_add)) { _, _ ->
                SteamStore.addFree(activity, game) { why ->
                    activity.runOnUiThread {
                        if (activity.isDestroyed) return@runOnUiThread
                        if (why == null) then()
                        else AlertDialog.Builder(activity).setTitle(game.name).setMessage(str(R.string.free_game_not_added, game.name, why))
                            .setPositiveButton(str(android.R.string.ok), null).show()
                    }
                }
            }
            .show()
    }

    /** What a game without an .app needs beside its own files. */
    private fun folderGameNote(g: FolderGames.Game, dest: File): String =
        str(R.string.folder_game_dotnet, g.name) + if (File(dest, g.baseApp).normalize().isDirectory) "" else
            "\n\n" + str(R.string.folder_game_needs, g.name, g.baseName, dest.parent ?: "")

    /** Which branch of the game is downloaded; null when it has only the public one. Another one: what it takes is read anew ([pick]). */
    private fun branchRow(game: SteamSession.Game, now: String, pick: (String) -> Unit): View? {
        val all = SteamStore.branchesFor(activity, game).first
        if (all.size < 2) return null
        return ui.choice(str(R.string.game_branch), str(R.string.game_branch_note), all.map { SteamStore.label(it) }, all.indexOfFirst { it.name == now }.coerceAtLeast(0), usual = 0) { i ->
            if (all[i].name != now) pick(all[i].name)
        }.first
    }

    /** An installed GOG game: its files are compared with GOG's list, and only what differs is downloaded. */
    private fun repairGog(game: GogSession.Game) {
        AlertDialog.Builder(activity).setTitle(game.title)
            .setMessage(str(R.string.check_the_game_s_files_they))
            .setNegativeButton(str(R.string.cancel), null)
            .setPositiveButton(str(R.string.check)) { _, _ -> askInstallGog(game, null) }
            .show()
    }

    private fun askInstallGog(game: GogSession.Game, into: File?) {
        val parent = into ?: StoreJob.installedParent(activity, "gog", game.id) ?: DmgInstallUi.defaultInstallDir(activity)
        if (preparing.isNotEmpty() || !folderUsable(parent)) return
        StoreNet.gate(activity, game.title, go = {
            withPrepWindow("gog_${game.id}", game.title, "MLR_GOG") { prep, done ->
                GogStore.prepare(activity, game, parent, prep) { p, why ->
                    done(p != null, why) {
                        confirmInstall(game.title, p!!.plan, p.exe, p.wrapper, p.room, p.free, p.remaining, "",
                            start = { GogStore.start(activity, p) }, another = { askInstallGog(game, it) })
                    }
                }
            }
        }, waitForWifi = {
            StoreJob.enqueueWaiting(activity, "gog", game.id, game.title, StoreJob.destFor(activity, "gog", game.id, parent, game.title, "GOG ${game.id}"))
            renderRows()
        })
    }

    /** How a Windows game in a wrapper is marked in the lists. */
    private fun wrapperMark(kind: String): String =
        str(R.string.windows_game_in_a_wrapper_will, kind)

    private fun confirmInstall(title: String, plan: StoreDownload.Plan, exe: StoreDownload.Executable?, wrapper: WrapperCheck.Found?,
                               room: Long, free: Long, remaining: Long,
                               storeNote: String, start: () -> Unit, another: (File) -> Unit, notes: String = plan.notes,
                               /** A row of the store's own at the end; what it gets closes the window. */ more: (() -> Unit) -> View? = { null }) {
        val content = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(6), dp(22), 0)
        }
        fun line(text: String, color: Int = Ui.MUTED) = content.addView(TextView(activity).apply {
            this.text = text
            setTextColor(color)
            textSize = 13.5f
            setLineSpacing(0f, 1.15f)
            setPadding(0, dp(6), 0, 0)
        })
        // A wrapper with its own translator for arm64 (newer eON ports): nothing speaks against trying it.
        val tryWrapper = exe?.info?.hasArm64 == true && wrapper?.translatesForArm == true
        val arm = exe?.info?.hasArm64 == true && (wrapper == null || tryWrapper)
        val translated = !arm && exe?.info?.runs == MachO.CPU_X86_64 && wrapper == null
        // Nothing the launcher could start or put among the games: said before the gigabytes, not after them (Saints Row:
        // The Third and Serious Sam 3 of Steam, 2026-12-30: 15 GB, then no tile and no word).
        val noProgram = exe == null && wrapper == null && StoreListing.bundles(plan.files.map { it.path }, emptyList()).isEmpty()
        when {
            noProgram -> line((if (StoreListing.forLinux(plan.files.map { it.path })) str(R.string.store_gives_linux_files) + " " else "") +
                str(R.string.store_gives_no_mac_program), Ui.DANGER)
            tryWrapper -> line(str(R.string.a_windows_game_in_an_eon), Ui.WARN)
            // A second check beside the executable's: an arm64 executable may be the wrapper itself.
            wrapper != null -> line(str(R.string.a_windows_game_in_an_wrapper, wrapper.kind, wrapper.evidence.joinToString("; ")), Ui.DANGER)
            exe == null -> line(str(R.string.the_program_the_game_starts_with), Ui.WARN)
            !exe.info.isMachO -> line(str(R.string.what_the_game_starts_with_is, exe.path), Ui.WARN)
            // arm64 is what most listed games are: nothing to say (the player's remark: too much text here).
            arm -> {}
            translated -> line(str(R.string.intel_note), Ui.WARN)
            // No 64-bit code at all: it would not run with Rosetta either.
            !exe.info.hasX86_64 -> line(str(R.string.store_program_is_32_bit, exe.path, exe.info.describe()), Ui.DANGER)
            // The file the answer was read from is named: the player may have read elsewhere that the game has an arm64
            // build (2026-12-15, Mafia III), and what counts is what this store gives.
            else -> line(str(R.string.checked_just_now_the_store_s, exe.path, exe.info.describe()), Ui.DANGER)
        }
        if (arm || translated) onlineNote(notes).takeIf { it.isNotEmpty() }?.let { line(it, Ui.WARN) }
        line(str(R.string.size) + gb(plan.bytes) +
            (if (remaining < plan.bytes) str(R.string.already_downloaded) + gb(plan.bytes - remaining) else ""), Ui.TEXT)
        line(str(R.string.into) + plan.dest.absolutePath)
        val enough = remaining == 0L || free >= room
        line(str(R.string.room_needed) + gb(room) + str(R.string.free_2) + gb(free),
            if (enough) Ui.MUTED else Ui.DANGER)
        if (!enough) line(str(R.string.not_enough_room_free_more_or, gb(room - free)), Ui.DANGER)
        // What is left out (depots of other platforms' languages, add-ons not chosen) and the links made as copies are
        // the store log's matter: the window used to print them as a paragraph of depot numbers.
        if (plan.leftOut.isNotEmpty()) StoreLog.i("MLR_STORE", "install $title: left out: ${plan.leftOut.joinToString("; ")}")
        if (plan.links.isNotEmpty()) StoreLog.i("MLR_STORE", "install $title: ${plan.links.size} links made as copies (${mb(plan.linkBytes)})")
        if (plan.skippedLinks.isNotEmpty()) line(str(R.string.links_that_cannot_be_followed_and) + plan.skippedLinks.take(4).joinToString("; "), Ui.WARN)
        if (storeNote.isNotEmpty()) line(storeNote, Ui.MUTED)
        val b = AlertDialog.Builder(activity)
            .setTitle(title)
            .setView(android.widget.ScrollView(activity).apply { addView(content) })
            .setNegativeButton(str(R.string.cancel), null)
            .setNeutralButton(str(R.string.another_folder)) { _, _ -> pickFolder { chosen -> another(chosen) } }
        if (enough) b.setPositiveButton(if (arm || translated || (exe == null && wrapper == null && !noProgram)) str(R.string.download_2) else str(R.string.download_anyway)) { _, _ ->
            // The download's notification needs the player's leave on Android 13 and later; the download works without it.
            if (activity.checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != android.content.pm.PackageManager.PERMISSION_GRANTED)
                runCatching { activity.requestPermissions(arrayOf(android.Manifest.permission.POST_NOTIFICATIONS), 0) }
            start()
        }
        var window: AlertDialog? = null
        more { window?.dismiss() }?.let { content.addView(it, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(6) }) }
        window = b.show()
    }

    /** Games of Epic's store carry its library as a rule and are given their sign-in here: nothing to warn of. */
    private fun epicNotes(notes: String): String = notes.split(',').filter { it != StoreListing.EOS }.joinToString(",")

    private fun askInstallEpic(game: EpicSession.Game, into: File?) {
        val parent = into ?: StoreJob.installedParent(activity, "epic", game.appName) ?: DmgInstallUi.defaultInstallDir(activity)
        if (preparing.isNotEmpty() || !folderUsable(parent)) return
        StoreNet.gate(activity, game.title, go = {
            withPrepWindow("epic_${game.appName}", game.title, "MLR_EPIC") { prep, done ->
                EpicStore.prepare(activity, game, parent, prep) { p, why ->
                    done(p != null, why) {
                        confirmInstall(game.title, p!!.plan, p.exe, p.wrapper, p.room, p.free, p.remaining,
                            str(R.string.the_game_signs_in_to_epic),
                            start = { EpicStore.start(activity, p) }, another = { askInstallEpic(game, it) }, notes = epicNotes(p.plan.notes))
                    }
                }
            }
        }, waitForWifi = {
            StoreJob.enqueueWaiting(activity, "epic", game.appName, game.title, StoreJob.destFor(activity, "epic", game.appName, parent, game.title, "Epic ${game.appName}"))
            renderRows()
        })
    }

    companion object {
        const val STEAM = 0
        const val GOG = 1
        const val EPIC = 2
        /** The order of the ring, from the left to the right. */
        private val RING = listOf(STEAM, EPIC, GOG)
        /** The store on the page; a rotation keeps it. */
        private var store = STEAM
        /** And what is typed in its search. */
        private var query = ""
        /** The background check of the games' processors was started in this run of the app. */
        private var checkStarted = false
        private const val ROWS_AT_ONCE = 30
    }
}
