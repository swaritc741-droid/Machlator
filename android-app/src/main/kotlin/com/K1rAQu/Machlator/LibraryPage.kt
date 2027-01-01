package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView

/** The game lies on a drive that can be taken out and is not there now (a USB drive, a memory card). */
fun GameEntry.driveAway(): Boolean = !isNet && StoragePaths.missingVolume(appDir) != null

/** Whether the game runs, in a word or two, and the colour that goes with it. */
fun GameEntry.verdictText(): Pair<String, Int> = when (verdict()) {
    GameEntry.Verdict.SUPPORTED -> str(R.string.supported) to Ui.OK
    GameEntry.Verdict.TRY -> str(if (intelOnly) R.string.intel_verdict else R.string.experimental) to Ui.WARN
    GameEntry.Verdict.BROKEN -> str(R.string.will_not_run) to Ui.DANGER
    // A game on a USB drive or a memory card that is not plugged in is not lost: it is back with the drive.
    GameEntry.Verdict.MISSING -> if (driveAway()) str(R.string.drive_not_connected) to Ui.WARN else str(R.string.folder_not_found) to Ui.DANGER
}

/** The store the game is from; "" when that is not known. */
fun GameEntry.sourceName(): String = when (LibraryOrder.source(installedBy, store)) {
    LibraryOrder.Source.STEAM -> "Steam"
    LibraryOrder.Source.GOG -> "GOG"
    LibraryOrder.Source.EPIC -> "Epic"
    LibraryOrder.Source.FILES -> store
}

/**
 * The Games page: the last game and the work at hand at the top, then all games as covers or as a list, with search,
 * filters and an order of the player's choice. It only draws; what a tap does is [Host]'s.
 */
class LibraryPage(private val activity: Activity, private val ui: UiKit, private val host: Host) {
    interface Host {
        fun open(e: GameEntry)
        fun play(e: GameEntry)
        fun menu(e: GameEntry)
        fun add()
        fun openDownloads()
        fun grantAccess()
        fun restore(l: GameRemoval.Leftover)
        fun deleteFiles(l: GameRemoval.Leftover)
        /** The width of the page's content, in pixels. */
        fun width(): Int
    }

    /** What the page shows. */
    class State(
        val games: List<GameEntry>,
        val works: List<Work>,
        val leftovers: List<GameRemoval.Leftover> = emptyList(),
        val access: Boolean = true,
    )

    companion object {
        private const val KEY_LIST = "library_list"
        private const val KEY_SORT = "library_sort"
        // For as long as the launcher runs: a turned phone or a new theme makes the screen anew.
        private var filter = LibraryOrder.ALL
        private var query = ""
        private var searching = false
    }

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private fun prefs() = activity.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
    private val wide = ui.landscape
    private val match = ViewGroup.LayoutParams.MATCH_PARENT
    private val wrap = ViewGroup.LayoutParams.WRAP_CONTENT

    val view = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    private val head = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
    private val searchHost = FrameLayout(activity)
    private val notice = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    /** The large card's place. */
    private val now = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    private val chipRow = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL; gravity = Gravity.CENTER_VERTICAL }
    private val chips = HorizontalScrollView(activity).apply {
        isHorizontalScrollBarEnabled = false
        isHorizontalFadingEdgeEnabled = true
        setFadingEdgeLength(dp(20))
        addView(chipRow)
    }
    private val list = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }

    private var state = State(emptyList(), emptyList())
    private var shown = ""
    private var headShown = ""
    private var chipsShown = ""

    /** The large card, null when there is none. */
    var hero: View? = null
        private set
    val isSearching: Boolean get() = searching

    /** The views of a tile or a row of [Work] that move between rebuilds. */
    private class Moving(val bar: WorkBar, val status: TextView)
    private val moving = HashMap<String, ArrayList<Moving>>()

    init {
        view.addView(head, LinearLayout.LayoutParams(match, wrap).apply { bottomMargin = dp(if (wide) 10 else 14) })
        view.addView(searchHost)
        view.addView(notice)
        view.addView(now)
        if (!wide) view.addView(chips, LinearLayout.LayoutParams(match, wrap).apply { topMargin = dp(4); bottomMargin = dp(12) })
        view.addView(list)
    }

    private fun asList() = prefs().getBoolean(KEY_LIST, false)
    private fun sort() = LibraryOrder.sort(prefs().getString(KEY_SORT, null))

    /** Draws [s]; when nothing that is drawn changed only the bars move. */
    fun show(s: State) {
        state = s
        val key = s.games.joinToString("|") { "${it.id}:${it.name}:${it.version}:${it.exeMtime}:${it.updated}:${SteamUpdates.of(it) != null}:${it.verdict()}:${GameSizes.get(activity, it)}:${GameLibrary.played(activity, it.id)}" } +
            "#" + s.works.joinToString("|") { it.signature } + "#" + s.leftovers.joinToString("|") { "${it.dir.path}:${it.size.bytes}" } +
            "#${s.access}:${asList()}:${sort()}:$filter:$query:$searching:${host.width()}:${LauncherTheme.smallCovers(activity)}:${GameLibrary.lastGameId(activity)}"
        if (key != shown) {
            shown = key
            build()
        }
        move()
    }

    /** Back: the search is closed first. False when there was none. */
    fun back(): Boolean {
        if (!searching) return false
        closeSearch()
        return true
    }

    private fun again() = show(state)

    /** The filter [by] places further along the row of them, round at its end. False = there is nothing to choose from. */
    fun stepFilter(by: Int): Boolean {
        if (filters.size < 2) return false
        filter = filters[Math.floorMod(filters.indexOf(filter) + by, filters.size)]
        again()
        appear(list)
        return true
    }
    private var filters: List<String> = emptyList()
    val canFilter: Boolean get() = filters.size > 1 && chips.visibility == View.VISIBLE

    private fun move() {
        for (w in state.works) for (m in moving[w.key].orEmpty()) {
            m.bar.share = w.share()
            val s = w.status()
            if (m.status.text.toString() != s) m.status.text = s
        }
    }

    // ---------------------------------------------------------------- building

    private fun build() {
        moving.clear()
        val games = state.games
        val works = state.works
        val removing = works.mapNotNull { it.gameId }.toSet()
        // A game being deleted or updated shows as that work, not as itself. A further program of a game (The Long Dark's episodes
        // beside the survival game) has no tile unless the player asked for it in the game's details.
        val parts = GameLibrary.hiddenParts(activity, games)
        val byId = games.filter { it.id !in removing && it.id !in parts }.associateBy { it.id }
        val items = byId.values.map { e ->
            LibraryOrder.Item(e.id, e.name, LibraryOrder.source(e.installedBy, e.store), e.verdict() == GameEntry.Verdict.SUPPORTED,
                GameSizes.get(activity, e), GameLibrary.played(activity, e.id))
        }
        filters = LibraryOrder.filters(items)
        if (filter !in filters) filter = LibraryOrder.ALL
        val empty = games.isEmpty() && works.isEmpty()
        val sort = sort()

        buildHead(empty)
        buildSearch()
        buildChips(filters, sort, items.size)

        notice.removeAllViews()
        if (!state.access) notice.addView(noAccess(), ui.panelLp())

        now.removeAllViews()
        list.removeAllViews()
        this.hero = null
        if (empty) {
            list.addView(firstGame())
            addLeftovers()
            return
        }
        val hero = if (searching) null else LibraryOrder.hero(items.filter { byId.getValue(it.id).verdict().let { v ->
            v == GameEntry.Verdict.SUPPORTED || v == GameEntry.Verdict.TRY } }, GameLibrary.lastGameId(activity))
        if (!searching) {
            val high = heroHeight()
            if (hero != null) now.addView(heroCard(byId.getValue(hero.id), hero.played > 0, high).also { this.hero = it }, LinearLayout.LayoutParams(match, high))
        }
        (now.layoutParams as LinearLayout.LayoutParams).bottomMargin = if (now.childCount > 0) dp(12) else 0

        var picked = LibraryOrder.pick(items, filter, query, sort)
        // It is the large card already.
        if (hero != null && sort == LibraryOrder.Sort.RECENT && filter == LibraryOrder.ALL) picked = picked.filter { it.id != hero.id }
        // What is being installed, updated or deleted has its tile among the games and nothing else on this page (the owner's
        // wish; up to 0.5.56 a strip above the games said the same once more). The number on Downloads counts them.
        val at = if (filter == LibraryOrder.ALL) works.filter { LibraryOrder.passes(it.name, query) } else emptyList()
        val cells: List<Any> = at + picked.map { byId.getValue(it.id) }
        when {
            cells.isEmpty() && query.isNotBlank() -> list.addView(ui.body(str(R.string.nothing_found_for, query.trim()), Ui.MUTED, 14f)
                .apply { setPadding(dp(4), dp(10), dp(4), dp(10)) })
            asList() -> if (cells.isNotEmpty()) list.addView(ui.rows(*cells.map { if (it is GameEntry) gameRow(it) else workRow(it as Work) }.toTypedArray())
                .apply { setPadding(dp(12), dp(2), dp(10), dp(2)) }, ui.panelLp())
            else -> grid(cells)
        }
        if (!asList() && !searching && items.isNotEmpty()) list.addView(ui.body(str(R.string.hold_a_game_for_details_or), Ui.DIM, 12.5f).apply {
            gravity = Gravity.CENTER
            setPadding(0, dp(4), 0, dp(6))
        })
        if (filter == LibraryOrder.ALL && query.isBlank()) addLeftovers()
    }

    private fun buildHead(empty: Boolean) {
        val set = "$empty:$searching:${asList()}"
        if (set == headShown) return
        headShown = set
        head.removeAllViews()
        (chips.parent as? ViewGroup)?.let { if (wide) it.removeView(chips) }
        head.addView(ui.screenTitle(str(R.string.games), compact = wide), if (wide) LinearLayout.LayoutParams(wrap, wrap) else LinearLayout.LayoutParams(0, wrap, 1f))
        if (wide) head.addView(chips, LinearLayout.LayoutParams(0, wrap, 1f).apply { leftMargin = dp(16); rightMargin = dp(12) })
        // The add button stays while the first game is still being installed: the empty library's own button is not shown then.
        if (empty) return
        fun lp() = LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) }
        head.addView(ui.iconButton(if (searching) Icon.CLOSE else Icon.SEARCH, Ui.TEXT) { if (searching) closeSearch() else openSearch() }.apply {
            contentDescription = if (searching) str(R.string.close) else str(R.string.search_by_name)
        }, lp())
        // The button shows the view a tap switches to.
        val asList = asList()
        head.addView(ui.iconButton(if (asList) Icon.GAMES else Icon.LIST, Ui.TEXT) {
            prefs().edit().putBoolean(KEY_LIST, !asList).apply()
            again()
            appear(list)
        }.apply { contentDescription = str(if (asList) R.string.show_as_cards else R.string.show_as_a_list) }, lp())
        head.addView(ImageView(activity).apply {
            setImageDrawable(IconDrawable(Icon.PLUS, Ui.ON_ACCENT))
            setPadding(dp(10), dp(10), dp(10), dp(10))
            background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(22).toFloat())
            contentDescription = str(R.string.add_game)
            ui.tappable(this, 22f, Ui.ON_ACCENT)
            ui.once(this) { host.add() }
        }, lp())
    }

    private fun appear(v: View) {
        v.alpha = 0f
        v.animate().alpha(1f).setDuration(200L).start()
    }

    // ---- search

    private var field: EditText? = null

    fun openSearch() {
        if (searching) {
            field?.let { f -> f.requestFocus(); keyboard().showSoftInput(f, 0) }
            return
        }
        searching = true
        again()
        appear(searchHost)
        field?.let { f -> f.post { f.requestFocus(); keyboard().showSoftInput(f, 0) } }
    }

    private fun closeSearch() {
        field?.let { keyboard().hideSoftInputFromWindow(it.windowToken, 0) }
        searching = false
        query = ""
        again()
        appear(now)
    }

    private fun keyboard() = activity.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager

    /** The field outlives the list under it: each letter builds that anew. */
    private fun buildSearch() {
        if (searching == (field != null)) return
        searchHost.removeAllViews()
        field = null
        if (!searching) return
        val (bar, input) = ui.search(str(R.string.search_by_name), query) { q -> if (q != query) { query = q; again() } }
        field = input
        searchHost.addView(bar, FrameLayout.LayoutParams(match, dp(48)).apply { bottomMargin = dp(12) })
    }

    // ---- order and filters

    private fun sortName(s: LibraryOrder.Sort) = str(when (s) {
        LibraryOrder.Sort.RECENT -> R.string.sort_recent
        LibraryOrder.Sort.NAME -> R.string.sort_name
        LibraryOrder.Sort.SIZE -> R.string.sort_size
    })

    private fun filterName(f: String) = when (f) {
        LibraryOrder.ALL -> str(R.string.all_3)
        LibraryOrder.SUPPORTED -> str(R.string.filter_supported)
        LibraryOrder.Source.STEAM.id -> "Steam"
        LibraryOrder.Source.GOG.id -> "GOG"
        LibraryOrder.Source.EPIC.id -> "Epic"
        else -> str(R.string.filter_files)
    }

    private fun buildChips(filters: List<String>, sort: LibraryOrder.Sort, count: Int) {
        chips.visibility = if (count > 1) View.VISIBLE else if (wide) View.INVISIBLE else View.GONE
        val set = "$filters:$filter:$sort:$count"
        if (set == chipsShown) return
        chipsShown = set
        chipRow.removeAllViews()
        chipRow.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(20).toFloat())
            setPadding(dp(14), 0, dp(10), 0)
            addView(chipText(sortName(sort), Ui.TEXT))
            addView(ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.DOWN, Ui.MUTED)) }, LinearLayout.LayoutParams(dp(16), dp(16)).apply { leftMargin = dp(6) })
            contentDescription = "${str(R.string.sort_order)}: ${sortName(sort)}"
            ui.tappable(this, 20f)
            setOnClickListener {
                DropDown.show(this, LibraryOrder.Sort.entries.map { sortName(it) }, sort.ordinal) { i ->
                    prefs().edit().putString(KEY_SORT, LibraryOrder.Sort.entries[i].id).apply()
                    again()
                    appear(list)
                }
            }
        }, LinearLayout.LayoutParams(wrap, dp(40)))
        for (f in filters) {
            val on = f == filter
            chipRow.addView(chipText(filterName(f) + if (f == LibraryOrder.ALL) " · $count" else "", if (on) Ui.TEXT else Ui.MUTED).apply {
                background = RoundDrawable(if (on) Ui.ACCENT_SOFT else Ui.SURFACE, 0, 0f, dp(20).toFloat())
                setPadding(dp(14), 0, dp(14), 0)
                isSelected = on
                ui.tappable(this, 20f)
                setOnClickListener {
                    if (f == filter) return@setOnClickListener
                    filter = f
                    again()
                    appear(list)
                }
            }, LinearLayout.LayoutParams(wrap, dp(40)).apply { leftMargin = dp(8) })
        }
    }

    private fun chipText(text: String, color: Int) = TextView(activity).apply {
        this.text = text
        setTextColor(color)
        textSize = 14f
        typeface = Ui.MEDIUM
        maxLines = 1
        gravity = Gravity.CENTER_VERTICAL
    }

    // ---- the large card

    private fun heroHeight(): Int = when {
        !wide -> dp(236)
        activity.resources.configuration.smallestScreenWidthDp >= 600 -> dp(210)
        else -> dp(138)
    }

    private fun heroCard(e: GameEntry, played: Boolean, high: Int): View {
        return Covers.hero(activity, e, host.width(), high, dp(26).toFloat()).apply {
            addView(View(activity).apply {
                background = android.graphics.drawable.GradientDrawable(android.graphics.drawable.GradientDrawable.Orientation.BOTTOM_TOP,
                    intArrayOf(0xE6000000.toInt(), 0x99000000.toInt(), 0))
            }, FrameLayout.LayoutParams(match, high * 3 / 5, Gravity.BOTTOM))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(18), 0, dp(14), dp(14))
                addView(LinearLayout(activity).apply {
                    orientation = LinearLayout.VERTICAL
                    addView(TextView(activity).apply {
                        text = str(if (played) R.string.continue_text else R.string.ready_to_play)
                        setTextColor(0xD0FFFFFF.toInt())
                        textSize = 13f
                    })
                    addView(TextView(activity).apply {
                        text = e.name
                        setTextColor(0xFFFFFFFF.toInt())
                        textSize = if (wide) 20f else 23f
                        typeface = Ui.BOLD
                        maxLines = 2
                        ellipsize = android.text.TextUtils.TruncateAt.END
                        setLineSpacing(0f, 0.95f)
                    })
                }, LinearLayout.LayoutParams(0, wrap, 1f))
                addView(LinearLayout(activity).apply {
                    orientation = LinearLayout.HORIZONTAL
                    gravity = Gravity.CENTER
                    background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(27).toFloat())
                    setPadding(dp(18), 0, dp(22), 0)
                    addView(ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.PLAY, Ui.ON_ACCENT)) }, LinearLayout.LayoutParams(dp(22), dp(22)))
                    addView(TextView(activity).apply {
                        text = str(R.string.play)
                        setTextColor(Ui.ON_ACCENT)
                        textSize = 16f
                        typeface = Ui.BOLD
                        setPadding(dp(6), 0, 0, 0)
                    })
                    ui.tappable(this, 27f, Ui.ON_ACCENT)
                    ui.once(this) { host.play(e) }
                }, LinearLayout.LayoutParams(wrap, dp(if (wide) 48 else 54)).apply { leftMargin = dp(12) })
            }, FrameLayout.LayoutParams(match, wrap, Gravity.BOTTOM))
            contentDescription = e.name
            ui.tappable(this, 26f, 0xFFFFFFFF.toInt())
            tag = playAction(e)
            ui.once(this) { host.open(e) }
            setOnLongClickListener { host.menu(e); true }
        }
    }

    /** What X on a gamepad does with a game. */
    private fun playAction(e: GameEntry) = PadAction(str(R.string.play)) { host.play(e) }
    private fun cancelAction(w: Work) = w.actions.firstOrNull { it.cancels }?.let { a -> PadAction(str(R.string.cancel)) { a.run() } }

    // ---- covers

    private fun grid(cells: List<Any>) {
        val small = LauncherTheme.smallCovers(activity)
        val density = activity.resources.displayMetrics.density
        val widthDp = (host.width() / density).toInt()
        val gap = if (small) 10 else if (wide) 14 else 12
        val tablet = activity.resources.configuration.smallestScreenWidthDp >= 600
        // Upright phone: two covers across (three small ones); on its side five or so (seven); a tablet as many as fit.
        val least = when {
            tablet -> if (small) 118 else 148
            wide -> if (small) 98 else 132
            else -> if (small) 96 else 140
        }
        val across = ((widthDp + gap) / (least + gap)).coerceIn(if (small) 3 else 2, 12)
        val cell = (host.width() - dp(gap) * (across - 1)) / across
        for (rowItems in cells.chunked(across)) {
            val row = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
            for (i in 0 until across) {
                val c = rowItems.getOrNull(i)
                // An empty cell keeps the column width; height 1 (a plain View asked to wrap takes all the room there is).
                row.addView(when (c) { null -> View(activity); is GameEntry -> gameTile(c, cell, small); else -> workTile(c as Work, cell, small) },
                    LinearLayout.LayoutParams(0, if (c != null) wrap else 1, 1f).apply { if (i > 0) leftMargin = dp(gap); bottomMargin = dp(if (small) 12 else 16) })
            }
            list.addView(row)
        }
    }

    private fun tile(cover: View, name: String, line: View, small: Boolean): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        addView(cover, LinearLayout.LayoutParams(match, wrap))
        addView(TextView(activity).apply {
            text = name
            setTextColor(Ui.TEXT)
            textSize = if (small) 13.5f else 15f
            typeface = Ui.MEDIUM
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            setPadding(dp(2), dp(8), dp(2), 0)
        })
        addView(line.apply { setPadding(dp(2), dp(1), dp(2), 0) })
        ui.tappable(this, 20f)
    }

    private fun corner(gravity: Int, side: Int, margin: Int) = FrameLayout.LayoutParams(dp(side), dp(side), gravity).apply { setMargins(dp(margin), dp(margin), dp(margin), dp(margin)) }

    private fun gameTile(e: GameEntry, cell: Int, small: Boolean): View {
        val away = e.verdict() == GameEntry.Verdict.MISSING
        val cover = Covers.tile(activity, e, cell, dp(if (small) 16 else 20).toFloat()).apply {
            if (away) alpha = 0.45f
            // A press on the round button asks first (the cover is easy to touch by accident): PlayConfirm.
            else addView(ui.glassButton(Icon.PLAY, "${str(R.string.play)}: ${e.name}") { host.play(e) }, corner(Gravity.TOP or Gravity.END, 44, if (small) 4 else 8))
            if (e.isNet) addView(ImageView(activity).apply {
                setImageDrawable(IconDrawable(Icon.NETWORK, 0xFFFFFFFF.toInt()))
                setPadding(dp(5), dp(5), dp(5), dp(5))
                background = RoundDrawable(0x99000000.toInt(), 0, 0f, dp(14).toFloat())
                contentDescription = str(R.string.runs_from_a_pc)
            }, corner(Gravity.TOP or Gravity.START, 28, if (small) 6 else 10))
        }
        return tile(cover, e.name, line(e, small), small).apply {
            if (!away) tag = playAction(e)
            ui.once(this) { host.open(e) }
            setOnLongClickListener { host.menu(e); true }
        }
    }

    /** A dot in the colour of the verdict; beside it where the game is from and how large, or what is wrong with it. */
    private fun line(e: GameEntry, short: Boolean, sizeOnly: Boolean = short): View {
        val (verdict, color) = e.verdictText()
        val from = e.sourceName().ifEmpty { e.engine.ifEmpty { e.version } }
        val size = GameSizes.get(activity, e).let { if (it > 0) sizeText(it) else "" }
        val text = if (e.verdict() == GameEntry.Verdict.SUPPORTED) listOf(if (sizeOnly && size.isNotEmpty()) "" else from, size).filter { it.isNotEmpty() }.joinToString(" · ")
            else verdict
        return LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(View(activity).apply { background = RoundDrawable(color, 0, 0f, dp(4).toFloat()) }, LinearLayout.LayoutParams(dp(8), dp(8)))
            addView(TextView(activity).apply {
                val newer = SteamUpdates.of(e) != null
                this.text = if (newer) str(R.string.update_available) else text + if (e.updated) str(R.string.updated) else ""
                setTextColor(if (newer) Ui.ACCENT else Ui.MUTED)
                textSize = if (short) 12f else 13f
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
                setPadding(dp(6), 0, 0, 0)
            })
            contentDescription = "$verdict. $text" + if (SteamUpdates.of(e) != null) ". " + str(R.string.update_available) else ""
        }
    }

    private fun workColor(w: Work) = if (w.kind == Work.Kind.DELETE || w.stage == Work.Stage.FAILED) Ui.DANGER else Ui.ACCENT

    private fun status(w: Work, size: Float) = TextView(activity).apply {
        text = w.status()
        setTextColor(if (workColor(w) == Ui.DANGER) Ui.DANGER else Ui.MUTED)
        textSize = size
        maxLines = 1
        ellipsize = android.text.TextUtils.TruncateAt.END
    }

    private fun moves(w: Work, bar: WorkBar, status: TextView) { moving.getOrPut(w.key) { ArrayList() } += Moving(bar, status) }

    /** A game being installed or deleted, among the games: its cover quiet (or red) with the bar on it. */
    private fun workTile(w: Work, cell: Int, small: Boolean): View {
        val bar = WorkBar(activity, workColor(w), 0x66FFFFFF)
        val status = status(w, if (small) 12f else 13f)
        moves(w, bar, status)
        val cover = Covers.picture(activity, w.name, w.icon, w.art?.let { it.first + "_tall" to it.second }, cell, (cell * Covers.TALL).toInt(), Covers.TALL,
            dp(if (small) 16 else 20).toFloat(), 0.62f).apply {
            addView(View(activity).apply { setBackgroundColor(if (w.kind == Work.Kind.DELETE) Ui.alpha(Ui.mix(Ui.DANGER, 0xFF000000.toInt(), 0.45f), 0xB0) else 0x99000000.toInt()) },
                FrameLayout.LayoutParams(match, match))
            addView(bar, FrameLayout.LayoutParams(match, dp(6), Gravity.BOTTOM).apply { setMargins(dp(12), 0, dp(12), dp(14)) })
            w.actions.firstOrNull { it.cancels }?.let { a -> addView(ui.glassButton(a.icon, "${a.label}: ${w.name}") { a.run() }, corner(Gravity.TOP or Gravity.END, 44, if (small) 4 else 8)) }
        }
        return tile(cover, w.name, status, small).apply {
            tag = cancelAction(w)
            setOnClickListener { w.tap() }
            setOnLongClickListener { host.openDownloads(); true }
        }
    }

    // ---- the list

    private fun row(picture: View, name: String, line: View, vararg buttons: View): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(8), 0, dp(8))
        addView(picture, LinearLayout.LayoutParams(dp(52), dp(52)))
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), 0, dp(4), 0)
            addView(TextView(activity).apply {
                text = name
                setTextColor(Ui.TEXT)
                textSize = 15.5f
                typeface = Ui.MEDIUM
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
            })
            addView(line.apply { setPadding(0, dp(2), 0, 0) })
        }, LinearLayout.LayoutParams(0, wrap, 1f))
        for (b in buttons) addView(b, LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(4) })
        ui.tappable(this, 14f)
    }

    private fun gameRow(e: GameEntry): View {
        val away = e.verdict() == GameEntry.Verdict.MISSING
        val more = ui.iconButton(Icon.MORE, Ui.MUTED, filled = false) { host.menu(e) }.apply { contentDescription = str(R.string.actions_with, e.name) }
        val play = ui.iconButton(Icon.PLAY, Ui.TEXT) { host.play(e) }.apply { contentDescription = "${str(R.string.play)}: ${e.name}" }
        val picture = Covers.small(activity, e.name, GameIcons.get(activity, e.id), null, dp(52), dp(14).toFloat()).apply { if (away) alpha = 0.45f }
        return row(picture, e.name, line(e, false, sizeOnly = host.width() < dp(340)), *(if (away) arrayOf(more) else arrayOf(more, play))).apply {
            if (!away) tag = playAction(e)
            ui.once(this) { host.open(e) }
            setOnLongClickListener { host.menu(e); true }
        }
    }

    private fun workRow(w: Work): View {
        val bar = WorkBar(activity, workColor(w), Ui.SURFACE_HI)
        val status = status(w, 13f)
        moves(w, bar, status)
        val buttons = w.actions.map { a -> ui.iconButton(a.icon, Ui.TEXT, filled = false) { a.run() }.apply { contentDescription = "${a.label}: ${w.name}" } }
        return row(Covers.small(activity, w.name, w.icon, w.art, dp(52), dp(14).toFloat()), w.name, LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(status)
            addView(bar, LinearLayout.LayoutParams(match, dp(4)).apply { topMargin = dp(6) })
        }, *buttons.toTypedArray()).apply {
            setOnClickListener { w.tap() }
            setOnLongClickListener { host.openDownloads(); true }
        }
    }

    // ---- the rest of the page

    /**
     * "Not in library": folders of the games roots that hold a game the library does not list (a game removed from the
     * library whose files stayed). Each can be added back or have its files deleted; nothing is deleted by itself.
     */
    private fun addLeftovers() {
        if (state.leftovers.isEmpty()) return
        list.addView(ui.section(str(R.string.not_in_library)).apply { setPadding(dp(4), dp(14), dp(4), dp(8)) })
        val narrow = host.width() < dp(340)
        list.addView(ui.rows(*state.leftovers.map { l ->
            LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(0, dp(8), 0, dp(8))
                if (!narrow) addView(Covers.small(activity, l.name, null, null, dp(48), dp(13).toFloat()), LinearLayout.LayoutParams(dp(48), dp(48)).apply { rightMargin = dp(12) })
                addView(LinearLayout(activity).apply {
                    orientation = LinearLayout.VERTICAL
                    addView(TextView(activity).apply {
                        text = l.name
                        setTextColor(Ui.TEXT)
                        textSize = 15.5f
                        typeface = Ui.MEDIUM
                        maxLines = 1
                        ellipsize = android.text.TextUtils.TruncateAt.END
                    })
                    addView(ui.body(sizeText(l.size.bytes) + " · " + l.dir.path, Ui.MUTED, 12.5f).apply {
                        setPadding(0, dp(2), 0, 0)
                        maxLines = 2
                        ellipsize = android.text.TextUtils.TruncateAt.MIDDLE
                    })
                }, LinearLayout.LayoutParams(0, wrap, 1f))
                addView(TextView(activity).apply {
                    text = str(R.string.bring_back)
                    setTextColor(Ui.ACCENT)
                    textSize = 14.5f
                    typeface = Ui.MEDIUM
                    gravity = Gravity.CENTER
                    minimumHeight = dp(44)
                    setPadding(dp(12), 0, dp(12), 0)
                    contentDescription = "${str(R.string.add_to_library)}: ${l.name}"
                    ui.tappable(this, 14f, Ui.ACCENT)
                    ui.once(this) { host.restore(l) }
                })
                addView(ui.iconButton(Icon.TRASH, Ui.MUTED, filled = false) { host.deleteFiles(l) }.apply { contentDescription = "${str(R.string.delete_files)}: ${l.name}" })
            }
        }.toTypedArray()).apply { setPadding(dp(14), dp(2), dp(8), dp(2)) }, ui.panelLp())
        list.addView(ui.body(str(R.string.games_found_in_the_games_folder), Ui.DIM, 12.5f).apply { setPadding(dp(4), 0, dp(4), 0) })
    }

    private fun noAccess(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.DANGER_SOFT, 0, 0f, dp(22).toFloat())
        setPadding(dp(18), dp(16), dp(18), dp(18))
        addView(TextView(activity).apply {
            text = str(R.string.no_access_to_files)
            setTextColor(Ui.TEXT)
            textSize = 16f
            typeface = Ui.BOLD
        })
        addView(ui.body(str(R.string.without_it_machlator_cannot_find_games), Ui.TEXT, 13f))
        addView(ui.primary(str(R.string.grant_file_access), Ui.DANGER) { host.grantAccess() }, ui.full(View(activity), 14))
    }

    private fun firstGame(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(26).toFloat())
        setPadding(dp(24), dp(if (wide) 22 else 34), dp(24), dp(24))
        addView(ImageView(activity).apply {
            setImageDrawable(IconDrawable(Icon.GAMES, Ui.ACCENT))
            setPadding(dp(18), dp(18), dp(18), dp(18))
            background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(36).toFloat())
        }, LinearLayout.LayoutParams(dp(72), dp(72)))
        addView(TextView(activity).apply {
            text = str(R.string.add_your_first_game)
            setTextColor(Ui.TEXT)
            textSize = 20f
            typeface = Ui.BOLD
            gravity = Gravity.CENTER
            setPadding(0, dp(if (wide) 12 else 18), 0, 0)
        })
        addView(ui.body(str(R.string.first_game_note), Ui.MUTED, 14f).apply { gravity = Gravity.CENTER })
        addView(ui.primary(str(R.string.add_game)) { host.add() }, ui.full(View(activity), 20))
    }
}