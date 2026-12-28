package com.K1rAQu.Machlator

/**
 * The launcher's texts in one language as the APK's assets carry them (l10n/<language>.txt, written by
 * tools/launcher_strings.py from res/values): for a phone whose system gives texts in another language than the one
 * asked for ([L10n]). A line is a text's name, a tab and the text; a counted text has a line for each form, "name#few".
 */
class TextTable(file: String) {
    private val texts = HashMap<String, String>()

    init {
        for (line in file.lineSequence()) {
            val tab = line.indexOf('\t')
            if (tab > 0) texts[line.substring(0, tab)] = plain(line, tab + 1)
        }
    }

    val names: Set<String> get() = texts.keys

    fun text(name: String): String? = texts[name]

    /** [form]: "one", "few", "many"...; every counted text has "other". */
    fun counted(name: String, form: String): String? = texts["$name#$form"] ?: texts["$name#other"]

    /** A text has no line breaks or tabs of its own in the file: they are \n, \r and \t there, and a backslash is \\. */
    private fun plain(line: String, from: Int): String {
        if (line.indexOf('\\', from) < 0) return line.substring(from)
        val out = StringBuilder(line.length - from)
        var i = from
        while (i < line.length) {
            val c = line[i++]
            if (c != '\\' || i == line.length) out.append(c)
            else when (val e = line[i++]) {
                'n' -> out.append('\n')
                'r' -> out.append('\r')
                't' -> out.append('\t')
                else -> out.append(e)
            }
        }
        return out.toString()
    }
}
