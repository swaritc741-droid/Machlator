package com.K1rAQu.Machlator

import java.io.File
import java.nio.file.Files
import java.nio.file.StandardCopyOption

/**
 * The files of the games NxNative makes on the phone (the owner's fork of nxnative, folder machlator/ there): where they lie,
 * what a player can set for one, and what has to stand in one before it starts. NxNative unpacks and prepares a game;
 * from then on the game is one of the library's own, with NxNative's settings on its page.
 *
 * The layout is NxNative's (machlator/README.md of the fork):
 *   NxNative Games/<title>_build/nxnative-game.txt           what was unpacked: name, state ("ready"), app
 *   NxNative Games/<title>_build/<name>.app                  the game; its program is Contents/MacOS/nxnative-game
 *     Contents/Resources/icon.jpg                            its icon (before 0.1.25 only in extract/v<version>/)
 *     Contents/Resources/nxnative.txt                        NxNative.app's Contents folder
 *     Contents/Resources/dm/env.txt                          variables for the engine, the player's choices among them
 *     Contents/Resources/dm/nxnative-settings.<en|ru>.tsv    the settings, from 0.1.25 on
 *
 * Android-free (tests/test_library runs it on the PC).
 */
object NxNativeFiles {
    /** NxNative's own bundle. */
    const val APP_ID = "org.nxnative.machlator"
    private const val LAUNCHER = "nxnative-game"
    private const val MARKER = "nxnative-game.txt"
    private const val ICON = "icon.jpg"
    private const val LIBRARY_VAR = "DM_NVN_RUNTIME_LIBRARY"
    // The two lines around the player's choices in env.txt (main.m write_env, nxsettings.py BEGIN and END).
    private const val BEGIN = "# NxNative settings"
    private const val END = "# NxNative settings end"

    private fun at(app: File, path: String) = File(app, "Contents/$path")
    private fun env(app: File) = at(app, "Resources/dm/env.txt")

    /** The folder NxNative made for the game [app] (its unpacked files are there too); null for any other bundle. */
    fun folderOf(app: File): File? = app.absoluteFile.parentFile
        ?.takeIf { it.name.endsWith("_build") && File(it, MARKER).isFile && at(app, "MacOS/$LAUNCHER").isFile }

    /** Where the NxNative at [nxApp] keeps its games: beside its own folder, which goes when it is deleted. */
    fun gamesDir(nxApp: File): File? = nxApp.absoluteFile.parentFile?.parentFile?.let { File(it, "NxNative Games") }

    /** The games of [gamesDir] that are ready to start. */
    fun games(gamesDir: File): List<File> = gamesDir.listFiles().orEmpty().sortedBy { it.name }
        .filter { it.isDirectory && it.name.endsWith("_build") }.mapNotNull { build ->
            val about = runCatching { File(build, MARKER).readLines() }.getOrNull().orEmpty()
                .associate { it.substringBefore('=') to it.substringAfter('=', "") }
            about["app"]?.takeIf { about["state"] == "ready" && it.endsWith(".app") && '/' !in it }?.let { File(build, it) }
                ?.takeIf { folderOf(it) != null && at(it, "Info.plist").isFile }
        }

    /** The game's icon, a JPEG picture. */
    fun icon(app: File): File? {
        at(app, "Resources/$ICON").takeIf { it.isFile }?.let { return it }
        return folderOf(app)?.let { File(it, "extract").listFiles() }.orEmpty().map { File(it, ICON) }.filter { it.isFile }
            .maxByOrNull { it.lastModified() }
    }

    fun isJpeg(data: ByteArray): Boolean = data.size > 3 && data[0] == 0xFF.toByte() && data[1] == 0xD8.toByte() && data[2] == 0xFF.toByte()

    // ---- settings

    /** One setting. [needs]: it counts only while another variable has a value. A toggle's [values]: on, off. */
    class Row(val name: String, val toggle: Boolean, val section: String, val usual: String, val needs: Pair<String, String>?,
              val label: String, val note: String, val values: List<Pair<String, String>>)

    /** The lines of a settings file (nxsettings.py says what stands in one). A line that cannot be read is left out. */
    fun rows(text: String): List<Row> = text.lines().filter { !it.startsWith("#") }.mapNotNull { line ->
        val f = line.split('\t')
        if (f.size < 10) return@mapNotNull null
        fun pair(s: String) = s.substringBefore('=') to s.substringAfter('=', "")
        Row(f[0], f[1] == "toggle", f[2], f[3], f[4].takeIf { it.isNotEmpty() }?.let { pair(it) }, f[6], f[7], f.drop(8).map { pair(it) })
            .takeIf { r -> r.name.isNotEmpty() && r.values.any { it.first == r.usual } && (!r.toggle || r.values.size == 2) }
    }

    /** Of env.txt: what the player's own lines set (the first line of a variable counts), and what was chosen in the settings. */
    class Env(val own: Map<String, String>, val chosen: Map<String, String>)

    fun env(text: String): Env {
        val own = LinkedHashMap<String, String>()
        val chosen = LinkedHashMap<String, String>()
        var ours = false
        for (line in text.lines()) {
            val s = line.trim()
            when {
                s == BEGIN -> ours = true
                s == END -> ours = false
                s.startsWith("#") || s.indexOf('=') < 1 -> {}
                else -> (if (ours) chosen else own).putIfAbsent(s.substringBefore('=').trim(), s.substringAfter('='))
            }
        }
        return Env(own, chosen)
    }

    /** env.txt with [chosen] in place of the earlier choices and, when given, the shader translator's file; every other line stays. */
    fun withChoices(text: String, chosen: Map<String, String>, library: String? = null): String {
        val out = StringBuilder()
        if (library != null) out.append("$LIBRARY_VAR=$library\n")
        if (chosen.isNotEmpty()) {
            out.append(BEGIN).append('\n')
            for ((k, v) in chosen) out.append("$k=$v\n")
            out.append(END).append('\n')
        }
        var ours = false
        for (line in text.removeSuffix("\n").takeIf { it.isNotEmpty() }?.split('\n').orEmpty()) {
            when {
                line == BEGIN -> ours = true
                ours -> if (line == END) ours = false
                library != null && line.startsWith("$LIBRARY_VAR=") -> {}
                else -> out.append(line).append('\n')
            }
        }
        return out.toString()
    }

    /** The settings of one game, read when made; a choice is written into the game at once. */
    class Settings(private val app: File, russian: Boolean) {
        val rows: List<Row> = runCatching { at(app, "Resources/dm/nxnative-settings.${if (russian) "ru" else "en"}.tsv").readText() }
            .getOrNull()?.let { rows(it) }.orEmpty()
        private val env = env(readEnv(app))
        // Only what the game still offers: an update of the game or of NxNative can take a value away.
        private val chosen = LinkedHashMap(env.chosen.filter { (k, v) -> rows.any { r -> r.name == k && r.values.any { it.first == v } } })

        /** Set by a line of the player's own in env.txt: that line counts, not a choice made here. */
        fun fixed(r: Row): Boolean = r.name in env.own
        fun value(r: Row): String = env.own[r.name] ?: chosen[r.name] ?: r.usual
        fun shown(r: Row): Boolean {
            val (name, value) = r.needs ?: return true
            return rows.firstOrNull { it.name == name }?.let { value(it) == value } ?: true
        }
        fun changed(): List<Row> = rows.filter { !fixed(it) && it.name in chosen && shown(it) }

        /** False when the game's folder cannot be written to: the choice does not count then. */
        fun choose(r: Row, value: String): Boolean {
            if (value(r) == value) return true
            val before = chosen[r.name]
            if (value == r.usual) chosen.remove(r.name) else chosen[r.name] = value
            if (writeEnv(app, withChoices(readEnv(app), chosen))) return true
            if (before == null) chosen.remove(r.name) else chosen[r.name] = before
            return false
        }
    }

    private fun readEnv(app: File): String = env(app).takeIf { it.isFile }?.readText().orEmpty()

    /** Written beside and moved into place: a write cut short never leaves half a file. */
    private fun write(to: File, text: String): Boolean {
        val part = File(to.path + ".part")
        return runCatching { part.writeText(text); replace(part, to) }.isSuccess.also { if (!it) part.delete() }
    }

    private fun replace(part: File, to: File) { Files.move(part.toPath(), to.toPath(), StandardCopyOption.ATOMIC_MOVE) }

    private fun writeEnv(app: File, text: String): Boolean = write(env(app), text)

    // ---- before a start

    enum class Trouble { NO_NXNATIVE, NO_ENGINE_COPY, NOT_WRITABLE }

    private fun engine(nxApp: File) = at(nxApp, "Resources/engine/dmhost")

    fun hasEngine(nxApp: File): Boolean = engine(nxApp).isFile

    /** NxNative.app as the game was last told ([ready]), for a library that has no entry of it. */
    fun toldNxNative(app: File): File? = runCatching { at(app, "Resources/nxnative.txt").readText().lines()[0] }.getOrNull()
        ?.let { File(it) }?.takeIf { it.name == "Contents" }?.parentFile

    /** Both engines as they are now, in a word: equal words, nothing to compare byte by byte. */
    private fun stamp(from: File, to: File) = listOf(from.path, from.length(), from.lastModified(), to.length(), to.lastModified()).joinToString("|")

    /** As much of [buf] as the stream still has (InputStream.readNBytes is there only from Android 13 on). */
    private fun fill(s: java.io.InputStream, buf: ByteArray): Int {
        var n = 0
        while (n < buf.size) { val got = s.read(buf, n, buf.size - n); if (got < 0) break; n += got }
        return n
    }

    private fun same(a: File, b: File): Boolean {
        if (a.length() != b.length()) return false
        a.inputStream().use { x -> b.inputStream().use { y ->
            val one = ByteArray(1 shl 18)
            val two = ByteArray(1 shl 18)
            while (true) {
                val n = fill(x, one)
                if (fill(y, two) != n) return false
                if (n == 0) return true
                for (i in 0 until n) if (one[i] != two[i]) return false
            }
        } }
    }

    /**
     * What NxNative's own Play does before it starts [app]: NxNative's engine goes into the game (NxNative may have been
     * updated since the last start), and the game is told where NxNative and its shader translator are. Null, or what
     * went wrong. [known]: what [remember] was given after the last look, so equal engines are not read again. Off the UI thread.
     */
    fun ready(app: File, nxApp: File?, known: String?, remember: (String) -> Unit): Trouble? {
        if (nxApp == null || !hasEngine(nxApp)) return Trouble.NO_NXNATIVE
        val from = engine(nxApp)
        val to = at(app, "MacOS/dmhost")
        if (!to.isFile || stamp(from, to) != known) {
            if (!to.isFile || !runCatching { same(from, to) }.getOrDefault(false)) {
                val part = File(to.path + ".part")
                val copied = runCatching { from.copyTo(part, overwrite = true); part.setExecutable(true); check(part.length() == from.length()); replace(part, to) }
                if (copied.isFailure) { part.delete(); return Trouble.NO_ENGINE_COPY }
            }
            remember(stamp(from, to))
        }
        val told = at(app, "Resources/nxnative.txt")
        val contents = File(nxApp, "Contents").path + "\n"
        if (runCatching { told.readText() }.getOrNull() != contents && !write(told, contents)) return Trouble.NOT_WRITABLE
        val before = readEnv(app)
        val now = withChoices(before, env(before).chosen, at(nxApp, "Frameworks/libnxtranslate.dylib").path)
        return if (now == before || writeEnv(app, now)) null else Trouble.NOT_WRITABLE
    }
}
