package com.K1rAQu.Machlator

import java.util.Locale

/**
 * Numbers as the launcher's texts show them, in one place so that every screen says the same thing the same way.
 * The words are R.string / R.plurals texts (strings.xml); counted nouns use Android's plural forms per language.
 */

/**
 * A size for the player: "12.4 GB", "830 MB", "64 KB" (binary units, named as the phone's own screens name them).
 * Whole megabytes and kilobytes, one decimal for gigabytes.
 */
fun sizeText(bytes: Long): String {
    val b = bytes.coerceAtLeast(0)
    return when {
        b >= 1L shl 30 -> String.format(Locale.US, str(R.string.size_gb), b / 1073741824.0)
        b >= 1L shl 20 -> str(R.string.size_mb, b shr 20)
        else -> str(R.string.size_kb, b shr 10)
    }
}

/** [n] files, in the interface language. */
fun filesText(n: Int): String = plural(R.plurals.count_files, n)

/** The comma between a count and a size, like "3 files, 12 KB"; Chinese uses a full-width comma. */
fun countComma(): String = if (L10n.language == L10n.ZH_CN) "，" else ", "

/** The comma between items of a list, like "A, B, C"; Chinese uses the enumeration comma. */
fun listComma(): String = if (L10n.language == L10n.ZH_CN) "、" else ", "

/**
 * The diagnostic stored in a library entry, in the interface language. Entries keep it in English, Russian and
 * Ukrainian; for the other languages (Chinese, Spanish, Brazilian Portuguese) the English templates are read back and
 * said with R.string problem_*.
 */
private const val ENCRYPTED_PROGRAM = " is encrypted: this game's copy protection keeps its code closed, so it cannot be started here"

fun localizedProblem(problem: String, ru: String = "", uk: String = ""): String {
    if (problem.isEmpty()) return problem
    if (L10n.russian && ru.isNotEmpty()) return ru
    if (L10n.ukrainian && uk.isNotEmpty()) return uk
    if (L10n.language != L10n.ZH_CN && L10n.language != L10n.PT_BR && L10n.language != L10n.ES) return problem
    fun between(before: String, after: String): String =
        problem.removePrefix(before).removeSuffix(after)
    return when {
        problem == "Info.plist names no executable (CFBundleExecutable)" -> str(R.string.problem_no_executable)
        problem.startsWith("the launch script ") && problem.endsWith(" could not be read") ->
            str(R.string.problem_script_unreadable, between("the launch script ", " could not be read"))
        problem.startsWith("the launch script ") && problem.endsWith(" starts no executable that could be found") ->
            str(R.string.problem_script_starts_nothing, between("the launch script ", " starts no executable that could be found"))
        problem.startsWith("the launch script ") && problem.endsWith(", which is missing") -> {
            val parts = between("the launch script ", ", which is missing").split(" starts ", limit = 2)
            if (parts.size != 2) problem else str(R.string.problem_script_target_missing, parts[0], parts[1])
        }
        problem.startsWith("the executable Contents/MacOS/") && problem.endsWith(" is missing") ->
            str(R.string.problem_executable_missing, between("the executable ", " is missing"))
        problem.endsWith(ENCRYPTED_PROGRAM) -> str(R.string.problem_encrypted, problem.removeSuffix(ENCRYPTED_PROGRAM))
        problem.endsWith(" is not a Mach-O executable") ->
            str(R.string.problem_not_mach_o, problem.removeSuffix(" is not a Mach-O executable"))
        problem.startsWith("the executable") && problem.endsWith(" only: an Apple Silicon (arm64) build is needed") -> {
            // An executable name may itself contain " is ": cut off the fixed end of the sentence, then split at the
            // last " is " before the architecture name.
            val body = problem.removePrefix("the executable")
                .removeSuffix(" only: an Apple Silicon (arm64) build is needed")
            val sep = body.lastIndexOf(" is ")
            if (sep < 0) problem
            else str(R.string.problem_not_arm64, body.substring(0, sep), body.substring(sep + 4))
        }
        else -> problem
    }
}
