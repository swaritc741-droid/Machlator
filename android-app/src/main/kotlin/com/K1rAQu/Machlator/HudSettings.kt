package com.K1rAQu.Machlator

import java.io.File
import java.util.Properties

/**
 * The HUD over the game as the player wants it: one for all games (up to 0.5.59 each game had its own). Changed on the
 * launcher's page (HudPage), in the panel and in the menu on the HUD itself. No Android here (tests/test_overlay).
 */
class HudSettings {
    var on = true
    /** What it says, each figure by itself. What a game has nothing to say of is kept too ([HudItem.here]). */
    var items: Set<HudItem> = HudItem.USUAL
    /** All of it in one line. */
    var line = true
    /** Where the card stands (HudPlace: shares of the free room), its opacity and its size, percent. */
    var x = 0
    var y = 0
    var opacity = 90
    var scale = 100
    /** The dark card behind the figures. */
    var background = true
    /** A finger does not move the card, touches go through it to the game. */
    var locked = false
    /** The pipeline rows (the overlay's Debug page). */
    var pipelines = false

    val moved get() = x != 0 || y != 0

    /** All of it together, as the card takes it in a game that can have [offered] on it. */
    fun look(offered: List<HudItem>) = HudLook(on, HudItem.here(items, offered), line, x, y, opacity, scale, background, locked, pipelines)

    private var known = Properties()

    /** [filesDir]: the app's own folder. */
    fun save(filesDir: File) {
        val mine = toProperties()
        if (mine != known && SettingsFile.merge(file(filesDir), mine, known)) known = mine
    }

    private fun toProperties() = Properties().apply {
        setProperty(K_ON, on.toString())
        setProperty(K_ITEMS, HudItem.write(items))
        setProperty(K_LINE, line.toString())
        setProperty(K_X, x.toString())
        setProperty(K_Y, y.toString())
        setProperty(K_BACKGROUND, background.toString())
        setProperty(K_LOCKED, locked.toString())
        setProperty(K_OPACITY, opacity.toString())
        setProperty(K_SCALE, scale.toString())
        setProperty(K_PIPELINES, pipelines.toString())
    }

    companion object {
        const val OPACITY_MIN = 20
        const val OPACITY_USUAL = 90

        private const val K_ON = "hud_on"
        private const val K_ITEMS = "hud_items"
        private const val K_LINE = "hud_one_line"
        private const val K_MODE = "hud_mode"  // up to 0.5.56: 0 off, 1 compact, 2 detailed
        private const val K_POS = "hud_pos"  // up to 0.5.55: one of six places
        private const val K_X = "hud_x"
        private const val K_Y = "hud_y"
        private const val K_BACKGROUND = "hud_background"
        private const val K_LOCKED = "hud_locked"
        private const val K_OPACITY = "hud_opacity"
        private const val K_SCALE = "hud_scale"
        private const val K_PIPELINES = "hud_pipelines"

        private fun file(filesDir: File) = File(filesDir, "hud_settings.properties")

        fun load(filesDir: File): HudSettings {
            val f = file(filesDir)
            if (f.isFile) return of(SettingsFile.read(f)).also { it.known = it.toProperties() }
            return ofGames(filesDir).also { it.save(filesDir) }
        }

        /** The first start with one HUD for all: the one the player arranged last in any game. */
        private fun ofGames(filesDir: File): HudSettings {
            val name = "live_settings.properties"
            val usual = HudSettings().toProperties()
            return (File(filesDir, "games").listFiles().orEmpty().map { File(it, name) } + File(filesDir, name))
                .filter { it.isFile }.sortedByDescending { it.lastModified() }
                .map { of(SettingsFile.read(it)) }.firstOrNull { it.toProperties() != usual } ?: HudSettings()
        }

        private fun of(p: Properties) = HudSettings().apply {
            fun int(key: String, usual: Int) = p.getProperty(key)?.trim()?.toIntOrNull() ?: usual
            fun bool(key: String, usual: Boolean) = p.getProperty(key)?.trim()?.let { it == "true" } ?: usual
            val mode = int(K_MODE, 1)
            on = bool(K_ON, mode != 0)
            items = HudItem.read(p.getProperty(K_ITEMS)) ?: HudItem.ofMode(mode)
            line = bool(K_LINE, true)
            val corner = HudPlace.ofCorner(int(K_POS, 0))
            x = int(K_X, corner.first).coerceIn(0, HudPlace.FULL)
            y = int(K_Y, corner.second).coerceIn(0, HudPlace.FULL)
            background = bool(K_BACKGROUND, true)
            locked = bool(K_LOCKED, false)
            opacity = int(K_OPACITY, OPACITY_USUAL).coerceIn(OPACITY_MIN, 100)
            scale = int(K_SCALE, 100).coerceIn(HudPlace.SCALE_MIN, HudPlace.SCALE_MAX)
            pipelines = bool(K_PIPELINES, false)
        }
    }
}
