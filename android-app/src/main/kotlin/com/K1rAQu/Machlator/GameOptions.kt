package com.K1rAQu.Machlator

// A game's settings as data. Nothing here uses an Android class: GameHome draws what these describe, and the PC test
// (tests/test_library/run_launcher_logic_test.py) runs them as they are.

/** What stands at the right of a setting's title or under it, and how its value is read and written. */
sealed class Control {
    /** The value is not the usual one. */
    open val changed: Boolean get() = false
    /** The value in a word or two ("1080p"). */
    open fun value(): String = ""
    open fun reset() {}

    /** One of several. [usual]: the index of the usual one, -1 = there is none (it is never counted as changed). [brief]: the value in the row, where the list says more. */
    class Choice(val options: () -> List<String>, val usual: () -> Int, val get: () -> Int, val onReset: (() -> Unit)? = null,
                 val brief: ((Int) -> String)? = null, val set: (Int) -> Unit) : Control() {
        override val changed get() = usual().let { it >= 0 && it != get() }
        override fun value() = get().let { i -> val all = options(); if (i !in all.indices) "" else brief?.invoke(i) ?: all[i] }
        override fun reset() = onReset?.invoke() ?: set(usual())
    }

    /** On or off. [usual] null = there is no usual state. */
    class Toggle(val usual: () -> Boolean?, val get: () -> Boolean, val onReset: (() -> Unit)? = null, val set: (Boolean) -> Unit) : Control() {
        override val changed get() = usual().let { it != null && it != get() }
        override fun value() = str(if (get()) R.string.on else R.string.off_2)
        override fun reset() { onReset?.invoke() ?: usual()?.let(set) }
    }

    class Slider(val min: Int, val max: Int, val step: Int, val usual: Int, val format: (Int) -> String, val get: () -> Int,
                 val set: (Int) -> Unit) : Control() {
        // The slider stands on steps: a stored value between two of them is the lower one.
        private fun at(v: Int) = (v - min) / step
        override val changed get() = at(get()) != at(usual)
        override fun value() = format(get())
        override fun reset() = set(usual)
    }

    /** A line of text, or several. What was typed is the player's own work: it is not reset with the rest. */
    class Field(val hint: String, val lines: Int, val get: () -> String, val set: (String) -> Unit) : Control()

    /** The whole row does something. */
    class Action(val danger: Boolean = false, val run: () -> Unit) : Control()

    /** Only the title and the text. */
    object Info : Control()

    /** A view of its own under the title ([bare]: without the title). [build] returns an android.view.View. */
    class Custom(val bare: Boolean = false, val isChanged: () -> Boolean = { false }, val text: () -> String = { "" },
                 val toUsual: () -> Unit = {}, val build: () -> Any) : Control() {
        override val changed get() = isChanged()
        override fun value() = text()
        override fun reset() = toUsual()
    }
}

/**
 * One setting of a game. [about] is everything there is to say of it: [desc] is what fits under the title, [help] the
 * rest, behind the row's "More". [warn] is said in its place while it is not empty. [shown] is asked last (it may look at the
 * game's files).
 */
class GameOption(
    val id: String,
    val section: String,
    val group: String,
    val title: String,
    val control: Control,
    val about: () -> String = { "" },
    val warn: () -> String = { "" },
    val shown: () -> Boolean = { true },
) {
    val desc: String get() = split(about()).first
    val help: String get() = split(about()).second

    companion object {
        /** Longer than this under a title, a text makes the page a wall of words. */
        const val SHORT = 160

        /** -> what stands under the title, and what is behind "More" ("" = nothing). */
        fun split(text: String): Pair<String, String> {
            val t = text.trim()
            if (t.length <= SHORT) return t to ""
            var i = t.indexOf(". ")
            while (i in 0 until SHORT) {
                val next = t.getOrNull(i + 2)
                // "e.g. so": not the end of a sentence.
                if (i >= 15 && next != null && !next.isLowerCase()) return t.substring(0, i + 1) to t.substring(i + 2).trim()
                i = t.indexOf(". ", i + 1)
            }
            return "" to t
        }
    }
}

/** What the page asks of all the settings together. */
class GameOptions(val all: List<GameOption>) {
    /** The settings of [section], by group, in the order they were given. Those not shown now are among them. */
    fun groups(section: String): List<Pair<String, List<GameOption>>> =
        all.filter { it.section == section }.groupBy { it.group }.toList()

    /** What the player changed, of what is shown. */
    fun changed(): List<GameOption> = all.filter { it.control.changed && it.shown() }

    fun changedIn(section: String): Int = all.count { it.section == section && it.control.changed && it.shown() }

    /**
     * Settings with every word of [query] in the title, the texts or the group's name; those with all of them in the title
     * first. By section, in the order of [sections] (id to title).
     */
    fun find(query: String, sections: List<Pair<String, String>>): List<Pair<String, List<GameOption>>> {
        val words = query.lowercase().split(' ', '\n', '\t').filter { it.isNotEmpty() }
        if (words.isEmpty()) return emptyList()
        fun rank(o: GameOption, section: String): Int {
            val title = o.title.lowercase()
            if (words.all { it in title }) return 0
            val rest = "$title ${o.group} $section ${o.about()}".lowercase()
            return if (words.all { it in rest }) 1 else -1
        }
        return sections.mapNotNull { (id, name) ->
            val hits = all.filter { it.section == id }.map { it to rank(it, name) }.filter { it.second >= 0 && it.first.shown() }
            if (hits.isEmpty()) null else name to hits.sortedBy { it.second }.map { it.first }
        }
    }
}
