package com.K1rAQu.Machlator

import android.app.Activity
import android.view.Gravity
import android.view.View
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView

/**
 * The launcher's Settings: a list of sections, each a page of its own. Upright the list is one page and a section opens
 * over it (Back returns); on its side the list stays at the left and the section stands beside it.
 */
class LauncherSettings(private val activity: Activity, private val ui: UiKit, private val sections: List<Section>) {
    /**
     * [summary]: the quiet line under the title, read again on each [refresh]. [fill] puts the section's cards on a page.
     * [settings]: the titles of what is on it, for the search.
     */
    class Section(val id: String, val icon: Icon, val title: String, val summary: () -> String, val fill: (LinearLayout) -> Unit, vararg val settings: String)

    private val wide = ui.landscape
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private val match = LinearLayout.LayoutParams.MATCH_PARENT
    private val wrap = LinearLayout.LayoutParams.WRAP_CONTENT

    /** The section on screen; null = the list (upright only). */
    var open: String? = if (wide) sections.first().id else null
        private set

    /** The section the player went to; null while a screen on its side shows the first one only because it must show one. A
     *  phone turned upright again then has the list, as before the turn. */
    var picked: String? = null
        private set

    private val host = PageHost(activity)
    private val page: ScrollView? get() = host.page as ScrollView?
    private var body: LinearLayout? = null
    private val summaries = HashMap<String, TextView>()
    private var query = ""
    private val search = ui.search(str(R.string.find_setting), "") { q -> if (q != query) { query = q; showFound() } }
    /** Where the list of sections stands; the search puts what it found in its place. */
    private val listHost = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    private val side: SectionSide? = if (wide) SectionSide(activity, sections.map { row(it, small = true) }) else null
    private val sideScroll: ScrollView? = side?.let { list ->
        PageScroll(activity).apply {
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(8), dp(12), dp(8), dp(12))
                addView(ui.screenTitle(str(R.string.settings), "", compact = true).apply { setPadding(dp(10), 0, 0, dp(8)) })
                addView(search.first, LinearLayout.LayoutParams(match, dp(44)).apply { setMargins(dp(4), 0, dp(4), dp(8)) })
                listHost.addView(list, LinearLayout.LayoutParams(match, wrap))
                addView(listHost, LinearLayout.LayoutParams(match, wrap))
            })
        }
    }

    /** Room kept free under the last card: the system's navigation bar and, upright, the bar of destinations. */
    var bottomRoom = 0
        set(v) {
            if (field == v) return
            field = v
            page?.setPadding(0, 0, 0, v)
            sideScroll?.setPadding(0, 0, 0, v)
        }

    val view: View = if (sideScroll == null) host else LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        addView(sideScroll, LinearLayout.LayoutParams(sideWidth(), match))
        addView(View(activity).apply { setBackgroundColor(Ui.LINE) }, LinearLayout.LayoutParams(dp(1).coerceAtLeast(1), match))
        addView(host, LinearLayout.LayoutParams(0, match, 1f))
    }

    private fun sideWidth(): Int = dp(if (activity.resources.configuration.smallestScreenWidthDp >= 600) 340 else 280)

    /** Width the cards of a section have beside the list (landscape), in pixels. */
    fun contentWidth(pageWidth: Int): Int = if (wide) pageWidth - sideWidth() else pageWidth

    private fun row(s: Section, small: Boolean): View =
        SectionRow(activity, ui, s.icon, s.title, small) { show(s.id, animate = true) }.also { summaries[s.id] = it.summary }

    /** Opens [id] (null = the list; on its side the first section). An unknown one is taken as null. */
    fun show(id: String?, animate: Boolean) {
        val to = sections.firstOrNull { it.id == id }?.id ?: if (wide) sections.first().id else null
        clearSearch()
        picked = if (id == null) null else to
        if (page != null && to == open) return
        val before = sections.indexOfFirst { it.id == open }
        val after = sections.indexOfFirst { it.id == to }
        open = to
        side?.mark(after)
        val dir = if (after >= before) 1 else -1
        host.swap(build(to), if (wide || !animate) 0 else dp(30) * dir, if (wide && animate) dp(20) * dir else 0, animate)
    }

    /** Back: from a section to the list. False when there is nothing to go back to here. */
    fun back(): Boolean {
        if (query.isNotEmpty()) {
            clearSearch()
            return true
        }
        if (wide || open == null) return false
        show(null, animate = true)
        return true
    }

    /** What is shown is read again (a setting changed elsewhere, a driver installed); the place on the page stays. */
    fun refresh() {
        if (page == null) {
            show(picked, animate = false)
            return
        }
        val col = body
        if (open != null && col != null) {
            col.removeAllViews()
            fill(col, open)
        }
        refreshSummaries()
    }

    fun refreshSummaries() {
        for (s in sections) summaries[s.id]?.text = s.summary()
    }

    // ---- search

    /** The field to type into, null while a section covers it. */
    val searchField: EditText? get() = search.second.takeIf { it.isAttachedToWindow }

    fun openSearch() {
        val f = searchField ?: return
        f.requestFocus()
        activity.getSystemService(InputMethodManager::class.java)?.showSoftInput(f, 0)
    }

    /** The list at the left, on its side only. */
    val sideList: View? get() = side

    private fun clearSearch() {
        val f = search.second
        if (f.hasFocus()) {
            activity.getSystemService(InputMethodManager::class.java)?.hideSoftInputFromWindow(f.windowToken, 0)
            f.clearFocus()
        }
        if (query.isNotEmpty()) f.setText("")  // comes back through [showFound]
    }

    fun find(text: String) = search.second.setText(text)

    /** What is typed in the search. */
    val words: String get() = query

    private fun showFound() {
        listHost.removeAllViews()
        val q = query.trim().lowercase()
        if (q.isEmpty()) {
            listHost.addView(side ?: list(), LinearLayout.LayoutParams(match, wrap))
            refreshSummaries()
            return
        }
        // A section by its own name, then every setting whose name has the words, under its section's name.
        val found = sections.flatMap { s ->
            (if (s.title.lowercase().contains(q)) listOf(s to "") else emptyList()) + s.settings.filter { it.lowercase().contains(q) }.map { s to it }
        }
        if (found.isEmpty()) {
            listHost.addView(ui.body(str(R.string.nothing_found_for, query.trim()), Ui.MUTED, 14f).apply {
                gravity = Gravity.CENTER
                setPadding(dp(12), dp(28), dp(12), dp(28))
            }, LinearLayout.LayoutParams(match, wrap))
            return
        }
        listHost.addView(card(found.map { (s, setting) ->
            SectionRow(activity, ui, s.icon, setting.ifEmpty { s.title }, small = wide) {
                show(s.id, animate = true)
                if (setting.isNotEmpty()) pointAt(setting)
            }.apply { summary.text = if (setting.isEmpty()) s.summary() else s.title }
        }), LinearLayout.LayoutParams(match, wrap))
    }

    /** Brings the setting called [title] into sight and marks it for a moment. */
    private fun pointAt(title: String) {
        val scroll = page ?: return
        scroll.post {
            val at = textCalled(scroll, title) ?: return@post
            // The whole row it stands in: up to the card that holds the rows.
            var row: View = at
            while (row !== scroll) {
                val up = row.parent as? View ?: break
                if (up === body || up.background != null || up === scroll) break
                row = up
            }
            val r = android.graphics.Rect()
            row.getDrawingRect(r)
            scroll.offsetDescendantRectToMyCoords(row, r)
            scroll.smoothScrollTo(0, (r.top - dp(90)).coerceAtLeast(0))
            val was = row.foreground
            val mark = android.graphics.drawable.ColorDrawable(Ui.ACCENT_SOFT)
            row.foreground = mark
            android.animation.ObjectAnimator.ofInt(mark, "alpha", mark.alpha, 0).apply {
                duration = 1400L
                addListener(object : android.animation.AnimatorListenerAdapter() {
                    override fun onAnimationEnd(a: android.animation.Animator) { row.foreground = was }
                })
                start()
            }
        }
    }

    private fun textCalled(v: View, title: String): View? {
        if (v is TextView && v.text?.toString() == title) return v
        if (v is android.view.ViewGroup) for (i in 0 until v.childCount) textCalled(v.getChildAt(i), title)?.let { return it }
        return null
    }

    var scroll: Int
        get() = page?.scrollY ?: 0
        set(v) { page?.let { p -> p.post { p.scrollTo(0, v) } } }

    private fun build(id: String?): ScrollView {
        val col = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            if (wide) setPadding(dp(18), dp(14), dp(18), dp(16)) else setPadding(dp(16), dp(18), dp(16), dp(20))
        }
        body = col
        fill(col, id)
        refreshSummaries()
        return PageScroll(activity).apply {
            setPadding(0, 0, 0, bottomRoom)
            addView(col)
        }
    }

    /** One view for all the pages it stands on in turn. */
    private fun alone(v: View): View = v.also { (it.parent as? android.view.ViewGroup)?.removeView(it) }

    /** Rows one under another on a card (beside the page, in the list at the left, without one). */
    private fun card(rows: List<View>): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        if (!wide) background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22).toFloat())
        rows.forEachIndexed { i, r ->
            if (i > 0 && !wide) addView(View(activity).apply { setBackgroundColor(Ui.LINE) },
                LinearLayout.LayoutParams(match, dp(1).coerceAtLeast(1)).apply { leftMargin = dp(70); rightMargin = dp(16) })
            addView(r)
        }
    }

    private fun list(): View = card(sections.map { row(it, small = false) })

    private fun fill(col: LinearLayout, id: String?) {
        val s = sections.firstOrNull { it.id == id }
        if (s == null) {
            col.addView(ui.screenTitle(str(R.string.settings)).apply { setPadding(dp(4), 0, 0, dp(14)) })
            col.addView(alone(search.first), LinearLayout.LayoutParams(match, dp(48)).apply { bottomMargin = dp(14) })
            col.addView(alone(listHost), LinearLayout.LayoutParams(match, wrap))
            showFound()
            return
        }
        col.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, 0, 0, dp(if (wide) 8 else 12))
            if (!wide) addView(ui.iconButton(Icon.BACK, Ui.TEXT, filled = false) { back() }.apply {
                contentDescription = str(R.string.back)
                (layoutParams as LinearLayout.LayoutParams).apply { leftMargin = -dp(8); rightMargin = dp(4) }
            })
            addView(TextView(activity).apply {
                text = s.title
                setTextColor(Ui.TEXT)
                textSize = if (wide) 18f else 22f
                typeface = Ui.BOLD
            })
        })
        s.fill(col)
    }
}

/** Settings, Appearance: the theme, the accent, the size of the covers, the rotation. */
class AppearancePage(private val activity: Activity, private val ui: UiKit, private val onChanged: () -> Unit) {
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private val match = LinearLayout.LayoutParams.MATCH_PARENT
    private val wrap = LinearLayout.LayoutParams.WRAP_CONTENT

    fun summary(): String = str(LauncherTheme.BASES.first { it.first == LauncherTheme.base(activity) }.second) + " · " +
        str(LauncherTheme.accent(activity).label)

    fun fill(col: LinearLayout) {
        col.addView(ui.section(str(R.string.theme), first = true))
        val base = LauncherTheme.base(activity)
        val bases = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
        LauncherTheme.BASES.forEachIndexed { i, (id, label) ->
            bases.addView(basePreview(id, str(label), id == base), LinearLayout.LayoutParams(0, wrap, 1f).apply { if (i > 0) leftMargin = dp(8) })
        }
        col.addView(ui.panel().apply { addView(bases) }, ui.panelLp())

        col.addView(ui.section(str(R.string.accent_color)))
        val now = LauncherTheme.accent(activity)
        val dots = ui.panel()
        // Three across on a narrow phone: with four the longer names broke in the middle of a word.
        val across = if (activity.resources.configuration.screenWidthDp < 360) 3 else 4
        Accent.entries.chunked(across).forEachIndexed { r, line ->
            dots.addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                for (a in line) addView(accentDot(a, a == now), LinearLayout.LayoutParams(0, wrap, 1f))
                repeat(across - line.size) { addView(View(activity), LinearLayout.LayoutParams(0, 1, 1f)) }
            }, LinearLayout.LayoutParams(match, wrap).apply { if (r > 0) topMargin = dp(14) })
        }
        col.addView(dots, ui.panelLp())

        col.addView(ui.rows(
            ui.choice(str(R.string.screen_rotation), str(R.string.rotation_note),
                listOf(str(R.string.rotation_auto), str(R.string.rotation_portrait), str(R.string.rotation_landscape)),
                LauncherTheme.rotation(activity), usual = LauncherTheme.ROTATE_AUTO) { i ->
                LauncherTheme.setRotation(activity, i)
                LauncherTheme.rotate(activity)
            }.first,
            ui.choice(str(R.string.cover_size), str(R.string.covers_note), listOf(str(R.string.covers_large), str(R.string.covers_small)),
                if (LauncherTheme.smallCovers(activity)) 1 else 0, usual = 0) { i -> LauncherTheme.setSmallCovers(activity, i == 1) }.first,
            ui.choice(str(R.string.bottom_menu), str(R.string.bottom_menu_note), listOf(str(R.string.menu_floating), str(R.string.menu_fixed)),
                if (LauncherTheme.navFixed(activity)) 1 else 0, usual = 0) { i ->
                if (LauncherTheme.navFixed(activity) != (i == 1)) { LauncherTheme.setNavFixed(activity, i == 1); onChanged() }
            }.first,
            ui.toggle(str(R.string.game_color), str(R.string.game_color_note), LauncherTheme.gameColor(activity)) {
                LauncherTheme.setGameColor(activity, it)
            }.first,
        ), ui.panelLp())
        col.addView(ui.body(str(R.string.theme_note), Ui.MUTED, 13f).apply { setPadding(dp(4), 0, dp(4), 0) })
    }

    /** A small picture of the look: its background, a line of text, a card and a button. */
    private fun basePreview(id: String, label: String, on: Boolean): View {
        val accent = LauncherTheme.accent(activity)
        val dark = Palette.dark(accent.color(activity, false))
        val black = Palette.black(accent.color(activity, false))
        val light = Palette.light(accent.color(activity, true))
        fun lines(p: Palette) = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(p.bg)
            setPadding(dp(8), dp(10), dp(8), 0)
            for ((color, share) in listOf(p.muted to 0.6f, p.surfaceHi to 1f, p.accent to 0.45f)) addView(LinearLayout(activity).apply {
                addView(View(activity).apply { background = RoundDrawable(color, 0, 0f, dp(5).toFloat()) }, LinearLayout.LayoutParams(0, dp(9), share))
                if (share < 1f) addView(View(activity), LinearLayout.LayoutParams(0, dp(9), 1f - share))
            }, LinearLayout.LayoutParams(match, wrap).apply { bottomMargin = dp(7) })
        }
        val picture = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            when (id) {
                LauncherTheme.DARK -> addView(lines(dark), LinearLayout.LayoutParams(0, match, 1f))
                LauncherTheme.BLACK -> addView(lines(black), LinearLayout.LayoutParams(0, match, 1f))
                LauncherTheme.LIGHT -> addView(lines(light), LinearLayout.LayoutParams(0, match, 1f))
                else -> {
                    addView(lines(light), LinearLayout.LayoutParams(0, match, 1f))
                    addView(lines(dark), LinearLayout.LayoutParams(0, match, 1f))
                }
            }
            outlineProvider = object : android.view.ViewOutlineProvider() {
                override fun getOutline(view: View, outline: android.graphics.Outline) = outline.setRoundRect(0, 0, view.width, view.height, dp(14).toFloat())
            }
            clipToOutline = true
        }
        return option(label, on) {
            addView(FrameLayout(activity).apply {
                setPadding(dp(3), dp(3), dp(3), dp(3))
                background = RoundDrawable(0, if (on) Ui.ACCENT else Ui.LINE, dp(2).toFloat(), dp(17).toFloat())
                addView(picture, FrameLayout.LayoutParams(match, match))
            }, LinearLayout.LayoutParams(match, dp(84)))
        }.apply {
            setOnClickListener { if (!on) { LauncherTheme.setBase(activity, id); onChanged() } }
        }
    }

    private fun accentDot(a: Accent, on: Boolean): View = option(str(a.label), on) {
        addView(FrameLayout(activity).apply {
            setPadding(dp(4), dp(4), dp(4), dp(4))
            background = RoundDrawable(0, if (on) Ui.TEXT else 0, if (on) dp(2).toFloat() else 0f, dp(24).toFloat())
            val c = a.color(activity, Ui.palette.light)
            addView(ImageView(activity).apply {
                background = RoundDrawable(c, 0, 0f, dp(20).toFloat())
                if (on) {
                    setImageDrawable(IconDrawable(Icon.CHECK, Ui.onColor(c)))
                    setPadding(dp(9), dp(9), dp(9), dp(9))
                }
            }, FrameLayout.LayoutParams(match, match))
        }, LinearLayout.LayoutParams(dp(46), dp(46)))
    }.apply {
        setOnClickListener { if (!on) { LauncherTheme.setAccent(activity, a); onChanged() } }
    }

    private fun option(label: String, on: Boolean, picture: LinearLayout.() -> Unit): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        picture()
        addView(TextView(activity).apply {
            text = label
            textSize = 12.5f
            gravity = Gravity.CENTER
            maxLines = 2
            typeface = if (on) Ui.MEDIUM else Ui.REGULAR
            setTextColor(if (on) Ui.TEXT else Ui.MUTED)
            setPadding(0, dp(6), 0, 0)
        }, LinearLayout.LayoutParams(match, wrap))
        contentDescription = label
        isSelected = on
        ui.tappable(this, 14f)
    }
}
