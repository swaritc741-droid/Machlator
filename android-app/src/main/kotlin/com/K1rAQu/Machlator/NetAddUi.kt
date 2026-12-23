package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * "Add game → From a PC over the local network": the PCs running Machlator Host (tools/machlator_host.py) on this
 * network, pairing with one (the phone shows a code, the PC's console asks for it), the games in the folders that PC
 * shares, and adding one: its folder is mirrored into files/games/<id>/netcache/tree (names, sizes, and the few files
 * the library reads), so the library reads the bundle exactly like one on the phone ([MacBundles.inspect]). The game's
 * files stay on the PC; the PC is only read.
 */
class NetAddUi(private val activity: Activity, private val ui: UiKit, private val onAdded: () -> Unit) {
    private val ctx = activity.applicationContext
    private val main = Handler(Looper.getMainLooper())
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    private lateinit var dialog: Dialog
    private val page = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    @Volatile private var closed = false
    @Volatile private var pairHandle = 0

    fun show() {
        dialog = Dialog(activity).apply {
            requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
            setContentView(ScrollView(activity).apply {
                addView(FrameLayout(activity).apply {
                    setPadding(dp(16), dp(16), dp(16), dp(16))
                    addView(ui.panel().apply { addView(page) },
                        FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
                })
            })
            window?.apply {
                setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
                setGravity(Gravity.CENTER)
            }
            WindowWidths.fit(activity, this, 560)
            setCanceledOnTouchOutside(false)
            setOnDismissListener {
                closed = true
                val h = pairHandle
                if (h > 0) {
                    pairHandle = 0
                    Thread { MachlatorJni.nativeNetPairCancel(h) }.start()
                }
            }
            show()
        }
        showHosts()
    }

    private fun onUi(block: () -> Unit) = main.post { if (!closed && !activity.isFinishing && !activity.isDestroyed) block() }

    private fun title(text: String, sub: String = "") {
        page.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(ImageView(activity).apply {
                setImageDrawable(IconDrawable(Icon.NETWORK, Ui.ACCENT))
                setPadding(dp(8), dp(8), dp(8), dp(8))
                background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(20).toFloat())
            }, LinearLayout.LayoutParams(dp(40), dp(40)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(12), 0, 0, 0)
                addView(TextView(activity).apply {
                    this.text = text
                    setTextColor(Ui.TEXT); textSize = 18f; typeface = Ui.BOLD
                })
                if (sub.isNotEmpty()) addView(TextView(activity).apply {
                    this.text = sub
                    setTextColor(Ui.MUTED); textSize = 12.5f
                })
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        })
    }

    /** A tappable row: a title, a line under it, an optional tag on the right. */
    private fun row(name: String, line: String, tag: String = "", onLong: (() -> Unit)? = null, onTap: () -> Unit): View =
        LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(14).toFloat())
            setPadding(dp(14), dp(11), dp(14), dp(11))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(TextView(activity).apply {
                    text = name
                    setTextColor(Ui.TEXT); textSize = 14.5f; typeface = Ui.MEDIUM
                    maxLines = 2; ellipsize = android.text.TextUtils.TruncateAt.END
                })
                if (line.isNotEmpty()) addView(TextView(activity).apply {
                    text = line
                    setTextColor(Ui.MUTED); textSize = 12f
                    maxLines = 2; ellipsize = android.text.TextUtils.TruncateAt.MIDDLE
                })
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            if (tag.isNotEmpty()) addView(ui.pill(tag, Ui.ACCENT))
            setOnClickListener { onTap() }
            if (onLong != null) setOnLongClickListener { onLong(); true }
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
                .apply { topMargin = dp(6) }
        }

    private fun buttons(vararg items: Pair<String, () -> Unit>) {
        val r = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
        items.forEachIndexed { i, (text, act) ->
            r.addView(ui.ghost(text, if (i == items.lastIndex) Ui.ACCENT else Ui.MUTED) { act() },
                LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { if (i > 0) leftMargin = dp(8) })
        }
        page.addView(r, ui.full(View(activity), 16))
    }

    // ---------------------------------------------------------------- the PCs

    private fun showHosts() {
        page.removeAllViews()
        title(str(R.string.games_from_a_pc), str(R.string.over_the_local_network))
        page.addView(ui.body(str(R.string.on_the_pc_run_machlator_host), Ui.MUTED, 12.5f)
            .apply { setTextIsSelectable(true); setPadding(0, dp(12), 0, 0) })
        if (!NetHosts.onLocalNetwork(ctx)) {
            page.addView(ui.body(str(R.string.the_phone_is_not_on_wi), Ui.WARN, 12.5f))
        }

        val paired = NetHosts.load(ctx)
        if (paired.isNotEmpty()) {
            page.addView(ui.label(str(R.string.paired_pcs), top = 14))
            for (h in paired) {
                page.addView(row(h.name.ifEmpty { h.id }, "${h.addr}:${h.port}",
                    onLong = { forget(h) }) { showBrowse(h) })
            }
        }

        page.addView(ui.label(str(R.string.on_this_network), top = 14))
        val found = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        val status = ui.body(str(R.string.searching), Ui.DIM, 12.5f)
        page.addView(found)
        page.addView(status)

        val addr = ui.input("", mono = false).apply { hint = str(R.string.pc_address_e_g_192_168) }
        page.addView(addr, ui.full(View(activity), 10))

        fun search(direct: String) {
            status.text = str(R.string.searching)
            status.visibility = View.VISIBLE
            found.removeAllViews()
            Thread({
                val list = runCatching { NetHosts.discover(1500, direct) }.getOrDefault(emptyList())
                onUi {
                    found.removeAllViews()
                    val pairedIds = NetHosts.load(ctx).associateBy { it.id }
                    for (f in list) {
                        val known = pairedIds[f.id]
                        found.addView(row(f.name.ifEmpty { f.id }, "${f.addr}:${f.port}",
                            if (known != null) str(R.string.paired) else "") {
                            if (known != null) {
                                val now = known.copy(addr = f.addr, port = f.port)
                                if (now != known) NetHosts.put(ctx, now)
                                showBrowse(now)
                            } else {
                                showPairing(f)
                            }
                        })
                    }
                    status.text = if (list.isEmpty()) str(R.string.no_pc_answered_is_machlator_host) else ""
                    status.visibility = if (list.isEmpty()) View.VISIBLE else View.GONE
                }
            }, "mlr-net-discover").start()
        }

        page.addView(NetHosts.cacheSizeBlock(activity, ui), ui.full(View(activity), 14))

        buttons(
            str(R.string.close) to { dialog.dismiss() },
            str(R.string.by_address) to {
                val a = addr.text.toString().trim()
                if (a.isEmpty()) Toast.makeText(activity, str(R.string.enter_the_pc_s_address), Toast.LENGTH_SHORT).show()
                else search(a)
            },
            str(R.string.search_again) to { search(addr.text.toString().trim()) },
        )
        search("")
    }

    private fun forget(h: NetHost) {
        val games = GameLibrary.load(ctx).filter { it.netHost == h.id }
        AlertDialog.Builder(activity)
            .setTitle(str(R.string.forget, h.name))
            .setMessage(if (games.isEmpty()) str(R.string.the_phone_will_have_to_be)
            else str(R.string.its_games_stay_in_the_library) +
                games.joinToString { it.name })
            .setNegativeButton(str(R.string.cancel), null)
            .setPositiveButton(str(R.string.forget_2)) { _, _ ->
                NetHosts.forget(ctx, h.id)
                showHosts()
            }
            .show()
    }

    // ---------------------------------------------------------------- pairing

    private fun showPairing(f: FoundHost) {
        page.removeAllViews()
        title(str(R.string.pairing), f.name.ifEmpty { f.addr })
        val code = TextView(activity).apply {
            text = "…"
            setTextColor(Ui.TEXT); textSize = 40f; typeface = Ui.BOLD
            gravity = Gravity.CENTER
            letterSpacing = 0.12f
            setPadding(0, dp(18), 0, dp(6))
        }
        page.addView(code)
        val info = ui.body(str(R.string.connecting), Ui.MUTED, 13f).apply { gravity = Gravity.CENTER }
        page.addView(info)
        buttons(str(R.string.cancel) to {
            val h = pairHandle
            pairHandle = 0
            if (h > 0) Thread { MachlatorJni.nativeNetPairCancel(h) }.start()
            showHosts()
        })

        Thread({
            val phone = listOf(Build.MANUFACTURER, Build.MODEL).filter { it.isNotBlank() }.joinToString(" ")
            val begin = MachlatorJni.nativeNetPairBegin(f.addr, f.port, phone).split('\t')
            if (begin.firstOrNull() != "ok" || begin.size < 5) {
                val why = NetHosts.reason(begin.drop(1).joinToString("\t"))
                onUi { info.text = why; info.setTextColor(Ui.DANGER); code.text = "" }
                return@Thread
            }
            val handle = begin[1].toIntOrNull() ?: 0
            val hostId = begin[3]
            val hostName = begin[4].ifEmpty { f.name }
            pairHandle = handle
            if (closed) {
                MachlatorJni.nativeNetPairCancel(handle)
                return@Thread
            }
            val digits = begin[2]
            onUi {
                code.text = if (digits.length == 6) digits.substring(0, 3) + " " + digits.substring(3) else digits
                info.text = str(R.string.type_this_code_in_the_machlator, hostName)
            }
            val fin = MachlatorJni.nativeNetPairFinish(handle, 180_000).split('\t')
            if (pairHandle == handle) pairHandle = 0
            if (closed) return@Thread
            if (fin.firstOrNull() != "ok" || fin.size < 3) {
                val why = NetHosts.reason(fin.drop(1).joinToString("\t"))
                onUi { info.text = why; info.setTextColor(Ui.DANGER); code.text = "" }
                return@Thread
            }
            val host = NetHost(hostId, hostName, f.addr, f.port, fin[1], fin[2])
            NetHosts.put(ctx, host)
            onUi {
                Toast.makeText(activity, str(R.string.paired_with, hostName), Toast.LENGTH_SHORT).show()
                showBrowse(host)
            }
        }, "mlr-net-pair").start()
    }

    // ---------------------------------------------------------------- the PC's games

    private class RemoteApp(val root: String, val path: String) {
        val appName: String get() = path.substringAfterLast('/')
        /** The game folder: the one holding the .app ("" = the shared folder itself). */
        val base: String get() = if (path.contains('/')) path.substringBeforeLast('/') else ""
        val shownName: String get() = appName.removeSuffix(".app").removeSuffix(".APP")
    }

    private fun showBrowse(h: NetHost) {
        page.removeAllViews()
        title(h.name.ifEmpty { h.id }, "${h.addr}:${h.port}")
        val status = ui.body(str(R.string.reading_the_pc_s_folders), Ui.DIM, 12.5f)
        page.addView(status)
        val list = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        page.addView(list)
        buttons(str(R.string.back) to { showHosts() })

        Thread({
            val (host, why) = NetHosts.reach(ctx, h)
            val text = if (why.isEmpty()) MachlatorJni.nativeNetBrowse(host.addr, host.port, host.clientId, host.keyHex)
                       else "err\t"
            onUi {
                if (why.isNotEmpty() || !text.startsWith("ok")) {
                    status.text = if (why.isNotEmpty()) why else NetHosts.reason(text.substringAfter('\t'))
                    status.setTextColor(Ui.DANGER)
                    return@onUi
                }
                val lines = text.lines().drop(1).map { it.split('\t') }
                val roots = lines.filter { it.size >= 2 && it[0] == "root" }.map { it[1] }
                val apps = lines.filter { it.size >= 3 && it[0] == "app" }.map { RemoteApp(it[1], it[2]) }
                val inLibrary = GameLibrary.load(ctx).filter { it.netHost == host.id }
                    .map { it.netRoot + "/" + (if (it.netBase.isEmpty()) "" else it.netBase + "/") + File(it.appDir).name }.toSet()
                status.text = when {
                    roots.isEmpty() -> str(R.string.the_pc_shares_no_folder)
                    apps.isEmpty() -> str(R.string.no_app_found_in_the_shared) + roots.joinToString()
                    else -> str(R.string.tap_a_game_to_add_it)
                }
                for (r in roots) {
                    val mine = apps.filter { it.root == r }
                    if (mine.isEmpty()) continue
                    list.addView(ui.label(r, top = 12))
                    for (a in mine.sortedBy { it.shownName.lowercase() }) {
                        val added = (a.root + "/" + a.path) in inLibrary
                        list.addView(row(a.shownName, a.path, if (added) str(R.string.in_library) else "") {
                            addGame(host, a)
                        })
                    }
                }
            }
        }, "mlr-net-browse").start()
    }

    // ---------------------------------------------------------------- adding

    private fun addGame(h: NetHost, a: RemoteApp) {
        page.removeAllViews()
        title(a.shownName, a.root + "/" + a.path)
        val info = ui.body(str(R.string.reading_the_game_s_info_plist), Ui.MUTED, 13f)
        page.addView(info)
        val progress = android.widget.ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            progressTintList = android.content.res.ColorStateList.valueOf(Ui.ACCENT)
        }
        page.addView(progress, ui.full(View(activity), 10))
        buttons(str(R.string.back) to { showBrowse(h) })

        Thread({
            fun fail(msg: String) = onUi {
                info.text = msg
                info.setTextColor(Ui.DANGER)
                progress.visibility = View.GONE
            }
            val plistBytes = MachlatorJni.nativeNetReadFile(h.addr, h.port, h.clientId, h.keyHex, a.root,
                a.path + "/Contents/Info.plist", 4 shl 20)
            if (plistBytes == null) {
                fail(str(R.string.the_game_s_contents_info_plist))
                return@Thread
            }
            val plist = runCatching { Plist.parseDict(plistBytes) }.getOrNull()
            val bundleId = (plist?.get("CFBundleIdentifier") as? String)?.trim()?.takeIf { it.isNotEmpty() }
                ?: ("noid." + a.shownName)
            val existing = GameLibrary.find(ctx, bundleId)
            if (existing != null && !existing.isNet) {
                fail(str(R.string.is_already_in_the_library_from, existing.name))
                return@Thread
            }
            val gameDir = GameLibrary.gameDir(ctx, bundleId)
            onUi { info.text = str(R.string.mirroring_the_game_folder_and_fetching) }
            // Progress of the bundle files the library reads (the executable is the large one).
            val poll = object : Runnable {
                val p = LongArray(2)
                override fun run() {
                    if (closed) return
                    MachlatorJni.nativeNetSyncProgress(p)
                    if (p[1] > 0) progress.progress = (p[0] * 1000 / p[1]).toInt().coerceIn(0, 1000)
                    main.postDelayed(this, 300L)
                }
            }
            main.post(poll)
            val err = MachlatorJni.nativeNetSyncGame(h.addr, h.port, h.clientId, h.keyHex, a.root, a.base,
                gameDir.absolutePath, a.appName)
            main.removeCallbacks(poll)
            if (err.isNotEmpty()) {
                fail(NetHosts.reason(err))
                return@Thread
            }
            val app = File(GameLibrary.netTreeDir(ctx, bundleId), a.appName)
            val bundle = runCatching { MacBundles.inspect(app) }.getOrNull()
            if (bundle == null) {
                fail(str(R.string.the_bundle_could_not_be_read))
                return@Thread
            }
            if (bundle.bundleId != bundleId) {
                fail(str(R.string.the_bundle_id_changed_while_it))
                return@Thread
            }
            val entry = GameLibrary.addNet(ctx, bundle, h.id, a.root, a.base)
            onUi {
                progress.progress = 1000
                if (bundle.problem != null) {
                    info.text = str(R.string.added_but_it_will_not_run_2) + entry.shownProblem()
                    info.setTextColor(Ui.WARN)
                } else {
                    info.text = str(R.string.added_its_files_are_fetched_from)
                    info.setTextColor(Ui.OK)
                }
                onAdded()
            }
        }, "mlr-net-add").start()
    }
}
