package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.graphics.Canvas
import android.graphics.LinearGradient
import android.graphics.Outline
import android.graphics.Paint
import android.graphics.Shader
import android.text.TextUtils
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.ViewOutlineProvider
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import kotlin.math.min

/** A layout in small, as it lies on this phone's screen. [high]: the tallest it may be, dp. */
class LayoutPicture(ctx: Context, type: ControlProfile.Type, elements: List<ControlElement>, private val high: Int, radiusDp: Int = 14) : View(ctx) {
    private val d = ctx.resources.displayMetrics.density
    private val engine = ControlsEngine(NoSink).apply { setProfile(ControlProfile("", "", type, "", elements.map { it.copy() }.toMutableList())) }
    private val painter = ControlPainter().apply { preview = true; leastText = 4.6f * d }
    private val back = Paint()

    init {
        outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(view: View, outline: Outline) = outline.setRoundRect(0, 0, view.width, view.height, radiusDp * d)
        }
        clipToOutline = true
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        val w = MeasureSpec.getSize(widthMeasureSpec)
        val m = resources.displayMetrics
        val ratio = (maxOf(m.widthPixels, m.heightPixels).toFloat() / min(m.widthPixels, m.heightPixels)).coerceIn(1.5f, 2.2f)
        setMeasuredDimension(w, min(w / ratio, high * d).toInt())
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        engine.layout(w.toFloat(), h.toFloat(), 1f)
        painter.unit = engine.unit
        back.shader = LinearGradient(0f, 0f, w * 0.35f, h.toFloat(), 0xFF3A4152.toInt(), 0xFF161920.toInt(), Shader.TileMode.CLAMP)
    }

    override fun onDraw(canvas: Canvas) {
        canvas.drawPaint(back)
        // Areas first, so the things standing on them are drawn over their outlines.
        for (pass in 0..1) for (it in engine.items) if ((pass == 0) == it.el.isZone) painter.draw(canvas, it, false, engine.stickRadius(it))
    }
}

/**
 * The game's on-screen layouts as pictures: the one in use, large, with the way into its editor; the others, a tap on one puts
 * it to use; and a new one, started from a picture of a template. A layout's menu renames, copies, shares, resets and deletes
 * it. The same block stands on the game's page of the launcher and in the in-game panel; [profiles] gives the list each side
 * holds.
 */
class LayoutGallery(
    private val activity: Activity,
    private val ui: UiKit,
    private val profiles: () -> ControlProfiles,
    /** Another layout is in use, or this one was changed: the list is already saved. */
    private val onChanged: () -> Unit,
    /** Opens the editor for the layout in use. */
    private val onEdit: () -> Unit,
    /** Saves a layout's JSON to a file the player picks: suggested file name, text (the launcher). */
    private val onExportFile: ((String, String) -> Unit)? = null,
    /** Asks the player for a JSON file; the screen then calls [importText] with its text (the launcher). */
    private val onImportFile: (() -> Unit)? = null,
    /** There is room beside the picture of the layout in use (a phone on its side, a tablet), not only under it. */
    private val wide: Boolean = false,
) {
    val root: LinearLayout = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }

    private fun dp(v: Int) = (v * activity.resources.displayMetrics.density).toInt()

    private fun typeName(t: ControlProfile.Type): String =
        if (t == ControlProfile.Type.KBM) str(R.string.keyboard_and_mouse) else str(R.string.gamepad)

    private fun commit() {
        ControlStore.save(activity, profiles())
        onChanged()
        refresh()
    }

    private fun use(p: ControlProfile) {
        profiles().select(p.id)
        commit()
    }

    private fun edit(p: ControlProfile) {
        if (profiles().selected !== p) use(p)
        onEdit()
    }

    /** Adds the layouts a JSON text holds and puts the first of them to use. False: the text holds no layout. */
    fun importText(text: String): Boolean {
        val all = profiles()
        val added = all.importText(text)
        if (added.isEmpty()) {
            Toast.makeText(activity, str(R.string.no_layout_in_this_text), Toast.LENGTH_SHORT).show()
            return false
        }
        use(added.first())
        Toast.makeText(activity, str(R.string.imported_2, added.joinToString { it.name }), Toast.LENGTH_SHORT).show()
        return true
    }

    // ---------------------------------------------------------------- the pictures

    private fun words(title: String, quiet: String, size: Float): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        for ((s, main) in listOf(title to true, quiet to false)) if (s.isNotEmpty()) addView(TextView(activity).apply {
            text = s
            setTextColor(if (main) Ui.TEXT else Ui.MUTED)
            textSize = if (main) size else 12.5f
            typeface = if (main) Ui.MEDIUM else Ui.REGULAR
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.END
        })
    }

    private fun more(p: ControlProfile): View = ui.iconButton(Icon.MORE, Ui.MUTED, filled = false) { menu(p) }.apply { contentDescription = "${str(R.string.more)}: ${p.name}" }

    /** Builds the block again from the list (after a change here or on the other side: launcher / game). */
    fun refresh() {
        val all = profiles()
        val cur = all.selected
        root.removeAllViews()
        val picture = LayoutPicture(activity, cur.type, cur.elements, 240, 18).apply {
            ui.tappable(this, 18f)
            contentDescription = str(R.string.edit_layout)
            setOnClickListener { edit(cur) }
        }
        val name = words(cur.name, listOf(str(R.string.layout_in_use), typeName(cur.type)).filter { it != cur.name }.joinToString(" · "), if (wide) 19f else 16f)
        val change = ui.ghost(str(R.string.change), Ui.ACCENT) { edit(cur) }.apply { textSize = 14.5f; setPadding(dp(18), 0, dp(18), 0) }
        fun line(first: View) = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(first, LinearLayout.LayoutParams(0, if (first === change) dp(46) else LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(more(cur), LinearLayout.LayoutParams(dp(44), dp(44)))
        }
        if (wide) root.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(picture, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1.4f))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(name)
                addView(line(change), ui.full(this, 14))
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { leftMargin = dp(18) })
        }) else {
            root.addView(picture)
            root.addView(line(name).apply { addView(change, LinearLayout.LayoutParams(LinearLayout.LayoutParams.WRAP_CONTENT, dp(46))) }, ui.full(root, 10))
        }
        val cards = all.profiles.filter { it !== cur }.map { p ->
            card(LayoutPicture(activity, p.type, p.elements, 130), p.name, typeName(p.type).takeIf { it != p.name } ?: "", more(p)) { use(p) }
        } + plus()
        root.addView(grid(cards, if (wide) 3 else 2), ui.full(root, 14))
    }

    private fun grid(cards: List<View>, columns: Int): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        for ((n, some) in cards.chunked(columns).withIndex()) addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            for (i in 0 until columns) addView(some.getOrNull(i) ?: View(activity),
                LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.MATCH_PARENT, 1f).apply { if (i > 0) leftMargin = dp(10) })
        }, ui.full(this, if (n == 0) 0 else 10))
    }

    private fun card(picture: View, title: String, quiet: String, corner: View?, onClick: () -> Unit): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(18).toFloat())
        setPadding(dp(5), dp(5), dp(5), dp(8))
        addView(picture, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(8), dp(5), 0, 0)
            minimumHeight = dp(46)
            addView(words(title, quiet, 14.5f), LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (corner != null) addView(corner, LinearLayout.LayoutParams(dp(40), dp(40)))
        })
        ui.tappable(this, 18f)
        setOnClickListener { onClick() }
    }

    private fun plus(): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        gravity = Gravity.CENTER
        minimumHeight = dp(112)
        background = RoundDrawable(0, Ui.LINE, dp(1).toFloat() * 1.5f, dp(18).toFloat())
        addView(ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.PLUS, Ui.ACCENT)) }, LinearLayout.LayoutParams(dp(28), dp(28)))
        addView(TextView(activity).apply {
            text = str(R.string.new_layout)
            setTextColor(Ui.ACCENT)
            textSize = 14.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
            setPadding(dp(6), dp(6), dp(6), 0)
        })
        ui.tappable(this, 18f)
        setOnClickListener { openNew() }
    }

    // ---------------------------------------------------------------- a layout's menu

    private fun menu(p: ControlProfile) {
        val all = profiles()
        Sheet.show(activity, p.name, listOfNotNull(
            Sheet.Item(Icon.EDIT, str(R.string.edit_layout)) { edit(p) },
            Sheet.Item(Icon.LIST, str(R.string.rename)) { Sheet.ask(activity, str(R.string.rename), p.name) { s -> p.name = s; commit() } },
            Sheet.Item(Icon.COPY, str(R.string.duplicate)) { use(all.duplicate(p, all.freeName(p.name))) },
            Sheet.Item(Icon.SHARE, str(R.string.share), str(R.string.share_layout_note)) { share(p) },
            Sheet.Item(Icon.UNDO, str(R.string.reset_to_template), danger = true) {
                Sheet.confirm(activity, str(R.string.reset_layout_question, p.name), str(R.string.reset_layout_note), str(R.string.reset), danger = true) { all.reset(p); commit() }
            },
            if (all.isBuiltIn(p)) null else Sheet.Item(Icon.TRASH, str(R.string.delete), danger = true) {
                Sheet.confirm(activity, str(R.string.delete_layout_question, p.name), "", str(R.string.delete), danger = true) { all.remove(p.id); commit() }
            },
        ))
    }

    private fun share(p: ControlProfile) {
        fun copy() {
            ControlStore.copyToClipboard(activity, profiles(), p)
            Toast.makeText(activity, str(R.string.layout_copied_as_json), Toast.LENGTH_SHORT).show()
        }
        val file = onExportFile ?: return copy()
        Sheet.show(activity, str(R.string.share), listOf(
            Sheet.Item(Icon.COPY, str(R.string.copy_as_text)) { copy() },
            Sheet.Item(Icon.SAVE, str(R.string.save_to_a_file)) {
                val safe = p.name.replace(Regex("[^\\p{L}\\p{N} _-]"), "_").trim().ifEmpty { "layout" }
                file("$safe.machlator-layout.json", profiles().exportText(p))
            },
        ))
    }

    private fun import() {
        val file = onImportFile
        if (file == null) {
            importText(ControlStore.clipboardText(activity))
            return
        }
        Sheet.show(activity, str(R.string.import_a_layout), listOf(
            Sheet.Item(Icon.COPY, str(R.string.paste_from_clipboard)) { importText(ControlStore.clipboardText(activity)) },
            Sheet.Item(Icon.FOLDER, str(R.string.load_from_a_file)) { file() },
        ))
    }

    // ---------------------------------------------------------------- a new one

    private fun openNew() = Sheet.open(activity, maxDp = 760) { bottom -> newCard(bottom) }

    /** What a new layout can start from, as pictures: a tap makes it and opens the editor. */
    fun newCard(bottom: Int): View {
        val all = profiles()
        val cur = all.selected
        val types = listOf(ControlProfile.Type.GAMEPAD, ControlProfile.Type.KBM)
        val body = FrameLayout(activity)
        val threes = activity.resources.configuration.screenWidthDp >= 600
        fun make(p: ControlProfile) {
            Sheet.close()
            edit(p)
        }
        fun fill(type: ControlProfile.Type) {
            val cards = ArrayList<View>()
            for ((id, label) in ControlTemplates.choices(type, GameLibrary.current?.profileId ?: "")) {
                val name = label.substringBefore(":").trim()
                cards += card(LayoutPicture(activity, type, ControlTemplates.build(id, type), 130), name,
                    label.substringAfter(":", "").trim().replaceFirstChar { it.uppercase() }, null) { make(all.add(all.freeName(name), type, id)) }
            }
            if (cur.type == type) cards += card(LayoutPicture(activity, type, cur.elements, 130), str(R.string.copy_of, cur.name), "", null) {
                make(all.duplicate(cur, all.freeName(cur.name)))
            }
            cards += card(LayoutPicture(activity, type, ControlTemplates.build(ControlTemplates.EMPTY, type), 130), str(R.string.empty_layout), str(R.string.empty_layout_note), null) {
                make(all.add(all.freeName(str(R.string.layout_2)), type, ControlTemplates.EMPTY))
            }
            body.removeAllViews()
            body.addView(grid(cards, if (threes) 3 else 2))
        }
        val col = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(18), dp(20), dp(18), dp(16))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(TextView(activity).apply {
                    text = str(R.string.new_layout)
                    setTextColor(Ui.TEXT)
                    textSize = 21f
                    typeface = Ui.BOLD
                }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                addView(ui.ghost(str(R.string.import_text), Ui.ACCENT) { Sheet.close(); import() })
            })
            addView(SegmentRow(activity, types.map(::typeName), types.indexOf(cur.type)) { i -> fill(types[i]) },
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(44)).apply { topMargin = dp(12); bottomMargin = dp(12) })
            addView(body)
        }
        fill(cur.type)
        return Sheet.frame(activity, col, bottom)
    }

    init {
        refresh()
    }
}
