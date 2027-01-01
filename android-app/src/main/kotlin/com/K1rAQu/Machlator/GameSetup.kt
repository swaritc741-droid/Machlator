package com.K1rAQu.Machlator

import android.content.Context
import java.io.File
import java.util.Locale

/**
 * What a game starts with: the launcher's own settings of it (SharedPreferences, only the launcher writes these) and
 * [live], the values the in-game panel changes too (a file both processes read). Also what the settings need to know of
 * the game's files; that is looked up once and kept until [lookAgain].
 */
class GameSetup(private val ctx: Context, val game: GameEntry) {
    companion object {
        /** The executable "Start" opens in a bundle with several (absolute path); absent = ask. */
        private const val KEY_LAUNCH_TARGET = "launch_target"
        private const val KEY_STEAM_MODE = "steam_mode"
        /** The player set "Start with Steam" themselves; until then it follows the default (on for a Steam install). */
        private const val KEY_STEAM_MODE_CHOSEN = "steam_mode_chosen"
        private const val KEY_DEBUG_CLEANUP_1208 = "debug_cleanup_20261208"  // once: every debugging switch off

        /** RAM the kernel manages, MiB (/proc/meminfo MemTotal: a little under the advertised size), 0 = unreadable. */
        val DEVICE_RAM_MB: Int by lazy {
            try {
                File("/proc/meminfo").useLines { lines ->
                    lines.first { it.startsWith("MemTotal:") }.split(Regex("\\s+"))[1].toLong() / 1024
                }.toInt()
            } catch (_: Exception) {
                0
            }
        }

        /**
         * "Memory the game sees" choices, MiB (0 = the device's real RAM). Only sizes below the phone's own RAM: an
         * 8 GB phone (~7.4 GiB managed) is not offered "8 GB", which would be more than it has.
         */
        val GAME_RAM_OPTIONS_MB: List<Int>
            get() = listOf(0) + listOf(8192, 6144, 4096).filter { DEVICE_RAM_MB == 0 || it < DEVICE_RAM_MB }
        val GAME_RAM_LABELS: List<String>
            get() = GAME_RAM_OPTIONS_MB.map { if (it == 0) str(R.string.auto) else str(R.string.gb_2, it / 1024) }

        /** Twelve hex digits ("aa:bb:cc:dd:ee:ff", '-' or no separators): what the runtime takes as the Mac's address. */
        fun isMacAddress(text: String): Boolean {
            val digits = text.filter { it !in ":-. " }
            return digits.length == 12 && digits.all { it.isDigit() || it.lowercaseChar() in 'a'..'f' }
        }
    }

    var renderHeight = GameActivity.DEFAULT_RENDER_HEIGHT
    var textureChoice: Int? = null      // RuntimeVars.TEXTURE_SIDES; null = not chosen by the player
    var sparseChoice: Boolean? = null   // only for a game with a memory profile; null = not chosen
    var coldChoice: Boolean? = null     // the game's unused memory goes to storage; null = not chosen
    var alarmSec = 0
    var driverId = DriverStore.SYSTEM_ID
    val tuFlags = mutableSetOf<String>()
    var tuDebugExtra = ""
    var tuAutotune = ""
    var ir3Debug = ""
    var debugMode = false
        set(v) { field = v; live.debugMode = v }  // Debug-only choices apply only in debug mode
    var debugLog = false
    var shaderDebug = false
    var gpuBreadcrumbs = false
    var splitDraws = MachlatorJni.SPLIT_DRAWS_AUTO  // Debug: split large indexed draws (Auto / Off / On)
    var perfDiag = false
    var abFlags = 0  // MachlatorJni.AB_*: old code paths for A/B runs (debug mode only)
    /** "NAME=value" lines of the debug section. */
    var envVars = ""
    var launchOptions = ""
    var javaOptions = ""
    var discordStub = true
    var steamDrmFree = false
    /** Mac App Store game: the en0 address of the Mac it was downloaded on (RunnerConfig::mac_address); "" = none. */
    var macAddress = ""
    /** True if the bundle is known to check a Mac App Store receipt (observed exit(173) even without _MASReceipt). */
    private var appStoreCheck = false
    /** "Steam" (Valve's client through the Steam host) or "Offline" (the runtime's offline libsteam_api), per game. */
    var steamMode = false
    var live = LiveSettings()
        private set

    /** Memory the game is told the machine has, MiB; 0 = the device's real RAM. This game's own (LiveSettings). */
    var gameRamMb: Int
        get() = live.gameRamMb.let { if (it in GAME_RAM_OPTIONS_MB) it else 0 }
        set(v) { live.gameRamMb = v }

    fun prefs() = LogStorage.gamePrefs(ctx)
    fun dataDir(): File = GameLibrary.dataDir(ctx, game.id)
    fun exe(): File = File(game.exePath)

    fun load() {
        val p = prefs()
        live = LiveSettings.load(ctx)
        renderHeight = GameActivity.resolutionForHeight(
            p.getInt(LogStorage.KEY_RENDER_HEIGHT, GameActivity.DEFAULT_RENDER_HEIGHT),
        ).third
        alarmSec = when (p.getInt(LogStorage.KEY_ALARM_SEC, 0)) { 30 -> 30; 15 -> 15; else -> 0 }
        driverId = p.getString(LogStorage.KEY_VK_DRIVER, DriverStore.SYSTEM_ID) ?: DriverStore.SYSTEM_ID
        tuFlags.clear()
        tuFlags += TuDebugFlags.parse(p.getString(LogStorage.KEY_TU_DEBUG, "") ?: "")
        tuDebugExtra = p.getString(LogStorage.KEY_TU_DEBUG_EXTRA, "") ?: ""
        tuAutotune = (p.getString(LogStorage.KEY_TU_AUTOTUNE, "") ?: "")
            .let { v -> if (TuDebugFlags.AUTOTUNE_ALGOS.any { it.name == v }) v else "" }
        ir3Debug = (p.getString(LogStorage.KEY_IR3_DEBUG, "") ?: "")
            .let { v -> if (TuDebugFlags.IR3_DEBUG_OPTIONS.any { it.name == v }) v else "" }
        debugLog = p.getBoolean(LogStorage.KEY_DEBUG_LOG, false)
        shaderDebug = p.getBoolean(LogStorage.KEY_SHADER_DEBUG, false)
        perfDiag = p.getBoolean(LogStorage.KEY_PERF_DIAG, false)
        gpuBreadcrumbs = p.getBoolean(LogStorage.KEY_GPU_BREADCRUMBS, false)
        splitDraws = p.getInt(LogStorage.KEY_SPLIT_DRAWS, MachlatorJni.SPLIT_DRAWS_AUTO)
            .let { if (it == MachlatorJni.SPLIT_DRAWS_OFF || it == MachlatorJni.SPLIT_DRAWS_ON) it else MachlatorJni.SPLIT_DRAWS_AUTO }
        abFlags = p.getInt(LogStorage.KEY_AB_FLAGS, 0).let { f ->
            // A CPU count above this phone's cores (settings carried over from another phone) falls back to "System".
            val count = (f and MachlatorJni.EXP_CPU_COUNT_MASK) ushr MachlatorJni.EXP_CPU_COUNT_SHIFT
            val g = if (count > LiveSettings.CPU_COUNT) f and MachlatorJni.EXP_CPU_COUNT_MASK.inv() else f
            // Switches retired in the 2026-12-08 clean-up are dropped, so a saved one cannot stay on unseen.
            g and MachlatorJni.DEBUG_FLAGS_KNOWN
        }
        discordStub = p.getBoolean(LogStorage.KEY_DISCORD_STUB, true)
        steamDrmFree = p.getBoolean(LogStorage.KEY_STEAM_DRM_FREE, false)
        macAddress = p.getString(LogStorage.KEY_MAC_ADDRESS, "") ?: ""
        if (macAddress.isEmpty()) {
            val savedGlobal = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
                .getString(LogStorage.KEY_LAST_MAC_ADDRESS, "") ?: ""
            if (isMacAddress(savedGlobal)) macAddress = savedGlobal
        }
        appStoreCheck = p.getBoolean(LogStorage.KEY_APP_STORE_CHECK, false)
        // On by default for a Steam store install, or a copied Steam bundle when the Steam client is ready.
        steamMode = if (p.getBoolean(KEY_STEAM_MODE_CHOSEN, false)) p.getBoolean(KEY_STEAM_MODE, false)
            else isSteamInstall() || (canUseSteamMode() && SteamRuntime.installedVersion(ctx) != null && SteamHost.signedIn(ctx))
        // First start of a build with the debug switch: an installation that already has saved settings keeps
        // behaving exactly as before (its diagnostics, flags and run limit stay applied); a fresh one starts clean.
        debugMode = if (p.contains(LogStorage.KEY_DEBUG_MODE)) p.getBoolean(LogStorage.KEY_DEBUG_MODE, false)
        else p.contains(LogStorage.KEY_PERF_DIAG) || p.contains(LogStorage.KEY_TU_DEBUG)
        // 2026-12-08 clean-up (the user's request: no debugging left on): once, every debugging switch is turned off.
        // The Turnip flags and the run limit are kept as values; they apply only while debug mode is on again.
        if (!p.getBoolean(KEY_DEBUG_CLEANUP_1208, false)) {
            debugMode = false
            perfDiag = false
            debugLog = false
            shaderDebug = false
            gpuBreadcrumbs = false
            abFlags = abFlags and MachlatorJni.EXP_CPU_COUNT_MASK
            p.edit()
                .putBoolean(LogStorage.KEY_DEBUG_MODE, false)
                .putBoolean(LogStorage.KEY_PERF_DIAG, false)
                .putBoolean(LogStorage.KEY_DEBUG_LOG, false)
                .putBoolean(LogStorage.KEY_SHADER_DEBUG, false)
                .putBoolean(LogStorage.KEY_GPU_BREADCRUMBS, false)
                .putInt(LogStorage.KEY_AB_FLAGS, abFlags)
                .putBoolean(KEY_DEBUG_CLEANUP_1208, true)
                .apply()
        }
        textureChoice = if (p.contains(LogStorage.KEY_TEXTURE_MAX))
            p.getInt(LogStorage.KEY_TEXTURE_MAX, 0).takeIf { it in RuntimeVars.TEXTURE_SIDES } else null
        sparseChoice = if (p.contains(LogStorage.KEY_SPARSE_HEAPS)) p.getBoolean(LogStorage.KEY_SPARSE_HEAPS, false) else null
        coldChoice = if (p.contains(LogStorage.KEY_COLD_MEMORY)) p.getBoolean(LogStorage.KEY_COLD_MEMORY, false) else null
        if (!p.getBoolean(LogStorage.KEY_VARS_MOVED, false)) {
            // Up to 0.5.6 debug variables, which counted only in debug mode. A game with a memory profile starts with that.
            val profile = GameProfiles.hasMemoryProfile(game.bundleId)
            val moved = RuntimeVars.moveOut(p.getString(LogStorage.KEY_ENV_VARS, "") ?: "", profile)
            if (debugMode && !profile && moved.textureSide > 0) textureChoice = moved.textureSide
            p.edit().putBoolean(LogStorage.KEY_VARS_MOVED, true).putString(LogStorage.KEY_ENV_VARS, moved.text)
                .apply { textureChoice?.let { putInt(LogStorage.KEY_TEXTURE_MAX, it) } }.apply()
        }
        envVars = RuntimeVars.withoutGone(p.getString(LogStorage.KEY_ENV_VARS, "") ?: "")
        launchOptions = p.getString(LogStorage.KEY_LAUNCH_OPTIONS, "") ?: ""
        javaOptions = p.getString(LogStorage.KEY_JAVA_OPTIONS, "") ?: ""
    }

    /** The in-game panel may have changed these while the launcher was in the background. */
    fun reloadLive() {
        live = LiveSettings.load(ctx)
        live.debugMode = debugMode
    }

    fun save() {
        prefs().edit()
            .remove(LogStorage.KEY_LOG_DIR)
            .putInt(LogStorage.KEY_ALARM_SEC, alarmSec)
            .putBoolean(LogStorage.KEY_DEBUG_MODE, debugMode)
            .putBoolean(LogStorage.KEY_DEBUG_LOG, debugLog)
            .putBoolean(LogStorage.KEY_SHADER_DEBUG, shaderDebug)
            .putInt(LogStorage.KEY_RENDER_HEIGHT, renderHeight)
            .apply {
                // Not chosen (or put back): the game's profile decides again.
                textureChoice.let { if (it != null) putInt(LogStorage.KEY_TEXTURE_MAX, it) else remove(LogStorage.KEY_TEXTURE_MAX) }
                sparseChoice.let { if (it != null) putBoolean(LogStorage.KEY_SPARSE_HEAPS, it) else remove(LogStorage.KEY_SPARSE_HEAPS) }
                coldChoice.let { if (it != null) putBoolean(LogStorage.KEY_COLD_MEMORY, it) else remove(LogStorage.KEY_COLD_MEMORY) }
            }
            .putString(LogStorage.KEY_VK_DRIVER, driverId)
            .putBoolean(LogStorage.KEY_PERF_DIAG, perfDiag)
            .putBoolean(LogStorage.KEY_GPU_BREADCRUMBS, gpuBreadcrumbs)
            .putInt(LogStorage.KEY_SPLIT_DRAWS, splitDraws)
            .putInt(LogStorage.KEY_AB_FLAGS, abFlags)
            .putBoolean(LogStorage.KEY_DISCORD_STUB, discordStub)
            .putBoolean(LogStorage.KEY_STEAM_DRM_FREE, steamDrmFree)
            .putString(LogStorage.KEY_MAC_ADDRESS, macAddress)
            .putBoolean(LogStorage.KEY_APP_STORE_CHECK, appStoreCheck)
            .putBoolean(KEY_STEAM_MODE, steamMode)
            .putString(LogStorage.KEY_TU_DEBUG, TuDebugFlags.ALL.map { it.name }.filter { it in tuFlags }.joinToString(","))
            .putString(LogStorage.KEY_TU_DEBUG_EXTRA, tuDebugExtra.trim())
            .putString(LogStorage.KEY_TU_AUTOTUNE, tuAutotune)
            .putString(LogStorage.KEY_IR3_DEBUG, ir3Debug)
            .putString(LogStorage.KEY_ENV_VARS, envVars.trim())
            .putString(LogStorage.KEY_LAUNCH_OPTIONS, launchOptions.trim())
            .putString(LogStorage.KEY_JAVA_OPTIONS, javaOptions.trim())
            .apply()
        val trimmedMac = macAddress.trim()
        if (isMacAddress(trimmedMac)) {
            ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit()
                .putString(LogStorage.KEY_LAST_MAC_ADDRESS, trimmedMac)
                .apply()
        }
        live.save(ctx)
    }

    // ---- what follows from the settings

    /** The longest side of a texture the game starts with: the player's choice, else what its memory profile says. */
    fun textureMaxSide(): Int = textureChoice ?: textureSideByItself()
    fun textureSideByItself(): Int = GameProfiles.textureSideByItself(game.bundleId, DEVICE_RAM_MB)

    fun sparseHeaps(): Boolean = GameProfiles.hasMemoryProfile(game.bundleId) && (sparseChoice ?: sparseHeapsByItself())
    fun sparseHeapsByItself(): Boolean = GameProfiles.sparseHeapsByItself(game.bundleId, DEVICE_RAM_MB)

    /** What the game's memory profile adds to the Debug tab's flags, with debugging off too. */
    fun profileFlags(): Int =
        if (!sparseHeaps() && GameProfiles.heapTexturesByItself(game.bundleId, DEVICE_RAM_MB)) MachlatorJni.EXP_HEAP_TEXTURES else 0

    fun coldMemory(): Boolean = coldChoice ?: coldMemoryByItself()
    fun coldMemoryByItself(): Boolean = GameProfiles.coldMemoryByItself(game.bundleId, DEVICE_RAM_MB)

    fun tuDebugString(): String = TuDebugFlags.join(tuFlags, tuDebugExtra)

    /** The player decided about Steam: from now on the default no longer does. */
    fun chooseSteamMode(on: Boolean) {
        steamMode = on
        prefs().edit().putBoolean(KEY_STEAM_MODE_CHOSEN, true).apply()
    }

    /** What "Start" opens (absolute path); null = ask when there is more than one. */
    var launchTarget: String?
        get() = prefs().getString(KEY_LAUNCH_TARGET, null)
        set(v) { prefs().edit().apply { if (v == null) remove(KEY_LAUNCH_TARGET) else putString(KEY_LAUNCH_TARGET, v) }.apply() }

    /** What the bundle has to start, found off the UI thread; null until then. */
    var launchTargets: List<MacBundles.LaunchTarget>? = null

    // ---- the game's files

    private val found = HashMap<String, Any?>()

    /** Forgets what was looked up (the drive came back, a component was installed). */
    fun lookAgain() = found.clear()

    @Suppress("UNCHECKED_CAST")
    private fun <T> once(key: String, look: () -> T): T {
        if (key !in found) found[key] = look()
        return found[key] as T
    }

    val drivers: List<DriverStore.Driver>
        get() = once("drivers") { runCatching { DriverStore.list(ctx) }.getOrDefault(emptyList()) }
    fun driver(): DriverStore.Driver? = drivers.firstOrNull { it.id == driverId }

    /** A driver that was removed meanwhile: the phone's own takes its place. */
    fun dropMissingDriver() {
        if (driverId.isEmpty() || driver() != null) return
        driverId = DriverStore.SYSTEM_ID
        save()
    }

    fun lsfgDll(): File = Components.lsfgDll(ctx)
    val hasLsfgDll: Boolean get() = once("lsfg") { lsfgDll().exists() }
    val npuPack: NpuPacks.Pack? get() = once("npu") { Components.npuPack(ctx) }
    val nfruReady: Boolean get() = npuPack != null && once("nfru") { NfruFile.installed(ctx.filesDir) }
    val npuPackCount: Int get() = once("npus") { Components.npuPacks(ctx).size }

    /** True if the game bundles the Steam API: detected by [MacBundles.inspect], known from the store, or found on disk. */
    fun hasSteamApi(): Boolean = once("steam_api") { findSteamApi() }

    private fun findSteamApi(): Boolean {
        if (game.store == "Steam" || game.installedBy == "steam") return true
        val contents = File(game.appDir, "Contents")
        if (File(contents, "MacOS/steam_appid.txt").exists()) return true
        if (File(contents, "Game/steam_appid.txt").exists()) return true
        fun hasSteamLib(dir: File) = dir.listFiles()?.any {
            val n = it.name.lowercase(Locale.ROOT)
            n == "steam_api.bundle" || n == "libsteam_api.dylib"
        } == true
        for (d in listOf("PlugIns", "Frameworks", "MacOS")) if (hasSteamLib(File(contents, d))) return true
        val inside = File(contents, "Game")
        if (inside.isDirectory) for (inner in inside.listFiles().orEmpty()) {
            if (!inner.name.endsWith(".app")) continue
            val ic = File(inner, "Contents")
            for (d in listOf("PlugIns", "Frameworks", "MacOS")) if (hasSteamLib(File(ic, d))) return true
        }
        return false
    }

    /** The game's Steam app id when it came from the Steam store or ships steam_appid.txt; 0 otherwise. */
    fun steamAppId(): Int = once("steam_id") { findSteamAppId() }

    private fun findSteamAppId(): Int {
        if (game.installedBy == "steam") game.storeAppId.toIntOrNull()?.let { if (it > 0) return it }
        val app = File(game.appDir)
        val candidates = listOfNotNull(File(app, "Contents/MacOS/steam_appid.txt"), File(app, "Contents/Game/steam_appid.txt"),
            exe().parentFile?.let { File(it, "steam_appid.txt") }, app.parentFile?.let { File(it, "steam_appid.txt") })
        for (f in candidates) {
            val id = runCatching { if (f.isFile) f.readText().trim().toInt() else 0 }.getOrDefault(0)
            if (id > 0) return id
        }
        return 0
    }

    /** A game installed from the Steam store (Store tab). */
    fun isSteamInstall(): Boolean = game.installedBy == "steam" && steamAppId() > 0

    /** Any Steam game whose Steam App ID is known (Store install or copied bundle with steam_appid.txt). */
    fun canUseSteamMode(): Boolean = hasSteamApi() && steamAppId() > 0

    /** The Discord SDK library the game bundles next to its executable or in its Frameworks, null when none. */
    val discordSdk: String? get() = once("discord") {
        val contents = File(game.appDir, "Contents")
        listOf(File(contents, "MacOS"), File(contents, "Frameworks")).firstNotNullOfOrNull { dir ->
            dir.listFiles()?.firstOrNull { f ->
                val n = f.name.lowercase(Locale.ROOT)
                n.contains("discord") && n.endsWith(".dylib")
            }?.name
        }
    }

    /** A game in Java: its bundle carries a Java of its own (Contents/PlugIns/<jre>/Contents/Home) or a folder of jars. */
    val isJavaGame: Boolean get() = once("java") {
        val contents = File(game.appDir, "Contents")
        File(contents, "Java").isDirectory ||
            File(contents, "PlugIns").listFiles()?.any { File(it, "Contents/Home").isDirectory } == true
    }

    /** The game came from the Mac App Store (has Contents/_MASReceipt or exited with 173): it checks a receipt at start. */
    fun isAppStoreGame(): Boolean = game.store == "App Store" || appStoreCheck

    /** Unreal Engine 5. */
    val isUnreal5: Boolean get() = game.engine == "UE5" || game.engine.startsWith("UE 5")

    /** Runtime shader cache: v<N>/ (SPIR-V + VkPipelineCache), pso_library/, hot_pipelines.txt. */
    fun shaderCacheDir(): File = File(dataDir(), "shader_cache")

    /** What the runtime translated of an Intel game's code (runtime/third_party/aarchx/src/mlr_store.c); goes with the game's data. */
    fun translatedCodeDir(): File = File(dataDir(), "translated_code")
    /** What it takes on the storage. Its index is a file with holes: far smaller than its length says. */
    val translatedCodeBytes: Long get() = once("x86code") {
        translatedCodeDir().walkTopDown().filter { it.isFile }
            .sumOf { f -> runCatching { android.system.Os.lstat(f.path).st_blocks * 512 }.getOrDefault(f.length()) }
    }

    /** A config the builds up to 0.1.x left behind; it is still applied at every start. */
    fun oldUserIni(): File = File(dataDir(), "config_overrides/user.ini")
    val hasOldUserIni: Boolean get() = once("ini") { oldUserIni().exists() }

    private fun faultFiles(): List<File> = shaderCacheDir().listFiles { f -> f.isDirectory && f.name.matches(Regex("v\\d+")) }
        ?.map { File(it, "gpu_faults.txt") }?.filter { it.isFile } ?: emptyList()

    /**
     * shader_cache/v<N>/gpu_faults.txt: one "<tag> e<epoch> d=<driver> <context>" line per GPU fault the runtime blamed
     * on a shader. With two lines for one driver (runtime kGpuFaultStrikes) the shader runs there as an empty stub and the
     * picture is incomplete: in 0.1.176-0.1.189 the volumetric fog (cs:9e8b) was such a stub on Turnip for hours unnoticed.
     * "tag (driver)" to the number of faults. Lines of an older retry epoch still count until the next game start drops them.
     */
    val gpuFaults: Map<String, Int> get() = once("faults") {
        val counts = LinkedHashMap<String, Int>()
        for (f in faultFiles()) for (line in runCatching { f.readLines() }.getOrDefault(emptyList())) {
            val parts = line.trim().split(' ')
            val tag = parts.firstOrNull() ?: continue
            if (tag.length != 15 || tag[2] != ':') continue
            val drv = parts.firstOrNull { it.startsWith("d=") }?.substring(2) ?: str(R.string.driver_not_recorded)
            val key = "$tag ($drv)"
            counts[key] = (counts[key] ?: 0) + 1
        }
        counts
    }

    fun clearGpuFaults(): Boolean {
        val ok = faultFiles().all { !it.exists() || it.delete() }
        found.remove("faults")
        return ok
    }

    // ---- MetalFX

    /**
     * What the game's files say about MetalFX (MetalFxProbe); null until known. [mfxRan]: the game has run its upscaler
     * (user, 2026-12-14: the choice of its implementation and FSR 3.1 frame generation only then, not for a game that
     * merely carries an engine's MetalFX code).
     */
    var mfx: MetalFxProbe.Support? = null
    var mfxRan = false
    private var probeStarted = false
    val mfxFrameGen: Boolean get() = mfx?.frameInterpolation == true

    private fun mfxCacheFile(): File = File(dataDir(), "metalfx.txt")

    /** The cached answer at once, then a search on a worker thread (seconds for a large game, once per file change). */
    fun startMfxProbe(onFound: (MetalFxProbe.Support) -> Unit) {
        if (mfx == null) mfx = MetalFxProbe.cached(mfxCacheFile())
        mfxRan = MetalFxProbe.hasRun(dataDir())
        if (probeStarted) return
        probeStarted = true
        val app = File(game.appDir)
        val cache = mfxCacheFile()
        Thread({ runCatching { MetalFxProbe.forGame(app, cache) }.getOrNull()?.let(onFound) }, "mlr-metalfx-probe").start()
    }
}
