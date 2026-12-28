package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.content.res.ColorStateList
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.net.Uri
import android.text.InputType
import android.view.Gravity
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.view.Window
import android.view.WindowInsets
import android.view.WindowManager
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.webkit.WebChromeClient
import android.webkit.WebResourceError
import android.webkit.WebResourceRequest
import android.webkit.WebView
import android.webkit.WebViewClient
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.TextView

/**
 * The window a store's account is signed in to: Steam's name and password, its code or QR code; the own pages of GOG and
 * Epic, with their address over them. What stands in it follows the store's state ([SteamStore], [GogStore], [EpicStore]),
 * which outlives the screen. Closing it gives the sign-in up.
 */
class SignInUi(private val activity: Activity, private val ui: UiKit) {
    private companion object {
        /** The store whose window is open, -1 = none. Kept with the stores' own state, not with a screen. */
        var wanted = -1
        /** The account name typed last, for a form that comes back after a refusal or a rotation. */
        var typedName = ""
    }

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private val match = ViewGroup.LayoutParams.MATCH_PARENT
    private val wrap = ViewGroup.LayoutParams.WRAP_CONTENT
    private val wide: Boolean get() = ui.landscape

    private var dialog: Dialog? = null
    private var card: FrameLayout? = null
    private var shown = ""
    private var web: WebView? = null

    /** The window is there (or comes back with the next [update]). */
    val isOpen: Boolean get() = wanted >= 0

    fun open(store: Int) {
        wanted = store
        when (store) {
            StoreTab.GOG -> if (GogStore.auth == GogStore.Auth.SIGNED_OUT) GogStore.beginWeb()
            StoreTab.EPIC -> if (EpicStore.auth == EpicStore.Auth.SIGNED_OUT) EpicStore.beginWeb()
            else -> SteamStore.error = null
        }
        update()
    }

    /** The store's state changed, or the screen is back: the window shows what is true now. */
    fun update() {
        if (wanted < 0) return
        val signedIn = when (wanted) {
            StoreTab.GOG -> GogStore.auth == GogStore.Auth.SIGNED_IN
            StoreTab.EPIC -> EpicStore.auth == EpicStore.Auth.SIGNED_IN
            else -> SteamStore.auth == SteamStore.Auth.SIGNED_IN
        }
        if (signedIn) {
            wanted = -1
            typedName = ""
            dismiss()
            return
        }
        val now = when (wanted) {
            StoreTab.GOG -> "gog:${GogStore.auth}:${GogStore.error}"
            StoreTab.EPIC -> "epic:${EpicStore.auth}:${EpicStore.error}"
            else -> "steam:${SteamStore.auth}:${SteamStore.busyText}:${SteamStore.codeWasWrong}:${SteamStore.codeMailedTo}:${SteamStore.qrUrl}:${SteamStore.error}"
        }
        if (dialog != null && now == shown) return
        val follows = now.substringBefore(":http") == shown.substringBefore(":http")  // only the QR code was replaced
        shown = now
        show(when (wanted) {
            StoreTab.GOG -> page(GogStore.auth == GogStore.Auth.WEB, str(R.string.sign_in_to_gog), GogStore.error, { GogStore.recentLog() }) { GogStore.beginWeb() }
            StoreTab.EPIC -> page(EpicStore.auth == EpicStore.Auth.WEB, str(R.string.sign_in_to_epic_games), EpicStore.error, { EpicStore.recentLog() }) { EpicStore.beginWeb() }
            else -> steam()
        }, animate = !follows)
    }

    /** The player closes the window: the sign-in is given up. */
    private fun close() {
        val store = wanted
        wanted = -1
        dismiss()
        // What went wrong was read in the window; it does not stay on the page behind it.
        when (store) {
            StoreTab.GOG -> { GogStore.error = null; GogStore.cancelSignIn() }
            StoreTab.EPIC -> { EpicStore.error = null; EpicStore.cancelSignIn() }
            StoreTab.STEAM -> { SteamStore.error = null; SteamStore.cancelSignIn() }
        }
    }

    /** The screen was turned under the window: what is typed and the store's own page stay, the window takes its new size. */
    fun turned() {
        val host = card ?: return
        host.layoutParams = cardLp()
        (host.getChildAt(host.childCount - 1) as? Tall)?.let {
            it.most = pageHigh()
            it.requestLayout()
        }
    }

    private fun cardLp(): FrameLayout.LayoutParams {
        val narrow = activity.resources.configuration.screenWidthDp < 600
        val across = if (narrow) match else dp(if (wanted == StoreTab.STEAM && !wide) 480 else 640)
        return FrameLayout.LayoutParams(across, wrap, if (narrow) Gravity.BOTTOM else Gravity.CENTER)
    }

    private fun pageHigh(): Int = dp(if (wide) 460 else 620)

    /** The screen goes; the sign-in itself goes on and has its window again on the next screen. */
    fun destroy() = dismiss()

    private fun dismiss() {
        dropWeb()
        shown = ""
        card = null
        dialog?.let { runCatching { it.dismiss() } }
        dialog = null
    }

    /** A WebView holds its screen and a renderer: it goes with its window. Not inside its own callback. */
    private fun dropWeb() {
        val w = web ?: return
        web = null
        (w.parent as? ViewGroup)?.removeView(w)
        w.post { runCatching { w.destroy() } }
    }

    // ---- the window

    private fun show(content: View, animate: Boolean) {
        if (activity.isFinishing || activity.isDestroyed) return
        val host = card ?: window()
        val old = host.getChildAt(host.childCount - 1)
        for (i in host.childCount - 2 downTo 0) host.removeViewAt(i)
        host.addView(content, FrameLayout.LayoutParams(match, wrap))
        if (old == null) return
        if (!animate) { host.removeView(old); return }
        old.animate().alpha(0f).setDuration(Motion.OUT_MS).withEndAction { host.removeView(old) }.start()
        content.alpha = 0f
        content.translationX = dp(24).toFloat()
        content.animate().alpha(1f).translationX(0f).setDuration(Motion.PAGE_MS).setInterpolator(Motion.EASE).start()
    }

    private fun window(): FrameLayout {
        val host = FrameLayout(activity).apply {
            background = RoundDrawable(Ui.SURFACE, 0, 0f, dp(26).toFloat())
            outlineProvider = object : android.view.ViewOutlineProvider() {
                override fun getOutline(view: View, outline: android.graphics.Outline) = outline.setRoundRect(0, 0, view.width, view.height, dp(26).toFloat())
            }
            clipToOutline = true
            isClickable = true
        }
        card = host
        val root = FrameLayout(activity).apply {
            setPadding(dp(12), dp(12), dp(12), dp(12))
            addView(host, cardLp())
        }
        dialog = Dialog(activity).apply {
            setOwnerActivity(activity)
            requestWindowFeature(Window.FEATURE_NO_TITLE)
            setContentView(root)
            setCanceledOnTouchOutside(false)  // a stray touch must not throw a half typed sign-in away
            setOnKeyListener { _, code, e ->
                if (code != KeyEvent.KEYCODE_BACK) return@setOnKeyListener false
                if (e.action == KeyEvent.ACTION_UP && !e.isCanceled) {
                    val w = web
                    if (w != null && w.canGoBack()) w.goBack() else close()
                }
                true
            }
            window?.apply {
                setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
                // As large as the screen between the system's bars, and above the keyboard when that comes up.
                setLayout(match, match)
                @Suppress("DEPRECATION")
                setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE or WindowManager.LayoutParams.SOFT_INPUT_STATE_HIDDEN)
                addFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND)
                setDimAmount(0.62f)
                setWindowAnimations(0)
                PadNav.watch(this, activity)
            }
            show()
            window?.decorView?.let { v -> v.post { v.windowInsetsController?.hide(WindowInsets.Type.statusBars()) } }
        }
        host.alpha = 0f
        host.translationY = dp(48).toFloat()
        host.animate().alpha(1f).translationY(0f).setDuration(Motion.PAGE_MS).setInterpolator(Motion.EASE).start()
        return host
    }

    /** The upper line of the window: what it is, or [address] with a lock before it, and the cross. */
    private fun head(title: String, address: TextView? = null): View = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        if (address != null) {
            addView(ImageView(activity).apply { setImageDrawable(IconDrawable(Icon.LOCK, Ui.MUTED)) }, LinearLayout.LayoutParams(dp(18), dp(18)).apply { rightMargin = dp(8) })
            addView(address, LinearLayout.LayoutParams(0, wrap, 1f))
        } else addView(TextView(activity).apply {
            text = title
            setTextColor(Ui.TEXT)
            textSize = 21f
            typeface = Ui.BOLD
        }, LinearLayout.LayoutParams(0, wrap, 1f))
        addView(ui.iconButton(Icon.CLOSE, Ui.TEXT) { close() }.apply { contentDescription = str(R.string.close) },
            LinearLayout.LayoutParams(dp(40), dp(40)).apply { leftMargin = dp(8) })
    }

    /** A window of rows; it scrolls when the keyboard leaves too little room. */
    private fun sheet(title: String, fill: LinearLayout.() -> Unit): View = ScrollView(activity).apply {
        isVerticalScrollBarEnabled = false
        addView(LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(16), dp(16), dp(20))
            addView(head(title))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(0, 0, dp(4), 0)
                fill()
            }, LinearLayout.LayoutParams(match, wrap))
        })
    }

    private fun lp(top: Int, height: Int = wrap) = LinearLayout.LayoutParams(match, height).apply { topMargin = dp(top) }

    /** What went wrong, in red, with the store's own log a tap away. */
    private fun trouble(text: String, title: String, details: () -> String): View = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
        background = RoundDrawable(Ui.DANGER_SOFT, 0, 0f, dp(16).toFloat())
        setPadding(dp(14), dp(10), dp(14), dp(12))
        addView(ui.body(text, Ui.DANGER, 13.5f).apply { setPadding(0, 0, 0, 0) })
        addView(TextView(activity).apply {
            this.text = str(R.string.details_2)
            setTextColor(Ui.TEXT)
            textSize = 13f
            typeface = Ui.MEDIUM
            setPadding(0, dp(6), 0, 0)
            setOnClickListener { AlertDialog.Builder(activity).setTitle(title).setMessage(details().ifEmpty { "-" }).setPositiveButton(str(android.R.string.ok), null).show() }
        })
    }

    private fun waiting(text: String): View = LinearLayout(activity).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        minimumHeight = dp(64)
        addView(ProgressBar(activity).apply {
            isIndeterminate = true
            indeterminateTintList = ColorStateList.valueOf(Ui.ACCENT)
        }, LinearLayout.LayoutParams(dp(32), dp(32)))
        addView(ui.body(text, Ui.TEXT, 15f).apply { setPadding(0, 0, 0, 0) }, LinearLayout.LayoutParams(0, wrap, 1f).apply { leftMargin = dp(16) })
    }

    private fun cancel() = ui.ghost(str(R.string.cancel), Ui.TEXT) { close() }

    // ---- Steam

    private fun steam(): View = when (SteamStore.auth) {
        SteamStore.Auth.WAIT_APP -> sheet(str(R.string.steam_is_waiting)) {
            addView(waiting(str(R.string.approve_the_sign_in_in_the)), lp(12))
            addView(cancel(), lp(16))
        }
        SteamStore.Auth.NEED_CODE -> code()
        SteamStore.Auth.QR -> qr()
        SteamStore.Auth.SIGNED_OUT -> form()
        else -> sheet(str(R.string.sign_in_to_steam)) {
            addView(waiting(SteamStore.busyText), lp(12))
            addView(cancel(), lp(16))
        }
    }

    private fun field(hint: String, type: Int, autofill: String): EditText = EditText(activity).apply {
        this.hint = hint
        setHintTextColor(Ui.MUTED)
        setTextColor(Ui.TEXT)
        textSize = 16f
        inputType = InputType.TYPE_CLASS_TEXT or type
        // A password field would take its own typeface.
        typeface = Ui.REGULAR
        isSingleLine = true
        if (type and InputType.TYPE_TEXT_VARIATION_PASSWORD == InputType.TYPE_TEXT_VARIATION_PASSWORD &&
            type and InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD != InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD)
            transformationMethod = android.text.method.PasswordTransformationMethod.getInstance()
        background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, dp(1).toFloat(), dp(16).toFloat())
        setPadding(dp(16), 0, dp(16), 0)
        setAutofillHints(autofill)
        contentDescription = hint
    }

    private fun form(): View = sheet(str(R.string.sign_in_to_steam)) {
        SteamStore.error?.let { addView(trouble(it, "Steam") { SteamStore.recentLog() }, lp(12)) }
        val name = field(str(R.string.account_name), InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS,
            View.AUTOFILL_HINT_USERNAME).apply {
            setText(typedName.ifEmpty { SteamStore.account ?: "" })
            imeOptions = EditorInfo.IME_ACTION_NEXT or EditorInfo.IME_FLAG_NO_FULLSCREEN
            onText { typedName = it }
        }
        val password = field(str(R.string.password), InputType.TYPE_TEXT_VARIATION_PASSWORD, View.AUTOFILL_HINT_PASSWORD).apply {
            imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_FULLSCREEN
        }
        val go = {
            val n = name.text.toString().trim()
            val p = password.text.toString()
            when {
                n.isEmpty() -> name.requestFocus()
                p.isEmpty() -> password.requestFocus()
                else -> { hideKeyboard(password); SteamStore.signInWithPassword(activity, n, p) }
            }
            Unit
        }
        password.setOnEditorActionListener { _, _, _ -> go(); true }
        val words = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            addView(name, lp(0, dp(54)))
            addView(password, lp(10, dp(54)))
            addView(ui.primary(str(R.string.sign_in_2)) { go() }, lp(14))
        }
        val byCode = { SteamStore.signInWithQr(activity) }
        if (!wide) {
            addView(words, lp(14))
            addView(ui.ghost(str(R.string.with_a_qr_code_from_another), Ui.TEXT) { byCode() }, lp(10))
        } else addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(words, LinearLayout.LayoutParams(0, wrap, 1.25f))
            addView(View(activity).apply { setBackgroundColor(Ui.LINE) }, LinearLayout.LayoutParams(dp(1).coerceAtLeast(1), match).apply { leftMargin = dp(20); rightMargin = dp(20) })
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_VERTICAL
                addView(TextView(activity).apply {
                    text = str(R.string.sign_in_with_a_qr_code)
                    setTextColor(Ui.TEXT)
                    textSize = 16f
                    typeface = Ui.MEDIUM
                })
                addView(ui.body(str(R.string.qr_sign_in_note), Ui.MUTED, 13f))
                addView(ui.ghost(str(R.string.show_the_code), Ui.TEXT) { byCode() }, lp(12))
            }, LinearLayout.LayoutParams(0, match, 1f))
        }, lp(14))
        addView(ui.body(str(R.string.the_password_goes_to_steam_over), Ui.MUTED, 12.5f), lp(10))
    }

    private fun code(): View = sheet(str(R.string.steam_guard_code)) {
        val wrong = SteamStore.codeWasWrong
        addView(ui.body(if (SteamStore.codeMailedTo.isEmpty()) str(R.string.the_code_the_steam_app_shows)
            else str(R.string.the_code_steam_mailed_to) + SteamStore.codeMailedTo, Ui.MUTED, 14f), lp(4))
        val input = field("", InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS, "2faAppOTPCode").apply {
            contentDescription = str(R.string.steam_guard_code)
            typeface = Ui.MONO
            textSize = 30f
            letterSpacing = 0.28f
            gravity = Gravity.CENTER
            filters = arrayOf(android.text.InputFilter.LengthFilter(8), android.text.InputFilter.AllCaps())
            imeOptions = EditorInfo.IME_ACTION_DONE or EditorInfo.IME_FLAG_NO_FULLSCREEN
            if (wrong) background = RoundDrawable(Ui.BG_DEEP, Ui.DANGER, dp(2).toFloat(), dp(16).toFloat())
        }
        val go = { if (input.text.toString().isNotBlank()) { hideKeyboard(input); SteamStore.submitCode(input.text.toString()) } }
        input.setOnEditorActionListener { _, _, _ -> go(); true }
        addView(input, lp(12, dp(66)))
        if (wrong) addView(ui.body(str(R.string.that_code_did_not_fit_once), Ui.DANGER, 13.5f), lp(4))
        addView(ui.row(cancel(), ui.primary(str(R.string.continue_text)) { go() }), lp(8))
        input.post {
            input.requestFocus()
            activity.getSystemService(InputMethodManager::class.java)?.showSoftInput(input, 0)
        }
    }

    private fun qr(): View = sheet(str(R.string.sign_in_with_a_qr_code)) {
        // The address is not opened on this phone: the Steam app refuses a sign-in opened that way (tried, 0.1.34).
        val note = ui.body(str(R.string.scan_the_code_with_the_steam), Ui.MUTED, 14f)
        val back = ui.ghost(str(R.string.back_to_the_name_and_password), Ui.TEXT) { SteamStore.cancelSignIn() }
        val side = dp(210)
        val picture = ImageView(activity).apply {
            outlineProvider = object : android.view.ViewOutlineProvider() {
                override fun getOutline(view: View, outline: android.graphics.Outline) = outline.setRoundRect(0, 0, view.width, view.height, dp(16).toFloat())
            }
            clipToOutline = true
        }
        SteamStore.qrUrl?.let { QrCode.encode(it) }?.let { code ->
            val quiet = 4
            val n = code.size + 2 * quiet
            val bmp = Bitmap.createBitmap(n, n, Bitmap.Config.ARGB_8888)
            bmp.eraseColor(Color.WHITE)
            for (y in code.indices) for (x in code.indices) if (code[y][x]) bmp.setPixel(x + quiet, y + quiet, Color.BLACK)
            picture.setImageBitmap(Bitmap.createScaledBitmap(bmp, side, side, false))
            picture.contentDescription = str(R.string.sign_in_with_a_qr_code)
        }
        if (!wide) {
            addView(note, lp(2))
            addView(picture, LinearLayout.LayoutParams(side, side).apply { topMargin = dp(16); gravity = Gravity.CENTER_HORIZONTAL })
            addView(back, lp(18))
        } else addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(picture, LinearLayout.LayoutParams(side, side))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(note)
                addView(back, lp(16))
            }, LinearLayout.LayoutParams(0, wrap, 1f).apply { leftMargin = dp(20) })
        }, lp(6))
    }

    private fun hideKeyboard(v: View) {
        activity.getSystemService(InputMethodManager::class.java)?.hideSoftInputFromWindow(v.windowToken, 0)
    }

    // ---- the stores' own pages

    /** GOG and Epic: their page ([onPage]), the end of the sign-in, or what went wrong with it. */
    private fun page(onPage: Boolean, title: String, error: String?, details: () -> String, again: () -> Unit): View {
        if (onPage) return webPage()
        dropWeb()
        return sheet(title) {
            if (error != null) {
                addView(trouble(error, title, details), lp(12))
                addView(ui.row(cancel(), ui.primary(str(R.string.try_again)) { again() }), lp(8))
            } else {
                addView(waiting(str(R.string.finishing_the_sign_in)), lp(12))
                addView(cancel(), lp(16))
            }
        }
    }

    /** As high as there is room for, up to [most]. */
    private class Tall(ctx: android.content.Context, var most: Int) : FrameLayout(ctx) {
        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) = super.onMeasure(widthMeasureSpec,
            MeasureSpec.makeMeasureSpec(if (MeasureSpec.getMode(heightMeasureSpec) == MeasureSpec.UNSPECIFIED) most
                else minOf(most, MeasureSpec.getSize(heightMeasureSpec)), MeasureSpec.EXACTLY))
    }

    private fun webPage(): View {
        val address = TextView(activity).apply {
            setTextColor(Ui.TEXT)
            textSize = 14.5f
            typeface = Ui.MEDIUM
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.START
        }
        val bar = WorkBar(activity, Ui.ACCENT, 0)
        val failed = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            setBackgroundColor(Ui.SURFACE)
            setPadding(dp(24), 0, dp(24), 0)
            visibility = View.GONE
        }
        dropWeb()
        val w = if (wanted == StoreTab.GOG) gog() else epic()
        web = w
        failed.addView(ui.body(str(R.string.page_did_not_open), Ui.TEXT, 15f).apply { gravity = Gravity.CENTER })
        failed.addView(ui.primary(str(R.string.try_again)) { failed.visibility = View.GONE; w.reload() }, LinearLayout.LayoutParams(wrap, wrap).apply { topMargin = dp(16) })
        listen(w, address, bar, failed)
        w.loadUrl(if (wanted == StoreTab.GOG) GogSession.AUTH_URL else EpicSession.AUTH_URL)
        return Tall(activity, pageHigh()).apply {
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(head("", address).apply { setPadding(dp(18), dp(10), dp(12), dp(10)) })
                addView(bar, LinearLayout.LayoutParams(match, dp(3)))
                addView(FrameLayout(activity).apply {
                    addView(w, FrameLayout.LayoutParams(match, match))
                    addView(failed, FrameLayout.LayoutParams(match, match))
                }, LinearLayout.LayoutParams(match, 0, 1f))
            }, FrameLayout.LayoutParams(match, match))
        }
    }

    /** Where the page is and how far it has come, over what its store's client does ([gog], [epic]). */
    private fun listen(w: WebView, address: TextView, bar: WorkBar, failed: View) {
        w.webChromeClient = object : WebChromeClient() {
            override fun onProgressChanged(view: WebView, progress: Int) {
                bar.share = progress / 100f
                bar.visibility = if (progress >= 100) View.INVISIBLE else View.VISIBLE
            }
        }
        (w.webViewClient as Client).also { c ->
            c.onAt = { url -> Uri.parse(url).host?.let { address.text = it } }
            c.onFailed = { failed.visibility = View.VISIBLE }
        }
    }

    private open class Client : WebViewClient() {
        var onAt: (String) -> Unit = {}
        var onFailed: () -> Unit = {}
        override fun onPageStarted(view: WebView, url: String?, favicon: Bitmap?) { if (url != null) onAt(url) }
        override fun onReceivedError(view: WebView, request: WebResourceRequest, error: WebResourceError) {
            if (request.isForMainFrame) onFailed()
        }
    }

    @android.annotation.SuppressLint("SetJavaScriptEnabled")
    private fun webView(client: Client) = WebView(activity).apply {
        settings.javaScriptEnabled = true  // the stores' pages do not work without it
        settings.domStorageEnabled = true
        webViewClient = client
    }

    /** GOG's page ends on an address that has a one-time code in it. */
    private fun gog(): WebView = webView(object : Client() {
        fun seen(url: String?): Boolean {
            val code = GogSession.codeFrom(url ?: return false) ?: return false
            GogStore.finishSignIn(activity, code)
            return true
        }
        override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest): Boolean = seen(request.url.toString())
        override fun onPageStarted(view: WebView, url: String?, favicon: Bitmap?) { if (!seen(url)) super.onPageStarted(view, url, favicon) }
    })

    /** Epic's page ends on an address whose text is a small JSON object with the one-time code; the code is in no address. */
    private fun epic(): WebView = webView(object : Client() {
        var taken = false
        var empty = 0
        override fun onPageFinished(view: WebView, url: String?) {
            if (taken || !EpicSession.isRedirect(url)) return
            view.evaluateJavascript("document.body ? document.body.innerText : ''") { text ->
                val code = EpicSession.codeFromPage(text ?: "")
                if (code != null && !taken) {
                    taken = true
                    EpicStore.finishSignIn(activity, code)
                } else if (code == null && ++empty <= 3) {
                    // Not signed in yet (the redirect without a session): back to the sign-in page.
                    StoreLog.i("MLR_EPIC", "sign-in: the redirect page holds no code yet; showing the sign-in page again")
                    view.loadUrl(EpicSession.AUTH_URL)
                }
            }
        }
    })
}
