package com.K1rAQu.Machlator

import android.view.Gravity
import android.view.View
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.Switch
import android.widget.TextView

// The rows every page of the in-game overlay is made of (user, 2026-12-10): a title, a line under it, and the control
// at the right where one fits (a select, a switch, a button); a slider takes the width under its title. A page is one
// block of such rows (OverlayPages.build lays them out, in two columns on a wide sheet). The rows go into
// OverlayHost.units in the order they are made.

/**
 * A row: its view and its words ([title], the line under it). [sub] rewrites the line, "" hides it; [color] for a state
 * (Ui.WARN / Ui.DANGER / Ui.OK).
 */
class OverlayRow internal constructor(val view: LinearLayout, private val words: RowWords) {
    fun sub(text: String, color: Int = Ui.MUTED) = words.state(text, color)

    /** Shown or not (rows that belong to a choice above them). */
    var shown: Boolean
        get() = view.visibility == View.VISIBLE
        set(v) { view.visibility = if (v) View.VISIBLE else View.GONE }
}

/** A select row: the row, and a function that moves the selection without calling back. */
class OverlaySelect(val row: OverlayRow, val set: (Int) -> Unit)

/**
 * The words of a row, as the launcher's rows have them (UiKit.choice): the title, with [tag] (e.g. "after a restart") as a
 * quiet pill beside it, and the line under it. An explanation that is long shows its first sentence and "More"; what a
 * row reports of its state is always shown whole.
 */
internal class RowWords(h: OverlayHost, title: String, about: String, tag: String) {
    private val quiet = TextView(h.activity).apply {
        textSize = 13f
        setLineSpacing(0f, 1.12f)
        setPadding(0, h.dp(2), h.dp(10), 0)
    }
    private val more = TextView(h.activity).apply {
        text = str(R.string.more)
        setTextColor(Ui.ACCENT)
        textSize = 13f
        typeface = Ui.MEDIUM
        setPadding(0, h.dp(3), h.dp(16), h.dp(3))
        setOnClickListener { state(about, Ui.MUTED) }
    }
    val view = LinearLayout(h.activity).apply {
        orientation = LinearLayout.VERTICAL
        val name = TextView(h.activity).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = 15.5f
            typeface = Ui.MEDIUM
        }
        if (tag.isEmpty()) addView(name) else addView(LinearLayout(h.activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(name, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT, 0f))
            addView(h.ui.pill(tag), LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT).apply { leftMargin = h.dp(8) })
        })
        addView(quiet)
        addView(more, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT))
    }

    init {
        val (short, rest) = GameOption.split(about)
        state(short, Ui.MUTED)
        if (rest.isNotEmpty()) more.visibility = View.VISIBLE
    }

    fun state(text: String, color: Int) {
        // Refreshed twice a second: the same words are not laid out again.
        if (quiet.text.toString() != text) quiet.text = text
        quiet.setTextColor(color)
        quiet.visibility = if (text.isEmpty()) View.GONE else View.VISIBLE
        more.visibility = View.GONE
    }
}

/** The words at the left and [control] at the right. */
private fun OverlayHost.head(words: RowWords, control: View?): LinearLayout = LinearLayout(activity).apply {
    orientation = LinearLayout.HORIZONTAL
    gravity = Gravity.CENTER_VERTICAL
    minimumHeight = dp(56)
    setPadding(0, dp(10), 0, dp(10))
    addView(words.view, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
    if (control != null) addView(control, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT,
        LinearLayout.LayoutParams.WRAP_CONTENT).apply { leftMargin = dp(12) })
}

/** A plain row: title, line under it, an optional [control] at the right. */
fun OverlayHost.row(title: String, sub: String = "", control: View? = null, tag: String = ""): OverlayRow {
    val words = RowWords(this, title, sub, tag)
    val head = head(words, control)
    units += head
    return OverlayRow(head, words)
}

/**
 * A row with a select: the chosen option at the right, a tap anywhere on the row opens the list over the page
 * ([DropDown]; the rows below stay where they are). [enabled] greys an option out: it stays visible, a tap on it calls
 * [onDisabled] (to say why) instead of choosing it.
 */
fun OverlayHost.selectRow(
    title: String,
    sub: String,
    options: List<String>,
    selected: Int,
    tag: String = "",
    enabled: (Int) -> Boolean = { true },
    onDisabled: (Int) -> Unit = {},
    onSelect: (Int) -> Unit,
): OverlaySelect {
    var current = selected
    val value = TextView(activity).apply {
        text = options.getOrNull(current) ?: ""
        setTextColor(Ui.MUTED)
        textSize = 14f
        maxLines = 2
        gravity = Gravity.END
        maxWidth = dp(170)
    }
    val field = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        addView(value)
        addView(ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.DOWN, Ui.MUTED)) },
            LinearLayout.LayoutParams(dp(18), dp(18)).apply { leftMargin = dp(6) })
    }
    val r = row(title, sub, field, tag)
    fun set(i: Int) {
        current = i
        value.text = options.getOrNull(i) ?: ""
    }
    ui.tappable(r.view, 12f)
    r.view.setOnClickListener {
        DropDown.show(field, options, current, enabled = enabled, onDisabled = onDisabled) { i ->
            if (i == current) return@show
            set(i)
            onSelect(i)
        }
    }
    return OverlaySelect(r, ::set)
}

/** A row with a switch at the right; a tap anywhere on the row flips it. */
fun OverlayHost.switchRow(title: String, sub: String, checked: Boolean, tag: String = "", onChange: (Boolean) -> Unit): Pair<OverlayRow, Switch> {
    val sw = launcherSwitch(activity).apply {
        isChecked = checked
        setOnCheckedChangeListener { _, v -> onChange(v) }
    }
    val r = row(title, sub, sw, tag)
    ui.tappable(r.view, 12f)
    r.view.setOnClickListener { sw.toggle() }
    return r to sw
}

/**
 * A slider row: the title with the value at the right, the bar under them across the row. Values are min, min + step,
 * ... max; [onChange] gets every value while the thumb moves, [onDone] the last one when it is let go.
 */
fun OverlayHost.sliderRow(
    title: String,
    sub: String,
    min: Int,
    max: Int,
    value: Int,
    step: Int,
    format: (Int) -> String,
    onChange: (Int) -> Unit,
    onDone: (Int) -> Unit = {},
): Pair<OverlayRow, SeekBar> {
    val st = step.coerceAtLeast(1)
    val valueText = TextView(activity).apply {
        text = format(min + ui.sliderProgress(value, min, max, st) * st)
        setTextColor(Ui.TEXT)
        textSize = 14f
        typeface = Ui.MEDIUM
    }
    val bar = ui.seekBar(min, max, value, st, onDone) { v, fromUser ->
        valueText.text = format(v)
        if (fromUser) onChange(v)
    }
    val words = RowWords(this, title, sub, "")
    val box = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(0, 0, 0, dp(4))
        addView(head(words, valueText).apply { minimumHeight = 0; setPadding(0, dp(10), 0, 0) })
        addView(bar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
    }
    units += box
    return OverlayRow(box, words) to bar
}

/** A view of its own as a row of the block (the layout list, the core grid, a log). */
fun OverlayHost.block(v: View) {
    units += LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(0, dp(6), 0, dp(6))
        addView(v)
    }
}

/** A section folded under its title (a debug tool): the panel remembers it was opened. Returns the content to fill. */
fun OverlayHost.foldRow(id: String, title: String): LinearLayout {
    val content = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    block(ui.fold(title, content, id in state.unfolded) { state.fold(id, it) })
    return content
}
