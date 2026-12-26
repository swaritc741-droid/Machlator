package com.K1rAQu.Machlator

/** The text of the debug tab's variables field, one NAME=value a line. Without Android classes (tests/test_library). */
object RuntimeVars {
    const val TEXTURE_MAX = "MACHLATOR_TEXTURE_MAX"
    const val DRIVER_HEAP = "MACHLATOR_DRIVER_HEAP"
    const val SPARSE_HEAPS = "MACHLATOR_SPARSE_HEAPS"
    const val COLD_MEMORY = "MACHLATOR_COLD_MEMORY"
    const val TURNIP_NOLRZ = "MACHLATOR_TURNIP_NOLRZ"
    const val TURNIP_NOPREAMBLE = "MACHLATOR_TURNIP_NOPREAMBLE"
    const val PAD_XINPUT_ORDER = "MACHLATOR_PAD_XINPUT_ORDER"
    /** =0: the screen keeps the refresh rate it has (GameActivity, not the runtime, asks for the fastest). */
    const val FAST_DISPLAY = "MACHLATOR_FAST_DISPLAY"

    /**
     * Test switches that are gone, with what they turned on (0.6.15): the search for Resident Evil Village's lost GPU, solved
     * in 0.5.44, guesses that did not hold, and old ways kept to compare with.
     */
    private val GONE = setOf("MACHLATOR_TURNIP_NO_OVERLAP", "MACHLATOR_TURNIP_ONE_WAVE", "MACHLATOR_TURNIP_NO_SCALAR_ALU",
        "MACHLATOR_KEEP_PIPELINES", "MACHLATOR_INDIRECT_PLAIN", "MACHLATOR_INDIRECT_COUNT", "MACHLATOR_SCHEDULED_LATE",
        "MACHLATOR_ICB_UNPACK", "MACHLATOR_SPARSE_PLAIN", "MACHLATOR_AIR_STATIC_INIT_TRACE")

    /** [text] without the lines of switches that are [GONE]: no box shows them any more. */
    fun withoutGone(text: String): String =
        if (text.lines().none { nameOf(it) in GONE }) text else text.lines().filter { nameOf(it) !in GONE }.joinToString("\n")

    /** The texture quality setting: the longest side of a texture, 0 = as the game made it. */
    val TEXTURE_SIDES = listOf(0, 1024, 512, 256, 128, 64)

    /** [text] with [name] set to [value] (or removed when null), other lines as they are. */
    fun with(text: String, name: String, value: String?): String {
        val lines = text.lines().filter { it.isNotBlank() && nameOf(it) != name }.toMutableList()
        if (value != null) lines += "$name=$value"
        return lines.joinToString("\n")
    }

    /**
     * Whether a switch's box is ticked when its variable is [now] (null = not in the field). [value] is what the switch
     * writes; for one that is on by itself that value turns it off, so it is ticked unless the field holds it.
     */
    fun ticked(now: String?, value: String, onByDefault: Boolean): Boolean = (now == value) != onByDefault

    /** What the field gets for the switch when its box is [ticked] or not; null = no line. */
    fun valueFor(ticked: Boolean, value: String, onByDefault: Boolean): String? = if (ticked != onByDefault) value else null

    /**
     * Whether the runtime sets [PAD_XINPUT_ORDER] by itself for a Unity game with these files in Data/Managed: Rewired's part
     * for Windows without the one for the Mac, a converted game. The rule is runtime/engines/unity/rewired_files.hpp's: change both.
     */
    fun windowsRewired(managed: List<String>): Boolean {
        val dlls = managed.filter { it.endsWith(".dll") }
        return dlls.any { it.startsWith("Rewired_Windows") } && dlls.none { it.startsWith("Rewired_OSX") }
    }

    /** What [moveOut] leaves in the field, and the texture limit it found there (0 = none). */
    class Moved(val text: String, val textureSide: Int)

    /**
     * The field as 0.5.6 and older saved it, for the settings that left it: the texture limit is an ordinary setting now
     * (a size that setting does not offer stays in the field, which wins over it), the driver's heap is on by itself, and
     * a game with a memory profile ([GameProfiles.hasMemoryProfile]) has a switch for its heaps.
     */
    fun moveOut(text: String, memoryProfile: Boolean): Moved {
        var out = text
        val side = valueOf(text, TEXTURE_MAX)?.toIntOrNull()?.takeIf { it > 0 && it in TEXTURE_SIDES } ?: 0
        if (side > 0) out = with(out, TEXTURE_MAX, null)
        if (valueOf(text, DRIVER_HEAP) == "1") out = with(out, DRIVER_HEAP, null)
        if (memoryProfile) out = with(out, SPARSE_HEAPS, null)
        return Moved(out, side)
    }

    private fun bare(line: String) = line.trim().removePrefix("export ").trim()
    private fun nameOf(line: String): String? = bare(line).takeIf { '=' in it }?.substringBefore('=')?.trim()

    /** The value of the last line that sets [name]: the one that counts. */
    private fun valueOf(text: String, name: String): String? =
        text.lines().lastOrNull { nameOf(it) == name }?.let { bare(it).substringAfter('=').trim().removeSurrounding("\"") }
}
