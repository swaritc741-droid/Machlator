package com.K1rAQu.Machlator

import android.app.Application
import android.content.Context

/**
 * The application of every process (launcher, ":game", ":steam"). It hands its context to [L10n] before any activity,
 * service or provider runs, so a text (str) is in the interface language wherever it is asked for, and [Https] a log.
 */
class MachlatorApp : Application() {
    override fun attachBaseContext(base: Context) {
        super.attachBaseContext(base)
        L10n.attach(base)
        Https.log = { StoreLog.i("MLR_STORE", it) }
    }
}
