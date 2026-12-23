package com.K1rAQu.Machlator

import android.app.Activity
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.View
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast

/**
 * Settings, Version and updates: the installed version or the newer one with what is new in it and the one button, the
 * channel and the check at the start; and the offer that comes up when the launcher is opened ([offer]). What is done is
 * [AppUpdate]'s.
 */
class UpdatePage(private val activity: Activity, private val ui: UiKit, private val host: Host) {
    interface Host {
        /** Why nothing may be installed now (a game runs, files are being deleted), null = it may. */
        fun busyWith(): String?
        /** Shows this page. */
        fun openUpdates()
    }

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private val match = LinearLayout.LayoutParams.MATCH_PARENT
    private val wrap = LinearLayout.LayoutParams.WRAP_CONTENT

    private var card: LinearLayout? = null
    private var shown = ""
    private var bar: WorkBar? = null
    private var step: TextView? = null
    private var allNews = false

    fun summary(): String = AppUpdate.installed(activity) + if (fresh()) " · " + str(R.string.update_available) else ""

    private fun fresh(): Boolean = AppUpdate.supported(activity) && AppUpdate.available(activity)

    fun fill(col: LinearLayout) {
        shown = ""
        card = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(22).toFloat())
            setPadding(dp(20), dp(18), dp(20), dp(18))
        }
        col.addView(card, ui.panelLp())
        update()
        if (!AppUpdate.supported(activity)) {
            col.addView(ui.note(str(R.string.this_copy_is_built_under_another)))
            return
        }
        val beta = AppUpdate.testBuilds(activity)
        val ahead = AppUpdate.latest?.let { !beta && AppRelease.newer(AppUpdate.installed(activity), it.version) } ?: false
        var move: (Int) -> Unit = {}
        val channel = ui.choice(str(R.string.update_channel), when {
            ahead -> str(R.string.channel_beta_stays, AppUpdate.installed(activity))
            beta -> str(R.string.channel_beta_note)
            else -> str(R.string.channel_stable_note)
        }, listOf(str(R.string.channel_stable), str(R.string.beta)), if (beta) 1 else 0, usual = 0) { i ->
            if (AppUpdate.setTestBuilds(activity, i == 1)) refill(col) else {
                move(if (AppUpdate.testBuilds(activity)) 1 else 0)
                Toast.makeText(activity, str(R.string.wait_until_the_update_in_progress), Toast.LENGTH_SHORT).show()
            }
        }
        move = channel.second
        col.addView(ui.rows(channel.first,
            ui.toggle(str(R.string.check_at_start), str(R.string.check_at_start_note), AppUpdate.checksAtStart(activity)) { AppUpdate.setChecksAtStart(activity, it) }.first,
        ), ui.panelLp())
        col.addView(ui.note(str(R.string.new_versions_come_from_the_project)))
    }

    /** The page's own cards again, the title over them kept. */
    private fun refill(col: LinearLayout) {
        val top = col.indexOfChild(card)
        if (top < 0) return
        col.removeViews(top, col.childCount - top)
        fill(col)
    }

    /** The state of the update changed: the card follows it while it is on the screen. */
    fun update() {
        val box = card ?: return
        val u = AppUpdate
        val r = u.latest
        val now = "${u.state}:${r?.version}:${u.error}:${u.ready}:${u.checkedWall}:$allNews:${fresh()}"
        if (now != shown) {
            shown = now
            bar = null
            step = null
            box.removeAllViews()
            if (r != null && fresh()) fillNew(box, r) else fillCurrent(box)
        }
        if (r != null && u.state == AppUpdate.State.DOWNLOADING) {
            bar?.share = u.share
            step?.text = str(R.string.downloading) + " · ${(u.share * 100).toInt()}% · ${sizeText((u.share * r.size).toLong())} / ${sizeText(r.size)}"
        }
    }

    private fun version(text: String, beta: Boolean): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        addView(TextView(activity).apply {
            this.text = text
            setTextColor(Ui.TEXT)
            textSize = 32f
            typeface = Ui.BOLD
            includeFontPadding = false
        })
        if (beta) addView(ui.pill(str(R.string.beta), Ui.WARN), LinearLayout.LayoutParams(wrap, wrap).apply { leftMargin = dp(10) })
    }

    private fun fillCurrent(box: LinearLayout) {
        val u = AppUpdate
        val busy = u.state != AppUpdate.State.IDLE
        val line = when {
            !u.supported(activity) -> str(R.string.installed_version)
            busy -> str(R.string.checking)
            u.error != null && u.latest == null -> str(R.string.not_checked)
            u.latest == null -> str(R.string.installed_version)
            else -> str(R.string.newest_version) + checkedText()
        }
        box.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(version(u.installed(activity), beta = false))
                addView(ui.body(line, Ui.MUTED, 14f))
            }, LinearLayout.LayoutParams(0, wrap, 1f))
            if (u.supported(activity)) addView(ui.iconButton(Icon.REFRESH, Ui.TEXT) { u.check(activity) }.apply {
                contentDescription = str(R.string.check_now)
                isEnabled = !busy
                alpha = if (busy) 0.4f else 1f
            })
        })
        trouble(box)
    }

    private fun trouble(box: LinearLayout) {
        AppUpdate.error?.let { box.addView(ui.body(str(R.string.did_not_work) + it, Ui.DANGER, 13f), ui.full(box, 8)) }
    }

    private fun fillNew(box: LinearLayout, r: AppRelease) {
        val u = AppUpdate
        box.addView(TextView(activity).apply {
            text = str(R.string.new_version_out)
            setTextColor(Ui.ACCENT)
            textSize = 14f
            typeface = Ui.MEDIUM
        })
        box.addView(version(r.version, r.prerelease), ui.full(box, 6))
        box.addView(ui.body(listOf(releaseDate(r.published), sizeText(r.size), str(R.string.you_have_version, u.installed(activity)))
            .filter { it.isNotEmpty() }.joinToString(" · "), Ui.MUTED, 13.5f))
        news(box, r, if (allNews) Int.MAX_VALUE else NEWS) { allNews = true; update() }
        when (u.state) {
            AppUpdate.State.DOWNLOADING, AppUpdate.State.VERIFYING, AppUpdate.State.INSTALLING -> {
                bar = WorkBar(activity, Ui.ACCENT).apply { share = if (u.state == AppUpdate.State.DOWNLOADING) u.share else 1f }
                box.addView(bar, LinearLayout.LayoutParams(match, dp(8)).apply { topMargin = dp(18) })
                step = ui.body(str(if (u.state == AppUpdate.State.INSTALLING) R.string.handing_it_to_android else R.string.checking_the_file), Ui.MUTED, 13.5f)
                box.addView(step, ui.full(box, 4))
                if (u.state == AppUpdate.State.DOWNLOADING) box.addView(ui.ghost(str(R.string.cancel), Ui.TEXT) { u.cancel() }, ui.full(box, 12))
            }
            else -> {
                trouble(box)
                box.addView(ui.primary(str(if (u.ready) R.string.install_2 else R.string.update_now)) { go() }.apply {
                    isEnabled = u.state == AppUpdate.State.IDLE
                }, ui.full(box, 18))
                box.addView(ui.body(str(if (u.ready) R.string.launcher_closes_for_a_minute else R.string.games_saves_and_settings_stay), Ui.MUTED, 13f).apply {
                    gravity = Gravity.CENTER_HORIZONTAL
                }, ui.full(box, 6))
            }
        }
    }

    /** What is new, a line each, the first [most] of them; [onMore]: the rest was asked for (null = only its count is said). */
    private fun news(box: LinearLayout, r: AppRelease, most: Int, onMore: (() -> Unit)?) {
        val lines = r.news.ifEmpty { listOf(r.notes).filter { it.isNotEmpty() } }
        val some = if (lines.size <= most + 1) lines else lines.take(most)
        some.forEachIndexed { i, text ->
            box.addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(View(activity).apply { background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(3).toFloat()) },
                    LinearLayout.LayoutParams(dp(6), dp(6)).apply { topMargin = dp(8); rightMargin = dp(11) })
                addView(ui.body(text, Ui.TEXT, 14f).apply { setPadding(0, 0, 0, 0) }, LinearLayout.LayoutParams(0, wrap, 1f))
            }, ui.full(box, if (i == 0) 14 else 7))
        }
        if (some.size < lines.size) box.addView(TextView(activity).apply {
            text = str(R.string.more_changes, lines.size - some.size)
            setTextColor(if (onMore != null) Ui.ACCENT else Ui.MUTED)
            textSize = 13.5f
            typeface = Ui.MEDIUM
            setPadding(dp(17), dp(8), dp(17), dp(8))
            if (onMore != null) {
                ui.tappable(this, 12f, Ui.ACCENT)
                setOnClickListener { onMore() }
            }
        }, LinearLayout.LayoutParams(wrap, wrap).apply { topMargin = dp(2) })
    }

    /** " · checked at 21:30" after the last answer from GitHub, empty before it. */
    private fun checkedText(): String {
        val t = AppUpdate.checkedWall
        return if (t == 0L) "" else " · " + str(R.string.checked_at_time, android.text.format.DateFormat.getTimeFormat(activity).format(java.util.Date(t)))
    }

    /** "11 Dec 2026" in the launcher's language, from GitHub's "published_at"; empty when there is none. */
    private fun releaseDate(iso: String): String = runCatching {
        java.time.Instant.parse(iso).atZone(java.time.ZoneId.systemDefault()).toLocalDate().format(
            java.time.format.DateTimeFormatter.ofLocalizedDate(java.time.format.FormatStyle.MEDIUM)
                .withLocale(java.util.Locale.forLanguageTag(L10n.language)))
    }.getOrDefault("")

    // ---- doing it

    /** The one button: downloads, then installs; Android asks the player before anything is replaced. */
    fun go() {
        if (AppUpdate.ready) install() else AppUpdate.download(activity) {
            // Android's question can only be shown over a visible launcher: otherwise "Install" waits on the page.
            activity.runOnUiThread { if (AppUpdate.onChange != null && !activity.isFinishing && !activity.isDestroyed) install() }
        }
    }

    /** The installation closes the whole app: not under a running game; what is being downloaded stops first and goes on after it. */
    private fun install() {
        if (stopping) return
        val why = host.busyWith()
        if (why != null) {
            Toast.makeText(activity, why, Toast.LENGTH_LONG).show()
            return
        }
        stopping = true
        AppUpdate.holdDownloads(activity)
        val hand = Handler(Looper.getMainLooper())
        val since = android.os.SystemClock.elapsedRealtime()
        // A chunk or a file under way ends first; what does not in ten seconds is read again after the update, as after any restart.
        val wait = object : Runnable {
            override fun run() {
                if (activity.isFinishing || activity.isDestroyed) return
                if ((StoreJob.active != null || DmgInstallJob.running) && android.os.SystemClock.elapsedRealtime() - since < 10_000L) hand.postDelayed(this, 200L)
                else {
                    AppUpdate.install(activity)
                    stopping = false
                }
            }
        }
        wait.run()
    }

    /** What is being downloaded is stopping for the update: it must not be told to go on now. */
    var stopping = false
        private set

    // ---- the offer

    /** The launcher was opened and a newer version is out: says so once, with what is new. */
    fun offer() {
        val r = AppUpdate.latest ?: return
        AppUpdate.offered = r.version
        Sheet.open(activity) { bottom -> offerCard(r, bottom, later = {
            AppUpdate.putOff(activity, r.version)
            Sheet.close()
            Toast.makeText(activity, str(R.string.a_dot_will_remind, str(R.string.settings)), Toast.LENGTH_SHORT).show()
        }, now = {
            Sheet.close()
            host.openUpdates()
            go()
        }) }
    }

    fun offerCard(r: AppRelease, bottom: Int, later: () -> Unit, now: () -> Unit): View {
        val col = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(22), dp(22), dp(22), dp(18))
        }
        col.addView(version("Machlator ${r.version}", r.prerelease).apply { (getChildAt(0) as TextView).textSize = 23f })
        col.addView(ui.body(str(R.string.new_version_offer, sizeText(r.size), AppUpdate.installed(activity)), Ui.MUTED, 14f))
        news(col, r, NEWS, null)
        col.addView(ui.row(ui.ghost(str(R.string.not_now), Ui.TEXT) { later() }.apply { textSize = 15f; minHeight = dp(54) },
            ui.primary(str(R.string.update_now)) { now() }), ui.full(col, 14))
        return Sheet.frame(activity, col, bottom)
    }

    private companion object {
        const val NEWS = 4
    }
}
