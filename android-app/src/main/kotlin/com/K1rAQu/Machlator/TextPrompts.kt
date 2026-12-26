package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.WindowManager
import android.view.inputmethod.EditorInfo
import android.widget.EditText
import android.widget.FrameLayout

/**
 * An NSAlert with a text field, a Mac program's "type a name" (nxnative shows one for a console game's keyboard): a dialog
 * with a field over the game's screen, typed into with the phone's keyboard (runtime/frameworks/frameworks_appkit_extra.inl,
 * set_text_prompt_sink). The program waits for the answer; what was typed outlives a screen that Android makes again.
 */
object TextPrompts {
    private class Ask(val id: Int, val secure: Boolean, val title: String, val message: String, var text: String, val hint: String, val buttons: List<String>)

    private val main = Handler(Looper.getMainLooper())
    // All of these on the main thread.
    private var ask: Ask? = null
    private var front: Activity? = null
    private var dialog: AlertDialog? = null
    private var owner: Activity? = null

    /** Before nativeRunGame: the runtime's alerts with a field come here. */
    fun attach() = MachlatorJni.nativeSetTextPromptSink(true)

    /** Called by the runtime; [texts]: title, message, text, hint, then the buttons. One at a time: the runtime sees to it. */
    fun open(id: Int, secure: Boolean, texts: List<String>): Boolean {
        if (texts.size < 5) return false
        main.post {
            ask = Ask(id, secure, texts[0].trim(), texts[1].trim(), texts[2], texts[3], texts.drop(4))
            front?.let { show(it) }  // a screen in the background asks when it is back (resumed)
        }
        return true
    }

    fun resumed(activity: Activity) {
        front = activity
        show(activity)
    }

    fun paused(activity: Activity) {
        if (front === activity) front = null
    }

    fun destroyed(activity: Activity) {
        if (owner !== activity) return
        dialog?.setOnCancelListener(null)
        dialog?.dismiss()
        dialog = null
        owner = null
        front?.let { show(it) }
    }

    private fun show(activity: Activity) {
        val a = ask ?: return
        if (dialog != null) return
        val field = EditText(activity).apply {
            isSingleLine = true
            inputType = if (a.secure) InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
            else InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS or InputType.TYPE_TEXT_FLAG_CAP_SENTENCES
            // No full-screen editor in landscape: it would hide what is asked for.
            imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_EXTRACT_UI or EditorInfo.IME_FLAG_NO_FULLSCREEN
            hint = a.hint
            setText(a.text)
            setSelection(text.length)
            onText { a.text = it }
            setOnEditorActionListener { _, _, _ ->
                finish(a, 0)  // Return is the first button, as on a Mac
                true
            }
        }
        val side = (20 * activity.resources.displayMetrics.density).toInt()
        val box = FrameLayout(activity).apply {
            setPadding(side, side / 4, side, 0)
            addView(field)
        }
        owner = activity
        dialog = AlertDialog.Builder(activity)
            .setTitle(a.title.ifEmpty { str(R.string.the_game_asks) })
            .setMessage(a.message.ifEmpty { null })
            .setView(box)
            .setPositiveButton(a.buttons[0]) { _, _ -> finish(a, 0) }
            .apply {
                if (a.buttons.size > 1) setNegativeButton(a.buttons[1]) { _, _ -> finish(a, 1) }
                if (a.buttons.size > 2) setNeutralButton(a.buttons[2]) { _, _ -> finish(a, 2) }
            }
            .setOnCancelListener { finish(a, if (a.buttons.size > 1) 1 else 0) }  // the Back key: the second button, "Cancel"
            .create()
            .apply {
                setCanceledOnTouchOutside(false)  // a finger on the game's buttons beside it
                window?.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE or WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE)
                show()
            }
        field.requestFocus()
    }

    private fun finish(a: Ask, button: Int) {
        if (ask !== a) return
        ask = null
        dialog?.setOnCancelListener(null)
        dialog?.dismiss()
        dialog = null
        owner = null
        MachlatorJni.nativeTextPromptAnswer(a.id, button, a.text.toByteArray())
    }
}
