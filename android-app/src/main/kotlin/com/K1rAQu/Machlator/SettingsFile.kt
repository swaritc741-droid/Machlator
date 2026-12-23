package com.K1rAQu.Machlator

import java.io.File
import java.util.Properties

/**
 * A small settings file that the launcher and the game, two processes, both write. No Android here (tests/test_overlay).
 */
object SettingsFile {
    /** What is in [f]; empty when it is not there or cannot be read. */
    fun read(f: File): Properties = Properties().also { p -> if (f.isFile) runCatching { f.inputStream().use { p.load(it) } } }

    /**
     * Puts into [target] what differs between [mine] and [known], the values as this side last read or wrote them. A value the
     * other side changed meanwhile is in the file only, and it stays (until 0.3.8 a save wrote everything, and the older of
     * the two put its stale values back). False: the file could not be written.
     */
    fun merge(target: File, mine: Properties, known: Properties): Boolean {
        val p = read(target)
        for (key in mine.stringPropertyNames() + known.stringPropertyNames()) {
            val now = mine.getProperty(key)
            if (now == known.getProperty(key) && p.getProperty(key) != null) continue
            if (now == null) p.remove(key) else if (now != known.getProperty(key) || p.getProperty(key) == null) p.setProperty(key, now)
        }
        val tmp = File(target.parentFile, target.name + ".tmp")
        return try {
            java.io.FileOutputStream(tmp).use { p.store(it, "Machlator live settings"); it.fd.sync() }
            if (!tmp.renameTo(target)) {
                target.delete()
                tmp.renameTo(target)
            }
            true
        } catch (_: Exception) {
            tmp.delete()
            false
        }
    }
}
