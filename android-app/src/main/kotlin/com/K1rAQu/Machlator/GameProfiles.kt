package com.K1rAQu.Machlator

/**
 * What the launcher does differently for a game with a runtime game profile (runtime/profiles/<id>; its id is
 * [GameEntry.profileId]). Every such check is here: the rest of the launcher asks these questions and names no game.
 * Before 0.4.14 the ids were repeated in ControlModel, GameGraphics, OverlayModel and MachlatorJni, and checked in place.
 */
object GameProfiles {
    const val CP2077 = "cp2077"
    const val PALWORLD = "palworld"
    const val POE = "pathofexile"
    const val POE2 = "pathofexile2"
    const val ACSHADOWS = "acshadows"
    const val DEATHSTRANDING = "deathstranding"

    /**
     * When memory is saved: the longest side of a texture, whether the game's heaps are backed only where used (up to
     * [sparseUpToRamMb]), whether what the game does not use goes to storage, whether its textures lie in the heaps'
     * own memory while those are whole, and up to which size of RAM the saving starts by itself.
     */
    private class MemoryProfile(
        val textureSide: Int, val sparseHeaps: Boolean, val coldMemory: Boolean = false, val upToRamMb: Int = 12 * 1024,
        val sparseUpToRamMb: Int = upToRamMb, val heapTextures: Boolean = false,
    )

    private val MEMORY_PROFILES = mapOf(
        "com.nacon.robocoproguecity" to MemoryProfile(256, true),       // RoboCop: Rogue City
        // Assassin's Creed Shadows: 6.8 and 7.6 GB while the world loads, closed by the system on a phone with 16 GB too;
        // 3.8 GB of the GPU's and 2.3 GB free with the saving (logs of 2026-12-23). Since 2026-12-24 a phone with 16 GB keeps
        // the heaps whole, with the textures inside them: 2.4 GB of the phone's memory free in the world against 2.7 with
        // heaps backed where used, and no GPU fault in 5 minutes where every such run had some.
        "com.ubisoft.assassinscreed.Red" to MemoryProfile(256, true, upToRamMb = 16 * 1024, sparseUpToRamMb = 12 * 1024,
            heapTextures = true),
        // No Man's Sky: 5.3 GiB of textures while a world loads (0.5.14 log), none of them in a heap.
        "uk.co.hellogames.nms" to MemoryProfile(512, false),
        // Rust: 7.2 GB of its own and 2.5 GB of the GPU's before its menu is there (0.5.80 logs), most of it unused.
        "com.Facepunch-Studios-LTD.Rust" to MemoryProfile(512, false, coldMemory = true),
    )

    private fun memoryProfile(bundleId: String): MemoryProfile? =
        MEMORY_PROFILES.entries.firstOrNull { bundleId.startsWith(it.key, ignoreCase = true) }?.value

    /** A keyboard-and-mouse template of its own (ControlModel.KBM_CP2077), offered next to the general ones. */
    fun hasOwnKeyboardLayout(id: String?): Boolean = id == CP2077

    /** Groups of switches in "Game graphics" (GameGraphics; Cyberpunk 2077's presets, Palworld's view distance, the shadows
     *  and plants of Path of Exile 2, the ground of Assassin's Creed Shadows, the texture filtering of Death Stranding). */
    fun hasGraphicsGroups(id: String?): Boolean = id == CP2077 || id == PALWORLD || id == POE2 || id == ACSHADOWS || id == DEATHSTRANDING

    /** Settings of its own at all: the game's page has a section for them, the same as the panel's page in the game. */
    fun hasSettings(id: String?): Boolean = hasGraphicsGroups(id) || hasPopulation(id) || hasOwnGamepadSwitch(id)

    /** The crowd density setting (GameGraphics.applyPopulation). */
    fun hasPopulation(id: String?): Boolean = id == CP2077

    /** The game's own FSR 3 frame generation menu on its page. */
    fun hasGameFrameGeneration(id: String?): Boolean = id == CP2077

    /** A switch between the game's own gamepad controls and the runtime's pad-as-mouse (Path of Exile). */
    fun hasOwnGamepadSwitch(id: String?): Boolean = id == POE || id == POE2

    /** The in-game "Game graphics" page holds this profile's own settings and is named "Game profile" / "Profile". */
    fun graphicsPageIsProfile(id: String?): Boolean = id == POE || id == POE2 || id == ACSHADOWS || id == DEATHSTRANDING

    /** Its "Memory for the game" setting, with its own text; up to 0.4.12 it was the only game with one (a global one). */
    fun hasOwnMemoryText(id: String?): Boolean = id == CP2077

    /** The global "Memory for the game" of 0.4.12 and older was this profile's: carried over into its per-game setting. */
    fun inheritsGlobalMemorySetting(id: String?): Boolean = id == CP2077

    /**
     * Games that run out of memory on phones (by bundle id; owner, 2026-12-19): their page has a panel that saves some,
     * smaller textures, heaps backed only where used, unused memory on storage (MACHLATOR_TEXTURE_MAX,
     * MACHLATOR_SPARSE_HEAPS, MACHLATOR_COLD_MEMORY).
     */
    fun hasMemoryProfile(bundleId: String): Boolean = memoryProfile(bundleId) != null

    /** Such a game saves memory without being asked on a phone with no more RAM than its profile names, 12 GB for most
     *  ([ramMb]: what the phone has, a little below what it is sold with; 0 = not known). */
    fun savesMemoryByItself(bundleId: String, ramMb: Int): Boolean = ramMb > 0 && ramMb <= (memoryProfile(bundleId)?.upToRamMb ?: 0)

    /** What such a phone starts the game with: the longest side of a texture (0 = as the game made them). */
    fun textureSideByItself(bundleId: String, ramMb: Int): Int =
        if (savesMemoryByItself(bundleId, ramMb)) memoryProfile(bundleId)!!.textureSide else 0

    /** And whether its heaps are backed only where used. */
    fun sparseHeapsByItself(bundleId: String, ramMb: Int): Boolean =
        savesMemoryByItself(bundleId, ramMb) && memoryProfile(bundleId)!!.let { it.sparseHeaps && ramMb <= it.sparseUpToRamMb }

    /** Whether its textures lie in the memory of the game's heaps (MachlatorJni.EXP_HEAP_TEXTURES): only while the heaps are
     *  whole, those backed where used hold their textures anyway. */
    fun heapTexturesByItself(bundleId: String, ramMb: Int): Boolean =
        savesMemoryByItself(bundleId, ramMb) && memoryProfile(bundleId)!!.heapTextures

    /** And whether the memory it does not use goes to storage. */
    fun coldMemoryByItself(bundleId: String, ramMb: Int): Boolean =
        savesMemoryByItself(bundleId, ramMb) && memoryProfile(bundleId)!!.coldMemory

    /**
     * Games whose GPU hangs on Turnip while its LRZ is on (MACHLATOR_TURNIP_NOLRZ, configure_driver in game_runner.cpp):
     * they start without it unless the player unticks the switch. Only games a run without LRZ has helped.
     */
    fun hangsWithLrz(bundleId: String): Boolean = bundleId.startsWith("com.plaion.DeadIsland2", ignoreCase = true)

    /**
     * Games whose picture flickers with the preamble of Turnip's compiler (what a shader works out once for a whole draw) on
     * this chip: they start without it (MACHLATOR_TURNIP_NOPREAMBLE, turnip_options.hpp) unless the player unticks the switch.
     * Baldur's Gate 3 on an Adreno 740 (issue 107, 2026-12-25): the ground flickered in every run, with the changes to the
     * game's code and without them, and not in the one run without the preamble. The chips are those with an Adreno 7xx,
     * by [android.os.Build.SOC_MODEL]; it has not been seen on the 8xx, and without the preamble a draw costs more.
     */
    fun flickersWithPreamble(bundleId: String, socModel: String): Boolean =
        isBaldursGate3(bundleId) && socModel.uppercase().let { soc -> ADRENO_7XX.any { soc.startsWith(it) } }

    private val ADRENO_7XX = listOf("SM8450", "SM8475", "SM8550", "QCS8550", "QCM8550", "SG8275", "SM8635", "SM8650",
        "SM7475", "SM7550", "SM7675")

    /**
     * Games that ask for Apple's 8th GPU family (M2) and take another way without it: they get the switch that answers yes
     * (MACHLATOR_APPLE8). Assassin's Creed Shadows, 2026-12-23: whether that way is faster here is not known.
     */
    fun asksForApple8(bundleId: String): Boolean = bundleId.startsWith("com.ubisoft.assassinscreed.Red", ignoreCase = true)

    /**
     * What a game's Java starts with here (by bundle id; owner, 2026-12-19), before the player's own options, which win.
     * Project Zomboid: its Mac build asks for ZGC, which cannot run here, so its Java falls back to G1 with a heap of 3 GB.
     * The values are the ones the Zomdroid port settled on for Build 42: short collections, unused heap given back soon,
     * equal strings kept once; a phone with 8 GB or less gets 2 GB of heap (the game needs 1.4 to 1.8 GB alive).
     */
    fun javaOptionsByItself(bundleId: String, ramMb: Int): String {
        if (!bundleId.equals("Project Zomboid", ignoreCase = true)) return ""
        val heap = if (ramMb in 1..8 * 1024) "-Xmx2048m " else ""
        return "-Xms512m $heap-XX:MaxGCPauseMillis=120 -XX:+UseStringDeduplication -XX:MinHeapFreeRatio=10 " +
            "-XX:MaxHeapFreeRatio=20 -XX:ParallelGCThreads=6 -XX:ConcGCThreads=2"
    }

    /**
     * A Nintendo Switch game packed as a Mac app by nxnative (runtime/engines/nxnative, is_shell): its buttons have that
     * pad's letters ([PadButtons.nintendo]). Told by the app's files, as each game's bundle has an id of its own.
     */
    fun isNintendo(app: java.io.File): Boolean = java.io.File(app, "Contents/MacOS/dmhost").isFile && java.io.File(app, "Contents/Resources/dm").isDirectory

    /** Cyberpunk 2077 from any store (by bundle id): its profile's own Debug switches are offered. */
    fun isCyberpunk(bundleId: String): Boolean = bundleId.startsWith("com.cdprojektred.cyberpunk", ignoreCase = true)

    /** Baldur's Gate 3: the changes its profile (runtime/profiles/bg3) makes to the game's code can be turned off. */
    fun isBaldursGate3(bundleId: String): Boolean = bundleId.startsWith("com.larian.bg3", ignoreCase = true)

    /** Death Stranding: its main thread waits for work in a command queue of its own (MACHLATOR_QUEUE_AHEAD, on by its profile). */
    fun isDeathStranding(bundleId: String): Boolean = bundleId.startsWith("com.505games.deathstranding", ignoreCase = true)

    /**
     * NBA 2K Arcade of any year: where the CPU sees graphics memory without its cache (no Snapdragon does), its profile
     * (runtime/profiles/nba2k) gives the game's large buffer ordinary memory.
     */
    fun isNba2k(bundleId: String): Boolean = bundleId.startsWith("com.2ksports.nba2k", ignoreCase = true)

    /** Cronos: The New Dawn: with Turnip its profile (runtime/profiles/cronos) turns some of the Debug switches on. */
    fun isCronos(bundleId: String): Boolean = bundleId.equals("com.bloober.Cronos", ignoreCase = true)

    /** Games whose hero walks after the cursor: the pad-as-mouse scheme starts as WALK (by bundle id). */
    fun walksAfterCursor(bundleId: String): Boolean = bundleId.startsWith("com.GGG.PathOfExile", ignoreCase = true)
}
