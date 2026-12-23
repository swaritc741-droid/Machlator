package com.K1rAQu.Machlator

import android.content.Context
import android.content.res.Configuration
import android.content.res.Resources
import android.os.LocaleList
import java.util.Locale

/** Interface language for the launcher and the in-game panel. */
object L10n {
    const val AUTO = "auto"
    const val EN = "en"
    const val RU = "ru"
    const val UK = "uk"
    const val PT_BR = "pt-BR"
    const val ES = "es"
    private const val KEY_LANGUAGE = "ui_language"

    val LANGUAGES: List<Pair<String, String>> = listOf(
        AUTO to "System / Sistema",
        EN to "English",
        PT_BR to "Português (Brasil)",
        ES to "Español",
        UK to "Українська",
        RU to "Русский"
    )

    @Volatile
    var selection: String = AUTO
        private set

    @Volatile
    var language: String = EN
        private set

    val russian: Boolean get() = language == RU
    val ukrainian: Boolean get() = language == UK

    /** Resolve the first system locale to a supported interface language. */
    private fun ofSystem(ctx: Context): String {
        val locales = ctx.resources.configuration.locales
        for (i in 0 until locales.size()) {
            when (locales[i].language.lowercase()) {
                "pt" -> return PT_BR
                "es" -> return ES
                "uk" -> return UK
                "ru" -> return RU
                "en" -> return EN
            }
        }
        return EN
    }

    /** The application's context, set before any component of the process runs ([MachlatorApp]). */
    @Volatile
    private var appContext: Context? = null

    /** The app's resources in [language]: res/values-<language>/strings.xml, English (res/values) where it has no text. */
    @Volatile
    private var localized: Resources? = null

    fun attach(ctx: Context) {
        appContext = ctx.applicationContext ?: ctx  // the language is read at the first text (resources())
    }

    fun load(ctx: Context) {
        val saved = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getString(KEY_LANGUAGE, null)
        selection = saved?.takeIf { code -> LANGUAGES.any { it.first == code } } ?: AUTO
        language = if (selection == AUTO) ofSystem(ctx) else selection
        localized = resourcesFor(ctx, language)
    }

    fun set(ctx: Context, code: String) {
        if (LANGUAGES.none { it.first == code }) return
        selection = code
        language = if (code == AUTO) ofSystem(ctx) else code
        localized = resourcesFor(ctx, language)
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().putString(KEY_LANGUAGE, code).apply()
    }

    private fun resourcesFor(ctx: Context, lang: String): Resources {
        val base = ctx.applicationContext ?: ctx
        val config = Configuration(base.resources.configuration)
        config.setLocales(LocaleList(Locale.forLanguageTag(lang)))
        return base.createConfigurationContext(config).resources
    }

    /** A text in another language than the interface's ([lang]: one of [LANGUAGES]' codes). */
    fun textIn(lang: String, id: Int): String {
        val ctx = appContext ?: error("L10n: no context yet")
        return resourcesFor(ctx, lang).getString(id)
    }

    /** The resources in the interface language (loaded on first use if no component loaded them yet). */
    fun resources(): Resources {
        localized?.let { return it }
        val ctx = appContext ?: error("L10n: no context yet (MachlatorApp.attachBaseContext runs first)")
        load(ctx)
        return localized!!
    }
}

/**
 * A launcher text (R.string.name) in the interface language. The texts are in res/values/strings.xml (English, used
 * wherever a language has no text) and res/values-ru, values-uk, values-pt-rBR, values-es (the same names).
 */
fun str(id: Int): String = L10n.resources().getString(id)

/** A text with its %1$s, %2$s... filled in. */
fun str(id: Int, vararg args: Any?): String = L10n.resources().getString(id, *args)

/** A counted text (R.plurals.name): the form the language uses for [n]; its %1$d is [n] unless [args] are given. */
fun plural(id: Int, n: Int, vararg args: Any?): String =
    if (args.isEmpty()) L10n.resources().getQuantityString(id, n, n) else L10n.resources().getQuantityString(id, n, *args)
