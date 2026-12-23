package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import java.util.Locale

/**
 * The Downloads page: how far everything is, what runs, what waits its turn, what waits for the player, and what is done.
 * It only draws [Work] and [Finished]; what the buttons do comes with them and with [Host].
 */
class DownloadsPage(private val activity: Activity, private val ui: UiKit, private val host: Host) {
    interface Host {
        fun openSettings()
        fun pauseAll()
        fun resumeAll()
        fun game(id: String): GameEntry?
        fun play(e: GameEntry)
        fun freeBytes(): Long
        /** New versions of installed games the player has not taken yet. */
        fun updates(): List<SteamUpdates.Update>
        fun update(list: List<SteamUpdates.Update>)
        /** What is known of the games' updates, in a few words; null = there is no game to look at. */
        fun updatesState(): String?
        fun lookForUpdates()
    }

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    /** Not wider than can be read across: on a tablet a column in the middle. */
    private class Column(ctx: Context, private val most: Int) : FrameLayout(ctx) {
        val inner = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        init { addView(inner, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER_HORIZONTAL)) }
        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
            inner.layoutParams.width = minOf(MeasureSpec.getSize(widthMeasureSpec) - paddingLeft - paddingRight, most)
            super.onMeasure(widthMeasureSpec, heightMeasureSpec)
        }
    }

    private val column = Column(activity, dp(860))
    val view: View get() = column
    private val body = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }

    init {
        column.inner.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(ui.screenTitle(str(R.string.downloads), compact = ui.landscape), LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            addView(ui.iconButton(Icon.SETTINGS, Ui.TEXT) { host.openSettings() }.apply { contentDescription = str(R.string.installing_and_downloads) })
        }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { bottomMargin = dp(if (ui.landscape) 10 else 16) })
        column.inner.addView(body)
    }

    private class Row(val detail: TextView, val bar: WorkBar?)
    private val rows = HashMap<String, Row>()
    private var shown: String? = null
    private var total: TextView? = null
    private var speed: TextView? = null
    private var free = 0L
    private var freeAt = 0L

    fun show(works: List<Work>, done: List<Finished.Item>) {
        val set = works.joinToString("|") { it.signature } + "#" + done.joinToString("|") { "${it.name}:${it.gameId}:${it.note}:${it.gameId?.let { g -> host.game(g) != null }}" } +
            "#" + host.updates().joinToString("|") { it.key } + "#" + host.updatesState()
        if (set != shown) {
            shown = set
            build(works, done)
        }
        for (w in works) {
            val r = rows[w.key] ?: continue
            r.bar?.share = w.share()
            val s = w.detail()
            if (r.detail.text.toString() != s) r.detail.text = s
        }
        // What is being deleted is not part of "how far".
        val counted = works.filter { it.kind != Work.Kind.DELETE }.map { it.bytes() }.filter { it.second > 0 }
        val all = counted.sumOf { it.second }
        total?.text = if (all > 0) "${counted.sumOf { it.first } * 100 / all} %" else "…"
        val bps = works.sumOf { it.speed() }
        val now = android.os.SystemClock.elapsedRealtime()
        if (freeAt == 0L || now - freeAt > 3000) { free = host.freeBytes(); freeAt = now }
        speed?.text = (if (bps > 0) String.format(Locale.US, "%.1f", bps / (1024.0 * 1024)) + str(R.string.mb_2) + str(R.string.s) else str(R.string.network_idle)) +
            (if (ui.landscape) " · " else "\n") + str(R.string.free_room, sizeText(free).replace(' ', '\u00A0'))
    }

    private fun build(works: List<Work>, done: List<Finished.Item>) {
        rows.clear()
        total = null
        speed = null
        body.removeAllViews()
        val updates = host.updates()
        if (works.isEmpty() && done.isEmpty()) body.addView(nothing(), ui.panelLp())
        if (works.any { it.kind != Work.Kind.DELETE }) body.addView(summary(works), ui.panelLp())
        val now = works.filter { it.stage == Work.Stage.RUNNING }
        val queue = works.filter { it.stage == Work.Stage.QUEUED || it.stage == Work.Stage.WAITING }
        val yours = works.filter { it.stage == Work.Stage.FAILED } + works.filter { it.stage == Work.Stage.PAUSED }
        section(str(R.string.downloads_now), now.map { row(it) })
        section(str(R.string.downloads_queue, queue.size), queue.map { row(it) })
        section(str(R.string.downloads_wait_for_you), yours.map { row(it) })
        val look = host.updatesState()?.let { now -> ui.action(str(R.string.check_the_games_now), now, onClick = if (SteamUpdates.checking) null else ({ host.lookForUpdates() })) }
        section(str(R.string.game_updates), updates.map { update(it) } + listOfNotNull(look), if (updates.size > 1) str(R.string.update_all) else "") { host.update(updates) }
        section(str(R.string.downloads_finished), done.map { finished(it) }, str(R.string.downloads_clear)) { Finished.clear(); show(works, Finished.items) }
        if (works.isNotEmpty()) body.addView(ui.body(str(R.string.downloads_foot) + "\n\n" + str(R.string.the_download_goes_on_with_the), Ui.DIM, 12.5f)
            .apply { setPadding(dp(4), dp(8), dp(4), 0) })
    }

    private fun nothing(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22).toFloat())
        setPadding(dp(24), dp(if (ui.landscape) 22 else 34), dp(24), dp(if (ui.landscape) 22 else 30))
        addView(ImageView(activity).apply {
            setImageDrawable(IconDrawable(Icon.DOWNLOAD, Ui.ACCENT))
            setPadding(dp(16), dp(16), dp(16), dp(16))
            background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(32).toFloat())
        }, LinearLayout.LayoutParams(dp(64), dp(64)))
        addView(ui.body(str(R.string.nothing_is_being_downloaded), Ui.TEXT, 16f).apply { gravity = Gravity.CENTER; setPadding(0, dp(14), 0, 0) })
        addView(ui.body(str(R.string.what_you_install_shows_here), Ui.MUTED, 13.5f).apply { gravity = Gravity.CENTER })
    }

    private fun summary(works: List<Work>): View = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22).toFloat())
        setPadding(dp(18), dp(14), dp(14), dp(14))
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            total = TextView(activity).apply {
                setTextColor(Ui.TEXT)
                textSize = 30f
                typeface = Ui.BOLD
                includeFontPadding = false
            }
            addView(total)
            speed = ui.body("", Ui.MUTED, 13.5f).apply { setPadding(0, dp(4), 0, 0) }
            addView(speed)
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        val mine = works.filter { it.kind != Work.Kind.DELETE }
        val going = mine.any { it.stage == Work.Stage.RUNNING || it.stage == Work.Stage.QUEUED }
        if (going || mine.any { it.stage == Work.Stage.PAUSED }) addView(TextView(activity).apply {
            text = str(if (going) R.string.pause_all else R.string.continue_all)
            setTextColor(Ui.TEXT)
            textSize = 14.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
            maxWidth = dp(150)
            minimumHeight = dp(46)
            setPadding(dp(16), dp(6), dp(16), dp(6))
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(16).toFloat())
            ui.tappable(this, 16f)
            ui.once(this) { if (going) host.pauseAll() else host.resumeAll() }
        }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply { leftMargin = dp(10) })
    }

    private fun section(title: String, views: List<View>, action: String = "", onAction: () -> Unit = {}) {
        if (views.isEmpty()) return
        body.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(ui.section(title), LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            if (action.isNotEmpty()) addView(TextView(activity).apply {
                text = action
                setTextColor(Ui.ACCENT)
                textSize = 14f
                typeface = Ui.MEDIUM
                setPadding(dp(12), dp(8), dp(12), dp(8))
                ui.tappable(this, 12f, Ui.ACCENT)
                setOnClickListener { onAction() }
            })
        })
        body.addView(ui.rows(*views.toTypedArray()).apply { setPadding(dp(14), dp(4), dp(10), dp(4)) }, ui.panelLp())
    }

    private fun title(text: String) = TextView(activity).apply {
        this.text = text
        setTextColor(Ui.TEXT)
        textSize = 15.5f
        typeface = Ui.MEDIUM
        maxLines = 2
        ellipsize = android.text.TextUtils.TruncateAt.END
    }

    private fun buttonLp() = LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(4) }

    private fun row(w: Work): View {
        val red = w.kind == Work.Kind.DELETE || w.stage == Work.Stage.FAILED
        val detail = ui.body("", if (red) Ui.DANGER else Ui.MUTED, 13f).apply {
            setPadding(0, dp(2), 0, 0)
            setTextIsSelectable(w.stage == Work.Stage.FAILED)
        }
        val bar = if (w.stage == Work.Stage.QUEUED || w.stage == Work.Stage.WAITING) null else WorkBar(activity,
            if (red) Ui.DANGER else if (w.stage == Work.Stage.PAUSED) Ui.MUTED else Ui.ACCENT, Ui.SURFACE_HI)
        rows[w.key] = Row(detail, bar)
        val head = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(Covers.small(activity, w.name, w.icon, w.art, dp(48), dp(13).toFloat()), LinearLayout.LayoutParams(dp(48), dp(48)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(12), 0, dp(4), 0)
                addView(title(w.name))
                if (bar == null) addView(detail)
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            for (a in w.actions) addView(ui.iconButton(a.icon, Ui.TEXT, filled = false) { a.run() }.apply { contentDescription = "${a.label}: ${w.name}" }, buttonLp())
        }
        return LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, dp(10), 0, dp(12))
            addView(head)
            if (bar != null) {
                addView(bar, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(6)).apply { topMargin = dp(10); rightMargin = dp(4) })
                addView(detail.apply { setPadding(0, dp(7), dp(4), 0) })
            }
        }
    }

    private fun update(u: SteamUpdates.Update): View = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(10), 0, dp(10))
        addView(Covers.small(activity, u.name, GameIcons.get(activity, u.gameId), null, dp(48), dp(13).toFloat()), LinearLayout.LayoutParams(dp(48), dp(48)))
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(12), 0, dp(4), 0)
            addView(title(u.name))
            addView(ui.body(SteamUpdateSheet.version(u).ifEmpty { str(R.string.update_available) }, Ui.MUTED, 13f).apply { setPadding(0, dp(2), 0, 0) })
        }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        addView(ui.iconButton(Icon.DOWNLOAD, Ui.ACCENT) { host.update(listOf(u)) }.apply { contentDescription = "${str(R.string.update_now)}: ${u.name}" }, buttonLp())
    }

    private fun finished(f: Finished.Item): View {
        val e = f.gameId?.let { host.game(it) }
        return LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(10), 0, dp(10))
            addView(Covers.small(activity, f.name, f.gameId?.let { GameIcons.get(activity, it) }, null, dp(48), dp(13).toFloat()), LinearLayout.LayoutParams(dp(48), dp(48)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(12), 0, dp(4), 0)
                addView(title(f.name))
                addView(ui.body(f.note.ifEmpty { str(R.string.installed_5) }, if (f.ok) Ui.MUTED else Ui.DANGER, 13f).apply { setPadding(0, dp(2), 0, 0) })
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            if (e != null) addView(ui.iconButton(Icon.PLAY, Ui.TEXT) { host.play(e) }.apply { contentDescription = "${str(R.string.play)}: ${f.name}" }, buttonLp())
        }
    }
}