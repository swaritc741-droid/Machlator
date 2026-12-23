package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Outline
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Shader
import android.view.View
import android.view.ViewOutlineProvider
import android.widget.FrameLayout
import java.util.WeakHashMap

/** A picture with round corners whose height is [ratio] of its width (0: as laid out). */
class CoverFrame(ctx: Context, private val ratio: Float, radius: Float) : FrameLayout(ctx) {
    init {
        outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(view: View, outline: Outline) = outline.setRoundRect(0, 0, view.width, view.height, radius)
        }
        clipToOutline = true
    }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) = super.onMeasure(widthMeasureSpec,
        if (ratio <= 0f) heightMeasureSpec else MeasureSpec.makeMeasureSpec((MeasureSpec.getSize(widthMeasureSpec) * ratio).toInt(), MeasureSpec.EXACTLY))
}

/**
 * A cover made from what every game has: its icon over a wash of the icon's own colours. A game without an icon gets the
 * first letter of its name over a colour that goes with the name.
 */
class IconCover(ctx: Context, private val icon: Bitmap?, name: String, private val iconShare: Float, private val centerY: Float = 0.5f) : View(ctx) {
    private val colors = icon?.let { CoverColors.of(it) } ?: CoverColors.of(name)
    private val letter = name.trim().take(1).uppercase()
    private val wash = Paint()
    private val picture = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
    private val at = RectF()

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        wash.shader = LinearGradient(0f, 0f, w * 0.35f, h.toFloat(), colors.first, colors.second, Shader.TileMode.CLAMP)
    }

    override fun onDraw(canvas: Canvas) {
        canvas.drawRect(0f, 0f, width.toFloat(), height.toFloat(), wash)
        val side = minOf(width, height) * iconShare
        val cx = width / 2f
        val cy = height * centerY
        if (icon != null) {
            at.set(cx - side / 2f, cy - side / 2f, cx + side / 2f, cy + side / 2f)
            canvas.drawBitmap(icon, null, at, picture)
        } else {
            picture.color = 0xE6FFFFFF.toInt()
            picture.typeface = Ui.BOLD
            picture.textAlign = Paint.Align.CENTER
            picture.textSize = side * 0.72f
            canvas.drawText(letter, cx, cy - (picture.descent() + picture.ascent()) / 2f, picture)
        }
    }
}

/** The two colours a cover's wash runs between; deep enough for white text on both. */
object CoverColors {
    private val seen = WeakHashMap<Bitmap, Pair<Int, Int>>()

    fun of(name: String): Pair<Int, Int> {
        val hue = ((name.lowercase().hashCode() % 360) + 360) % 360f
        return Color.HSVToColor(floatArrayOf(hue, 0.5f, 0.52f)) to Color.HSVToColor(floatArrayOf((hue + 28f) % 360f, 0.6f, 0.24f))
    }

    @Synchronized
    fun of(icon: Bitmap): Pair<Int, Int> = seen.getOrPut(icon) { runCatching { find(icon) }.getOrDefault(0xFF3A404C.toInt() to 0xFF1B1E25.toInt()) }

    private fun find(icon: Bitmap): Pair<Int, Int> {
        var bmp = icon
        while (bmp.width / 2 >= 16 && bmp.height / 2 >= 16) bmp = Bitmap.createScaledBitmap(bmp, bmp.width / 2, bmp.height / 2, true)
        val px = IntArray(bmp.width * bmp.height)
        bmp.getPixels(px, 0, bmp.width, 0, 0, bmp.width, bmp.height)
        fun average(from: Int, to: Int): Int {
            var r = 0L; var g = 0L; var b = 0L; var n = 0L
            for (i in from until to) {
                val c = px[i]
                if ((c ushr 24) < 128) continue
                r += (c shr 16) and 0xFF; g += (c shr 8) and 0xFF; b += c and 0xFF; n++
            }
            return if (n == 0L) 0xFF3A404C.toInt() else Color.rgb((r / n).toInt(), (g / n).toInt(), (b / n).toInt())
        }
        // The hue the icon is remembered by, or the average alone where it has none.
        val main = GameAccent.of(icon)?.first
        fun deep(c: Int, v: Float): Int {
            val hsv = FloatArray(3)
            Color.colorToHSV(if (main != null) Ui.mix(main, c, 0.45f) else c, hsv)
            hsv[2] = hsv[2].coerceIn(0.2f, 1f) * v
            return Color.HSVToColor(hsv)
        }
        val half = px.size / 2
        return deep(average(0, half), 0.62f) to deep(average(half, px.size), 0.3f)
    }
}

/** The pictures of games: the store's cover where there is one, else [IconCover]. */
object Covers {
    const val TALL = 4f / 3f

    fun steamTall(appId: String) = "${SteamSession.PICTURES}/$appId/library_600x900.jpg"
    private fun steamWide(appId: String) = "${SteamSession.PICTURES}/$appId/library_hero.jpg"
    private fun steamApp(e: GameEntry): String? = e.storeAppId.takeIf { e.installedBy == "steam" && it.isNotEmpty() && it.all(Char::isDigit) }

    /** The tall cover of a tile, [widthPx] across. */
    fun tile(ctx: Context, e: GameEntry, widthPx: Int, radius: Float): CoverFrame =
        picture(ctx, e.name, GameIcons.get(ctx, e.id), steamApp(e)?.let { "steam_${it}_tall" to listOf(steamTall(it)) },
            widthPx, (widthPx * TALL).toInt(), TALL, radius, 0.62f)

    /** The wide picture of the large card. */
    fun hero(ctx: Context, e: GameEntry, widthPx: Int, heightPx: Int, radius: Float): CoverFrame =
        picture(ctx, e.name, GameIcons.get(ctx, e.id), steamApp(e)?.let { "steam_${it}_wide" to listOf(steamWide(it)) },
            widthPx, heightPx, 0f, radius, 0.54f, centerY = 0.36f)  // clear of the words at the foot

    /** The store's wide ([tall]: the upright) picture of a game where the phone has it already, else null. */
    fun kept(ctx: Context, e: GameEntry, tall: Boolean): Bitmap? = steamApp(e)?.let { app ->
        StoreArt.kept(ctx, "steam_${app}_" + if (tall) "tall" else "wide", listOf(if (tall) steamTall(app) else steamWide(app)), Int.MAX_VALUE, Int.MAX_VALUE)
    }

    /** The small square of a row: always the icon, a cover is not readable at that size. */
    fun small(ctx: Context, name: String, icon: Bitmap?, art: Pair<String, List<String>>?, sidePx: Int, radius: Float): CoverFrame =
        picture(ctx, name, icon, if (icon == null) art?.let { it.first + "_small" to it.second } else null, sidePx, sidePx, 1f, radius, 0.86f)

    /** [art]: the name of the store's picture in the cache and where it may be had from. */
    fun picture(ctx: Context, name: String, icon: Bitmap?, art: Pair<String, List<String>>?, w: Int, h: Int, ratio: Float, radius: Float,
                iconShare: Float, centerY: Float = 0.5f): CoverFrame = CoverFrame(ctx, ratio, radius).apply {
        val fill = FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)
        addView(IconCover(ctx, icon, name, iconShare, centerY), fill)
        // Over the icon, which stays when the store has no such picture or there is no network.
        if (art != null && art.second.isNotEmpty()) addView(StoreArt.view(ctx, art.first, art.second, w, h, 0f).apply { background = null },
            FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
    }
}