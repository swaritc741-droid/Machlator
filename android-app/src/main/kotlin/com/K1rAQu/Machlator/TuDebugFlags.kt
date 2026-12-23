package com.K1rAQu.Machlator

/**
 * Mesa Turnip TU_DEBUG flags. Names are taken verbatim from tu_debug_options[] in
 * mesa/src/freedreno/vulkan/tu_util.cc (Mesa main, fetched 2026-11-24). Turnip parses the variable with
 * parse_debug_string(), so names an older Turnip build does not know are ignored. Proprietary Qualcomm
 * drivers ignore TU_DEBUG entirely.
 *
 * Descriptions are short paraphrases of what the flag name controls; see Mesa's freedreno docs for details.
 * The texts are R.string tu_*, tu_autotune_*, ir3_* (strings.xml); [Flag.hint] / [Group.title] follow the interface
 * language (L10n).
 */
object TuDebugFlags {
    data class Flag(val name: String, private val hintId: Int) {
        val hint: String get() = str(hintId)
    }

    data class Group(private val titleId: Int, val flags: List<Flag>) {
        val title: String get() = str(titleId)
    }

    val GROUPS = listOf(
        Group(R.string.tu_group_rendering_compatibility, listOf(
                Flag("sysmem", R.string.tu_sysmem),
                Flag("gmem", R.string.tu_gmem),
                Flag("nobin", R.string.tu_nobin),
                Flag("forcebin", R.string.tu_forcebin),
                Flag("nobinmerging", R.string.tu_nobinmerging),
                Flag("nocb", R.string.tu_nocb),
                Flag("forcecb", R.string.tu_forcecb),
                Flag("noubwc", R.string.tu_noubwc),
                Flag("nolrz", R.string.tu_nolrz),
                Flag("nolrzfc", R.string.tu_nolrzfc),
                Flag("nomultipos", R.string.tu_nomultipos),
                Flag("nofdm", R.string.tu_nofdm),
                Flag("noconcurrentresolves", R.string.tu_noconcurrentresolves),
                Flag("noconcurrentunresolves", R.string.tu_noconcurrentunresolves),
                Flag("3d_load", R.string.tu_t_3d_load),
                Flag("unaligned_store", R.string.tu_unaligned_store),
                Flag("rast_order", R.string.tu_rast_order),
                Flag("push_consts_per_stage", R.string.tu_push_consts_per_stage),
                Flag("dynamic", R.string.tu_dynamic),
                Flag("hiprio", R.string.tu_hiprio),
                Flag("computeroundrobin", R.string.tu_computeroundrobin),
                Flag("gmem_warmup", R.string.tu_gmem_warmup),
                Flag("fdm", R.string.tu_fdm),
                Flag("fdmoffset", R.string.tu_fdmoffset),
            )),
        Group(R.string.tu_group_crash_hunting_slow, listOf(
                Flag("flushall", R.string.tu_flushall),
                Flag("syncdraw", R.string.tu_syncdraw),
                Flag("check_cmd_buffer_status", R.string.tu_check_cmd_buffer_status),
            )),
        Group(R.string.tu_group_logs_and_dumps, listOf(
                Flag("startup", R.string.tu_startup),
                Flag("perf", R.string.tu_perf),
                Flag("perfc", R.string.tu_perfc),
                Flag("perfcraw", R.string.tu_perfcraw),
                Flag("nir", R.string.tu_nir),
                Flag("dumpas", R.string.tu_dumpas),
                Flag("layout", R.string.tu_layout),
                Flag("bos", R.string.tu_bos),
                Flag("log_skip_gmem_ops", R.string.tu_log_skip_gmem_ops),
                Flag("rd", R.string.tu_rd),
                Flag("comm", R.string.tu_comm),
            )),
        // No longer in Mesa main's tu_debug_options[]: only Turnip builds on an older Mesa base / forks read them.
        Group(R.string.tu_group_old_turnip_builds, listOf(
                Flag("noconform", R.string.tu_noconform),
                Flag("deck_emu", R.string.tu_deck_emu),
            )),
    )

    val ALL: List<Flag> = GROUPS.flatMap { it.flags }

    /**
     * TU_AUTOTUNE_ALGO values (tu_autotune::get_env_config in src/freedreno/vulkan/tu_autotune.cc): how Turnip picks
     * sysmem vs GMEM (tiled) rendering per render pass. "" = unset (driver default = bandwidth). Older Turnip builds
     * without the variable ignore it; unknown values make Turnip warn and keep its default.
     */
    val AUTOTUNE_ALGOS: List<Flag> = listOf(
        Flag("", R.string.tu_autotune_default),
        Flag("bandwidth", R.string.tu_autotune_bandwidth),
        Flag("profiled", R.string.tu_autotune_profiled),
        Flag("profiled_imm", R.string.tu_autotune_profiled_imm),
        Flag("prefer_sysmem", R.string.tu_autotune_prefer_sysmem),
        Flag("prefer_gmem", R.string.tu_autotune_prefer_gmem),
    )

    fun autotuneLabel(value: String): String =
        AUTOTUNE_ALGOS.firstOrNull { it.name == value }?.let { if (it.name.isEmpty()) "default" else it.name } ?: value

    /**
     * IR3_SHADER_DEBUG values (shader_debug_options in src/freedreno/ir3/ir3_compiler.c) worth an A/B test. Unknown
     * names are ignored by Mesa. A non-empty value makes the runtime use its own pipeline cache file (cold compile on
     * the first launch), so binaries built without the flag are not reused. 0.5.26 also had "spillall": one frame took
     * 1.2 s with it (RE Village did not get to its menu), so it tested nothing; a saved one is dropped at the load.
     */
    val IR3_DEBUG_OPTIONS: List<Flag> = listOf(
        Flag("", R.string.ir3_default),
        Flag("nopreamble", R.string.ir3_nopreamble),
        Flag("noearlypreamble", R.string.ir3_noearlypreamble),
        // BioSensor MK-V (a Turnip on which RE Village's new game is said not to crash) carries an
        // alias_tex_no_gpr_reuse quirk that no other Turnip build has; this is Mesa's own way to keep alias.tex out.
        // PS_Forward (RE Village's suspect): 472 alias.tex -> 0, 8679 -> 8505 instructions, no spills (PC check).
        Flag("noaliastex", R.string.ir3_noaliastex),
        Flag("nodescprefetch", R.string.ir3_nodescprefetch),
        Flag("fullsync", R.string.ir3_fullsync),
        Flag("fullnop", R.string.ir3_fullnop),
    )

    fun ir3DebugLabel(value: String): String =
        IR3_DEBUG_OPTIONS.firstOrNull { it.name == value }
            ?.let { if (it.name.isEmpty()) str(R.string.not_set) else it.name } ?: value

    fun parse(value: String): Set<String> =
        value.split(',').map { it.trim() }.filter { it.isNotEmpty() }.toSet()

    /** Joins checked flags (table order) and free-form extra flags into the TU_DEBUG value. */
    fun join(checked: Set<String>, extra: String): String {
        val known = ALL.map { it.name }.filter { it in checked }
        val extras = parse(extra).filter { it !in known }
        return (known + extras).joinToString(",")
    }
}
