package com.K1rAQu.Machlator

import android.content.Context
import android.content.res.Configuration
import android.content.res.Resources
import android.icu.text.PluralRules
import android.os.LocaleList
import android.util.Log
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap

/** Interface language for the launcher and the in-game panel. */
object L10n {
    const val AUTO = "auto"
    const val EN = "en"
    const val RU = "ru"
    const val UK = "uk"
    const val PT_BR = "pt-BR"
    const val ES = "es"
    const val ZH_CN = "zh-CN"
    private const val KEY_LANGUAGE = "ui_language"

    val LANGUAGES: List<Pair<String, String>> = listOf(
        AUTO to "System",
        EN to "English",
        ZH_CN to "简体中文",
        PT_BR to "Português (Brasil)",
        ES to "Español",
        UK to "Українська",
        RU to "Русский"
    )

    /** How the picker names a language: its own name, or for [AUTO] "follow the system" in the interface language. */
    fun label(code: String): String =
        if (code == AUTO) str(R.string.follow_system) else LANGUAGES.firstOrNull { it.first == code }?.second ?: code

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
            val locale = locales[i]
            if (locale.language.equals("zh", ignoreCase = true)) {
                // Simplified Chinese only: Traditional scripts and regions fall through to the next locale.
                val traditional = locale.script.equals("Hant", ignoreCase = true) ||
                    locale.country == "TW" || locale.country == "HK" || locale.country == "MO"
                if (!traditional) return ZH_CN
                continue
            }
            when (locale.language.lowercase()) {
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

    /** The launcher's texts in one language: res/values-<language>/strings.xml, English (res/values) where it has no text. */
    private class Texts(val locale: Locale, val resources: Resources, val table: TextTable?) {
        fun text(id: Int): String = table?.text(resources.getResourceEntryName(id)) ?: resources.getString(id)

        fun counted(id: Int, n: Int): String =
            table?.counted(resources.getResourceEntryName(id), PluralRules.forLocale(locale).select(n.toDouble()))
                ?: resources.getQuantityText(id, n).toString()
    }

    private val byLanguage = ConcurrentHashMap<String, Texts>()

    @Volatile
    private var localized: Texts? = null

    fun attach(ctx: Context) {
        appContext = ctx.applicationContext ?: ctx  // the language is read at the first text (texts())
    }

    fun load(ctx: Context) {
        val saved = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getString(KEY_LANGUAGE, null)
        selection = saved?.takeIf { code -> LANGUAGES.any { it.first == code } } ?: AUTO
        language = if (selection == AUTO) ofSystem(ctx) else selection
        localized = textsFor(ctx, language)
    }

    fun set(ctx: Context, code: String) {
        if (LANGUAGES.none { it.first == code }) return
        selection = code
        language = if (code == AUTO) ofSystem(ctx) else code
        localized = textsFor(ctx, language)
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().putString(KEY_LANGUAGE, code).apply()
    }

    private fun textsFor(ctx: Context, lang: String): Texts = byLanguage.getOrPut(lang) { findTexts(ctx.applicationContext ?: ctx, lang) }

    /**
     * Android picks the texts of the language it is asked for. A Lenovo tablet with a Chinese system (issue 218) gave the
     * Chinese ones for every language. So each language's texts say which one they are (language_tag); where that is not the
     * one asked for, it is asked for with its country, and after that the texts come from the launcher's own table.
     */
    private fun findTexts(base: Context, lang: String): Texts {
        val locale = Locale.forLanguageTag(lang)
        var got = ""
        for (tag in listOfNotNull(lang, WITH_COUNTRY[lang])) {
            val config = Configuration(base.resources.configuration)
            config.setLocales(LocaleList(Locale.forLanguageTag(tag)))
            val resources = base.createConfigurationContext(config).resources
            val given = resources.getString(R.string.language_tag)
            if (given == lang) return Texts(locale, resources, null)
            got += " $tag -> $given (${resources.configuration.locales.toLanguageTags()});"
        }
        val table = runCatching { base.assets.open("l10n/$lang.txt").use { TextTable(it.readBytes().decodeToString()) } }.getOrNull()
        Log.w("MLR_UI", "The system gives the texts of another language:$got " + if (table != null) "the launcher's own table is used" else "no table for $lang")
        return Texts(locale, base.resources, table)
    }

    private val WITH_COUNTRY = mapOf(EN to "en-US", RU to "ru-RU", UK to "uk-UA", ES to "es-ES", ZH_CN to "zh-Hans-CN")

    /** A text in another language than the interface's ([lang]: one of [LANGUAGES]' codes). */
    fun textIn(lang: String, id: Int): String = textsFor(appContext ?: error("L10n: no context yet"), lang).text(id)

    /** The texts in the interface language (loaded on first use if no component loaded them yet). */
    private fun texts(): Texts {
        localized?.let { return it }
        val ctx = appContext ?: error("L10n: no context yet (MachlatorApp.attachBaseContext runs first)")
        load(ctx)
        return localized!!
    }

    fun text(id: Int): String = texts().text(id)

    fun text(id: Int, args: Array<out Any?>): String = texts().let { String.format(it.locale, it.text(id), *args) }

    /** The player's language for a game: the one chosen in the launcher, or with "System" the phone's, which may be one the launcher has no texts in. */
    fun playerLocale(): Locale {
        texts()  // reads the choice when nothing has yet
        return if (selection == AUTO) Locale.getDefault() else Locale.forLanguageTag(selection)
    }

    fun counted(id: Int, n: Int, args: Array<out Any?>): String = texts().let { String.format(it.locale, it.counted(id, n), *args) }
}

/**
 * A launcher text (R.string.name) in the interface language. The texts are in res/values/strings.xml (English, used
 * wherever a language has no text) and res/values-ru, values-uk, values-pt-rBR, values-es, values-zh-rCN (the same names).
 */
fun str(id: Int): String = L10n.text(id)

/** A text with its %1$s, %2$s... filled in. */
fun str(id: Int, vararg args: Any?): String = L10n.text(id, args)

/** A counted text (R.plurals.name): the form the language uses for [n]; its %1$d is [n] unless [args] are given. */
fun plural(id: Int, n: Int, vararg args: Any?): String = L10n.counted(id, n, if (args.isEmpty()) arrayOf(n) else args)
