package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.view.ViewGroup
import android.content.res.Configuration
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.Settings
import android.view.Gravity
import android.view.View
import android.view.WindowInsets
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * The launcher's main window, four destinations on a bar at the bottom (a rail at the left in landscape):
 *
 *  - Games: the library ([LibraryPage]). "+" can open the system folder picker; the chosen folder is searched for macOS .app bundles
 *    ([MacBundles.scan]) and each one found becomes a cover with the name, icon and version read from the bundle. A
 *    tap opens the game's own screen (MainActivity: start, and every setting of that game).
 *  - Store: Steam, GOG, Epic ([StoreTab]).
 *  - Downloads: everything being installed or deleted ([DownloadsPage], [WorkList]).
 *  - Settings: the launcher's own, by section ([LauncherSettings]): its look, the gamepad ([PadPage]), the components all
 *    games share (Vulkan drivers, Lossless.dll, the NPU's files), installing, Steam ([SteamPage]), updates ([UpdatePage]),
 *    language, logs, about.
 *
 * All of it can be used with a gamepad ([PadNav]).
 *
 * The first start shows a welcome page that asks for all-files access (games are read through ordinary file paths:
 * the runtime opens them with open(2)). The picker returns a document tree URI, which is turned into a path; a
 * provider whose folders have no path (cloud storage) cannot hold a game.
 */
class LibraryActivity : Activity(), TurnedScreen {
    companion object {
        /** Which destination to show: [TAB_GAMES], [TAB_STORE], [TAB_DOWNLOADS], [TAB_SETTINGS], [TAB_COMPONENTS] or [TAB_HUD]. */
        const val EXTRA_TAB = "tab"
        /** Set by the download's notification: the Downloads page is shown. */
        const val EXTRA_DOWNLOADS = "downloads"
        /** Set by a Steam game's page: the add-ons and language window of that app id is opened (with [TAB_STORE]). */
        const val EXTRA_STEAM_PARTS = "steam_parts"
        const val TAB_GAMES = 0
        const val TAB_STORE = 1
        const val TAB_DOWNLOADS = 2
        const val TAB_SETTINGS = 3
        /** The Settings page, opened at its section of drivers and components. */
        const val TAB_COMPONENTS = 4
        /** The same, at the HUD's section. */
        const val TAB_HUD = 5
        private const val SECTION_HUD = "hud"
        private const val SECTION_COMPONENTS = "components"
        private const val SECTION_INSTALLING = "installing"
        private const val SECTION_STEAM = "steam"
        private const val SECTION_UPDATES = "updates"
        private const val KEY_SECTION = "settings_section"
        private const val KEY_SECTION_SCROLL = "settings_scroll"
        private const val KEY_PAGE_SCROLL = "page_scroll"

        private const val REQ_MANAGE_STORAGE = 2001
        private const val REQ_PICK_TREE = 2002
        private const val REQ_PICK_DRIVER = 2003
        private const val REQ_PICK_LSFG = 2004
        private const val REQ_PICK_DMG = 2005
        private const val REQ_PICK_INSTALL_DIR = 2006
        private const val REQ_PICK_NPU = 2008
        private const val REQ_EXPORT_LAUNCHER_LOG = 2007
        /** How often the removable drives that hold games are looked at while the library is on screen (driveWatch). */
        private const val DRIVE_WATCH_MS = 2500L
        private const val KEY_WELCOME_DONE = "welcome_done"
        /** The project's home: source code, releases, bug reports (the About card links to it). */
        private const val PROJECT_URL = "https://github.com/swaritc741-droid/Machlator"
        private const val SUPPORT_URL = "https://ko-fi.com/k1raqu"
    }

    private lateinit var ui: UiKit
    private lateinit var dmgUi: DmgInstallUi
    /** The launcher's own log in the Settings page: shared, saved or copied from there. */
    private lateinit var launcherLog: LogPanel
    /** Folders of the games roots holding a game the library does not list; looked for on each return. */
    private var leftovers: List<GameRemoval.Leftover> = emptyList()
    /** Who asked for a folder through the system picker (an installation, or the default-folder setting). */
    private var pendingFolderPick: ((File) -> Unit)? = null

    private fun pickInstallFolder(onPicked: (File) -> Unit) {
        pendingFolderPick = onPicked
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_PICK_INSTALL_DIR)
    }
    private val pages = ArrayList<View>()
    private lateinit var nav: NavBar
    private var tab = TAB_GAMES

    private lateinit var gamesBody: LinearLayout
    private lateinit var storeBody: LinearLayout
    private lateinit var storeTab: StoreTab
    private lateinit var works: WorkList
    private lateinit var libraryPage: LibraryPage
    private lateinit var downloadsPage: DownloadsPage
    private lateinit var downloadsBody: LinearLayout
    private lateinit var settings: LauncherSettings
    private lateinit var updates: UpdatePage
    private lateinit var pad: PadNav
    private lateinit var welcome: View
    private var games: List<GameEntry> = emptyList()
    @Volatile private var refreshGen = 0

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()
    private fun prefs() = getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
    private fun hasAccess(): Boolean = Environment.isExternalStorageManager()

    override fun onCreate(savedInstanceState: Bundle?) {
        LauncherTheme.apply(this)
        super.onCreate(savedInstanceState)
        StoreLog.init(this)
        L10n.load(this)
        if (OldProcessorActivity.instead(this)) return
        // Steam signs in with the app (unless switched off in the Steam settings): only on a fresh start of the screen.
        if (savedInstanceState == null) SteamHost.startWithApp(this)
        ui = UiKit(this, oncePerPress = true)
        // The launcher's own log (StoreLog: the stores, downloads and installations, the drives it found), one file a day. It
        // lies where no file manager is let in since Android 11: without this page it could not be sent (user, 2026-12-13).
        launcherLog = LogPanel(this, ui, { StoreLog.files(this) }, str(R.string.launcher_log_appears), "Machlator launcher log") { f ->
            startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "text/plain"
                putExtra(Intent.EXTRA_TITLE, f.name)
            }, REQ_EXPORT_LAUNCHER_LOG)
        }
        dmgUi = DmgInstallUi(this, ui, pickFolder = { onPicked -> pickInstallFolder(onPicked) }) {
            games = GameLibrary.load(this)
            showGames()
        }
        ui.fullScreen(window)
        ui.fadeBetweenScreens(this)

        storeBody = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        storeTab = StoreTab(this, ui, storeBody, pickFolder = { onPicked -> pickInstallFolder(onPicked) }, openDownloads = { selectTab(TAB_DOWNLOADS) },
            openSteamSettings = { openSection(SECTION_STEAM) })
        works = WorkList(this, dmgUi) { storeTab.render() }
        works.onJobs = { if (!isFinishing && !isDestroyed) refreshPending() }

        val frame = FrameLayout(this)
        rootFrame = frame
        buildScreen()
        frame.addView(mainRoot)
        frame.addView(welcome)
        splash = LaunchSplash.attachIfNeeded(this, frame, savedInstanceState, ui.landscape)
        frame.setOnApplyWindowInsetsListener { _, insets ->
            // The status bar is hidden and the screen runs under the camera cut-out: only the navigation bar is kept clear.
            bars = insets.getInsets(WindowInsets.Type.navigationBars())
            val sides = bars.left + bars.right
            if (sides != sideInsets) {
                sideInsets = sides
                frame.post { if (!isFinishing && !isDestroyed) showGames() }  // the covers share the width there is
            }
            pad.fit(bars.left, bars.right, bars.bottom)
            fitScreen()
            welcome.setPadding(bars.left + dp(28), bars.top + dp(24), bars.right + dp(28), bars.bottom + dp(24))
            splash?.applyBarInsets(bars.left, bars.top, bars.right, bars.bottom)
            insets
        }
        setContentView(frame)
        pad = PadNav.screen(this, padHost)
        frame.addView(pad.strip, frame.indexOfChild(mainRoot) + 1,
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, dp(PadStrip.HIGH), Gravity.BOTTOM))
        fitScreen()  // the bar of destinations has its room from the first moment, whatever the system says of its own bars and when
        savedInstanceState?.getString(KEY_SECTION)?.let { id ->
            settings.show(id, animate = false)
            settings.scroll = savedInstanceState.getInt(KEY_SECTION_SCROLL)
        }
        // A screen made anew (another theme, the app brought back) shows the page it had. The tab the intent names comes second: the
        // way back from a game's page leaves "Games" in it for good, and up to 0.5.56 every turn of the phone then went there.
        selectTab(savedInstanceState?.getInt(EXTRA_TAB) ?: intent.getIntExtra(EXTRA_TAB, TAB_GAMES))
        savedInstanceState?.let { goTo(it.getFloat(KEY_PAGE_SCROLL)) }
    }

    /** Where the page on screen stands, as a part of its length: the two orientations lay it out differently. */
    private fun place(): Float = (pages[tab] as? ScrollView)?.let { p -> p.scrollY / (p.getChildAt(0)?.height ?: 0).coerceAtLeast(1).toFloat() } ?: 0f

    /** Back to that place, once the page is filled. */
    private fun goTo(part: Float) {
        if (part > 0f) (pages[tab] as? ScrollView)?.let { p -> p.post { p.post { p.scrollTo(0, (part * (p.getChildAt(0)?.height ?: 0)).toInt()) } } }
    }

    /**
     * The pages and what stands around them ([mainRoot], [welcome]) for the screen as it is now. Upright: pages over a bar of
     * destinations; on its side a rail of destinations at the left, pages beside it. What works on (the store, the
     * installations, the sections of the settings) is not made here: it outlives a turn of the phone.
     */
    private fun buildScreen() {
        shape = WindowShape.of(resources.configuration)
        val root = FrameLayout(this).apply { setBackgroundColor(Ui.BG) }
        val pageHost = FrameLayout(this)
        gamesBody = pageColumn()
        downloadsBody = pageColumn()
        (storeBody.parent as? ViewGroup)?.removeView(storeBody)
        fitColumn(storeBody)
        libraryPage = LibraryPage(this, ui, libraryHost)
        gamesBody.addView(libraryPage.view)
        downloadsPage = DownloadsPage(this, ui, downloadsHost)
        downloadsBody.addView(downloadsPage.view)
        settings = LauncherSettings(this, ui, sections)
        pages.clear()
        for (body in listOf(gamesBody, storeBody, downloadsBody)) pages += PageScroll(this).apply { addView(body) }
        pages += settings.view
        for (p in pages) {
            p.visibility = View.GONE
            pageHost.addView(p, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        }
        nav = ui.nav(listOf(
            Icon.GAMES to str(R.string.games),
            Icon.STORE to str(R.string.store),
            Icon.DOWNLOAD to str(R.string.downloads),
            Icon.SETTINGS to str(R.string.settings),
        )) { i ->
            // The destination one is at already: from a section of the settings back to their list.
            if (i == tab && i == TAB_SETTINGS) settings.back() else selectTab(i)
        }
        root.addView(pageHost, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)
            .apply { if (ui.landscape) leftMargin = ui.navRailWidth })
        root.addView(nav, ui.navLp())
        mainRoot = root
        welcome = buildWelcome()
    }

    private lateinit var shape: WindowShape
    private val sections by lazy { settingsSections() }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        if (::pad.isInitialized && WindowShape.of(newConfig) != shape) turned()
    }

    /** The phone was turned: the pages are laid out anew under whatever is open over them, each where it was. */
    private fun turned() {
        ui.fullScreen(window)
        WindowWidths.turned(this)
        splash?.let { rootFrame.removeView(it) }
        splash = null
        val typing = currentFocus is android.widget.EditText
        val part = place()
        val section = settings.picked
        val sectionAt = settings.scroll
        val words = settings.words
        val greets = welcome.visibility
        val at = rootFrame.indexOfChild(mainRoot)
        val welcomeAt = rootFrame.indexOfChild(welcome)
        rootFrame.removeView(welcome)
        rootFrame.removeView(mainRoot)
        buildScreen()
        rootFrame.addView(mainRoot, at)
        rootFrame.addView(welcome, welcomeAt)
        welcome.visibility = greets
        fitScreen()
        rootFrame.requestApplyInsets()
        storeTab.turned()
        settingsStale = true
        if (section != null) {
            settings.show(section, animate = false)
            settings.scroll = sectionAt
        }
        tabShown = false
        selectTab(tab)
        showGames()
        markUpdate()
        if (words.isNotEmpty()) settings.find(words)
        goTo(part)
        if (typing && padHost.canSearch()) rootFrame.post { padHost.search() }
        staleWindow = !hasWindowFocus()
    }

    /** A window opened from a page that is gone is still there: what it changes shows once it is closed. */
    private var staleWindow = false

    override fun chosenAfterTurn() {
        settingsStale = true
        freshen(tab)
        if (tab == TAB_STORE) storeTab.render()
    }

    private lateinit var mainRoot: FrameLayout
    private var splash: LaunchSplashView? = null
    private var bars: android.graphics.Insets = android.graphics.Insets.NONE

    /** Everything stands clear of the system's bar at the foot, or of the gamepad's hints when they are there. */
    private fun fitScreen() {
        val strip = pad.stripHeight
        mainRoot.setPadding(bars.left, 0, bars.right, strip)
        // The pages run on under a floating bar of destinations (a fixed one hides them): what they keep free at their end lets the last card clear it.
        val foot = ui.fitNav(nav, if (strip > 0) 0 else bars.bottom)
        for (p in pages) if (p is ScrollView) p.setPadding(0, 0, 0, foot)
        settings.bottomRoom = foot
    }

    // ---------------------------------------------------------------- the gamepad

    private val padHost = object : PadHost() {
        override fun scope(): View? = when {
            launchSplash != null -> null
            welcome.visibility == View.VISIBLE -> welcome
            else -> mainRoot
        }
        override fun screen(): String = if (welcome.visibility == View.VISIBLE) "welcome" else
            "$tab" + if (tab == TAB_SETTINGS && settings.sideList == null) settings.open ?: "" else ""
        // Out of the launcher only by the phone's own Back or Home: a pad's B is pressed too easily.
        override fun canBack(): Boolean = welcome.visibility != View.VISIBLE && (tab != TAB_GAMES || libraryPage.isSearching)
        @Suppress("DEPRECATION")
        override fun back() = onBackPressed()
        override fun first(): View? = if (tab == TAB_GAMES) libraryPage.hero else null
        override fun side(): View? = if (tab == TAB_SETTINGS) settings.sideList else null
        override fun canSearch(): Boolean = when (tab) {
            TAB_GAMES -> games.isNotEmpty()
            TAB_STORE -> storeTab.canSearch
            TAB_SETTINGS -> settings.searchField != null
            else -> false
        }
        override fun search() {
            when (tab) {
                TAB_GAMES -> libraryPage.openSearch()
                TAB_STORE -> storeTab.openSearch()
                TAB_SETTINGS -> settings.openSearch()
            }
        }
        override fun shoulder(dir: Int) { if (tab + dir in pages.indices) selectTab(tab + dir) }
        override val triggers: String get() = when {
            tab == TAB_STORE -> str(R.string.pad_stores)
            tab == TAB_GAMES && libraryPage.canFilter -> str(R.string.pad_filters)
            else -> ""
        }
        override fun trigger(dir: Int) {
            if (tab == TAB_STORE) storeTab.turn(dir) else if (tab == TAB_GAMES) libraryPage.stepFilter(dir)
        }
        override fun stripChanged() = fitScreen()
    }

    // ---------------------------------------------------------------- updates

    /** A section of the settings, from elsewhere. */
    private fun openSection(id: String) {
        settings.show(id, animate = false)
        selectTab(TAB_SETTINGS)
    }

    private val updatesHost = object : UpdatePage.Host {
        override fun busyWith(): String? = when {
            gameRunning() -> str(R.string.a_game_is_running_close_it)
            GameRemoval.jobs.isNotEmpty() -> str(R.string.files_are_being_deleted_wait)
            else -> null
        }
        override fun openUpdates() = openSection(SECTION_UPDATES)
    }

    private fun updateChanged() {
        updates.update()
        settings.refreshSummaries()
        markUpdate()
        goOnAfterUpdate()
        offerUpdate()
    }

    /** What stopped for an update goes on: in the new version, or here when the player did not let Android install it. */
    private fun goOnAfterUpdate() {
        if (updates.stopping || gameRunning()) return
        val (keys, image) = AppUpdate.heldDownloads(this) ?: return
        StoreJob.resumeOnly(this, keys)
        if (image) works.resumeImage()
    }

    /** Newer versions of the launcher itself and of Valve's Steam client: each offered once, over a launcher that is doing nothing else. */
    private fun offerUpdate() {
        if (isFinishing || isDestroyed) return
        val own = AppUpdate.toOffer(this)
        val client = if (own) null else SteamRuntime.toOffer(this)
        if (!own && client == null) return
        // The answer from GitHub may be here before the picture of the start is gone.
        if (splash?.parent != null) { rootFrame.removeCallbacks(offerSoon); rootFrame.postDelayed(offerSoon, 500L); return }
        if (!hasWindowFocus() || launchSplash != null || welcome.visibility == View.VISIBLE ||
            Sheet.layer != null || DropDown.layer != null || currentFocus is android.widget.EditText) return
        if (tab == TAB_SETTINGS && (settings.open == SECTION_UPDATES || !own && settings.open == SECTION_STEAM) || gameRunning()) return
        if (client != null) SteamUpdateSheet(this, ui).askClient(client) {
            SteamRuntime.download(this)
            openSection(SECTION_STEAM)
        } else updates.offer()
        // The other of the two may be waiting for this one to go.
        Sheet.layer?.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) {}
            override fun onViewDetachedFromWindow(v: View) {
                rootFrame.removeCallbacks(offerSoon)
                rootFrame.postDelayed(offerSoon, 600L)
            }
        })
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        // A window was in the way, or the player is back from a game.
        if (!hasFocus || !::updates.isInitialized) return
        if (staleWindow) {
            staleWindow = false
            chosenAfterTurn()
        }
        rootFrame.removeCallbacks(offerSoon)
        rootFrame.postDelayed(offerSoon, 400L)
    }

    private val offerSoon = Runnable { offerUpdate() }

    /** Back from Android's question about the update, and neither replaced nor told that it was refused. */
    private val noAnswer = Runnable {
        AppUpdate.noAnswer()
        goOnAfterUpdate()
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent.hasExtra(EXTRA_TAB)) selectTab(intent.getIntExtra(EXTRA_TAB, TAB_GAMES))
    }

    private fun gameRunning(): Boolean = runCatching {
        (getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager).runningAppProcesses.orEmpty().any { it.processName.endsWith(":game") }
    }.getOrDefault(false)

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putInt(EXTRA_TAB, tab)
        outState.putFloat(KEY_PAGE_SCROLL, place())
        if (tab == TAB_SETTINGS && settings.picked != null) {
            outState.putString(KEY_SECTION, settings.picked)
            outState.putInt(KEY_SECTION_SCROLL, settings.scroll)
        }
    }

    /** Back: an open list, then a section of the settings, then the destination itself; out of the launcher from Games. */
    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        if (Sheet.close() || DropDown.close()) return
        if (welcome.visibility != View.VISIBLE) {
            if (tab == TAB_SETTINGS && settings.back()) return
            if (tab == TAB_STORE && storeTab.back()) return
            if (tab != TAB_GAMES) {
                selectTab(TAB_GAMES)
                return
            }
            if (libraryPage.back()) return
        }
        @Suppress("DEPRECATION")
        super.onBackPressed()
    }

    override fun onDestroy() {
        // Until 2026-12-09 the store sign-in WebViews outlived the window (Activity and renderer leaked).
        if (::storeTab.isInitialized) storeTab.destroy()
        super.onDestroy()
    }

    /** The whole window: the picture of a start is laid over all of it ([showLaunchSplash]). */
    private lateinit var rootFrame: FrameLayout
    private var launchSplash: View? = null

    /**
     * "Play" was pressed: the picture of the start (the game's icon and name, "Starting": the same view the game
     * screen opens with) over the whole window at once, then [start]. The game's page that carries the start takes
     * most of a second to build on this thread, and its process another: up to 0.2.92 the library stood frozen and
     * then an empty screen showed for a couple of seconds (user, 2026-12-10). The picture is drawn before [start]
     * runs (two frames), and goes when another screen covers this one, or on the way back.
     */
    private fun showLaunchSplash(e: GameEntry, start: () -> Unit) {
        hideLaunchSplash()
        val v = LoadingView(this, e).apply {
            starting()
            translationZ = dp(64).toFloat()  // above every page
        }
        rootFrame.addView(v, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        launchSplash = v
        val frames = android.view.Choreographer.getInstance()
        frames.postFrameCallback { frames.postFrameCallback { if (!isFinishing && !isDestroyed) start() } }
    }

    private fun hideLaunchSplash() {
        launchSplash?.let { rootFrame.removeView(it) }
        launchSplash = null
    }

    override fun onStop() {
        super.onStop()
        hideLaunchSplash()
    }

    /** Which of the removable drives that hold games are there, as last seen by [driveWatch]; null = not looked yet. */
    private var drivesSeen: String? = null

    /**
     * A USB drive or a memory card with games on it, plugged in or taken out while the library is on screen: the tiles
     * follow within a few seconds (up to 0.3.49 only on the next return to this screen, so a drive plugged in with the
     * library open went on showing "folder not found"). The system's own word about it does not reach an app for a
     * USB drive it does not show to apps, so the drives' folders are looked at, off the UI thread, and only when some
     * game is on such a drive.
     */
    private val driveWatch = object : Runnable {
        override fun run() {
            val roots = games.filter { !it.isNet && StoragePaths.removable(it.appDir) }.mapNotNull { StoragePaths.volumeRoot(it.appDir) }.distinct()
            if (roots.isNotEmpty()) Thread({
                val now = roots.joinToString("|") { "$it:${File(it).list() != null}" }
                runOnUiThread {
                    if (isFinishing || isDestroyed) return@runOnUiThread
                    val before = drivesSeen
                    drivesSeen = now
                    if (before != null && before != now) {
                        showGames()
                        lookForLeftovers()
                    }
                }
            }, "mlr-drive-watch").start()
            rootFrame.postDelayed(this, DRIVE_WATCH_MS)
        }
    }

    override fun onPause() {
        super.onPause()
        DropDown.close()
        Sheet.close()
        rootFrame.removeCallbacks(driveWatch)
        rootFrame.removeCallbacks(noAnswer)
        DmgInstallJob.listener = null
        GameRemoval.listener = null
        storeTab.detach()
        works.detach()
        refreshGen++  // the counting of the games' sizes stops: a game may be about to start
        StoreJob.onLibraryChanged = null
        AppUpdate.onChange = null
        SteamUpdates.onChange = null
        SteamRuntime.onLooked = null
    }

    /** An installation from a disk image changed (several times a second while a game is unpacked): its card among the games. */
    private fun refreshDmg() {
        dmgUi.settle()
        refreshPending()
    }

    /**
     * Deletions at work show on their games' cards (refreshPending); when one ended, its notice, and the list and the
     * leftovers looked at again.
     */
    private var removalsShown = 0
    private fun refreshRemoveCard() {
        val n = GameRemoval.jobs.size
        if (n < removalsShown) {
            removalsShown = n
            GameRemoval.notice?.let { Toast.makeText(this, it, Toast.LENGTH_LONG).show(); GameRemoval.notice = null }
            libraryChanged()
            return
        }
        removalsShown = n
        refreshPending()
    }

    /** The library changed here (removed, added, deleted): the list again now, the leftovers again off the UI thread. */
    private fun libraryChanged() {
        games = GameLibrary.load(this)
        showGames()
        lookForLeftovers()
    }

    private fun lookForLeftovers() {
        if (!hasAccess()) return
        val gen = ++leftoverGen
        Thread {
            val found = runCatching { GameRemoval.leftovers(applicationContext) }.getOrDefault(emptyList())
            runOnUiThread {
                if (!isFinishing && !isDestroyed && gen == leftoverGen) {
                    val changed = found.map { it.dir.path } != leftovers.map { it.dir.path } ||
                        found.map { it.size.bytes } != leftovers.map { it.size.bytes }
                    leftovers = found
                    if (changed) showGames()
                }
            }
        }.start()
    }
    private var leftoverGen = 0

    override fun onResume() {
        LauncherTheme.load(this)  // a game's page of this process may have shown in the game's own colour
        super.onResume()
        hideLaunchSplash()
        DmgInstallJob.listener = { runOnUiThread { if (!isFinishing && !isDestroyed) refreshDmg() } }
        dmgUi.settle()
        GameRemoval.listener = { runOnUiThread { if (!isFinishing && !isDestroyed) refreshRemoveCard() } }
        welcome.visibility = if (!hasAccess() && !prefs().getBoolean(KEY_WELCOME_DONE, false)) View.VISIBLE else View.GONE
        games = GameLibrary.load(this)
        drivesSeen = null
        rootFrame.removeCallbacks(driveWatch)
        rootFrame.postDelayed(driveWatch, DRIVE_WATCH_MS)
        showGames()
        // The settings are filled again when they are next looked at, not on every return to this screen: up to
        // 0.3.49 all pages were rebuilt here (drivers listed, free room asked, dozens of views made) in the very
        // frames of the way back from a game's page, which stuttered (user, 2026-12-13).
        settingsStale = true
        freshen(tab)
        AppUpdate.onChange = { runOnUiThread { if (!isFinishing && !isDestroyed) updateChanged() } }
        SteamUpdates.onChange = { runOnUiThread { if (!isFinishing && !isDestroyed) showGames() } }
        SteamRuntime.onLooked = { runOnUiThread { if (!isFinishing && !isDestroyed) { settings.refreshSummaries(); markUpdate(); offerUpdate() } } }
        markUpdate()
        if (AppUpdate.checksAtStart(this)) {
            AppUpdate.checkIfStale(this)
            SteamRuntime.checkIfStale(this)
        }
        works.attach()
        goOnAfterUpdate()
        if (AppUpdate.asking) rootFrame.postDelayed(noAnswer, 30_000L)
        storeTab.attach()
        intent.getIntExtra(EXTRA_STEAM_PARTS, 0).let { appId ->
            if (appId > 0) {
                intent.removeExtra(EXTRA_STEAM_PARTS)
                storeTab.openParts(appId)
            }
        }
        // Downloads that made way for a game go on now that the player is back and the game is gone.
        if (!gameRunning()) StoreJob.resumeAfterGame(this)
        if (intent.getBooleanExtra(EXTRA_DOWNLOADS, false)) {
            intent.removeExtra(EXTRA_DOWNLOADS)
            selectTab(TAB_DOWNLOADS)
        }
        StoreJob.onLibraryChanged = {
            runOnUiThread {
                if (!isFinishing && !isDestroyed) {
                    games = GameLibrary.load(this)
                    showGames()
                }
            }
        }
        // Off the UI thread: the first start after an update carries the single-game installation over, and every
        // return looks at the games' folders again (a changed bundle is read again, which scans its executable).
        rereadLibrary()
    }

    /** Looks at the games' folders again, off the UI thread, and shows what is there. */
    private fun rereadLibrary() {
        val gen = ++refreshGen
        Thread {
            GameLibrary.migrateLegacy(applicationContext)
            val fresh = GameLibrary.refresh(applicationContext)
            runOnUiThread {
                if (!isFinishing && !isDestroyed && gen == refreshGen) {
                    games = fresh
                    showGames()
                    lookForLeftovers()
                }
            }
            // What the games take on the disk, for those not counted yet; ends with this look at the screen.
            val parts = GameLibrary.hiddenParts(applicationContext, fresh)
            for (e in fresh) if (e.id !in parts && gen == refreshGen && GameSizes.measure(applicationContext, listOf(e)) { gen != refreshGen })
                runOnUiThread { if (!isFinishing && !isDestroyed) showGames() }
        }.start()
    }

    /** A page has been shown: from then on a change of tab brings its page in with a short animation (UiKit.showPage). */
    private var tabShown = false

    /** The settings show what was true when they were last filled: they are filled again when next shown. */
    private var settingsStale = true

    /** Fills the page of tab [index] again when what it shows may be out of date. */
    private fun freshen(index: Int) {
        if (index == TAB_GAMES) showGames()
        if (index == TAB_SETTINGS && settingsStale) {
            settingsStale = false
            settings.refresh()
        }
    }

    private fun selectTab(index: Int) {
        val section = when (index) {
            TAB_COMPONENTS -> SECTION_COMPONENTS
            TAB_HUD -> SECTION_HUD
            else -> null
        }
        if (section != null) settings.show(section, animate = false)
        val to = (if (section != null) TAB_SETTINGS else index).coerceIn(0, pages.size - 1)
        val from = tab
        tab = to
        freshen(tab)
        ui.showPage(pages, pages[tab], animate = tabShown && to != from, dir = if (to >= from) 1 else -1)
        tabShown = true
        nav.mark(tab)
        if (tab == TAB_SETTINGS) AppUpdate.checkIfStale(this)
    }

    /** A dot on Settings while a newer version of the launcher or of the Steam client is known. */
    private fun markUpdate() = nav.badge(TAB_SETTINGS, if (AppUpdate.supported(this) && AppUpdate.available(this) || SteamRuntime.newer(this) != null) "" else null)

    private fun pageColumn(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        fitColumn(this)
    }

    private fun fitColumn(col: LinearLayout) =
        if (ui.landscape) col.setPadding(dp(8), dp(14), dp(20), dp(16)) else col.setPadding(dp(16), dp(18), dp(16), dp(20))

    /** Left and right system insets (a display cut-out in landscape), known after the first layout pass. */
    private var sideInsets = 0

    /** Width a page's content has, in pixels: the screen without the rail, the insets and the page's padding. */
    private fun contentWidth(): Int =
        resources.displayMetrics.widthPixels - sideInsets - (if (ui.landscape) ui.navRailWidth + dp(28) else dp(32))

    private fun requestAccess() {
        startActivityForResult(
            Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")),
            REQ_MANAGE_STORAGE,
        )
    }

    private fun spacer(height: Int): View = View(this).apply {
        layoutParams = LinearLayout.LayoutParams(1, dp(height))
    }

    // ---------------------------------------------------------------- welcome (first start)

    /**
     * The page scrolls and, in landscape, stands in two columns: what Machlator is on the left, the file access request
     * and its buttons on the right. As one column that does not scroll, a landscape handheld (AYN Odin 3, 1080 px tall)
     * showed the art, the name and the three lines and left "Grant file access" and "Not now" below the screen: the
     * player had to turn the device to portrait to go on.
     */
    private fun buildWelcome(): View {
        val wide = ui.landscape
        val col = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val ask = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val welcomeArt = LaunchSplash.art(this)
        if (welcomeArt != null) {
            val side = dp(if (wide) 84 else 120)
            col.addView(ImageView(this).apply {
                setImageBitmap(welcomeArt)
                scaleType = ImageView.ScaleType.FIT_CENTER
            }, LinearLayout.LayoutParams(side, side))
        } else {
            col.addView(TextView(this).apply {
                text = "M"
                setTextColor(Ui.ON_ACCENT)
                textSize = 34f
                typeface = Ui.BOLD
                gravity = Gravity.CENTER
                background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(22).toFloat())
            }, LinearLayout.LayoutParams(dp(72), dp(72)))
        }
        col.addView(TextView(this).apply {
            text = "Machlator"
            setTextColor(Ui.TEXT)
            textSize = 34f
            typeface = Ui.BOLD
            setPadding(0, dp(if (welcomeArt != null) 10 else 20), 0, 0)
        })
        col.addView(ui.body(str(R.string.mac_games_built_for_apple_silicon), Ui.MUTED, 15f))
        col.addView(spacer(22))
        for ((icon, text) in listOf(
            Icon.FOLDER to str(R.string.point_at_a_folder_the_game),
            Icon.COMPONENTS to str(R.string.drivers_and_other_components_in_one),
            Icon.SETTINGS to str(R.string.every_game_keeps_its_own_settings),
        )) {
            col.addView(LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(0, dp(9), 0, dp(9))
                addView(ImageView(this@LibraryActivity).apply {
                    setImageDrawable(IconDrawable(icon, Ui.ACCENT))
                    setPadding(dp(9), dp(9), dp(9), dp(9))
                    background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(14).toFloat())
                }, LinearLayout.LayoutParams(dp(42), dp(42)))
                addView(TextView(this@LibraryActivity).apply {
                    this.text = text
                    setTextColor(Ui.TEXT)
                    textSize = 14.5f
                    setLineSpacing(0f, 1.12f)
                    setPadding(dp(14), 0, 0, 0)
                }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            })
        }
        ask.addView(ui.body(str(R.string.machlator_needs_access_to_all_files), Ui.MUTED, 13f))
        ask.addView(ui.primary(str(R.string.grant_file_access)) { requestAccess() }, ui.full(View(this), 16))
        ask.addView(TextView(this).apply {
            text = str(R.string.not_now)
            setTextColor(Ui.MUTED)
            textSize = 14.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
            setPadding(0, dp(16), 0, dp(8))
            setOnClickListener {
                prefs().edit().putBoolean(KEY_WELCOME_DONE, true).apply()
                welcome.visibility = View.GONE
            }
        })
        val wrap = LinearLayout.LayoutParams.WRAP_CONTENT
        val page = LinearLayout(this)
        if (wide) {
            page.orientation = LinearLayout.HORIZONTAL
            page.gravity = Gravity.CENTER_VERTICAL
            page.addView(col, LinearLayout.LayoutParams(0, wrap, 1f))
            page.addView(View(this), LinearLayout.LayoutParams(dp(40), 1))
            page.addView(ask, LinearLayout.LayoutParams(0, wrap, 1f))
        } else {
            page.orientation = LinearLayout.VERTICAL
            page.addView(View(this), LinearLayout.LayoutParams(1, 0, 1f))
            page.addView(col, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, wrap))
            page.addView(View(this), LinearLayout.LayoutParams(1, 0, 1.4f))
            page.addView(ask, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, wrap))
        }
        // fillViewport: a page shorter than the screen still fills it (the spacers above share what is left), a taller
        // one scrolls. The insets listener pads this view.
        return ScrollView(this).apply {
            isFillViewport = true
            setBackgroundColor(Ui.BG)
            isClickable = true  // nothing under the page reacts to touches
            addView(page, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, wrap))
        }
    }

    // ---------------------------------------------------------------- games

    /** The Games page and the Downloads page as things stand; what did not change is not drawn again. */
    private fun showGames() {
        if (!::works.isInitialized) return
        val items = works.items(games)
        removalsShown = GameRemoval.jobs.size
        libraryPage.show(LibraryPage.State(games, items, leftovers, hasAccess()))
        showDownloads(items)
    }

    /** A download, an installation or a deletion came, went or moved on. */
    private fun refreshPending() = showGames()

    private fun showDownloads(items: List<Work>) {
        // How much is being done; a dot when only updates of games wait there.
        nav.badge(TAB_DOWNLOADS, items.count { it.kind != Work.Kind.DELETE }.takeIf { it > 0 }?.toString() ?: if (SteamUpdates.waiting().isNotEmpty()) "" else null)
        downloadsPage.show(items, Finished.items)
    }

    private val libraryHost = object : LibraryPage.Host {
        override fun open(e: GameEntry) = openGame(e)
        override fun play(e: GameEntry) = playGame(e)
        override fun menu(e: GameEntry) = gameMenu(e)
        override fun add() = addGame()
        override fun openDownloads() = selectTab(TAB_DOWNLOADS)
        override fun grantAccess() = requestAccess()
        override fun restore(l: GameRemoval.Leftover) {
            for (b in l.bundles) GameLibrary.add(applicationContext, b, beside = l.bundles.map { it.appDir })
            Toast.makeText(this@LibraryActivity, str(R.string.is_back_in_the_library, l.name), Toast.LENGTH_SHORT).show()
            libraryChanged()
        }
        override fun deleteFiles(l: GameRemoval.Leftover) = RemoveDialog(this@LibraryActivity, ui) { libraryChanged() }.show(l)
        override fun width(): Int = contentWidth()
    }

    private val downloadsHost = object : DownloadsPage.Host {
        override fun openSettings() = openSection(SECTION_INSTALLING)
        override fun pauseAll() = works.pauseAll()
        override fun resumeAll() = works.resumeAll()
        override fun game(id: String): GameEntry? = games.firstOrNull { it.id == id }
        override fun play(e: GameEntry) = playGame(e)
        override fun freeBytes(): Long = DmgInstallUi.freeBytes(DmgInstallUi.defaultInstallDir(this@LibraryActivity))
        override fun updates() = SteamUpdates.waiting()
        override fun update(list: List<SteamUpdates.Update>) = SteamUpdates.begin(this@LibraryActivity, list) { showGames() }
        override fun updatesState() = if (games.none { it.installedBy == "steam" } || !SteamHost.signedIn(this@LibraryActivity)) null else SteamUpdates.state(this@LibraryActivity)
        override fun lookForUpdates() = SteamUpdates.check(this@LibraryActivity)
    }

    /** From a cover, a row or the large card; a press asks first (they are easy to touch by accident). */
    private fun playGame(e: GameEntry) = PlayConfirm(this, ui) { game, start -> showLaunchSplash(game, start) }.show(e)

    private fun gameMenu(e: GameEntry) = Sheet.show(this, e.name, listOfNotNull(
        SteamUpdates.of(e)?.let { u -> Sheet.Item(Icon.DOWNLOAD, str(R.string.update_now), SteamUpdateSheet.version(u)) { SteamUpdates.begin(this, listOf(u)) { showGames() } } },
        Sheet.Item(Icon.SETTINGS, str(R.string.configure), str(R.string.configure_note)) { openGame(e) },
        Sheet.Item(Icon.SAVE, str(R.string.saves), str(R.string.saves_note)) { openGame(e, MainActivity.SEC_SAVES) },
        Sheet.Item(Icon.INFO, str(R.string.details), GameLibrary.about(e)) { GameDetails(this).show(e, games) { libraryChanged() } },
        Sheet.Item(Icon.TRASH, str(R.string.delete), str(R.string.delete_game_note), danger = true) { confirmRemove(e) },
    ))

    /** [section]: the part of the game's page to open at; null = its first page. */
    private fun openGame(e: GameEntry, section: String? = null) {
        startActivity(Intent(this, MainActivity::class.java).putExtra(MainActivity.EXTRA_GAME_ID, e.id).putExtra(MainActivity.EXTRA_SECTION, section))
    }

    /** From the library only, or with the game's files: [RemoveDialog] decides with the player what goes. */
    private fun confirmRemove(e: GameEntry) {
        RemoveDialog(this, ui) { libraryChanged() }.show(e)
    }

    // ---------------------------------------------------------------- adding games

    /** "+": from a store, from a disk image, a folder that already holds the game, or a game on a PC. */
    private fun addGame() {
        if (!hasAccess()) {
            Toast.makeText(this, str(R.string.grant_file_access_first), Toast.LENGTH_LONG).show()
            requestAccess()
            return
        }
        Sheet.show(this, str(R.string.add_game), listOf(
            Sheet.Item(Icon.STORE, str(R.string.add_from_store), "Steam, GOG, Epic") { selectTab(TAB_STORE) },
            Sheet.Item(Icon.COMPONENTS, str(R.string.add_from_image), str(R.string.add_from_image_note)) {
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "*/*"
                }, REQ_PICK_DMG)
            },
            Sheet.Item(Icon.FOLDER, str(R.string.add_from_folder), str(R.string.add_from_folder_note)) { pickFolder() },
            Sheet.Item(Icon.NETWORK, str(R.string.add_from_pc), str(R.string.add_from_pc_note)) { NetAddUi(this, ui) { libraryChanged() }.show() },
        ))
    }

    private fun pickFolder() {
        if (!hasAccess()) {
            Toast.makeText(this, str(R.string.grant_file_access_first), Toast.LENGTH_LONG).show()
            requestAccess()
            return
        }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_PICK_TREE)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        when (requestCode) {
            REQ_EXPORT_LAUNCHER_LOG -> launcherLog.exportTo(uri)
            REQ_PICK_DRIVER -> Components.installDriver(this, uri) { if (!isDestroyed) showComponents() }
            REQ_PICK_LSFG -> Components.installLsfgDll(this, uri) { showComponents() }
            REQ_PICK_NPU -> Components.installNpuPack(this, uri) { showComponents() }
            REQ_PICK_INSTALL_DIR -> {
                val onPicked = pendingFolderPick
                pendingFolderPick = null
                val place = treePlace(uri)
                val path = place?.path
                if (path == null) {
                    folderWithoutPath(uri, place?.report.orEmpty())
                } else {
                    onPicked?.invoke(File(path))
                }
            }
            REQ_PICK_DMG -> {
                val path = dmgUi.documentPath(uri)
                val f = path?.let { File(it) }
                if (f == null || !f.isFile) {
                    AlertDialog.Builder(this)
                        .setTitle(str(R.string.this_file_cannot_be_used))
                        .setMessage(str(R.string.the_image_must_be_an_ordinary, uri))
                        .setPositiveButton(str(android.R.string.ok), null)
                        .show()
                } else {
                    dmgUi.offer(f)
                }
            }
            REQ_PICK_TREE -> {
                val place = treePlace(uri)
                val path = place?.path
                if (path == null) {
                    folderWithoutPath(uri, place?.report.orEmpty())
                } else {
                    scanFolder(File(path))
                }
            }
        }
    }

    /** The folder chosen in the system's picker as a path: the phone's storage, a memory card or a USB drive. */
    private fun treePlace(uri: Uri): StorageVolumes.Found? = StorageVolumes.ofTree(this, uri)

    /** [tried]: the places looked at and what the system answered, for a report from the player. */
    private fun folderWithoutPath(uri: Uri, tried: String) {
        AlertDialog.Builder(this)
            .setTitle(str(R.string.this_folder_cannot_be_used))
            .setMessage(str(R.string.the_phone_does_not_let_the_2) + "\n\n" + tried.ifEmpty { uri.toString() })
            .setPositiveButton(str(android.R.string.ok), null)
            .show()
    }

    private fun scanFolder(folder: File) {
        val cancelled = java.util.concurrent.atomic.AtomicBoolean(false)
        val progress = AlertDialog.Builder(this)
            .setTitle(str(R.string.looking_for_games))
            .setMessage(str(R.string.app_bundles_levels_deep, folder.absolutePath, MacBundles.MAX_DEPTH))
            .setNegativeButton(str(R.string.cancel)) { _, _ -> cancelled.set(true) }
            .setOnCancelListener { cancelled.set(true) }
            .show()
        Thread {
            // Every executable scan happens here, off the UI thread.
            val found = runCatching { MacBundles.scan(folder) { cancelled.get() } }.getOrDefault(emptyList())
            runOnUiThread {
                if (progress.isShowing) progress.dismiss()
                if (!cancelled.get() && !isFinishing && !isDestroyed) offerFound(folder, found)
            }
        }.start()
    }

    private fun offerFound(folder: File, found: List<MacBundle>) {
        if (found.isEmpty()) {
            // No unpacked game, but a disk image in the folder: offer to install from it.
            val images = runCatching {
                folder.walkTopDown().maxDepth(2).filter { it.isFile && it.name.endsWith(".dmg", ignoreCase = true) }.take(8).toList()
            }.getOrDefault(emptyList())
            if (images.isNotEmpty()) {
                AlertDialog.Builder(this)
                    .setTitle(str(R.string.a_disk_image_is_here))
                    .setItems(images.map { "${it.name} · ${sizeText(it.length())}" }.toTypedArray()) { _, i -> dmgUi.offer(images[i]) }
                    .setNegativeButton(str(R.string.cancel), null)
                    .show()
                return
            }
            AlertDialog.Builder(this)
                .setTitle(str(R.string.no_games_found))
                .setMessage(str(R.string.has_no_app_folder_with_contents, folder.absolutePath, MacBundles.MAX_DEPTH))
                .setPositiveButton(str(android.R.string.ok), null)
                .show()
            return
        }
        // Every bundle found, also two with one bundle id: they may be two games (The Long Dark and its Episode 5 build;
        // up to 0.3.58 only the first was offered). The list below shows each one's folder, for a second copy of a game.
        val bundles = found
        if (bundles.size == 1) {
            addBundles(bundles)
            return
        }
        val checked = BooleanArray(bundles.size) { true }
        val labels = bundles.map { b ->
            "${b.name}${if (b.version.isNotEmpty()) " " + b.version else ""}\n${b.appDir.absolutePath}" +
                (b.problem?.let { "\n" + localizedProblem(it, b.problemRu.orEmpty(), b.problemUk.orEmpty()) } ?: "")
        }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle(str(R.string.found_games, bundles.size))
            .setMultiChoiceItems(labels, checked) { _, i, on -> checked[i] = on }
            .setPositiveButton(str(R.string.add)) { _, _ -> addBundles(bundles.filterIndexed { i, _ -> checked[i] }, bundles) }
            .setNegativeButton(str(R.string.cancel), null)
            .show()
    }

    /** [together]: every bundle found in the folder the player chose; those are not each other's replacement. */
    private fun addBundles(bundles: List<MacBundle>, together: List<MacBundle> = bundles) {
        if (bundles.isEmpty()) return
        Thread {
            val beside = together.map { it.appDir }
            val added = bundles.map { GameLibrary.add(applicationContext, it, beside = beside) }
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                games = GameLibrary.load(this)
                showGames()
                val broken = added.filter { it.problem.isNotEmpty() }
                val text = if (added.size == 1) {
                    val e = added[0]
                    if (e.problem.isNotEmpty()) str(R.string.added_but_it_will_not_run, e.name, e.shownProblem())
                    else str(R.string.added, e.name)
                } else {
                    str(R.string.added_games, added.size) +
                        if (broken.isNotEmpty()) str(R.string.will_not_run_2, broken.size) else ""
                }
                Toast.makeText(this, text, Toast.LENGTH_LONG).show()
            }
        }.start()
    }

    // ---------------------------------------------------------------- components

    /** A component was installed, removed or chosen. */
    private fun showComponents() {
        driverCount = -1
        settings.refresh()
    }

    /** How many drivers are installed, for the quiet line in the list of settings; -1 = to be counted. */
    private var driverCount = -1
    private fun drivers(): Int {
        if (driverCount < 0) driverCount = DriverStore.list(this).size
        return driverCount
    }

    private fun fillComponents(col: LinearLayout) {
        val drv = ui.panel()
        drv.addView(ui.header("", str(R.string.vulkan_drivers), "adrenotools"))
        // The phone's own driver is not listed (the player's remark: it is there anyway); only what was installed here.
        val drivers = DriverStore.list(this)
        driverCount = drivers.size
        if (drivers.isEmpty()) drv.addView(ui.body(str(R.string.no_drivers_installed_yet_games_use), Ui.MUTED, 13.5f))
        for ((n, d) in drivers.withIndex()) {
            val meta = listOf(d.vendor, d.driverVersion, sizeText(d.sizeBytes)).filter { it.isNotBlank() }
                .joinToString(" · ")
            val warn = if (d.minApi > Build.VERSION.SDK_INT) str(R.string.needs_android_api, d.minApi) else null
            if (n > 0) drv.addView(ui.divider())
            drv.addView(componentRow(d.name, meta, warn) {
                Components.confirmDeleteDriver(this, d) { if (!isDestroyed) showComponents() }
            })
        }
        drv.addView(ui.ghost(str(R.string.install_from_a_zip_file)) { Components.pickDriver(this, REQ_PICK_DRIVER) }, ui.full(View(this), 14))
        drv.addView(ui.body(str(R.string.adrenotools_packages_zip_with_meta_json), Ui.DIM, 12f))
        if (Components.hasMali()) {
            drv.addView(ui.body(str(R.string.mali_drivers_note), Ui.MUTED, 13.5f), ui.full(View(this), 14))
            for ((name, url) in Components.MALI_DRIVERS) drv.addView(ui.ghost(name) { openLink(url) }, ui.full(View(this), 10))
        }
        col.addView(drv, ui.panelLp())

        val fg = ui.panel()
        fg.addView(ui.header("", str(R.string.frame_generation), "LSFG"))
        val dll = Components.lsfgDll(this)
        fg.addView(componentRow("Lossless.dll",
            if (dll.exists()) str(R.string.installed_4) + sizeText(dll.length())
            else str(R.string.not_installed_lsfg_frame_generation_is),
            null,
            onDelete = if (dll.exists()) ({ Components.confirmDeleteLsfg(this) { showComponents() } }) else null))
        fg.addView(ui.ghost(str(R.string.choose_lossless_dll)) {
            startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*"
            }, REQ_PICK_LSFG)
        }, ui.full(View(this), 14))
        fg.addView(ui.body(str(R.string.lsfg_lossless_scaling_3_1_inserts),
            Ui.DIM, 12f))
        if (Components.npuPossible()) {
            val there = NfruFile.installed(filesDir)
            fg.addView(ui.divider())
            fg.addView(componentRow("NFRU", if (there) str(R.string.installed_4) + sizeText(NfruFile.BYTES) else str(R.string.not_installed_nfru),
                if (there && Components.npuPack(this) == null) str(R.string.nfru_needs_its_files) else null,
                onDelete = if (there) ({ Components.confirmDeleteNfru(this) { showComponents() } }) else null))
            if (!there) fg.addView(ui.ghost(str(R.string.download) + " · " + sizeText(NfruFile.BYTES)) {
                Components.downloadNfru(this) { showComponents() }
            }, ui.full(View(this), 14))
            fg.addView(ui.body(str(R.string.nfru_in_short), Ui.DIM, 12f))
        }
        col.addView(fg, ui.panelLp())

        val npu = ui.panel()
        npu.addView(ui.header("", str(R.string.npu_for_fsr_4_lite) + (if (Components.npuPossible()) " · NFRU" else ""), "QNN"))
        val npuArch = Components.npuArch()
        val packs = Components.npuPacks(this)
        val inUse = Components.npuPack(this)?.id
        if (packs.isEmpty()) npu.addView(ui.body(
            if (!Components.npuPossible()) str(R.string.not_for_this_phone) + SocNames.display()
            else str(R.string.not_installed_fsr_4_lite_runs), Ui.MUTED, 13.5f))
        for ((n, p) in packs.withIndex()) {
            if (n > 0) npu.addView(ui.divider())
            val meta = listOf(
                if (p.id == inUse) str(R.string.in_use) else "",
                if (p.downloaded) "Maven Central" else p.source,
                sizeText(p.size)).filter { it.isNotEmpty() }.joinToString(" · ")
            npu.addView(componentRow(p.title, meta, Components.npuWarning(p.arch),
                if (p.id == inUse) null else ({ NpuPacks.choose(filesDir, p.id); showComponents() })) {
                Components.confirmDeleteNpu(this, p) { showComponents() }
            })
        }
        if (npuArch != null && packs.none { it.downloaded && it.arch == npuArch }) npu.addView(ui.ghost(
            str(R.string.download) + " · V$npuArch · " + sizeText(NpuFiles.downloadBytes(npuArch))) {
            Components.downloadNpu(this, npuArch) { showComponents() }
        }, ui.full(View(this), 14))
        if (Components.npuPossible()) {
            npu.addView(ui.ghost(str(R.string.download_for_another_version_of_the)) {
                Components.chooseNpuArch(this) { showComponents() }
            }, ui.full(View(this), 8))
            npu.addView(ui.ghost(str(R.string.install_from_a_file)) {
                startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "*/*"
                }, REQ_PICK_NPU)
            }, ui.full(View(this), 8))
        }
        npu.addView(ui.body(str(R.string.fsr_4_lite_is_an_upscaler), Ui.DIM, 12f))
        col.addView(npu, ui.panelLp())
    }

    /** A component in a list: name, a quiet line, an optional warning, "Use" when it can be chosen, and a delete button. */
    private fun componentRow(name: String, meta: String, warning: String?, onUse: (() -> Unit)? = null, onDelete: (() -> Unit)?): View =
        LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(6), 0, dp(6))
            addView(LinearLayout(this@LibraryActivity).apply {
                orientation = LinearLayout.VERTICAL
                addView(TextView(this@LibraryActivity).apply {
                    text = name
                    setTextColor(Ui.TEXT)
                    textSize = 15f
                    typeface = Ui.MEDIUM
                })
                if (meta.isNotEmpty()) addView(TextView(this@LibraryActivity).apply {
                    text = meta
                    setTextColor(Ui.MUTED)
                    textSize = 12.5f
                    setPadding(0, dp(2), 0, 0)
                })
                if (warning != null) addView(TextView(this@LibraryActivity).apply {
                    text = warning
                    setTextColor(Ui.WARN)
                    textSize = 12.5f
                    setPadding(0, dp(2), 0, 0)
                })
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (onUse != null) addView(ui.ghost(str(R.string.use_2)) { onUse() },
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT).apply { rightMargin = dp(8) })
            if (onDelete != null) addView(ui.iconButton(Icon.TRASH, Ui.DANGER) { onDelete() })
        }

    // ---------------------------------------------------------------- settings

    private fun showSettings() = settings.refresh()

    private fun settingsSections(): List<LauncherSettings.Section> {
        val look = AppearancePage(this, ui) { recreate() }
        val hud = HudPage(this, ui) { settings.refresh() }
        val controller = PadPage(this, ui) { settings.refresh() }
        val intel = IntelPage(this, ui) { rereadLibrary(); settings.refreshSummaries() }
        val steam = SteamPage(this, ui) { selectTab(TAB_STORE); storeTab.signInToSteam() }
        updates = UpdatePage(this, ui, updatesHost)
        return listOf(
            LauncherSettings.Section("look", Icon.PAINT, str(R.string.appearance), look::summary, look::fill,
                str(R.string.theme), str(R.string.accent_color), str(R.string.screen_rotation), str(R.string.cover_size), str(R.string.game_color)),
            LauncherSettings.Section(SECTION_HUD, Icon.GAUGE, "HUD", hud::summary, hud::fill,
                str(R.string.hud_over_the_game), str(R.string.hud_layout), str(R.string.hud_size), str(R.string.hud_opacity), str(R.string.hud_background),
                str(R.string.hud_lock), str(R.string.hud_shows)),
            LauncherSettings.Section("controller", Icon.GAMEPAD, str(R.string.gamepad), controller::summary, controller::fill,
                str(R.string.pad_labels), str(R.string.pad_choose_button), str(R.string.pad_hints), str(R.string.pad_what_buttons_do)),
            LauncherSettings.Section(SECTION_COMPONENTS, Icon.CHIP, str(R.string.drivers_and_components),
                { str(R.string.drivers_installed_n, drivers()) }, ::fillComponents,
                str(R.string.vulkan_drivers), str(R.string.frame_generation), str(R.string.npu_for_fsr_4_lite)),
            LauncherSettings.Section("intel", Icon.CHIP, str(R.string.intel_games), intel::summary, intel::fill, str(R.string.intel_switch), str(R.string.intel_speed)),
            LauncherSettings.Section(SECTION_INSTALLING, Icon.FOLDER, str(R.string.installing_and_downloads),
                { str(R.string.free) + sizeText(DmgInstallUi.freeBytes(DmgInstallUi.defaultInstallDir(this))) }, ::fillInstalling,
                str(R.string.folder_for_installed_games), str(R.string.download_over_mobile_data), str(R.string.install_even_if_files_differ_from),
                str(R.string.access_to_all_files)),
            LauncherSettings.Section(SECTION_STEAM, Icon.STORE, "Steam", steam::summary, steam::fill,
                str(R.string.steam_for_games), str(R.string.sign_in_to_steam_when_the), str(R.string.steam_cloud_sync), str(R.string.online_status),
                str(R.string.download_region), str(R.string.all_games_for_mac)),
            LauncherSettings.Section(SECTION_UPDATES, Icon.REFRESH, str(R.string.version_and_updates), updates::summary, updates::fill,
                str(R.string.update_channel), str(R.string.check_at_start)),
            LauncherSettings.Section("language", Icon.LANGUAGE, str(R.string.language),
                { L10n.label(L10n.selection) }, ::fillLanguage),
            LauncherSettings.Section("logs", Icon.LOG, str(R.string.logs), { str(R.string.logs_section_note) }, ::fillLogs, str(R.string.delete_all_logs)),
            LauncherSettings.Section("about", Icon.INFO, str(R.string.about), { str(R.string.about_section_note) }, ::fillAbout,
                str(R.string.project_page), str(R.string.report_a_problem), str(R.string.support_the_project), str(R.string.licences)),
        )
    }

    private fun fillLanguage(col: LinearLayout) {
        // A drop-down (user, 2026-12-10): the row of cells had no room for a third language.
        col.addView(ui.rows(ui.choice(str(R.string.language), "", L10n.LANGUAGES.map { L10n.label(it.first) },
            L10n.LANGUAGES.indexOfFirst { it.first == L10n.selection }.coerceAtLeast(0), usual = 0) { i ->
            val was = L10n.language
            L10n.set(this, L10n.LANGUAGES[i].first)
            if (L10n.language != was) recreate() else settings.refreshSummaries()
        }.first), ui.panelLp())
    }

    private fun fillInstalling(col: LinearLayout) {
        // Where games unpacked from disk images go. Each installation can still name another folder.
        val installDir = DmgInstallUi.defaultInstallDir(this)
        val folder = arrayListOf<View>(ui.action(str(R.string.folder_for_installed_games),
            installDir.absolutePath + "\n" + str(R.string.free) + sizeText(DmgInstallUi.freeBytes(installDir)), str(R.string.change)) {
            pickInstallFolder { chosen ->
                val why = DmgInstallUi.folderProblem(chosen)
                if (why != null) {
                    AlertDialog.Builder(this)
                        .setTitle(str(R.string.this_folder_cannot_be_used))
                        .setMessage("${chosen.absolutePath}: $why")
                        .setPositiveButton(str(android.R.string.ok), null)
                        .show()
                } else {
                    DmgInstallUi.setDefaultInstallDir(this, chosen)
                    showSettings()
                }
            }
        })
        if (installDir.absolutePath != DmgInstallUi.builtInInstallDir().absolutePath)
            folder += ui.action(str(R.string.back_to_the_standard_one), DmgInstallUi.builtInInstallDir().absolutePath) {
                DmgInstallUi.setDefaultInstallDir(this, null)
                showSettings()
            }
        col.addView(ui.rows(*folder.toTypedArray()), ui.panelLp())
        col.addView(ui.note(str(R.string.a_game_installed_from_a_disk, DmgInstallUi.builtInInstallDir().absolutePath)))
        col.addView(ui.rows(
            // Whether a mobile or metered network (a phone's hotspot too) may be used.
            ui.toggle(str(R.string.download_over_mobile_data), str(R.string.also_on_a_mobile_or_metered),
                StoreNet.allowMobile(this)) { on -> StoreNet.setAllowMobile(this, on) }.first,
            // Before an image is used up its files are compared with the hashes the game's publisher signed; an image changed
            // after signing (Assassin's Creed Shadows: 15 sound files emptied) is refused. Off by default.
            ui.toggle(str(R.string.install_even_if_files_differ_from), str(R.string.for_images_changed_after_the_game),
                DmgInstallUi.acceptSealMismatch(this)) { on -> DmgInstallUi.setAcceptSealMismatch(this, on) }.first,
            ui.action(str(R.string.access_to_all_files), str(R.string.needed_to_read_the_games_you),
                str(if (hasAccess()) R.string.granted else R.string.not_granted), valueColor = if (hasAccess()) Ui.OK else Ui.DANGER,
                onClick = if (hasAccess()) null else ({ requestAccess() })),
        ), ui.panelLp())
    }

    /** The launcher's own log, and the logs and shader dumps of every game to delete (LogCleanup: only our own files). */
    private fun fillLogs(col: LinearLayout) {
        col.addView(ui.section(str(R.string.launcher_log), first = true))
        col.addView(ui.rows(launcherLog.view()), ui.panelLp())
        col.addView(ui.note(str(R.string.what_the_launcher_itself_writes_the)))
        col.addView(ui.section(str(R.string.clean_up)))
        col.addView(ui.rows(LogPanel.cleanup(this, ui, null) { launcherLog.load(latest = true) }), ui.panelLp())
        col.addView(ui.note(str(R.string.machlator_s_run_logs_and_shader)))
    }

    private fun fillAbout(col: LinearLayout) {
        val about = ui.panel()
        about.addView(ui.stat("Machlator", runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: "?", Ui.TEXT))
        about.addView(ui.stat(str(R.string.phone), "${Build.MANUFACTURER} ${Build.MODEL}", Ui.TEXT))
        about.addView(ui.stat(str(R.string.processor), SocNames.brand(), Ui.TEXT))
        about.addView(ui.stat("Android", Build.VERSION.RELEASE ?: "?", Ui.TEXT))
        col.addView(about, ui.panelLp())
        col.addView(ui.rows(
            ui.action(str(R.string.project_page), "github.com/swaritc741-droid/Machlator") { openLink(PROJECT_URL) },
            ui.action(str(R.string.report_a_problem), "") { openLink("$PROJECT_URL/issues") },
            ui.action(str(R.string.support_the_project), SUPPORT_URL.removePrefix("https://")) { openLink(SUPPORT_URL) },
            ui.action(str(R.string.licences), "") { showLicences() },
        ), ui.panelLp())
        col.addView(ui.note(str(R.string.free_and_open_source_machlator_contains)))
    }

    /** Opens [url] in the phone's browser; a phone without one says so instead of failing silently. */
    private fun openLink(url: String) {
        runCatching { startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url))) }.onFailure {
            Toast.makeText(this, str(R.string.no_app_can_open, url), Toast.LENGTH_LONG).show()
        }
    }

    /** The licence texts that travel inside the APK (assets/licenses/, put there by tools/build_apk.py). */
    private fun showLicences() {
        val names = runCatching { assets.list("licenses")?.sorted() }.getOrNull().orEmpty()
        if (names.isEmpty()) {
            Toast.makeText(this, str(R.string.no_licence_texts_in_this_build), Toast.LENGTH_SHORT).show()
            return
        }
        AlertDialog.Builder(this)
            .setTitle(str(R.string.licences))
            .setItems(names.toTypedArray()) { _, which ->
                val text = runCatching { assets.open("licenses/${names[which]}").bufferedReader().use { it.readText() } }
                    .getOrElse { it.message ?: "?" }
                val body = TextView(this).apply {
                    this.text = text
                    textSize = 11.5f
                    typeface = Ui.MONO
                    setTextIsSelectable(true)
                    setPadding(dp(20), dp(12), dp(20), dp(12))
                }
                AlertDialog.Builder(this).setTitle(names[which]).setView(ScrollView(this).apply { addView(body) })
                    .setPositiveButton(str(android.R.string.ok), null).show()
            }
            .show()
    }
}
