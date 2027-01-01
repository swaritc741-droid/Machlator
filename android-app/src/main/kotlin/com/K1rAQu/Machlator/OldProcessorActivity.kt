package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Intent
import android.os.Build
import android.os.Bundle
import android.view.Gravity
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView

/** All the launcher has to say on a phone whose processor cannot run Mac games ([CpuFeatures]): why, and a way out. */
class OldProcessorActivity : Activity() {
    companion object {
        /** True: this phone cannot run the launcher's library, [from] is closed and this page is up in its place. */
        fun instead(from: Activity): Boolean {
            if (!CpuFeatures.tooOld) return false
            from.startActivity(Intent(from, OldProcessorActivity::class.java))
            from.finish()
            return true
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        LauncherTheme.apply(this)
        super.onCreate(savedInstanceState)
        L10n.load(this)
        val ui = UiKit(this, oncePerPress = true)
        ui.fullScreen(window)
        val chip = "${Build.SOC_MANUFACTURER} ${Build.SOC_MODEL}".replace(Build.UNKNOWN, "").trim().ifEmpty { Build.HARDWARE }
        val box = ui.panel()
        box.addView(ui.header("", str(R.string.processor_too_old)))
        box.addView(ui.body(str(R.string.processor_too_old_about, chip), Ui.TEXT, 14.5f))
        box.addView(ui.primary(str(R.string.close)) { finishAndRemoveTask() }, ui.full(box, 16))
        val side = ui.px(16)
        val width = minOf(ui.px(520), resources.displayMetrics.widthPixels - 2 * side)
        setContentView(ScrollView(this).apply {
            setBackgroundColor(Ui.BG)
            isFillViewport = true
            addView(LinearLayout(context).apply {
                gravity = Gravity.CENTER
                setPadding(side, side, side, side)
                addView(box, LinearLayout.LayoutParams(width, ViewGroup.LayoutParams.WRAP_CONTENT))
            }, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        })
    }
}
