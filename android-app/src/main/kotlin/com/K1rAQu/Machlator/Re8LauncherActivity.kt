package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.LayerDrawable
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.Settings
import android.text.method.LinkMovementMethod
import android.text.util.Linkify
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import java.io.File

/**
 * The front screen of the Resident Evil Village build for Mali: tap to start, then Play / Game data / Options / About.
 * It plays one game only: the bundle id has to be Resident Evil Village's, anything else is refused as wrong files.
 * Import, settings, drivers and the start itself are the app's own (MainActivity, LibraryActivity, GameLibrary).
 * shortcut: touch only (no gamepad focus); upgrade when a gamepad needs to drive the menu.
 */
class Re8LauncherActivity : Activity() {
    companion object {
        const val RE8_ID_PREFIX = "jp.co.capcom.Village"
        private const val REQ_GAME_FOLDER = 3101
        const val REPO_FORK = "https://github.com/swaritc741-droid/Machlator"
        const val REPO_ORIGINAL = "https://github.com/K1rAQu/Machlator"

        fun isRe8(bundleId: String): Boolean = LibraryIds.withoutStore(bundleId).startsWith(RE8_ID_PREFIX)

        /** Mali Valhall and later (G610, G615, G620, G710, G715, G720, G725 ...) and Adreno are what this build is made for. */
        fun gpuFamily(): Pair<String, Boolean> {
            val mali = listOf("/sys/class/misc/mali0/device/gpuinfo", "/sys/class/misc/mali0/device/gpu_id")
                .firstNotNullOfOrNull { p -> runCatching { File(p).readText().trim() }.getOrNull()?.takeIf { it.isNotEmpty() } }
            if (File("/dev/kgsl-3d0").exists()) return "Adreno" to true
            if (Components.hasMali()) {
                val model = Regex("G(\\d{2,3})").find(mali.orEmpty())?.groupValues?.get(1)?.toIntOrNull()
                val label = mali?.lineSequence()?.firstOrNull()?.take(32) ?: "Mali"
                // An unreadable model is not held against the phone: Pixels only name it in some builds.
                return label to (model == null || model >= 610)
            }
            if (File("/dev/pvrsrvkm").exists()) return "PowerVR" to false
            return Build.HARDWARE to false
        }
    }

    private lateinit var root: FrameLayout
    private lateinit var splash: View
    private lateinit var menu: View
    private lateinit var status: TextView

    private fun dp(v: Int) = (v * resources.displayMetrics.density).toInt()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.decorView.systemUiVisibility = View.SYSTEM_UI_FLAG_LAYOUT_STABLE or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
            View.SYSTEM_UI_FLAG_FULLSCREEN or View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
        root = FrameLayout(this)
        root.background = backdrop()
        splash = buildSplash()
        menu = buildMenu().apply { visibility = View.GONE }
        root.addView(menu, match())
        root.addView(splash, match())
        setContentView(root)
    }

    override fun onResume() {
        super.onResume()
        showStatus()
    }

    private fun match() = FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)

    // The picture is drawn for this app (res/drawable-nodpi/re8_backdrop.jpg), not Capcom's art; a dark ramp on the left
    // keeps the menu readable.
    private fun backdrop() = LayerDrawable(arrayOf(
        android.graphics.drawable.BitmapDrawable(resources, android.graphics.BitmapFactory.decodeResource(resources, R.drawable.re8_backdrop))
            .apply { gravity = Gravity.FILL },
        GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT, intArrayOf(0xDD000000.toInt(), 0x66000000, 0x00000000)),
        GradientDrawable(GradientDrawable.Orientation.BOTTOM_TOP, intArrayOf(0xCC000000.toInt(), 0x00000000)),
    ))

    private fun text(s: String, sp: Float, bold: Boolean = true, color: Int = Color.WHITE, spacing: Float = 0.08f) =
        TextView(this).apply {
            text = s
            setTextColor(color)
            textSize = sp
            letterSpacing = spacing
            typeface = Typeface.create("sans-serif-condensed", if (bold) Typeface.BOLD else Typeface.NORMAL)
        }

    private fun title(sp: Float) = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        addView(text("PROJECT", sp * 0.55f, color = 0xFFE01B24.toInt(), spacing = 0.12f))
        addView(text("VILLAGE", sp, spacing = 0.06f))
    }

    private fun buildSplash(): View = FrameLayout(this).apply {
        addView(title(54f).apply { gravity = Gravity.CENTER_HORIZONTAL }, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.CENTER))
        addView(text("TAP TO START", 20f, spacing = 0.3f), FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL)
            .apply { bottomMargin = dp(64) })
        addView(text("FOR THE MAC VERSION OF RESIDENT EVIL VILLAGE YOU OWN · PRE-RELEASE · BUGS ARE EXPECTED", 11f, false, 0x99FFFFFF.toInt()),
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL).apply { bottomMargin = dp(18) })
        setOnClickListener {
            splash.visibility = View.GONE
            menu.visibility = View.VISIBLE
        }
    }

    private fun item(label: String, sub: String?, onClick: () -> Unit) = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        setPadding(dp(18), dp(10), dp(18), dp(10))
        addView(text(label, 24f))
        if (sub != null) addView(text(sub, 13f, false, 0xCCFFFFFF.toInt(), 0.02f))
        setOnClickListener { onClick() }
        isClickable = true
    }

    private fun buildMenu(): View = FrameLayout(this).apply {
        val col = LinearLayout(context).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(56), dp(28), dp(24), dp(24))
            addView(title(34f))
            addView(View(context), LinearLayout.LayoutParams(1, dp(26)))
            val play = item("PLAY", "Start the game with your current settings.") { play() }
            play.background = GradientDrawable().apply { setColor(0x99600A10.toInt()) }
            addView(play)
            addView(item("GAME DATA", "Choose the Resident Evil Village files.") { chooseGameFolder() })
            addView(item("OPTIONS", "Graphics, controls, drivers.") { options() })
            addView(item("ABOUT & SUPPORT", "Version, credits, source code.") { about() })
        }
        addView(col, FrameLayout.LayoutParams(dp(420), ViewGroup.LayoutParams.MATCH_PARENT))
        status = text("", 13f, spacing = 0.1f)
        addView(status, FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM or Gravity.END).apply { setMargins(0, 0, dp(32), dp(22)) })
        addView(text("PROJECT VILLAGE · FORK OF MACHLATOR FOR MALI GPUS · NOT AFFILIATED WITH CAPCOM", 10f, false, 0x77FFFFFF.toInt()),
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START).apply { setMargins(dp(56), 0, 0, dp(8)) })
    }

    private fun re8Entry(): GameEntry? = GameLibrary.load(this).firstOrNull { isRe8(it.bundleId) }

    private fun versionName(): String = runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: "?"

    private fun showStatus() {
        if (!::status.isInitialized) return
        val (gpu, ok) = gpuFamily()
        val game = re8Entry()
        val state = when {
            game == null && GameLibrary.load(this).isNotEmpty() -> "WRONG FILES · RESIDENT EVIL VILLAGE ONLY"
            game == null -> "NO GAME FILES YET"
            game.problem.isNotEmpty() -> "✗ ${game.shownProblem()}"
            else -> "✓ READY TO PLAY"
        }
        status.text = "$state\nGPU: $gpu${if (ok) "" else " (not supported)"} · v${versionName()}"
    }

    private fun play() {
        val game = re8Entry()
        if (game == null) {
            val others = GameLibrary.load(this).isNotEmpty()
            message(if (others) "Wrong files" else "No game files",
                if (others) "These files are not Resident Evil Village. This launcher only plays Resident Evil Village: choose its folder under GAME DATA."
                else "Choose your Resident Evil Village files under GAME DATA first.")
            return
        }
        val (gpu, ok) = gpuFamily()
        val go = {
            startActivity(Intent(this, MainActivity::class.java)
                .putExtra(MainActivity.EXTRA_GAME_ID, game.id)
                .putExtra(MainActivity.EXTRA_AUTOSTART, true))
        }
        if (ok) { go(); return }
        AlertDialog.Builder(this)
            .setTitle("This GPU is not supported")
            .setMessage("Your GPU ($gpu) is not an Adreno or a recent Mali (G610 and newer). The game might not work as expected, " +
                "can run very slowly and can crash. You can still try.")
            .setPositiveButton("Play anyway") { _, _ -> go() }
            .setNegativeButton("Cancel", null)
            .show()
    }

    private fun options() {
        val game = re8Entry()
        AlertDialog.Builder(this)
            .setTitle("Options")
            .setItems(arrayOf("Game settings (graphics, controls, logs)", "Launcher, drivers and components")) { _, which ->
                if (which == 0) {
                    if (game == null) message("No game files", "Choose your Resident Evil Village files under GAME DATA first.")
                    else startActivity(Intent(this, MainActivity::class.java).putExtra(MainActivity.EXTRA_GAME_ID, game.id))
                } else {
                    startActivity(Intent(this, LibraryActivity::class.java))
                }
            }
            .show()
    }

    private fun about() {
        val body = TextView(this).apply {
            text = "Project Village, version ${versionName()}\n\n" +
                "An unofficial fork of Machlator for Mali GPUs (tested on a Pixel 9a, Mali-G715). It runs the Mac version of " +
                "Resident Evil Village that you own, directly on the phone: no game files are included, and it is not " +
                "affiliated with or endorsed by Capcom.\n\n" +
                "Credits\n• Machlator: K1rAQu and contributors (the original creator)\n" +
                "• Mali fork: swaritc741-droid\n• Built with Claude (Anthropic)\n\n" +
                "Source code\n$REPO_FORK\nOriginal: $REPO_ORIGINAL\n\nResident Evil is a trademark of Capcom. " +
                "Not affiliated with or endorsed by Capcom."
            setPadding(dp(24), dp(12), dp(24), dp(0))
            autoLinkMask = Linkify.WEB_URLS
            movementMethod = LinkMovementMethod.getInstance()
            textSize = 14f
        }
        AlertDialog.Builder(this).setTitle("About & Support").setView(android.widget.ScrollView(this).apply { addView(body) })
            .setPositiveButton("OK", null).show()
    }

    private fun message(title: String, body: String) {
        AlertDialog.Builder(this).setTitle(title).setMessage(body).setPositiveButton("OK", null).show()
    }

    private fun chooseGameFolder() {
        if (!Environment.isExternalStorageManager()) {
            AlertDialog.Builder(this)
                .setTitle("All files access")
                .setMessage("The game's files are read from your storage: allow \"All files access\" for this app, then come back.")
                .setPositiveButton("Open settings") { _, _ ->
                    startActivity(Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")))
                }
                .setNegativeButton("Cancel", null).show()
            return
        }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_GAME_FOLDER)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (requestCode != REQ_GAME_FOLDER || resultCode != RESULT_OK || uri == null) return
        val place = StorageVolumes.ofTree(this, uri)
        val path = place?.path
        if (path == null) {
            message("This folder cannot be used", "Pick a folder on the phone's storage that holds the game (the .app).")
            return
        }
        Thread {
            val found = runCatching { MacBundles.scan(File(path)) }.getOrDefault(emptyList())
            val good = found.filter { isRe8(it.bundleId) }
            val added = good.map { GameLibrary.add(applicationContext, it, beside = good.map { b -> b.appDir }) }
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                showStatus()
                when {
                    added.isNotEmpty() -> message("Game files added", "${added.first().name} is ready. Tap PLAY.")
                    found.isNotEmpty() -> message("Wrong files",
                        "That folder holds ${found.first().name}, not Resident Evil Village. This launcher only plays Resident Evil Village.")
                    else -> message("No game found", "No Resident Evil Village (.app) was found in that folder.")
                }
            }
        }.start()
    }
}
