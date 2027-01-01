package com.K1rAQu.Machlator

import android.app.Application
import android.content.Context
import org.bouncycastle.jce.provider.BouncyCastleProvider
import java.security.Security

/**
 * The application of every process (launcher, ":game", ":steam"). It hands its context to [L10n] before any activity,
 * service or provider runs, so a text (str) is in the interface language wherever it is asked for, and [Https] a log.
 */
class MachlatorApp : Application() {
    override fun attachBaseContext(base: Context) {
        super.attachBaseContext(base)
        installJavaSteamProvider(base)
        L10n.attach(base)
        IntelGames.load(base)
        Https.log = { StoreLog.i("MLR_STORE", it) }
    }

    /**
     * Android's own "BC" provider is a cut-down one; JavaSteam needs the full Bouncy Castle under that name. It is
     * put in place here, on the one thread a new process starts with: done later while other threads were already
     * opening HTTPS connections, taking "BC" out also took BKS away for a moment, and the TLS context built then
     * failed with "BKS not found" for the whole process (2026-12-29).
     */
    private fun installJavaSteamProvider(base: Context) {
        val process = runCatching { Application.getProcessName() }.getOrNull()
        if (process != null && process != base.packageName) return
        runCatching {
            if (Security.getProvider("BC")?.javaClass != BouncyCastleProvider::class.java) {
                Security.removeProvider("BC")
                Security.addProvider(BouncyCastleProvider())
            }
        }.onFailure { StoreLog.i("MLR_STEAM", "security provider: $it") }
    }
}
