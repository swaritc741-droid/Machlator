package com.K1rAQu.Machlator

import android.animation.ObjectAnimator
import android.app.Activity
import android.app.AlertDialog
import android.graphics.drawable.ColorDrawable
import android.graphics.drawable.GradientDrawable
import android.text.SpannableString
import android.text.Spanned
import android.text.style.ForegroundColorSpan
import android.text.style.RelativeSizeSpan
import android.transition.AutoTransition
import android.transition.TransitionManager
import android.transition.TransitionSet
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
 * A game's page: its picture, a search over its settings, what the player changed, the sections and "Play". Upright a section
 * opens over the first page; on its side the sections stay at the left with the open one beside them. What the settings are
 * is [GameSettingsList]'s; here they are drawn, and after each change everything that depends on it follows at once.
 */
class GameHome(private val activity: Activity, private val ui: UiKit, private val game: GameEntry, private val options: GameOptions,
               private val sections: List<Section>, private val host: Host) {
    /** [parts]: what the section is set to, in a few words each. */
    class Section(val id: String, val icon: Icon, val title: String, val parts: () -> List<String>)

    /** Why the game cannot start, or - not [blocks] - something about it: a tap does [run]; [hint] says what that is ("" = nothing). */
    class Notice(val title: String, val detail: String, val hint: String, val blocks: Boolean = true, val run: () -> Unit)

    interface Host {
        fun save()
        fun play()
        fun back()
        fun menu()
        fun notice(): Notice?
        /** Two short lines beside "Play"; true = the second one is a warning. */
        fun quick(): Triple<String, String, Boolean>
    }

    private val wide = ui.landscape
    private val density = activity.resources.displayMetrics.density
    private fun dp(v: Int): Int = (v * density).toInt()
    private val match = LinearLayout.LayoutParams.MATCH_PARENT
    private val wrap = LinearLayout.LayoutParams.WRAP_CONTENT
    private val names = sections.map { it.id to it.title }
    private val tablet = activity.resources.configuration.smallestScreenWidthDp >= 600
    /** A phone on its side: the picture must not take the sections' place. */
    private val low = wide && activity.resources.configuration.screenHeightDp < 520

    /** The section on screen; null = the first page (upright only). */
    var open: String? = if (wide) sections.first().id else null
        private set

    /** The section the player went to; null while a screen on its side shows the first one only because it must show one. A
     *  phone turned upright again then has the first page, as before the turn. */
    var picked: String? = null
        private set
    private var query = ""

    private val stage = PageHost(activity)
    private val page: ScrollView? get() = stage.page as ScrollView?
    /** What a change of the search or of a setting fills anew: the page itself, or on the first page what is under the search. */
    private var body = LinearLayout(activity)
    private val cards = ArrayList<Card>()
    private val summaries = HashMap<String, TextView>()
    private var changedBox: LinearLayout? = null
    private var changedShown = ""
    private var allChanged = false
    private var bottomRoom = 0

    private val noticeBox = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    private var noticeShown = ""
    private val quickTop = quickLine(Ui.TEXT, 14f)
    private val quickFoot = quickLine(Ui.MUTED, 12.5f)
    val playButton = ui.primary(str(R.string.play)) { host.play() }
    private val search = ui.search(str(R.string.find_setting), "") { q -> if (q != query) { query = q; searched() } }
    private val searchView = search.first
    private val searchField = search.second
    private val side: SectionSide? = if (wide) SectionSide(activity, sections.map { row(it, small = true) }) else null
    private val bar = if (wide) playFoot() else playBar()
    val view: LinearLayout = if (wide) wideView() else LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        addView(stage, LinearLayout.LayoutParams(match, 0, 1f))
        addView(bar, LinearLayout.LayoutParams(match, wrap))
    }

    init {
        // No field takes the focus, and the cursor with it, by itself when the page opens ([PadNav] keeps it after that).
        view.isFocusableInTouchMode = true
        view.descendantFocusability = android.view.ViewGroup.FOCUS_BEFORE_DESCENDANTS
    }

    // ---- the frame

    private fun quickLine(color: Int, size: Float) = TextView(activity).apply {
        setTextColor(color)
        textSize = size
        maxLines = 1
        ellipsize = android.text.TextUtils.TruncateAt.END
        if (color == Ui.TEXT) typeface = Ui.MEDIUM
    }

    private fun line() = View(activity).apply { setBackgroundColor(Ui.LINE) }
    private val hair = dp(1).coerceAtLeast(1)

    private fun playBar() = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        addView(line(), LinearLayout.LayoutParams(match, hair))
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(20), dp(10), dp(16), dp(10))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(quickTop)
                addView(quickFoot)
            }, LinearLayout.LayoutParams(0, wrap, 0.42f))
            addView(playButton, LinearLayout.LayoutParams(0, wrap, 0.58f).apply { leftMargin = dp(12) })
        })
    }

    private fun playFoot() = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        addView(line(), LinearLayout.LayoutParams(match, hair))
        addView(playButton, LinearLayout.LayoutParams(match, wrap).apply { dp(if (low) 6 else 10).let { setMargins(dp(14), it, dp(14), it) } })
    }

    private fun wideView() = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        val width = dp(if (tablet) 360 else 300)
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(ScrollView(activity).apply {
                isVerticalScrollBarEnabled = false
                addView(LinearLayout(activity).apply {
                    orientation = LinearLayout.VERTICAL
                    addView(header(width, dp(if (tablet) 190 else if (low) 104 else 132), if (low) 18f else 20f))
                    addView(noticeBox, LinearLayout.LayoutParams(match, wrap).apply { setMargins(dp(12), dp(10), dp(12), 0) })
                    addView(side, LinearLayout.LayoutParams(match, wrap).apply { setMargins(dp(8), dp(if (low) 4 else 8), dp(8), dp(10)) })
                })
            }, LinearLayout.LayoutParams(match, 0, 1f))
            addView(bar, LinearLayout.LayoutParams(match, wrap))
        }, LinearLayout.LayoutParams(width, match))
        addView(line(), LinearLayout.LayoutParams(hair, match))
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(searchView, LinearLayout.LayoutParams(match, dp(46)).apply { setMargins(dp(18), dp(12), dp(18), 0) })
            addView(stage, LinearLayout.LayoutParams(match, 0, 1f))
        }, LinearLayout.LayoutParams(0, match, 1f))
    }

    /** The game's picture running out into the background, its name and what it is over the end of it. */
    private fun header(width: Int, height: Int, nameSize: Float): View {
        val pad = dp(if (wide) 16 else 20)
        val art = FrameLayout(activity).apply {
            addView(Covers.hero(activity, game, width, height, 0f), FrameLayout.LayoutParams(match, match))
            addView(View(activity).apply {
                background = GradientDrawable(GradientDrawable.Orientation.TOP_BOTTOM, intArrayOf(Ui.alpha(Ui.BG, 0), Ui.alpha(Ui.BG, 0x30), Ui.BG))
            }, FrameLayout.LayoutParams(match, match))
            fun corner(v: View, side: Int) = addView(v, FrameLayout.LayoutParams(dp(44), dp(44), Gravity.TOP or side).apply {
                topMargin = dp(if (wide) 12 else 16); leftMargin = dp(14); rightMargin = dp(14)
            })
            corner(ui.glassButton(Icon.BACK, str(R.string.library)) { host.back() }, Gravity.START)
            corner(ui.glassButton(Icon.MORE, str(R.string.actions_with, game.name)) { host.menu() }, Gravity.END)
        }
        val (verdict, color) = game.verdictText()
        val about = listOf(verdict, game.sourceName().ifEmpty { game.engine }, GameSizes.get(activity, game).let { if (it > 0) sizeText(it) else "" })
        return LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(art, LinearLayout.LayoutParams(match, height))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(pad, 0, pad, 0)
                addView(TextView(activity).apply {
                    text = game.name
                    setTextColor(Ui.TEXT)
                    textSize = nameSize
                    typeface = Ui.BOLD
                    maxLines = if (low) 1 else 2
                    ellipsize = android.text.TextUtils.TruncateAt.END
                })
                addView(LinearLayout(activity).apply {
                    orientation = LinearLayout.HORIZONTAL
                    gravity = Gravity.CENTER_VERTICAL
                    setPadding(0, dp(if (low) 1 else 3), 0, 0)
                    addView(View(activity).apply { background = RoundDrawable(color, 0, 0f, dp(4).toFloat()) }, LinearLayout.LayoutParams(dp(8), dp(8)))
                    addView(TextView(activity).apply {
                        text = about.filter { it.isNotEmpty() }.joinToString(" · ")
                        setTextColor(Ui.MUTED)
                        textSize = if (wide) 13f else 14f
                        maxLines = 1
                        ellipsize = android.text.TextUtils.TruncateAt.END
                        setPadding(dp(7), 0, 0, 0)
                    })
                })
            }, LinearLayout.LayoutParams(match, wrap).apply { topMargin = -dp(if (low) 28 else if (wide) 34 else 56) })
        }
    }

    /** [bottom]: the system's bar at the lower edge; [keyboard]: the height of the keyboard, 0 = not there. */
    fun insets(bottom: Int, keyboard: Int) {
        val typing = keyboard > bottom
        view.setPadding(0, 0, 0, if (typing) keyboard else 0)
        bar.visibility = if (typing) View.GONE else View.VISIBLE
        bar.setPadding(0, 0, 0, if (typing) 0 else bottom)
        bottomRoom = if (wide && !typing) bottom else 0
        page?.setPadding(0, 0, 0, bottomRoom)
    }

    // ---- moving about

    private fun row(s: Section, small: Boolean): View =
        SectionRow(activity, ui, s.icon, s.title, small) { hideKeyboard(); clearSearch(); show(s.id, animate = true) }.also { summaries[s.id] = it.summary }

    /** Opens [id] (null = the first page; on its side the first section). An unknown one is taken as null. */
    fun show(id: String?, animate: Boolean) {
        val to = sections.firstOrNull { it.id == id }?.id ?: if (wide) sections.first().id else null
        picked = if (id == null) null else to
        if (page != null && to == open && query.isEmpty() && !resultsShown) return
        val before = sections.indexOfFirst { it.id == open }
        val after = sections.indexOfFirst { it.id == to }
        open = to
        side?.mark(after)
        wanted = -1
        val dir = if (after >= before) 1 else -1
        stage.swap(build(), if (wide || !animate) 0 else dp(30) * dir, if (wide && animate) dp(20) * dir else 0, animate)
    }

    /** This page takes the place of [was], made before the phone was turned and still on the screen: its section, its search, its place and the cursor. */
    fun takeOver(was: GameHome) {
        val typing = was.view.findFocus() as? EditText
        val cursor = typing?.selectionStart ?: 0
        val option = typing?.let { f -> was.cards.firstNotNullOfOrNull { it.around(f) } }
        allChanged = was.allChanged
        // Upright what a search found stands on the first page.
        show(if (was.resultsShown && !wide) null else was.picked, animate = false)
        if (was.picked == was.open) scroll = was.scroll
        if (was.query.isNotEmpty()) find(was.query)
        view.post {
            val field = if (typing == null) return@post else if (typing === was.searchField) searchField
                else cards.firstNotNullOfOrNull { c -> option?.let { c.holder(it) } }?.let { fieldIn(it) }
            if (field == null || !field.isAttachedToWindow) return@post
            field.requestFocus()
            field.setSelection(cursor.coerceIn(0, field.text.length))
            activity.getSystemService(InputMethodManager::class.java)?.showSoftInput(field, 0)
        }
    }

    private fun fieldIn(v: View): EditText? {
        if (v is EditText) return v
        if (v is android.view.ViewGroup) for (i in 0 until v.childCount) fieldIn(v.getChildAt(i))?.let { return it }
        return null
    }

    /** Opens the section [o] stands in, with it in sight. */
    private fun showOption(o: GameOption) {
        hideKeyboard()
        clearSearch()
        show(o.section, animate = true)
        val row = cards.firstNotNullOfOrNull { it.holder(o.id) } ?: return
        val scroll = page ?: return
        scroll.post {
            val at = android.graphics.Rect()
            row.getDrawingRect(at)
            scroll.offsetDescendantRectToMyCoords(row, at)
            scroll.smoothScrollTo(0, (at.top - dp(90)).coerceAtLeast(0))
            val mark = ColorDrawable(Ui.ACCENT_SOFT)
            row.foreground = mark
            ObjectAnimator.ofInt(mark, "alpha", mark.alpha, 0).setDuration(1400L).start()
        }
    }

    /** Back: from the search, then from a section to the first page. False when there is nothing to go back to here. */
    fun back(): Boolean {
        if (query.isNotEmpty() && (wide || open == null)) {
            hideKeyboard()
            clearSearch()
            if (wide) show(picked, animate = false)
            return true
        }
        if (wide || open == null) return false
        hideKeyboard()
        show(null, animate = true)
        return true
    }

    /** The list of sections beside the page, on its side only. */
    val sideList: View? get() = side

    /** The section [by] places further on; from the first page of a phone held upright, the first or the last one. */
    fun step(by: Int) {
        val at = sections.indexOfFirst { it.id == open }
        val to = if (at < 0) (if (by > 0) 0 else sections.size - 1) else at + by
        if (to !in sections.indices) return
        hideKeyboard()
        clearSearch()
        show(sections[to].id, animate = true)
    }

    /** Puts the cursor into the search; on a phone held upright it stands on the first page. */
    fun openSearch() {
        if (!wide && open != null) show(null, animate = true)
        searchField.post {
            searchField.requestFocus()
            activity.getSystemService(InputMethodManager::class.java)?.showSoftInput(searchField, 0)
        }
    }

    private fun hideKeyboard() {
        val focused = view.findFocus() ?: return
        activity.getSystemService(InputMethodManager::class.java)?.hideSoftInputFromWindow(focused.windowToken, 0)
        focused.clearFocus()
    }

    // ---- search

    private var resultsShown = false

    private fun clearSearch() {
        if (query.isEmpty()) return
        searchField.setText("")  // comes back through [searched]
    }

    private fun searched() {
        if (wide) {
            val was = resultsShown
            if (query.isEmpty() && !was) return
            if (was && query.isNotEmpty()) refill() else stage.swap(build(), 0, 0, animate = false)
        } else if (open == null) {
            refill()
            page?.let { p -> if (query.isNotEmpty()) p.post { wanted = -1; p.smoothScrollTo(0, (searchView.top - dp(10)).coerceAtLeast(0)) } }
        }
    }

    fun find(text: String) = searchField.setText(text)

    private fun fillResults(col: LinearLayout) {
        val found = options.find(query, names)
        if (found.isEmpty()) {
            col.addView(ui.body(str(R.string.nothing_found_for, query.trim()), Ui.MUTED, 15f).apply {
                gravity = Gravity.CENTER
                setPadding(dp(16), dp(36), dp(16), dp(36))
            })
            return
        }
        found.forEachIndexed { i, (name, list) -> cards += Card(name, list, col, first = i == 0, found = true) }
    }

    // ---- pages

    private fun build(): ScrollView {
        val scroll = PageScroll(activity).apply { setPadding(0, 0, 0, bottomRoom) }
        body = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            if (wide) setPadding(dp(18), dp(10), dp(18), dp(16)) else setPadding(dp(16), if (open == null) 0 else dp(18), dp(16), dp(20))
        }
        if (!wide && open == null) {
            scroll.addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                val width = activity.resources.displayMetrics.widthPixels
                addView(header(width, dp(if (activity.resources.configuration.screenHeightDp < 700) 220 else 300), 30f))
                addView(alone(noticeBox), LinearLayout.LayoutParams(match, wrap).apply { setMargins(dp(16), dp(14), dp(16), 0) })
                addView(alone(searchView), LinearLayout.LayoutParams(match, dp(48)).apply { setMargins(dp(16), dp(4), dp(16), dp(16)) })
                addView(body, LinearLayout.LayoutParams(match, wrap))
            })
        } else scroll.addView(body)
        fill()
        return scroll
    }

    /** One view for all the pages it stands on in turn. */
    private fun alone(v: View): View = v.also { (it.parent as? android.view.ViewGroup)?.removeView(it) }

    /** What is under the search (or the whole section) anew, the place on the page kept. */
    private fun refill() {
        val y = scroll
        fill()
        scroll = y
    }

    private fun fill() {
        body.removeAllViews()
        cards.clear()
        changedBox = null
        changedShown = ""
        resultsShown = query.isNotEmpty() && (wide || open == null)
        val s = sections.firstOrNull { it.id == open }
        when {
            resultsShown -> fillResults(body)
            s == null -> fillFirst(body)
            else -> fillSection(body, s)
        }
        update(animate = false)
    }

    private fun addChanged(col: LinearLayout) {
        changedBox = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        col.addView(changedBox, LinearLayout.LayoutParams(match, wrap))
    }

    private fun fillFirst(col: LinearLayout) {
        addChanged(col)
        col.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22).toFloat())
            sections.forEachIndexed { i, x ->
                if (i > 0) addView(line(), LinearLayout.LayoutParams(match, hair).apply { leftMargin = dp(70); rightMargin = dp(16) })
                addView(row(x, small = false))
            }
        }, LinearLayout.LayoutParams(match, wrap))
    }

    private fun fillSection(col: LinearLayout, s: Section) {
        if (!wide) col.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, 0, 0, dp(8))
            addView(ui.iconButton(Icon.BACK, Ui.TEXT, filled = false) { back() }.apply {
                contentDescription = str(R.string.back)
                (layoutParams as LinearLayout.LayoutParams).apply { leftMargin = -dp(8); rightMargin = dp(4) }
            })
            addView(TextView(activity).apply {
                text = s.title
                setTextColor(Ui.TEXT)
                textSize = 22f
                typeface = Ui.BOLD
            })
        })
        if (wide && s === sections.first()) addChanged(col)
        options.groups(s.id).forEachIndexed { i, (name, list) -> cards += Card(if (name == s.title) "" else name, list, col, first = i == 0 && changedBox == null, found = false) }
    }

    /** A place asked for before the page was laid out; -1 = none. A page filled anew meanwhile keeps to it. */
    private var wanted = -1
    var scroll: Int
        get() = if (wanted >= 0) wanted else page?.scrollY ?: 0
        set(v) {
            wanted = v
            page?.let { p -> p.post { if (wanted >= 0) p.scrollTo(0, wanted); wanted = -1 } }
        }

    // ---- what changed

    /** A setting was changed here: saved, and everything that depends on it follows. */
    private fun touched() {
        host.save()
        update()
    }

    /** All that is shown is read again. */
    fun update(animate: Boolean = true) {
        if (animate && view.isAttachedToWindow && cards.any { it.moves() }) TransitionManager.beginDelayedTransition(body,
            AutoTransition().apply { ordering = TransitionSet.ORDERING_TOGETHER; duration = 200L })
        for (c in cards) c.sync()
        for (s in sections) {
            val n = options.changedIn(s.id)
            summaries[s.id]?.text = (listOf(if (n > 0) str(R.string.changed_n, n) else "") + s.parts()).filter { it.isNotEmpty() }.joinToString(" · ")
        }
        fillChanged()
        val (top, foot, warns) = host.quick()
        quickTop.text = top
        quickFoot.text = foot
        quickFoot.setTextColor(if (warns) Ui.WARN else Ui.MUTED)
        fillNotice()
    }

    /** The page is built anew where it stands (the game or another screen may have changed anything). */
    fun refresh() {
        if (page == null) show(picked, animate = false) else refill()
    }

    private fun fillNotice() {
        val n = host.notice()
        playButton.alpha = if (n != null && n.blocks) 0.4f else 1f
        val now = n?.let { "${it.title}\n${it.detail}\n${it.hint}" } ?: ""
        if (now == noticeShown) return
        noticeShown = now
        noticeBox.removeAllViews()
        noticeBox.setOnClickListener(null)
        noticeBox.isClickable = false
        if (n == null) return
        noticeBox.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(if (n.blocks) Ui.DANGER_SOFT else Ui.ACCENT_SOFT, 0, 0f, dp(18).toFloat())
            setPadding(dp(16), dp(12), dp(16), dp(14))
            addView(TextView(activity).apply {
                text = if (n.blocks) str(R.string.cannot_start) + n.title else n.title
                setTextColor(if (n.blocks) Ui.DANGER else Ui.ACCENT)
                textSize = 15f
                typeface = Ui.MEDIUM
            })
            if (n.detail.isNotEmpty()) addView(ui.body(n.detail, Ui.TEXT, 13f))
            if (n.hint.isNotEmpty()) {
                addView(ui.body(n.hint, Ui.MUTED, 13f))
                ui.tappable(this, 18f)
                setOnClickListener { n.run() }
            }
        }, LinearLayout.LayoutParams(match, wrap).apply { bottomMargin = dp(12) })
    }

    private fun fillChanged() {
        val box = changedBox ?: return
        val list = options.changed()
        val now = list.joinToString("\n") { it.id + it.control.value() } + allChanged
        if (now == changedShown) return
        changedShown = now
        box.removeAllViews()
        if (list.isEmpty()) return
        box.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(ui.section(str(R.string.changed_by_you, list.size), first = true).apply { setPadding(dp(4), 0, dp(4), 0) }, LinearLayout.LayoutParams(0, wrap, 1f))
            addView(TextView(activity).apply {
                text = str(R.string.reset_all)
                setTextColor(Ui.ACCENT)
                textSize = 14f
                typeface = Ui.MEDIUM
                gravity = Gravity.CENTER
                setPadding(dp(10), 0, dp(6), 0)
                ui.tappable(this, 12f, Ui.ACCENT)
                setOnClickListener { askReset(list) }
            }, LinearLayout.LayoutParams(wrap, dp(44)))
        })
        val most = 6
        val chips = FlowLayout(activity, dp(8))
        val shown = if (allChanged || list.size <= most + 1) list else list.take(most)
        for (o in shown) chips.addView(chip(o.title, o.control.value()) { showOption(o) })
        if (shown.size < list.size) chips.addView(chip(str(R.string.more_n, list.size - shown.size), "") { allChanged = true; fillChanged() })
        box.addView(chips, LinearLayout.LayoutParams(match, wrap).apply { bottomMargin = dp(if (wide) 6 else 16) })
    }

    private fun chip(title: String, value: String, onClick: () -> Unit) = TextView(activity).apply {
        text = if (value.isEmpty()) title else SpannableString("$title: $value").apply {
            setSpan(ForegroundColorSpan(Ui.TEXT), title.length + 2, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
            setSpan(android.text.style.StyleSpan(android.graphics.Typeface.BOLD), title.length + 2, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
        }
        setTextColor(Ui.MUTED)
        textSize = 13f
        maxLines = 1
        ellipsize = android.text.TextUtils.TruncateAt.MIDDLE
        gravity = Gravity.CENTER_VERTICAL
        minHeight = dp(38)
        setPadding(dp(13), dp(6), dp(13), dp(7))
        background = RoundDrawable(Ui.SURFACE, Ui.LINE, density, dp(19).toFloat())
        ui.tappable(this, 19f)
        setOnClickListener { onClick() }
    }

    private fun askReset(list: List<GameOption>) {
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.reset_all_ask))
            .setMessage(list.joinToString("\n") { it.title } + "\n\n" + str(R.string.reset_all_note))
            .setNegativeButton(str(R.string.cancel), null)
            .setPositiveButton(str(R.string.reset)) { _, _ ->
                for (o in list) o.control.reset()
                host.save()
                refill()
            }
            .show()
    }

    // ---- rows

    private class Row(val view: View, val sync: () -> Unit)

    /** Settings of one group: their title and a card of rows, of which those with nothing to say now are left out. */
    private inner class Card(title: String, private val list: List<GameOption>, into: LinearLayout, first: Boolean, private val found: Boolean) {
        private val head = if (title.isEmpty()) null else ui.section(title, first)
        private val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22).toFloat())
            setPadding(dp(18), dp(4), dp(18), dp(4))
        }
        private val holders = list.map { LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL; visibility = View.GONE } }
        private val rows = arrayOfNulls<Row>(list.size)

        init {
            head?.let { into.addView(it) }
            for (h in holders) box.addView(h, LinearLayout.LayoutParams(match, wrap))
            into.addView(box, LinearLayout.LayoutParams(match, wrap).apply { bottomMargin = dp(14) })
        }

        fun holder(id: String): View? = list.indexOfFirst { it.id == id }.let { holders.getOrNull(it) }

        /** The setting [v] is a part of. */
        fun around(v: View): String? = generateSequence(v as Any?) { (it as? View)?.parent }.firstNotNullOfOrNull { p ->
            list.getOrNull(holders.indexOfFirst { it === p })?.id
        }

        /** Some row is about to come or go. */
        fun moves(): Boolean = list.indices.any { list[it].shown() != (holders[it].visibility == View.VISIBLE) }

        fun sync() {
            var any = false
            for (i in list.indices) {
                val on = list[i].shown()
                val h = holders[i]
                h.visibility = if (on) View.VISIBLE else View.GONE
                if (!on) continue
                val r = rows[i] ?: make(list[i], found).also {
                    rows[i] = it
                    h.addView(line(), LinearLayout.LayoutParams(match, hair))
                    h.addView(it.view, LinearLayout.LayoutParams(match, wrap))
                }
                h.getChildAt(0).visibility = if (any) View.VISIBLE else View.GONE
                any = true
                r.sync()
            }
            head?.visibility = if (any) View.VISIBLE else View.GONE
            box.visibility = if (any) View.VISIBLE else View.GONE
        }
    }

    /** The title (with a dot when the player changed the value), the quiet text under it and the rest of it on request. [beside]: at the title's right. */
    private inner class Texts(private val o: GameOption, private val color: Int = Ui.TEXT, beside: View? = null) : LinearLayout(activity) {
        private val title = TextView(activity).apply { setTextColor(color); textSize = 15.5f; typeface = Ui.MEDIUM }
        private val desc = quiet(Ui.MUTED)
        private val warn = quiet(Ui.WARN)
        private val more = TextView(activity).apply {
            text = str(R.string.more)
            setTextColor(Ui.ACCENT)
            textSize = 13f
            typeface = Ui.MEDIUM
            setPadding(0, dp(3), dp(16), dp(3))
            setOnClickListener { opened = true; sync() }
        }
        private var opened = false

        init {
            orientation = VERTICAL
            addView(if (beside == null) title else LinearLayout(activity).apply {
                orientation = HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(title, LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f))
                addView(beside)
            }, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT))
            addView(warn)
            addView(desc)
            addView(more, LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT))
            sync()
        }

        private fun quiet(color: Int) = TextView(activity).apply {
            setTextColor(color)
            textSize = 13f
            setLineSpacing(0f, 1.12f)
            setPadding(0, dp(2), dp(10), 0)
        }

        private fun put(v: TextView, s: String) {
            v.visibility = if (s.isEmpty()) View.GONE else View.VISIBLE
            if (v.text.toString() != s) v.text = s
        }

        fun sync() {
            title.text = if (!o.control.changed) o.title else SpannableString(o.title + "  ●").apply {
                setSpan(ForegroundColorSpan(Ui.ACCENT), length - 1, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
                setSpan(RelativeSizeSpan(0.6f), length - 1, length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
            }
            val help = o.help
            put(desc, if (opened) o.about().trim() else o.desc)
            put(warn, o.warn())
            more.visibility = if (help.isNotEmpty() && !opened) View.VISIBLE else View.GONE
        }
    }

    private fun flat(texts: View, vararg right: View) = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(12), 0, dp(12))
        minimumHeight = dp(56)
        addView(texts, LinearLayout.LayoutParams(0, wrap, 1f))
        for (v in right) addView(v)
    }

    private fun make(o: GameOption, found: Boolean): Row = when (val c = o.control) {
        is Control.Choice -> choice(o, c)
        is Control.Toggle -> toggle(o, c)
        is Control.Slider -> slider(o, c)
        is Control.Field -> field(o, c)
        is Control.Action -> action(o, if (c.danger) Ui.DANGER else Ui.ACCENT, c.run)
        is Control.Info -> Texts(o).let { t -> Row(flat(t)) { t.sync() } }
        // Too much for a line of the search: its own place is a tap away.
        is Control.Custom -> if (found) action(o, Ui.TEXT) { showOption(o) } else custom(o, c)
    }

    private fun action(o: GameOption, color: Int, run: () -> Unit): Row {
        val t = Texts(o, color)
        val row = flat(t, ImageView(activity).apply {
            setImageDrawable(IconDrawable(Icon.NEXT, Ui.MUTED))
            layoutParams = LinearLayout.LayoutParams(dp(18), dp(18)).apply { leftMargin = dp(8) }
        })
        ui.tappable(row, 12f)
        ui.once(row) { run() }
        return Row(row) { t.sync() }
    }

    private fun choice(o: GameOption, c: Control.Choice): Row {
        val value = TextView(activity).apply {
            textSize = 14f
            maxLines = 2
            gravity = Gravity.END
            maxWidth = dp(if (activity.resources.configuration.screenWidthDp < 360) 120 else 170)
        }
        val field = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(value)
            addView(ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.DOWN, Ui.MUTED)) },
                LinearLayout.LayoutParams(dp(18), dp(18)).apply { leftMargin = dp(6) })
        }
        field.setPadding(dp(10), 0, 0, 0)
        val t = Texts(o, beside = field)
        val row = flat(t)
        ui.tappable(row, 12f)
        row.setOnClickListener {
            DropDown.show(field, c.options(), c.get(), c.usual()) { i -> if (i != c.get()) { c.set(i); touched() } }
        }
        return Row(row) {
            t.sync()
            value.text = c.value()
            value.setTextColor(if (c.changed) Ui.ACCENT else Ui.MUTED)
        }
    }

    private fun toggle(o: GameOption, c: Control.Toggle): Row {
        val t = Texts(o)
        val sw = launcherSwitch(activity).apply { isChecked = c.get() }
        sw.setOnCheckedChangeListener { _, on -> if (on != c.get()) { c.set(on); touched() } }
        val row = flat(t, sw)
        ui.tappable(row, 12f)
        row.setOnClickListener { sw.toggle() }
        return Row(row) { t.sync(); if (sw.isChecked != c.get()) sw.isChecked = c.get() }
    }

    private fun slider(o: GameOption, c: Control.Slider): Row {
        val value = TextView(activity).apply { textSize = 14f; typeface = Ui.MEDIUM; setTextColor(Ui.TEXT) }
        val undo = ui.iconButton(Icon.UNDO, Ui.ACCENT, filled = false) { c.reset(); touched() }.apply {
            contentDescription = str(R.string.back_to_usual)
            layoutParams = LinearLayout.LayoutParams(dp(40), dp(40))
        }
        val bar = ui.seekBar(c.min, c.max, c.get(), c.step, onDone = { touched() }) { v, byHand ->
            value.text = c.format(v)
            if (byHand) c.set(v)
        }
        val t = Texts(o, beside = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = dp(40)
            addView(undo)
            addView(value)
        })
        val head = flat(t).apply { setPadding(0, dp(6), 0, 0); minimumHeight = dp(44) }
        val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, 0, 0, dp(12))
            addView(head)
            addView(bar, LinearLayout.LayoutParams(match, dp(36)))
        }
        return Row(box) {
            t.sync()
            undo.visibility = if (c.changed) View.VISIBLE else View.GONE
            value.text = c.value()
            val at = ui.sliderProgress(c.get(), c.min, c.max, c.step)
            if (bar.progress != at) bar.progress = at
        }
    }

    private fun field(o: GameOption, c: Control.Field): Row {
        val t = Texts(o)
        val input = ui.input(c.get()).apply {
            hint = c.hint
            if (c.lines > 1) {
                inputType = android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_FLAG_MULTI_LINE or
                    android.text.InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
                isSingleLine = false
                maxLines = c.lines
                gravity = Gravity.TOP or Gravity.START
            }
            imeOptions = android.view.inputmethod.EditorInfo.IME_FLAG_NO_FULLSCREEN
            onText { if (it != c.get()) { c.set(it); update() } }
            setOnFocusChangeListener { _, focused -> if (!focused) host.save() }
        }
        val box = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, dp(12), 0, dp(14))
            addView(t)
            addView(input, LinearLayout.LayoutParams(match, wrap).apply { topMargin = dp(8) })
        }
        return Row(box) { t.sync(); if (input.text.toString() != c.get()) input.setText(c.get()) }
    }

    private fun custom(o: GameOption, c: Control.Custom): Row {
        val inner = c.build() as View
        if (c.bare) return Row(inner) {}
        val t = Texts(o)
        return Row(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, dp(12), 0, dp(14))
            addView(t)
            addView(inner, LinearLayout.LayoutParams(match, wrap).apply { topMargin = dp(8) })
        }) { t.sync() }
    }
}

/** [then] gets the text after each change of it. */
fun EditText.onText(then: (String) -> Unit) = addTextChangedListener(object : android.text.TextWatcher {
    override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
    override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
    override fun afterTextChanged(s: android.text.Editable?) = then(s?.toString() ?: "")
})
