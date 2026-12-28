package com.K1rAQu.Machlator

import android.annotation.SuppressLint
import android.app.Activity
import android.graphics.Outline
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.view.ViewOutlineProvider
import android.widget.CheckBox
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.Toast

/** What a figure of the HUD is called beside its check mark. */
fun HudItem.title(): String = when (this) {
    HudItem.FPS -> str(R.string.hud_fps)
    HudItem.GENERATED -> str(R.string.hud_generated)
    HudItem.FRAME_TIME -> str(R.string.hud_frame_time)
    HudItem.CPU_LOAD -> str(R.string.hud_cpu_load)
    HudItem.CPU_TEMP -> str(R.string.hud_cpu_temp)
    HudItem.THREAD -> str(R.string.hud_thread)
    HudItem.GPU_LOAD -> str(R.string.hud_gpu_load)
    HudItem.GPU_CLOCK -> str(R.string.hud_gpu_clock)
    HudItem.GPU_TEMP -> str(R.string.hud_gpu_temp)
    HudItem.RAM -> str(R.string.hud_ram)
    HudItem.GAME_RAM -> str(R.string.hud_game_ram)
    HudItem.BATTERY -> str(R.string.hud_battery)
    HudItem.BATTERY_TEMP -> str(R.string.hud_battery_temp)
    HudItem.POWER -> str(R.string.hud_power)
    HudItem.CLOCK -> str(R.string.hud_clock)
    HudItem.FSR4 -> "FSR 4 Lite"
    HudItem.NET -> str(R.string.hud_net)
}

/** How the figures stand; the first is [HudSettings.line]. */
val HUD_LAYOUTS get() = listOf(str(R.string.hud_one_line), str(R.string.hud_column))

/** Check marks for [items], what the HUD can say here, [columns] side by side; [changed]: [HudSettings.items] is another. */
fun hudChecks(activity: Activity, ui: UiKit, hud: HudSettings, items: List<HudItem>, columns: Int, changed: () -> Unit): LinearLayout {
    val grid = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
    // Down the first column, then down the next: what belongs together stays together.
    val rows = (items.size + columns - 1) / columns
    for ((c, part) in items.chunked(rows).withIndex()) {
        grid.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            for (item in part) {
                lateinit var box: CheckBox
                box = ui.check(item.title(), "", item in HudItem.here(hud.items, items)) { on ->
                    if (on == item in HudItem.here(hud.items, items)) return@check
                    val now = HudItem.switched(hud.items, item, on, items)
                    if (now == hud.items) {
                        box.isChecked = true
                        Toast.makeText(activity, str(R.string.hud_last_one), Toast.LENGTH_SHORT).show()
                    } else {
                        hud.items = now
                        changed()
                    }
                }
                addView(box.apply {
                    textSize = 13.5f
                    minimumHeight = ui.px(40)
                    gravity = Gravity.CENTER_VERTICAL
                }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
            }
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { if (c > 0) leftMargin = ui.px(8) })
    }
    return grid
}

/**
 * What a tap on the HUD opens beside it: what it says, in a column or in one line, its size and opacity, the card behind the
 * figures, the lock. The same settings stand in the panel; here the picture is in full view while they are tried. The game
 * goes on under it; a touch beside it closes it and is not the game's. [changed]: a value moved, [LiveSettings.hud] has it.
 */
class HudMenu(private val activity: Activity, private val hud: GameHud, private val live: LiveSettings, private val changed: () -> Unit) {
    private val set get() = live.hud
    private val ui = UiKit(activity, touch = true)
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    private var layer: FrameLayout? = null
    private var box: View? = null
    /** The touch that closed it: the tap on the HUD it ends in must not open it again. */
    private var closedBy = -1L

    /** A tap on the HUD whose touch began at [touch]. */
    fun toggle(touch: Long, over: FrameLayout) {
        if (touch == closedBy) return
        if (!close()) open(over)
    }

    /** False: it was not open. */
    fun close(): Boolean {
        val l = layer ?: return false
        layer = null
        hud.chosen = false
        hud.aside = null
        box?.animate()?.alpha(0f)?.setDuration(Motion.OUT_MS)?.withEndAction { (l.parent as? FrameLayout)?.removeView(l) }?.start()
        return true
    }

    /** How it looks. */
    private fun look(): LinearLayout = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        addView(ui.chips(HUD_LAYOUTS, 2, isOn = { i -> set.line == (i == 0) }) { i ->
            set.line = i == 0
            changed()
            save()
            follow()
        }.first, ui.full(this, 12))
        addView(ui.slider(str(R.string.hud_menu_size), HudPlace.SCALE_MIN, HudPlace.SCALE_MAX, set.scale, { "$it %" },
            onChange = { set.scale = it; changed() }, onDone = { save(); beside(true) }, step = 5).first)
        addView(ui.slider(str(R.string.opacity), HudSettings.OPACITY_MIN, 100, set.opacity, { "$it %" },
            onChange = { set.opacity = it; changed() }, onDone = { save() }, step = 5).first)
        addView(ui.chips(listOf(str(R.string.hud_menu_background), str(R.string.hud_menu_lock)), 2,
            isOn = { i -> if (i == 0) set.background else set.locked }) { i ->
            if (i == 0) set.background = !set.background
            else {
                set.locked = true
                close()
                Toast.makeText(activity, str(R.string.hud_locked_how_to_unlock), Toast.LENGTH_LONG).show()
            }
            changed()
            save()
        }.first, ui.full(this, 10))
    }

    @SuppressLint("ClickableViewAccessibility")
    private fun open(over: FrameLayout) {
        val l = object : FrameLayout(activity) {
            override fun onTouchEvent(e: MotionEvent): Boolean {
                if (e.actionMasked != MotionEvent.ACTION_DOWN || layer !== this) return layer === this
                closedBy = e.eventTime
                close()
                // On the card itself: the same touch goes on to drag it.
                return !hud.holds(e.x, e.y)
            }
        }
        val room = over.width - dp(20)
        val wide = room >= dp(560)
        val checks = hudChecks(activity, ui, set, live.hudOffered(), 2) { changed(); save(); follow() }
        val inside = LinearLayout(activity).apply {
            orientation = if (wide) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
            setPadding(dp(16), dp(4), dp(14), dp(12))
            if (wide) {
                addView(look(), LinearLayout.LayoutParams(dp(220), LinearLayout.LayoutParams.WRAP_CONTENT))
                addView(View(activity).apply { setBackgroundColor(Ui.LINE) },
                    LinearLayout.LayoutParams(dp(1), LinearLayout.LayoutParams.MATCH_PARENT).apply { setMargins(dp(14), dp(10), dp(8), dp(2)) })
                addView(checks, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { topMargin = dp(8) })
            } else {
                addView(checks, ui.full(this, 8))
                addView(look())
            }
        }
        val b = ScrollView(activity).apply {
            isVerticalScrollBarEnabled = false
            background = RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), dp(22).toFloat())
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) = outline.setRoundRect(0, 0, view.width, view.height, dp(22).toFloat())
            }
            clipToOutline = true
            elevation = dp(12).toFloat()
            isClickable = true
            addView(inside)
        }
        val w = if (wide) dp(if (room >= dp(620)) 620 else 560) else minOf(room, dp(360))
        val most = over.height - dp(20)
        b.measure(View.MeasureSpec.makeMeasureSpec(w, View.MeasureSpec.EXACTLY), View.MeasureSpec.makeMeasureSpec(most, View.MeasureSpec.AT_MOST))
        l.addView(b, FrameLayout.LayoutParams(w, b.measuredHeight, Gravity.TOP or Gravity.LEFT))
        layer = l
        box = b
        hud.chosen = true
        over.addView(l, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        l.elevation = dp(20).toFloat()
        l.outlineProvider = null
        beside(false)
        b.alpha = 0f
        b.scaleX = 0.94f
        b.scaleY = 0.94f
        b.animate().alpha(1f).scaleX(1f).scaleY(1f).setDuration(170L).setInterpolator(Motion.EASE).start()
    }

    private fun save() = set.save(activity.filesDir)

    /** The card has another size when it is laid out again. */
    private fun follow() { hud.root.post { beside(true) } }

    /** To its place next to the card. Not while a slider is held: it would move away from under the finger. */
    private fun beside(smooth: Boolean) {
        val b = box ?: return
        val screen = hud.root.parent as? View ?: return
        if (layer == null) return
        val (left, top) = hud.home() ?: return
        val at = HudPlace.apart(left, top, hud.root.width, hud.root.height, b.layoutParams.width, b.layoutParams.height, screen.width, screen.height, dp(10), dp(8))
        val (x, y) = at.x to at.y
        hud.aside = at.cardX to at.cardY
        if (smooth) b.animate().alpha(1f).scaleX(1f).scaleY(1f).translationX(x.toFloat()).translationY(y.toFloat()).setDuration(200L).setInterpolator(Motion.EASE).start()
        else {
            b.translationX = x.toFloat()
            b.translationY = y.toFloat()
        }
    }
}
