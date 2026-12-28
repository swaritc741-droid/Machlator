package com.K1rAQu.Machlator

import android.app.Activity
import android.view.View
import android.widget.LinearLayout

/** Settings, HUD: the same for every game. In a game the panel and the HUD's own menu change the same values. */
class HudPage(private val activity: Activity, private val ui: UiKit, private val onChanged: () -> Unit) {
    private fun load() = HudSettings.load(activity.filesDir)

    /** Everything a game on this phone can show. */
    private val offered = HudItem.offered(fromPc = true, fsr4Lite = true, gpuClock = GpuClock.phone.offered)

    fun summary(): String {
        val hud = load()
        if (!hud.on) return str(R.string.off_2)
        val separator = if (L10n.language == L10n.ZH_CN) "、" else ", "
        return offered.filter { it in hud.items }.joinToString(separator) { it.title() }
    }

    fun fill(col: LinearLayout) {
        val hud = load()
        fun save() = hud.save(activity.filesDir)
        val on = ui.toggle(str(R.string.hud_over_the_game), str(R.string.hud_over_the_game_note), hud.on) { hud.on = it; save(); onChanged() }.first
        if (!hud.on) {
            col.addView(ui.rows(on), ui.panelLp())
            return
        }
        col.addView(ui.rows(on,
            ui.choice(str(R.string.hud_layout), "", HUD_LAYOUTS, if (hud.line) 0 else 1, usual = 0) { hud.line = it == 0; save() }.first,
            ui.slider(str(R.string.hud_size), HudPlace.SCALE_MIN, HudPlace.SCALE_MAX, hud.scale, { "$it %" },
                onChange = { hud.scale = it }, onDone = { save() }, step = 5).first,
            ui.slider(str(R.string.hud_opacity), HudSettings.OPACITY_MIN, 100, hud.opacity, { "$it %" },
                onChange = { hud.opacity = it }, onDone = { save() }, step = 5).first,
            ui.toggle(str(R.string.hud_background), str(R.string.hud_background_note), hud.background) { hud.background = it; save() }.first,
            ui.toggle(str(R.string.hud_lock), str(R.string.hud_lock_note), hud.locked) { hud.locked = it; save() }.first,
        ), ui.panelLp())

        col.addView(ui.section(str(R.string.hud_shows)))
        var watts = HudItem.POWER in hud.items
        val shows = ArrayList<View>()
        shows += hudChecks(activity, ui, hud, offered, 2) {
            save()
            // How the watts are counted is asked only while they are shown.
            if (watts != (HudItem.POWER in hud.items)) { watts = !watts; onChanged() }
        }
        if (watts) shows += ui.choice(str(R.string.hud_batteries), str(R.string.hud_batteries_note), PhonePower.BATTERIES,
            PhonePower.batteries(activity), usual = PowerMeter.AUTO) { PhonePower.setBatteries(activity, it) }.first
        col.addView(ui.rows(*shows.toTypedArray()), ui.panelLp())

        // Where it stands is chosen with a finger in a game; here it can only be put back.
        if (hud.moved) col.addView(ui.rows(ui.choice(str(R.string.hud_place), str(R.string.hud_place_note),
            listOf(str(R.string.top_left), str(R.string.hud_place_own)), 1, usual = 0) {
            if (it == 0) { hud.x = 0; hud.y = 0; save(); onChanged() }
        }.first), ui.panelLp())
    }
}
