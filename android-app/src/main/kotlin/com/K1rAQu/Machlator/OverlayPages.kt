package com.K1rAQu.Machlator

import android.view.View
import android.widget.LinearLayout
import android.widget.TextView

/** Puts the rows of one OverlayItem into OverlayHost.units (OverlayRows). */
typealias OverlayBuilder = (OverlayHost, OverlayItem) -> Unit

/**
 * The pages of the in-game overlay. What a page holds and in what order is OverlayModel.items; here every block's id
 * finds the function that makes its rows. A block the model names and no page draws is written to the log by its id: it
 * would otherwise be a setting that silently went missing.
 *
 * A page is one block (user, 2026-12-10): one card holding every row of the section, no titles of its own (the rail
 * says which section is open); on a sheet wide enough (a tablet) the rows stand in two columns inside it.
 */
object OverlayPages {
    private val builders: Map<String, OverlayBuilder> =
        GamePage.builders + OverlayHudPage.builders + PicturePage.builders + PerformancePage.builders + ControlsPage.builders +
            GameGraphicsPage.builders + DebugPage.builders

    /** Fills [into] with the block of [section] from the settings as they are now; [widthPx]: the page's width. */
    fun build(h: OverlayHost, section: OverlaySection, into: LinearLayout, widthPx: Int) {
        into.removeAllViews()
        h.ticks.clear()
        // Every item's rows make one group; the groups stand on the page itself (user, 2026-12-10: no box around them),
        // a thin line between one group and the next.
        val groups = ArrayList<View>()
        for (item in OverlayModel.items(section, h.facts)) {
            val b = builders[item.id]
            if (b == null) {
                MachlatorJni.nativeLogLine("Overlay: no view for the block '${item.id}' of section $section")
                continue
            }
            h.units.clear()
            b(h, item)
            if (h.units.isEmpty()) continue
            groups += LinearLayout(h.activity).apply {
                orientation = LinearLayout.VERTICAL
                for (u in h.units) addView(u, fullWidth())
            }
        }
        h.units.clear()
        val block = LinearLayout(h.activity).apply { orientation = LinearLayout.VERTICAL }
        val density = h.activity.resources.displayMetrics.density
        val inner = widthPx
        val units = groups
        if (widthPx / density >= OverlayModel.TWO_COLUMNS_DP && units.size >= 2) {
            // Two columns, the order kept: the first rows to the left, the rest to the right, split where the heights
            // come closest to even.
            val gap = h.dp(20)
            val colW = (inner - gap) / 2
            val heights = units.map {
                it.measure(View.MeasureSpec.makeMeasureSpec(colW, View.MeasureSpec.EXACTLY),
                    View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
                if (it.visibility == View.GONE) 0 else it.measuredHeight
            }
            val total = heights.sum()
            var acc = 0
            var split = units.size - 1
            for (i in units.indices) {
                if (acc + heights[i] / 2 >= total / 2) { split = i.coerceAtLeast(1); break }
                acc += heights[i]
            }
            val left = LinearLayout(h.activity).apply { orientation = LinearLayout.VERTICAL }
            val right = LinearLayout(h.activity).apply { orientation = LinearLayout.VERTICAL }
            units.forEachIndexed { i, u -> addGroup(h, if (i < split) left else right, u) }
            block.addView(LinearLayout(h.activity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(left, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                // A thin upright line between the columns too.
                addView(View(h.activity).apply { setBackgroundColor(Ui.LINE) },
                    LinearLayout.LayoutParams(h.dp(1), LinearLayout.LayoutParams.MATCH_PARENT).apply { leftMargin = gap / 2; rightMargin = gap / 2 })
                addView(right, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            })
        } else {
            for (u in units) addGroup(h, block, u)
        }
        into.addView(block, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
    }

    /** A group into a column: after the first one, a hairline with room above and below it. */
    private fun addGroup(h: OverlayHost, column: LinearLayout, group: View) {
        if (column.childCount > 0) {
            column.addView(View(h.activity).apply { setBackgroundColor(Ui.LINE) },
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, h.dp(1)).apply { topMargin = h.dp(8); bottomMargin = h.dp(8) })
        }
        column.addView(group, fullWidth())
    }

    private fun fullWidth() = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)

    /** Every block id some page draws (the launcher-side self-check and the log line above use the same map). */
    val drawn: Set<String> get() = builders.keys
}

/** The "after a restart" mark of an item, "" when it applies at once. */
internal fun OverlayHost.tagOf(item: OverlayItem): String = OverlayModel.applyLabel(item.apply(facts))

/** The first page: the video recorder and how this panel behaves. */
internal object GamePage {
    val builders: Map<String, OverlayBuilder> = mapOf("record" to ::record, "panel" to ::panel)

    /** The video recorder (GameRecorder). A choice made while it runs is for the next recording. */
    @Suppress("UNUSED_PARAMETER")
    private fun record(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        val idle = str(R.string.every_frame_as_it_was_shown)
        lateinit var sw: android.widget.Switch
        var own = false  // the switch follows the recorder: no new command
        val (row, control) = h.switchRow(str(R.string.record_video), idle, h.recorder.running) { on ->
            if (!own) h.recorder.toggle(on)
        }
        sw = control
        fun show() {
            val on = h.recorder.running
            if (sw.isChecked != on) {
                own = true
                sw.isChecked = on
                own = false
            }
            if (on) row.sub(h.recorder.status(), Ui.TEXT) else row.sub(idle)
        }
        show()
        h.ticks.add(::show)
        h.selectRow(str(R.string.video_resolution),
            str(R.string.never_larger_than_the_picture_on),
            listOf(str(R.string.screen_2), "1080p", "720p"),
            LiveSettings.RECORD_SIZES.indexOf(live.recordSize).coerceAtLeast(0)) { i ->
            live.recordSize = LiveSettings.RECORD_SIZES[i]
            h.save()
        }
        h.selectRow(str(R.string.video_quality), "",
            listOf(str(R.string.small_file), str(R.string.good), str(R.string.best)),
            live.recordQuality) { i ->
            live.recordQuality = i
            h.save()
        }
        lateinit var format: OverlayRow
        h.selectRow(str(R.string.video_encoder), str(R.string.video_encoder_about),
            listOf("CPU", "GPU"), if (live.recordOnGpu) 1 else 0) { i ->
            live.recordOnGpu = i == 1
            format.shown = live.recordOnGpu
            h.save()
        }
        format = h.selectRow(str(R.string.video_format),
            str(R.string.h_264_plays_everywhere_h_265),
            listOf("H.264", "H.265"), if (live.recordHevc) 1 else 0) { i ->
            live.recordHevc = i == 1
            h.save()
        }.row
        format.shown = live.recordOnGpu
        // This one also works while a recording runs (GameRecorder.showHud reads it every time).
        h.switchRow(str(R.string.hud_in_the_video),
            str(R.string.the_frame_rate_card_as_it), live.recordHud) { on ->
            live.recordHud = on
            h.save()
        }
        h.switchRow(str(R.string.record_the_microphone),
            str(R.string.your_voice_over_the_game_s), live.recordMic) { on ->
            live.recordMic = on
            h.save()
            if (on) h.recorder.askForMicrophone()
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun panel(h: OverlayHost, item: OverlayItem) {
        val prefs = h.live.overlay
        h.switchRow(str(R.string.pause_while_this_panel_is_open),
            str(R.string.the_game_is_told_its_window),
            prefs.pauseOnOpen) { on ->
            prefs.pauseOnOpen = on
            h.save()
            h.onPanelPrefs()
        }
        h.switchRow(str(R.string.stop_the_game_in_the_background),
            str(R.string.stop_the_game_in_the_background_note),
            prefs.stillWhenHidden) { on ->
            prefs.stillWhenHidden = on
            h.save()
        }
        h.selectRow(str(R.string.panel_side), "", listOf(str(R.string.left), str(R.string.right)),
            if (prefs.leftSide) 0 else 1) { i ->
            prefs.leftSide = i == 0
            h.save()
            h.onPanelPrefs()
        }
    }
}

/** The HUD over the game, the same in every game: what it says, how it looks and where it stands. */
internal object OverlayHudPage {
    val builders: Map<String, OverlayBuilder> = mapOf("hud_mode" to ::hudMode, "hud_place" to ::hudPlace)

    @Suppress("UNUSED_PARAMETER")
    private fun hudMode(h: OverlayHost, item: OverlayItem) {
        h.switchRow("HUD", str(R.string.hud_for_all_games), h.live.hud.on) { on ->
            h.live.hud.on = on
            h.save()
            h.onHudChanged()
            h.rebuild()  // the rows below belong to a HUD that is on
        }
        if (!h.live.hud.on) return
        var watts = HudItem.POWER in h.live.hud.items
        h.block(hudChecks(h.activity, h.ui, h.live.hud, h.live.hudOffered(), 2) {
            h.save()
            h.onHudChanged()
            // How the watts are counted is asked only while they are shown.
            if (watts != (HudItem.POWER in h.live.hud.items)) {
                watts = !watts
                h.rebuild()
            }
        })
        if (watts) h.selectRow(str(R.string.hud_batteries), str(R.string.hud_batteries_note), PhonePower.BATTERIES, PhonePower.batteries(h.activity)) { i ->
            PhonePower.setBatteries(h.activity, i)
        }
    }

    /** Column or line, its size, opacity, card and lock; its place is where the player drags it to. */
    @Suppress("UNUSED_PARAMETER")
    private fun hudPlace(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        if (!live.hud.on) return
        h.selectRow(str(R.string.hud_layout), "", HUD_LAYOUTS, if (live.hud.line) 0 else 1) { i ->
            live.hud.line = i == 0
            h.save()
            h.onHudChanged()
        }
        h.sliderRow(str(R.string.hud_size), "", HudPlace.SCALE_MIN, HudPlace.SCALE_MAX, live.hud.scale, 5, { "$it %" },
            onChange = { v ->
                live.hud.scale = v
                h.onHudChanged()
            },
            onDone = { h.save() })
        h.sliderRow(str(R.string.hud_opacity), "", HudSettings.OPACITY_MIN, 100, live.hud.opacity, 5, { "$it %" },
            onChange = { v ->
                live.hud.opacity = v
                h.onHudChanged()
            },
            onDone = { h.save() })
        h.switchRow(str(R.string.hud_background), str(R.string.hud_background_note), live.hud.background) { on ->
            live.hud.background = on
            h.save()
            h.onHudChanged()
        }
        h.switchRow(str(R.string.hud_lock), str(R.string.hud_lock_note), live.hud.locked) { on ->
            live.hud.locked = on
            h.save()
            h.onHudChanged()
        }
        val back = h.ui.ghost(str(R.string.hud_to_the_corner), Ui.ACCENT) {
            live.hud.x = 0
            live.hud.y = 0
            h.save()
            h.onHudChanged()
        }
        h.row(str(R.string.hud_place), str(R.string.hud_place_note), back)
        // It can be dragged with the panel open too.
        h.ticks += { back.visibility = if (live.hud.moved) View.VISIBLE else View.GONE }
    }
}

/** The on-screen controls: which layout, how it shows, how the camera and the gyroscope answer. */
internal object ControlsPage {
    val builders: Map<String, OverlayBuilder> = mapOf(
        "layout" to ::layout, "controls_show" to ::show, "pad_mode" to ::padMode, "look" to ::look, "haptics" to ::haptics,
        "gyro" to ::gyro)

    @Suppress("UNUSED_PARAMETER")
    private fun layout(h: OverlayHost, item: OverlayItem) {
        // The same block the launcher's game screen has; here the editor opens over the game.
        h.block(LayoutGallery(h.activity, h.ui, h.controls, onChanged = { h.onPadChanged() }, onEdit = { h.onEditLayout() }).root)
    }

    @Suppress("UNUSED_PARAMETER")
    private fun show(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.switchRow(str(R.string.on_screen_controls),
            str(R.string.off_only_the_service_buttons_stay),
            live.padEnabled) { on ->
            live.padEnabled = on
            h.save()
            h.onPadChanged()
        }
        h.selectRow(str(R.string.hide_when_not_touched),
            str(R.string.hidden_controls_keep_working_the_first),
            LiveSettings.AUTO_HIDE_LABELS, LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0)) { i ->
            live.padAutoHideSec = LiveSettings.AUTO_HIDE_SECONDS[i]
            h.save()
            h.onPadChanged()
        }
        h.sliderRow(str(R.string.opacity), "", 20, 100, live.padOpacity, 5, { "$it %" },
            onChange = { v ->
                live.padOpacity = v
                h.onPadChanged()
            },
            onDone = { h.save() })
        h.sliderRow(str(R.string.size_of_every_control),
            str(R.string.each_control_s_own_size_is),
            LiveSettings.PAD_SCALE_MIN, LiveSettings.PAD_SCALE_MAX, live.padScale, 5, { "$it %" },
            onChange = { v ->
                live.padScale = v
                h.onPadChanged()
            },
            onDone = { h.save() })
    }

    private fun padModeText(mode: PadMode, reads: Boolean): String = when {
        mode == PadMode.MOUSE -> str(R.string.the_gamepad_moves_the_cursor_and)
        reads -> str(R.string.the_game_reads_gamepads_and_gets)
        mode == PadMode.AUTO -> str(R.string.the_game_does_not_read_gamepads)
        else -> str(R.string.the_game_does_not_read_gamepads_2)
    }

    private fun padSchemeText(scheme: PadScheme): String = when (scheme) {
        PadScheme.WASD -> str(R.string.left_stick_w_a_s_d)
        PadScheme.WALK -> str(R.string.the_figure_walks_where_the_left)
        PadScheme.MAP -> str(R.string.left_stick_the_arrow_keys_they)
    }

    /** What a controller is in the game, and what its stick and buttons send as a mouse and keys (PadMouseLogic). */
    private fun padMode(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        val reads = MachlatorJni.nativeGameReadsControllers()
        val extras = ArrayList<View>()
        lateinit var mode: OverlayRow
        lateinit var buttons: () -> Unit
        fun paint() {
            mode.sub(padModeText(live.padMode, reads), if (live.padMode == PadMode.GAMEPAD && !reads) Ui.WARN else Ui.MUTED)
            val mouse = PadRouter.asMouse(live.padMode, reads)
            extras.forEach { it.visibility = if (mouse) View.VISIBLE else View.GONE }
        }
        mode = h.selectRow(str(R.string.gamepad_in_the_game), "",
            listOf(str(R.string.by_itself), str(R.string.gamepad), str(R.string.mouse_and_keys)),
            live.padMode.ordinal) { i ->
            live.padMode = PadMode.values()[i]
            h.save()
            h.onPadChanged()
            paint()
        }.row
        lateinit var scheme: OverlayRow
        scheme = h.selectRow(str(R.string.left_stick), padSchemeText(live.padMap.scheme),
            listOf("W A S D", str(R.string.walks_to_it), str(R.string.arrow_keys)),
            live.padMap.scheme.ordinal) { i ->
            live.padMap.scheme = PadScheme.values()[i]
            h.save()
            h.onPadChanged()
            scheme.sub(padSchemeText(live.padMap.scheme))
            buttons()
        }.row
        extras += scheme.view
        extras += h.sliderRow(str(R.string.speed_of_the_right_stick), "", LiveSettings.LOOK_SENS_MIN,
            LiveSettings.LOOK_SENS_MAX, live.padMouseSpeed, 10, { "$it %" },
            onChange = { v ->
                live.padMouseSpeed = v
                h.onPadChanged()
            },
            onDone = { h.save() }).first.view
        val box = h.foldRow(item.id, str(R.string.gamepad_buttons))
        extras += h.units.last()
        buttons = padButtons(h, box)
        paint()
    }

    /** Every button of the controller with what it sends; a tap on one opens the choice under the list. Returns "draw again". */
    private fun padButtons(h: OverlayHost, into: LinearLayout): () -> Unit {
        val map = h.live.padMap
        val ui = h.ui
        val all = PadButtons.ALL
        var chosen = -1
        var type: ControlAction.Type? = null  // null: the button does nothing
        lateinit var draw: () -> Unit
        fun later() { into.post { draw() } }
        fun set(action: ControlAction?) {
            map.set(chosen, action)
            h.save()
            h.onPadChanged()
            later()
        }
        draw = {
            into.removeAllViews()
            into.addView(ui.chips(all.map { (b, name) -> name + "  " + (map.action(b)?.name ?: "—") }, 3, isOn = { all[it].first == chosen }) { i ->
                chosen = if (chosen == all[i].first) -1 else all[i].first
                type = map.action(chosen)?.type
                later()
            }.first)
            if (chosen >= 0) {
                val now = map.action(chosen)
                val types = listOf(ControlAction.Type.KEY, ControlAction.Type.MOUSE, ControlAction.Type.WHEEL_UP, ControlAction.Type.WHEEL_DOWN, null)
                into.addView(ui.choice(str(R.string.what_sends, PadButtons.name(chosen)), "", listOf(str(R.string.key_2), str(R.string.mouse), str(R.string.wheel),
                    str(R.string.wheel_2), str(R.string.nothing)), types.indexOf(type)) { i ->
                    type = types[i]
                    when (val t = type) {
                        null -> set(null)
                        ControlAction.Type.WHEEL_UP, ControlAction.Type.WHEEL_DOWN -> set(ControlAction(t))
                        else -> later()
                    }
                }.first)
                when (type) {
                    ControlAction.Type.KEY -> into.addView(ui.chips(MacKeys.ALL.map { it.second }, 6,
                        isOn = { now?.type == ControlAction.Type.KEY && MacKeys.ALL[it].first == now.code }) { i -> set(ControlAction.key(MacKeys.ALL[i].first)) }.first,
                        ui.full(into, 10))
                    ControlAction.Type.MOUSE -> into.addView(ui.chips(listOf(0, 1, 2).map { ControlTemplates.mouseButtonName(it) }, 3,
                        isOn = { now?.type == ControlAction.Type.MOUSE && it == now.code }) { i -> set(ControlAction.mouse(i)) }.first, ui.full(into, 10))
                    else -> {}
                }
            }
            if (map.isChanged) into.addView(ui.ghost(str(R.string.as_they_were), Ui.MUTED) {
                map.reset()
                chosen = -1
                h.save()
                h.onPadChanged()
                later()
            }, ui.full(into, 10))
        }
        draw()
        return draw
    }

    @Suppress("UNUSED_PARAMETER")
    private fun look(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.sliderRow(str(R.string.look_sensitivity),
            str(R.string.the_camera_swipe_the_camera_area),
            LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.lookSens, 10, { "$it %" },
            onChange = { v ->
                live.lookSens = v
                h.onPadChanged()
            },
            onDone = { h.save() })
        val extras = ArrayList<OverlayRow>()
        fun paint() = extras.forEach { it.shown = live.pointerMouse }
        h.selectRow(str(R.string.cursor_in_menus_and_on_the),
            str(R.string.keyboard_and_mouse_layouts_touch_the),
            LiveSettings.POINTER_LABELS, if (live.pointerMouse) 1 else 0) { i ->
            live.pointerMouse = i == 1
            h.save()
            h.onPadChanged()
            paint()
        }
        extras += h.sliderRow(str(R.string.pointer_speed), "", LiveSettings.LOOK_SENS_MIN,
            LiveSettings.LOOK_SENS_MAX, live.pointerSpeed, 10, { "$it %" },
            onChange = { v ->
                live.pointerSpeed = v
                h.onPadChanged()
            },
            onDone = { h.save() }).first
        paint()
        if (KeyboardMouse.mousePresent()) {
            h.sliderRow(str(R.string.speed_of_the_connected_mouse),
                str(R.string.the_camera_and_the_cursor_ctrl),
                LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.mouseSpeed, 10, { "$it %" },
                onChange = { v ->
                    live.mouseSpeed = v
                    h.onPadChanged()
                },
                onDone = { h.save() })
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun haptics(h: OverlayHost, item: OverlayItem) {
        h.selectRow(str(R.string.vibration_on_a_press), "", LiveSettings.HAPTIC_LABELS,
            h.live.padHaptics.coerceIn(0, 2)) { i ->
            h.live.padHaptics = i
            h.save()
            h.onPadChanged()
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun gyro(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        val extras = ArrayList<OverlayRow>()
        fun paint() = extras.forEach { it.shown = live.gyroMode != 0 }
        h.selectRow(str(R.string.gyroscope_aiming),
            str(R.string.marked_buttons_only_while_a_button),
            LiveSettings.GYRO_LABELS, live.gyroMode.coerceIn(0, 2)) { i ->
            live.gyroMode = i
            h.save()
            h.onPadChanged()
            paint()
        }
        extras += h.sliderRow(str(R.string.gyroscope_speed), "", LiveSettings.LOOK_SENS_MIN,
            LiveSettings.LOOK_SENS_MAX, live.gyroSens, 10, { "$it %" },
            onChange = { v ->
                live.gyroSens = v
                h.onPadChanged()
            },
            onDone = { h.save() }).first
        extras += h.sliderRow(str(R.string.gyroscope_speed_up_down), str(R.string.gyroscope_speed_up_down_hint), LiveSettings.LOOK_SENS_MIN,
            LiveSettings.LOOK_SENS_MAX, live.gyroSensY, 10, { "$it %" },
            onChange = { v ->
                live.gyroSensY = v
                h.onPadChanged()
            },
            onDone = { h.save() }).first
        extras += h.switchRow(str(R.string.invert_up_down), "", live.gyroInvertY) { on ->
            live.gyroInvertY = on
            h.save()
            h.onPadChanged()
        }.first
        extras += h.switchRow(str(R.string.invert_left_right), "", live.gyroInvertX) { on ->
            live.gyroInvertX = on
            h.save()
            h.onPadChanged()
        }.first
        paint()
    }
}

/** Service things, away from the settings a player needs. */
internal object DebugPage {
    val builders: Map<String, OverlayBuilder> = mapOf("hud_pipelines" to ::hudPipelines, "wait_for_shaders" to ::waitForShaders,
        "frame_probe" to ::frameProbe, "log_tail" to ::logTail, "run_info" to ::runInfo)

    private const val LOG_LINES = 14

    /** The pipeline rows of the detailed HUD (user, 2026-12-10: off unless asked for here). */
    @Suppress("UNUSED_PARAMETER")
    private fun hudPipelines(h: OverlayHost, item: OverlayItem) {
        h.switchRow(str(R.string.pipelines_in_the_hud),
            str(R.string.the_detailed_hud_also_shows_the),
            h.live.hud.pipelines) { on ->
            h.live.hud.pipelines = on
            h.save()
            h.onHudChanged()
        }
    }

    /** Render pipelines as before 0.3.81 (LiveSettings.waitForShaders), to compare. */
    @Suppress("UNUSED_PARAMETER")
    private fun waitForShaders(h: OverlayHost, item: OverlayItem) {
        h.switchRow(str(R.string.wait_for_shader_compiles),
            str(R.string.the_frame_stands_still_until_what),
            h.live.waitForShaders) { on ->
            h.live.waitForShaders = on
            MachlatorJni.nativeSetPipelinesNoWait(!on)
            h.save()
        }
    }

    /** What every render pass of one frame wrote (PROBE lines in the log), for a black or broken picture. */
    @Suppress("UNUSED_PARAMETER")
    private fun frameProbe(h: OverlayHost, item: OverlayItem) {
        val b = h.ui.ghost(str(R.string.probe), Ui.ACCENT) {
            val ok = h.onFrameProbe("panel")
            h.toast(if (ok) str(R.string.the_next_frame_is_probed_probe)
            else str(R.string.no_probe_one_is_still_pending))
            h.close()
        }
        h.row(str(R.string.frame_probe),
            str(R.string.writes_what_every_pass_of_the), b)
    }

    /** The last lines of the runtime log, refreshed while the block is open. */
    private fun logTail(h: OverlayHost, item: OverlayItem) {
        val c = h.foldRow(item.id, str(R.string.log_last_lines))
        // A log is read line by line and compared by column: the one place of the overlay where the monospaced face belongs.
        val text = TextView(h.activity).apply {
            setTextColor(Ui.MUTED)
            textSize = 10.5f
            typeface = Ui.MONO
            setTextIsSelectable(false)
            background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, h.dp(1).toFloat(), h.dp(10).toFloat())
            setPadding(h.dp(10), h.dp(8), h.dp(10), h.dp(8))
        }
        c.addView(text)
        if (h.facts.logPath.isNotEmpty()) {
            c.addView(h.ui.body(str(R.string.file, h.facts.logPath), Ui.DIM, 12f))
        }
        h.ticks += {
            if (c.visibility == View.VISIBLE) text.text = MachlatorJni.nativeGetRecentLog(LOG_LINES).ifEmpty { str(R.string.nothing_yet) }
        }
    }

    /** What this run was started with: the facts a report about a problem needs (the only place they are shown). */
    private fun runInfo(h: OverlayHost, item: OverlayItem) {
        val f = h.facts
        val c = h.foldRow(item.id, str(R.string.this_run))
        fun row(key: String, value: String) = c.addView(h.ui.stat(key, value, Ui.TEXT))
        row("Machlator", f.version.ifEmpty { "?" })
        if (f.gameName.isNotEmpty()) row(str(R.string.game_2), f.gameName)
        row(str(R.string.game_profile), f.profileId.ifEmpty { str(R.string.none) })
        row(str(R.string.render_size), OverlayModel.resolutionText(f.renderWidth, f.renderHeight))
        row(str(R.string.vulkan_driver), f.driver.ifEmpty { str(R.string.system_3) })
        if (f.gameRamMb > 0) row(str(R.string.memory_told_to_the_game), str(R.string.gb_2, f.gameRamMb / 1024))
        val mfx = listOfNotNull(
            when {
                f.mfxUpscaler -> str(R.string.upscaler)
                f.mfxNamed -> str(R.string.upscaler_in_the_files_never_run)
                else -> null
            },
            if (f.mfxFrameGen) str(R.string.frame_generation_2) else null)
        row(str(R.string.metalfx_in_the_game), when {
            mfx.isNotEmpty() -> mfx.joinToString(listComma())
            !f.mfxKnown -> str(R.string.not_searched_yet)
            else -> str(R.string.none)
        })
        row("LSFG", if (f.frameGenLaunched) str(R.string.lossless_dll_handed_over) else str(R.string.no_lossless_dll))
        if (f.warmupRun) row(str(R.string.kind_of_run), str(R.string.shader_warm_up))
    }
}
