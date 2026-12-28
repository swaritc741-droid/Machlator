package com.K1rAQu.Machlator

import android.app.Activity
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.text.SpannableStringBuilder
import android.text.Spanned
import android.text.style.ForegroundColorSpan
import android.view.Gravity
import android.view.View
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.util.Calendar
import java.util.Date
import java.util.Locale

/**
 * A log on a page: which one it is (a tap opens the list of them all), what can be done with it, and its last lines,
 * coloured by how serious each is. A game's page and the launcher's settings show the same (user, 2026-12-22).
 *
 * [files]: the logs, the newest first. [emptyHint]: said while there is none. [saveAs]: the screen asks the system where
 * to save a copy and hands the answer to [exportTo].
 */
class LogPanel(
    private val activity: Activity,
    private val ui: UiKit,
    private val files: () -> List<File>,
    private val emptyHint: String,
    private val subject: String,
    private val saveAs: (File) -> Unit,
) {
    /** What a page needs of a log: read once, off the UI thread (a debug log runs to hundreds of megabytes). */
    class Read(
        val lines: Int,
        val tail: List<String>,
        /** The last warnings and errors of the whole log, and how many there are. */
        val problems: List<String>,
        val problemCount: Int,
        /** The lines say how serious they are (a game's log does, the launcher's does not). */
        val levels: Boolean,
        val error: String? = null,
    )

    companion object {
        private const val KEPT = 640      // lines held for "Show more"
        private const val AT_FIRST = 14
        private const val MORE = 120
        private const val COPIED = 150
        private const val LONGEST = 700   // characters of a line on the page

        /** "[2026-12-22 13:50:39.299] [W/MLR_UI] text": the level's place in such a line. */
        private const val LEVEL_AT = 27
        private fun levelOf(l: String): Char =
            if (l.length > LEVEL_AT + 3 && l[0] == '[' && l[LEVEL_AT - 1] == '[' && l[LEVEL_AT + 1] == '/') l[LEVEL_AT] else ' '

        fun read(f: File): Read {
            val tail = ArrayDeque<String>()
            val problems = ArrayDeque<String>()
            var lines = 0
            var bad = 0
            var levels = false
            val error = runCatching {
                f.bufferedReader().useLines { seq ->
                    for (line in seq) {
                        lines++
                        tail.addLast(line)
                        if (tail.size > KEPT) tail.removeFirst()
                        val level = levelOf(line)
                        if (level != ' ') levels = true
                        if (level != 'W' && level != 'E') continue
                        bad++
                        problems.addLast(line)
                        if (problems.size > KEPT) problems.removeFirst()
                    }
                }
            }.exceptionOrNull()
            return Read(lines, tail.toList(), problems.toList(), bad, levels, error?.let { it.message ?: it.toString() })
        }

        /**
         * The row that deletes logs and shader dumps, with how much there is: [game]'s, or everybody's and the launcher's
         * own (null). A game's stands under its log, after a line, and is not there while there is nothing to delete
         * ([some]: there is a log, so the row has its place before the count is done). [onDone]: after a deletion.
         */
        fun cleanup(activity: Activity, ui: UiKit, game: GameEntry?, some: Boolean = true, onDone: () -> Unit): View {
            val box = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
            lateinit var count: () -> Unit
            fun show(quiet: String, any: Boolean = true) {
                box.removeAllViews()
                if (!any && game != null) return
                if (game != null) box.addView(ui.hairline())
                val title = str(if (game != null) R.string.delete_this_game_s_logs else R.string.delete_all_logs)
                box.addView(if (!any) ui.action(title, quiet, onClick = null) else ui.action(title, quiet, color = Ui.DANGER) {
                    LogCleanup.confirmAndDelete(activity, game, SavesUi.gameRunning(activity)) {
                        count()
                        onDone()
                    }
                })
            }
            count = {
                val app = activity.applicationContext
                val running = SavesUi.gameRunning(activity)
                Thread({
                    val s = runCatching { LogCleanup.scan(app, game, running) }.getOrNull()
                    activity.runOnUiThread {
                        if (!activity.isFinishing && !activity.isDestroyed) show(when {
                            s == null -> str(R.string.could_not_count)
                            s.items.isEmpty() -> str(R.string.no_logs_to_delete)
                            else -> filesText(s.files) + countComma() + sizeText(s.bytes)
                        }, any = s == null || s.items.isNotEmpty())
                    }
                }, "mlr-logs-count").start()
            }
            if (some) show(str(R.string.counting_2))
            count()
            return box
        }
    }

    /** The log that is shown and shared while its file is there; else the newest. */
    var selected: File? = null
    private var card: LinearLayout? = null
    private var preview: LinearLayout? = null
    private var quiet: TextView? = null
    private var read: Read? = null
    private var onlyProblems = false
    private var shown = AT_FIRST
    private var gen = 0
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private fun toast(text: String) = Toast.makeText(activity.applicationContext, text, Toast.LENGTH_SHORT).show()

    private fun current(list: List<File> = files()): File? {
        selected?.takeIf { it.isFile }?.let { return it }
        selected = null
        return list.firstOrNull()
    }

    /** The content of a card; the screen puts it into one. */
    fun view(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        card = this
        load(latest = false)
    }

    /** Reads the newest log ([latest]) or the one picked again. Nothing while the page was never opened. */
    fun load(latest: Boolean) {
        val c = card ?: return
        if (latest) selected = null
        val list = files()
        val f = current(list)
        val mine = ++gen
        c.removeAllViews()
        preview = null
        quiet = null
        if (f == null) {
            c.addView(nothing())
            return
        }
        c.addView(which(list, f))
        c.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            listOf(tile(Icon.SHARE, str(R.string.share)) { share() }, tile(Icon.SAVE, str(R.string.save)) { export() },
                tile(Icon.COPY, str(R.string.copy_3)) { copy() }).forEachIndexed { i, t ->
                addView(t, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f).apply { if (i > 0) leftMargin = dp(8) })
            }
        }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(2) })
        preview = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        c.addView(preview, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { bottomMargin = dp(12) })
        Thread({
            val r = read(f)
            activity.runOnUiThread { if (mine == gen && !activity.isFinishing && !activity.isDestroyed) show(f, r) }
        }, "mlr-log-read").start()
    }

    /** What was read of [f] goes on the page. */
    internal fun show(f: File, r: Read) {
        read = r
        shown = AT_FIRST
        if (r.problemCount == 0) onlyProblems = false
        quiet?.text = sizeText(f.length()) + " · " + plural(R.plurals.count_lines, r.lines)
        paint()
    }

    private fun nothing(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER_HORIZONTAL
        setPadding(dp(8), dp(24), dp(8), dp(26))
        addView(mark(), LinearLayout.LayoutParams(dp(48), dp(48)))
        addView(TextView(activity).apply {
            text = str(R.string.no_logs_yet)
            setTextColor(Ui.TEXT)
            textSize = 15.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
            setPadding(0, dp(12), 0, dp(3))
        })
        addView(TextView(activity).apply {
            text = emptyHint
            setTextColor(Ui.MUTED)
            textSize = 13f
            gravity = Gravity.CENTER
            setLineSpacing(0f, 1.12f)
        })
    }

    private fun mark(): View = ImageView(activity).apply {
        setImageDrawable(IconDrawable(Icon.LOG, Ui.ACCENT))
        background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(14).toFloat())
        val p = dp(11)
        setPadding(p, p, p, p)
    }

    /** The log's row: when it was written, how large it is; with more than one, a tap opens the list. */
    private fun which(list: List<File>, f: File): View = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        setPadding(0, dp(12), 0, dp(12))
        addView(mark(), LinearLayout.LayoutParams(dp(44), dp(44)).apply { rightMargin = dp(12) })
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(TextView(activity).apply {
                text = whenText(f.lastModified())
                setTextColor(Ui.TEXT)
                textSize = 15.5f
                typeface = Ui.MEDIUM
            })
            addView(TextView(activity).apply {
                text = sizeText(f.length())
                setTextColor(Ui.MUTED)
                textSize = 13f
                setPadding(0, dp(2), 0, 0)
                quiet = this
            })
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        if (list.size < 2) return@apply
        val arrow = ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.DOWN, Ui.MUTED)) }
        addView(arrow, LinearLayout.LayoutParams(dp(20), dp(20)).apply { leftMargin = dp(10) })
        ui.tappable(this, 14f)
        setOnClickListener {
            DropDown.show(arrow, list.map { whenText(it.lastModified()) + " · " + sizeText(it.length()) },
                list.indexOfFirst { it.path == f.path }) { i ->
                selected = list[i]
                load(latest = false)
            }
        }
    }

    private fun tile(icon: Icon, label: String, onClick: () -> Unit): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER
        background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(16).toFloat())
        setPadding(dp(4), dp(11), dp(4), dp(10))
        addView(ImageView(activity).apply { setImageDrawable(IconDrawable(icon, Ui.ACCENT)) }, LinearLayout.LayoutParams(dp(22), dp(22)))
        addView(TextView(activity).apply {
            text = label
            setTextColor(Ui.TEXT)
            textSize = 12.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
            maxLines = 2
            setPadding(0, dp(6), 0, 0)
        })
        ui.tappable(this, 16f)
        ui.once(this, onClick)
    }

    /** "Today, 19:49". */
    private fun whenText(at: Long): String {
        val day = Calendar.getInstance()
        val that = Calendar.getInstance().apply { timeInMillis = at }
        fun same() = day.get(Calendar.YEAR) == that.get(Calendar.YEAR) && day.get(Calendar.DAY_OF_YEAR) == that.get(Calendar.DAY_OF_YEAR)
        val time = android.text.format.DateFormat.getTimeFormat(activity).format(Date(at))
        if (same()) return str(R.string.today_at, time)
        day.add(Calendar.DAY_OF_YEAR, -1)
        if (same()) return str(R.string.yesterday_at, time)
        return java.text.DateFormat.getDateInstance(java.text.DateFormat.MEDIUM, Locale.forLanguageTag(L10n.language)).format(Date(at)) + countComma() + time
    }

    private fun lines(): List<String> = read?.let { if (onlyProblems) it.problems else it.tail }.orEmpty()

    /** The last lines and what stands over them. */
    private fun paint() {
        val p = preview ?: return
        val r = read ?: return
        p.removeAllViews()
        p.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            val left = if (r.levels) ui.chips(listOf(str(R.string.all_lines), str(R.string.log_problems, r.problemCount)), 2,
                isOn = { (it == 1) == onlyProblems }) { i ->
                if (onlyProblems != (i == 1) && (i == 0 || r.problemCount > 0)) {
                    onlyProblems = i == 1
                    shown = AT_FIRST
                    post { paint() }
                }
            }.first else ui.label(str(R.string.last_lines), top = 0)
            addView(left, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { rightMargin = dp(8) })
            addView(ui.iconButton(Icon.REFRESH) { load(latest = false) }.apply { contentDescription = str(R.string.refresh) })
        }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { topMargin = dp(16) })
        val all = lines()
        p.addView(TextView(activity).apply {
            setTextColor(Ui.TEXT)
            textSize = 10.5f
            typeface = Ui.MONO
            setLineSpacing(0f, 1.14f)
            background = RoundDrawable(Ui.BG_DEEP, 0, 0f, dp(16).toFloat())
            setPadding(dp(12), dp(11), dp(12), dp(12))
            setTextIsSelectable(true)
            setText(r.error?.let { str(R.string.read_error, it) } ?: coloured(all.takeLast(shown)), TextView.BufferType.SPANNABLE)
        }, ui.full(View(activity), 8))
        if (all.size > shown) p.addView(ui.ghost(str(R.string.show_more_lines)) {
            shown += MORE
            paint()
        }, ui.full(View(activity), 8))
    }

    /** The time and the tag stand back, a warning and an error stand out. */
    private fun coloured(lines: List<String>): CharSequence {
        val out = SpannableStringBuilder()
        fun put(text: String, color: Int) {
            val from = out.length
            out.append(text)
            if (color != 0) out.setSpan(ForegroundColorSpan(color), from, out.length, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
        }
        lines.forEachIndexed { i, line ->
            if (i > 0) out.append('\n')
            val level = levelOf(line)
            val tagEnd = if (level != ' ') line.indexOf(']', LEVEL_AT) else if (line.length > 13 && line[2] == ':' && line[12] == ' ') line.indexOf(' ', 13) else -1
            if (tagEnd < 0) {
                put(line.take(LONGEST), 0)
                return@forEachIndexed
            }
            put(if (level != ' ') line.substring(12, 20) + " " + line.substring(LEVEL_AT + 2, tagEnd) else line.substring(0, 8) + line.substring(12, tagEnd), Ui.DIM)
            put(" " + line.substring(tagEnd + 1).trimStart().take(LONGEST), when (level) {
                'E' -> Ui.DANGER
                'W' -> Ui.WARN
                else -> 0
            })
        }
        return out
    }

    private fun share() {
        val f = current() ?: return load(latest = true)
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_STREAM, LogFileProvider.uriForLogFile(activity, f))
            putExtra(Intent.EXTRA_SUBJECT, "$subject ${f.name}")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        runCatching { activity.startActivity(Intent.createChooser(send, str(R.string.send_log, f.name))) }
            .onFailure { toast(str(R.string.no_app_can_take_the_file)) }
    }

    private fun export() {
        val f = current() ?: return load(latest = true)
        selected = f  // the answer comes later: the file asked about is the one saved
        saveAs(f)
    }

    /**
     * The system's answer to [saveAs]: the log is copied to [uri]. Off the UI thread, and a copy that failed says so: up to
     * 0.2.90 it ran here, an error closed the launcher and a refused file still read "saved".
     */
    fun exportTo(uri: Uri) {
        val f = current() ?: return
        val resolver = activity.applicationContext.contentResolver
        Thread({
            val ok = runCatching { resolver.openOutputStream(uri)?.use { out -> f.inputStream().use { it.copyTo(out) } } != null }.getOrDefault(false)
            activity.runOnUiThread { toast(if (ok) str(R.string.log_saved, f.name) else str(R.string.could_not_write_the_file)) }
        }, "mlr-log-export").start()
    }

    /** The last lines as they stand in the file, for a message where no file can be attached. */
    private fun copy() {
        val last = lines().takeLast(COPIED)
        if (last.isEmpty()) return toast(str(R.string.the_log_could_not_be_read))
        (activity.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager)
            .setPrimaryClip(ClipData.newPlainText(subject, last.joinToString("\n")))
        toast(str(R.string.log_tail_copied_lines, last.size))
    }
}
