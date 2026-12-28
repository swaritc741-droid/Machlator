package com.K1rAQu.Machlator

import android.Manifest
import android.app.Activity
import android.content.pm.PackageManager
import android.media.MediaScannerConnection
import android.os.Environment
import android.view.Gravity
import android.view.View
import android.widget.FrameLayout
import android.widget.TextView
import android.widget.Toast
import java.io.File
import java.util.Locale

/**
 * The video recorder of a running game, switched in the overlay (user, 2026-12-19). The runtime does the work
 * (metal_runtime_recorder.inl, media/game_recorder.cpp); this is the file's name, the mark on the screen, and what is said
 * when a recording ends. All on the main thread; [tick] comes with the HUD's update.
 */
class GameRecorder(private val activity: Activity, private val live: LiveSettings, private val gameName: () -> String) {
    private val state = LongArray(10)
    private var ended = 0L
    private var file: File? = null
    /** Started here, not yet seen ended: [tick] has to go on. */
    var asked = false
        private set
    private var stopping = false

    /** A small red dot with the time, at the top of the screen while a recording runs. It is not in the video. */
    val mark = TextView(activity).apply {
        setTextColor(Ui.TEXT)
        textSize = 12f
        typeface = Ui.MEDIUM
        fontFeatureSettings = "tnum"
        val d = resources.displayMetrics.density
        background = RoundDrawable(Ui.alpha(Ui.BG, 0xB0), Ui.alpha(Ui.LINE, 0xB0), d, 10f * d)
        setPadding((9 * d).toInt(), (3 * d).toInt(), (9 * d).toInt(), (4 * d).toInt())
        visibility = View.GONE
        importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
    }
    val markPlace = FrameLayout.LayoutParams(FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
        Gravity.TOP or Gravity.CENTER_HORIZONTAL).apply { topMargin = (6 * activity.resources.displayMetrics.density).toInt() }

    val running: Boolean get() = asked && !stopping && state[0] != SAVING

    fun toggle(on: Boolean) {
        if (on == running) return
        if (on) {
            start()
        } else {
            stopping = true
            MachlatorJni.nativeStopRecording(0)
        }
        tick()
    }

    private fun start() {
        if (asked) return  // the last one is still being saved
        MachlatorJni.nativeRecordingState(state)
        ended = state[8]
        @Suppress("DEPRECATION")
        val dir = File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES), "Machlator")
        dir.mkdirs()
        val target = File(dir, RecordNames.file(gameName(), java.time.LocalDateTime.now()))
        file = target
        stopping = false
        asked = MachlatorJni.nativeStartRecording(target.absolutePath, live.recordSize, live.recordQuality,
            !live.recordOnGpu, live.recordHevc, live.recordMic && hasMicrophone())
        if (!asked) say(str(R.string.the_recording_did_not_start_the))
    }

    /** "0:42 · 1576x720 · 61 MB", for the overlay's row and, the time alone, for the mark. */
    fun status(): String {
        val parts = mutableListOf(time(), "${state[5]}x${state[6]}", str(R.string.mb_3, state[4] shr 20))
        if (state[7] != 0L) parts += str(R.string.microphone)
        return parts.joinToString(" · ")
    }

    private fun time(): String = state[1].let { s ->
        if (s >= 3600) String.format(Locale.US, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60) else String.format(Locale.US, "%d:%02d", s / 60, s % 60)
    }

    fun tick() {
        if (!asked) return
        val why = MachlatorJni.nativeRecordingState(state)
        if (state[8] != ended) {
            asked = false
            ended = state[8]
            mark.visibility = View.GONE
            finished(state[9] != 0L, why)
            return
        }
        mark.visibility = View.VISIBLE
        mark.text = android.text.SpannableStringBuilder("● ").apply {
            setSpan(android.text.style.ForegroundColorSpan(Ui.DANGER), 0, 1, android.text.Spanned.SPAN_EXCLUSIVE_EXCLUSIVE)
            append(if (stopping || state[0] == SAVING) str(R.string.saving) else time())
        }
    }

    private val hudCard = RecordedHud()

    /**
     * The HUD as it stands now into the video (the player can leave it out). After the HUD's own update: [card] is its view,
     * [surface] the game's picture. The mark above is another view and never in the video.
     */
    fun showHud(card: View, surface: View) {
        if (asked && state[0] == RECORDING) hudCard.send(card.takeIf { live.recordHud }, surface, state[5].toInt(), state[6].toInt())
    }

    private fun finished(saved: Boolean, why: String) {
        val f = file
        if (saved && f != null) {
            MediaScannerConnection.scanFile(activity.applicationContext, arrayOf(f.absolutePath), arrayOf("video/mp4"), null)
            val place = "Movies/Machlator/${f.name}"
            say(if (why.isEmpty()) str(R.string.video_saved, place)
                else str(R.string.the_recording_stopped_by_itself_what, why, place))
        } else if (why == "HDR") {
            say(str(R.string.hdr_output_is_not_recorded_switch))
        } else {
            say(str(R.string.the_video_was_not_saved, why))
        }
    }

    private fun say(text: String) = Toast.makeText(activity, text, Toast.LENGTH_LONG).show()

    private fun hasMicrophone(): Boolean =
        activity.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED

    /** The microphone was switched on: Android asks the player once. Without the permission a recording has the game's sound only. */
    fun askForMicrophone() {
        if (!hasMicrophone()) activity.requestPermissions(arrayOf(Manifest.permission.RECORD_AUDIO), REQUEST_MICROPHONE)
    }

    private companion object {
        const val RECORDING = 2L
        const val SAVING = 3L
        const val REQUEST_MICROPHONE = 41
    }
}
