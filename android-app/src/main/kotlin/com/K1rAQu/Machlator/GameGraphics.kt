package com.K1rAQu.Machlator

/**
 * The game's own graphics switches, grouped into presets that run from "off" to "ultra".
 *
 * Every switch is one of the engine's config variables (group + name, listed from the binary by tools/cvar_scan.py);
 * the runtime finds it in the game's registry and writes its value while the game runs
 * (MachlatorJni.nativeGameVarSet). The last level of every group is always "ultra": no override at all, the game
 * decides. A lower level overrides the variables it names and gives the rest of the group back to the game.
 *
 * After the user tried everything on the phone (0.1.109-0.1.120) only shadows, anti-aliasing and the population
 * slider were kept. Fog, lighting, reflections, post-processing and world detail came back in 0.1.127 at their
 * request, this time with levels cut by measurement: every group and the single fog / lighting variables were
 * switched off for 20 s each in a still city scene (1280x720, system driver, GPU 61 ms per frame; the table is in
 * docs/game-cvars.md). The milliseconds in the hints are from that one scene. Any other variable can still be tried
 * through the runtime's command file.
 */
object GameGraphics {
    const val BOOL = 1
    const val FLOAT = 3
    /** The game profiles that have groups here (GameProfiles.hasGraphicsGroups). */
    const val PROFILE_CP2077 = GameProfiles.CP2077
    const val PROFILE_PALWORLD = GameProfiles.PALWORLD
    const val PROFILE_POE2 = GameProfiles.POE2
    const val PROFILE_ACSHADOWS = GameProfiles.ACSHADOWS
    const val PROFILE_DEATHSTRANDING = GameProfiles.DEATHSTRANDING
    private const val FT = "Developer/FeatureToggles"
    private const val SH = "Rendering/Shadows"

    /** One override: [mode] 0 = [value] itself, 1 = the game's own value multiplied by [value]. */
    class Op(val group: String, val name: String, val type: Int, val mode: Int, val value: Float)

    /**
     * One level of a group. [key] (the English label) is what LiveSettings saves, so a saved choice survives a change
     * of the interface language; its Russian label is also accepted when read back (builds before 0.1.207 saved the
     * Russian one). [labelId] / [hintId]: R.string texts (gfx_level_*, gfx_hint_*).
     */
    class Level(val key: String, private val labelId: Int, private val hintId: Int, val ops: List<Op>) {
        val label: String get() = str(labelId)
        val hint: String get() = str(hintId)
        fun matches(saved: String): Boolean = saved == key || saved == L10n.textIn(L10n.RU, labelId)
    }

    /** [atStart]: the game's profile applies it before the program runs ([startVars]), so a change needs a new start. */
    class Group(val id: String, private val titleId: Int, val levels: List<Level>, val profile: String = PROFILE_CP2077, val atStart: Boolean = false) {
        val title: String get() = str(titleId)
        val ultra: Int get() = levels.lastIndex
        /** Every variable some level of the group touches. */
        val vars: List<Op> by lazy { levels.flatMap { it.ops }.distinctBy { it.group + "/" + it.name } }
    }

    private fun off(vararg names: String) = names.map { Op(FT, it, BOOL, 0, 0f) }
    private fun on(vararg names: String) = names.map { Op(FT, it, BOOL, 0, 1f) }
    private fun scale(group: String, factor: Float, vararg names: String) = names.map { Op(group, it, FLOAT, 1, factor) }
    private fun mipBias(bias: Float) = listOf(
        Op("Editor/MipBias", "EnableCustomMipBias", BOOL, 0, 1f),
        Op("Editor/MipBias", "ForceCustomMipBias", FLOAT, 0, bias),
    )

    private val cascadeRanges = arrayOf(
        "CascadeRange0", "CascadeRange1", "CascadeRange2", "CascadeRange3",
        "CascadeRangeAtNight0", "CascadeRangeAtNight1", "CascadeRangeAtNight2", "CascadeRangeAtNight3",
    )
    private val cascadeMeshSizes = arrayOf(
        "CascadesHeuristicMinMeshSizeInCascade0", "CascadesHeuristicMinMeshSizeInCascade1",
        "CascadesHeuristicMinMeshSizeInCascade2", "CascadesHeuristicMinMeshSizeInCascade3",
    )
    private val ULTRA = Level("ULTRA", R.string.gfx_level_ultra, R.string.gfx_hint_as_the_game_set_it, emptyList())

    val groups: List<Group> = listOf(
        Group("shadows", R.string.gfx_group_shadows, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_shadows_sun_lamps_distant_contact, off("CascadeShadows", "LocalShadows", "DistantShadows", "ContactShadows")),
            Level("LOW", R.string.gfx_level_low, R.string.gfx_hint_sun_only_cascades_half_as_far, off("LocalShadows", "DistantShadows", "ContactShadows") + on("MacUseUnfilteredShadows") +
                    scale(SH, 0.5f, *cascadeRanges) + scale(SH, 3f, *cascadeMeshSizes)),
            Level("MEDIUM", R.string.gfx_level_medium, R.string.gfx_hint_sun_and_lamps_cascades_at_3, off("DistantShadows", "ContactShadows") +
                    scale(SH, 0.75f, *cascadeRanges) + scale(SH, 2f, *cascadeMeshSizes)),
            Level("HIGH", R.string.gfx_level_high, R.string.gfx_hint_everything_but_contact_shadows, off("ContactShadows")),
            ULTRA,
        )),
        // The game's variables hold one anti-aliasing switch (TAA): the binary has an FXAA render node
        // (CRenderNode_ApplyFXAA) but no variable that selects it. The middle level drops the game's sharpening pass
        // (CAS) that follows TAA. It was removed in 0.1.111 because it made no visible difference on the phone, and
        // came back at the user's request once the passes were measured (docs/optimization-audit-3.md): the CAS
        // dispatch costs about 0.3 ms of GPU time per frame at 720p, the TAA pass about 0.4 ms. Both flags are read
        // every frame by the function that builds the frame's feature mask (docs/game-cvars.md), so a write while
        // the game runs takes effect.
        Group("aa", R.string.gfx_group_aa, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_taa_and_no_sharpening_fastest, off("Antialiasing", "ConstrastAdaptiveSharpening")),
            Level("TAA NO CAS", R.string.gfx_level_taa_no_cas, R.string.gfx_hint_taa_without_the_game_s_sharpening, off("ConstrastAdaptiveSharpening")),
            Level("TAA", R.string.gfx_level_taa, R.string.gfx_hint_the_game_s_temporal_anti_aliasing, emptyList()),
        )),
        // The groups below are ordered by what switching them off saved in the measured scene.
        Group("fog", R.string.gfx_group_fog, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_fog_or_clouds_at_all, off("VolumetricFog", "DistantVolFog", "VolumetricClouds", "DistantFog")),
            Level("LOW", R.string.gfx_level_low, R.string.gfx_hint_only_the_simple_distant_fog_it, off("VolumetricFog", "DistantVolFog", "VolumetricClouds")),
            Level("MEDIUM", R.string.gfx_level_medium, R.string.gfx_hint_no_volumetric_fog_clouds_stay_about, off("VolumetricFog")),
            ULTRA,
        )),
        Group("lighting", R.string.gfx_group_lighting, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_ambient_occlusion_and_no_bounced, off("SSAO", "DistantGI", "GlobalIllumination")),
            Level("LOW", R.string.gfx_level_low, R.string.gfx_hint_no_ambient_occlusion_ssao_and_no, off("SSAO", "DistantGI")),
            Level("MEDIUM", R.string.gfx_level_medium, R.string.gfx_hint_no_ambient_occlusion_ssao_about_2, off("SSAO")),
            ULTRA,
        )),
        Group("post", R.string.gfx_group_post, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_bloom_blur_flares_grain_or, off("Bloom", "DepthOfField", "MotionBlur", "ChromaticAberration", "FilmGrain", "Vignette",
                    "ImageBasedFlares", "Distortion", "ScreenSpaceHeatHaze", "ScreenSpaceRain")),
            ULTRA,
        )),
        Group("reflections", R.string.gfx_group_reflections, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_screen_space_reflections_about_1, off("ScreenSpaceReflection", "ScreenSpacePlanarReflection")),
            ULTRA,
        )),
        // Texture mip bias of the frame (docs/game-cvars.md, function 0x1046271ac): with the game's upscaler on it is
        // log2(render width / output width) - 1, clamped to [-3, 0], e.g. -2 with FSR "Performance": textures are
        // read from finer mips than the output resolution needs, one level finer even than the output's own. With
        // Editor/MipBias/EnableCustomMipBias the frame uses ForceCustomMipBias instead (read every frame, so the
        // level applies live). Coarser mips mean fewer texture bytes read per pixel and better cache hits; on a phone
        // screen the difference in sharpness is small. Unmeasured (2026-12-04): fps / picture to be checked.
        Group("mipbias", R.string.gfx_group_mipbias, listOf(
            Level("+1", R.string.gfx_level_plus_1, R.string.gfx_hint_textures_one_mip_level_coarser_than, mipBias(1f)),
            Level("+0.5", R.string.gfx_level_plus_0_5, R.string.gfx_hint_half_a_mip_level_coarser_a, mipBias(0.5f)),
            Level("0", R.string.gfx_level_t_0, R.string.gfx_hint_mips_that_fit_the_screen_without, mipBias(0f)),
            Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_as_the_game_set_it, emptyList()),
        )),
        Group("world", R.string.gfx_group_world, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_hair_decals_or_weather_about, off("Hair", "DynamicDecals", "RainMap", "Weather", "RuntimeTangentUpdate")),
            ULTRA,
        )),
    ) + palworldGroups() + poe2Groups() + acShadowsGroups() + deathStrandingGroups()

    /** The groups of one game: only they are shown and applied while it runs. */
    fun groupsFor(profileId: String): List<Group> = groups.filter { it.profile == profileId }

    fun group(id: String): Group? = groups.firstOrNull { it.id == id }

    // ---- Palworld (user, 2026-12-10: view distance and LOD levels that change while the game runs) -----------------
    // Unreal console variables, sent by the profile through the game's own console command function (group "ue":
    // the variable's name, the value itself), and the profile's cap on the loading range of the far world pieces
    // (group "pal", "far_range_cm"; 0 = the game's own ranges). The engine has no "back to the game's value" for a
    // console variable, so every level names its values and the last level, "GAME", sends nothing: chosen at start
    // the game keeps its own values; chosen in the middle of a run it takes effect at the next start (the far pieces
    // are the exception: their cap is lifted at once).
    private fun ue(name: String, value: Float) = Op("ue", name, FLOAT, 0, value)
    private fun farRange(km: Int) = listOf(Op("pal", "far_range_cm", FLOAT, 0, km * 100000f))
    // A getter: `groups` above is built before the properties declared here get their values.
    private val PAL_GAME get() = Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_as_the_game_set_it_after, emptyList())

    private fun palworldGroups(): List<Group> = listOf(
        Group("pal_view", R.string.gfx_group_pal_view, listOf(
            Level("30 %", R.string.gfx_level_t_30_percent, R.string.gfx_hint_objects_disappear_at_30_of_their, listOf(ue("r.ViewDistanceScale", 0.3f))),
            Level("50 %", R.string.gfx_level_t_50_percent, R.string.gfx_hint_objects_disappear_at_half_their_distance, listOf(ue("r.ViewDistanceScale", 0.5f))),
            Level("65 %", R.string.gfx_level_t_65_percent, R.string.gfx_hint_what_the_game_gives_handhelds, listOf(ue("r.ViewDistanceScale", 0.65f))),
            Level("80 %", R.string.gfx_level_t_80_percent, R.string.gfx_hint_a_little_closer_than_full, listOf(ue("r.ViewDistanceScale", 0.8f))),
            Level("100 %", R.string.gfx_level_t_100_percent, R.string.gfx_hint_full_distance, listOf(ue("r.ViewDistanceScale", 1f))),
            PAL_GAME,
        ), profile = PROFILE_PALWORLD),
        Group("pal_far", R.string.gfx_group_pal_far, listOf(
            Level("1 KM", R.string.gfx_level_t_1_km, R.string.gfx_hint_far_rocks_towers_and_islands_load, farRange(1)),
            Level("2 KM", R.string.gfx_level_t_2_km, R.string.gfx_hint_within_2_km, farRange(2)),
            Level("4 KM", R.string.gfx_level_t_4_km, R.string.gfx_hint_within_4_km, farRange(4)),
            Level("8 KM", R.string.gfx_level_t_8_km, R.string.gfx_hint_within_8_km, farRange(8)),
            Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_as_the_game_set_it_up, listOf(Op("pal", "far_range_cm", FLOAT, 0, 0f))),
        ), profile = PROFILE_PALWORLD),
        Group("pal_lod", R.string.gfx_group_pal_lod, listOf(
            Level("LOWEST", R.string.gfx_level_lowest, R.string.gfx_hint_simple_models_four_times_closer_characters, listOf(ue("r.StaticMeshLODDistanceScale", 4f), ue("r.SkeletalMeshLODBias", 1f))),
            Level("LOW", R.string.gfx_level_low, R.string.gfx_hint_simple_models_twice_closer_what_the, listOf(ue("r.StaticMeshLODDistanceScale", 2f), ue("r.SkeletalMeshLODBias", 0f))),
            Level("MEDIUM", R.string.gfx_level_medium, R.string.gfx_hint_simple_models_one_and_a_half, listOf(ue("r.StaticMeshLODDistanceScale", 1.5f), ue("r.SkeletalMeshLODBias", 0f))),
            Level("FULL", R.string.gfx_level_full, R.string.gfx_hint_the_models_own_distances, listOf(ue("r.StaticMeshLODDistanceScale", 1f), ue("r.SkeletalMeshLODBias", 0f))),
            PAL_GAME,
        ), profile = PROFILE_PALWORLD),
        Group("pal_foliage", R.string.gfx_group_pal_foliage, listOf(
            Level("LOWEST", R.string.gfx_level_lowest, R.string.gfx_hint_grass_and_bushes_simplify_at_40, listOf(ue("foliage.LODDistanceScale", 0.4f), ue("foliage.MinimumScreenSize", 0.2f))),
            Level("LOW", R.string.gfx_level_low, R.string.gfx_hint_t_60_of_the_distance_small_plants, listOf(ue("foliage.LODDistanceScale", 0.6f), ue("foliage.MinimumScreenSize", 0.1f))),
            Level("MEDIUM", R.string.gfx_level_medium, R.string.gfx_hint_t_80_of_the_distance, listOf(ue("foliage.LODDistanceScale", 0.8f), ue("foliage.MinimumScreenSize", 0.02f))),
            Level("FULL", R.string.gfx_level_full, R.string.gfx_hint_full_distance_every_plant_drawn, listOf(ue("foliage.LODDistanceScale", 1f), ue("foliage.MinimumScreenSize", 0.000005f))),
            PAL_GAME,
        ), profile = PROFILE_PALWORLD),
    )

    // ---- Path of Exile 2 (owner, 2026-12-22: "no way to switch the shadows off") ----------------------------------------
    // Its own menu ends at shadows "Low", and a phone still draws 24 million indices a frame, three quarters of them in
    // four plants that are drawn three times: before the picture for its depth, into the shadow map, into the picture.
    // These are not variables of the game: the runtime leaves the draws out (runtime/graphics/metal/
    // metal_runtime_scene_detail.hpp; group "scene", "shadows" 0 - 4 and "plants" 1 - 4 quarters), so they apply at once.
    private fun scene(name: String, value: Int) = listOf(Op("scene", name, FLOAT, 0, value.toFloat()))

    private fun poe2Groups(): List<Group> = listOf(
        Group("poe2_shadows", R.string.gfx_group_shadows, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_nothing_casts_a_shadow, scene("shadows", 0)),
            Level("MOVING", R.string.gfx_level_moving, R.string.gfx_hint_only_heroes_and_monsters, scene("shadows", 1)),
            Level("NO PLANTS", R.string.gfx_level_no_plants, R.string.gfx_hint_grass_bushes_and_trees_cast, scene("shadows", 2)),
            Level("THIN PLANTS", R.string.gfx_level_thin_plants, R.string.gfx_hint_plants_cast_a_thinner_shadow, scene("shadows", 3)),
            Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_as_the_game_set_it, emptyList()),
        ), profile = PROFILE_POE2),
        Group("poe2_plants", R.string.gfx_group_plants, listOf(
            Level("25 %", R.string.gfx_level_t_25_percent, R.string.gfx_hint_a_quarter_of_the_leaves, scene("plants", 1)),
            Level("50 %", R.string.gfx_level_t_50_percent, R.string.gfx_hint_half_of_the_leaves, scene("plants", 2)),
            Level("75 %", R.string.gfx_level_t_75_percent, R.string.gfx_hint_three_quarters_of_the_leaves, scene("plants", 3)),
            Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_as_the_game_set_it, emptyList()),
        ), profile = PROFILE_POE2),
        // runtime/profiles/pathofexile/poe_weather_find.hpp
        Group("poe2_weather", R.string.gfx_group_weather, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_no_weather_around_the_hero, listOf(Op("start", "weather", BOOL, 0, 0f))),
            Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_weather_as_the_game_set_it, emptyList()),
        ), profile = PROFILE_POE2, atStart = true),
    )

    // ---- Assassin's Creed Shadows (owner, 2026-12-26) -------------------------------------------------------------------
    // Its ground is the dearest thing the graphics chip draws there, at any picture size: "ground" is the most parts the edge
    // of a piece of it is cut into (runtime/profiles/acshadows; the game asks for up to 8).
    private fun acShadowsGroups(): List<Group> = listOf(
        Group("acs_ground", R.string.gfx_group_ground, listOf(
            Level("SIMPLER", R.string.gfx_level_simpler, R.string.gfx_hint_ground_half_as_finely, listOf(Op("start", "ground", FLOAT, 0, 4f))),
            Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_weather_as_the_game_set_it, emptyList()),
        ), profile = PROFILE_ACSHADOWS, atStart = true),
    )

    // ---- Death Stranding (owner, 2026-12-26) ----------------------------------------------------------------------------
    // The game asks for anisotropic filtering of up to 4x and has no setting for it. The runtime holds its samplers back
    // (runtime/graphics/metal/metal_runtime_sampler_limit.hpp), at once and in the middle of the game.
    private fun deathStrandingGroups(): List<Group> = listOf(
        Group("ds_aniso", R.string.gfx_group_aniso, listOf(
            Level("OFF", R.string.gfx_level_off, R.string.gfx_hint_aniso_off, scene("anisotropy", 1)),
            Level("2X", R.string.gfx_level_t_2x, R.string.gfx_hint_aniso_2x, scene("anisotropy", 2)),
            Level("GAME", R.string.gfx_level_game, R.string.gfx_hint_aniso_game, emptyList()),
        ), profile = PROFILE_DEATHSTRANDING),
    )

    // ---- population: a slider instead of an on / off group --------------------------------------------------

    /**
     * Crowd and traffic at [percent] of what the game spawns (LiveSettings.population). 0 switches pedestrians and
     * vehicles off outright; 100 gives everything back to the game. In between the two variables that look like
     * amounts are scaled: the share of parked cars (0.8 in the game) and SpawnLimit (1 in the game). What SpawnLimit
     * does in this build has not been established, so the in-between positions are an experiment.
     */
    fun applyPopulation(percent: Int): Boolean {
        if (!MachlatorJni.nativeGameVarsReady()) return false
        val p = percent.coerceIn(0, 100)
        fun toggle(name: String, off: Boolean) {
            if (off) MachlatorJni.nativeGameVarSet("Crowd", name, BOOL, 0, 0f)
            else MachlatorJni.nativeGameVarReset("Crowd", name)
        }
        toggle("EnablePedestrians", p == 0)
        toggle("EnableVehicles", p == 0)
        for (name in listOf("BaseParkedCarProbability", "SpawnLimit")) {
            if (p == 100) MachlatorJni.nativeGameVarReset("Crowd", name)
            else MachlatorJni.nativeGameVarSet("Crowd", name, FLOAT, 1, p / 100f)
        }
        return true
    }

    /**
     * Makes [level] of [group] current in the running game. Returns the number of variables the game did not have
     * (0 = everything applied); -1 while the game has not created its config system yet.
     */
    fun apply(group: Group, level: Int): Int {
        if (group.atStart) return 0
        if (!MachlatorJni.nativeGameVarsReady()) return -1
        val lv = group.levels[level.coerceIn(0, group.ultra)]
        val wanted = lv.ops.associateBy { it.group + "/" + it.name }
        var missing = 0
        for (v in group.vars) {
            val op = wanted[v.group + "/" + v.name]
            if (op == null) MachlatorJni.nativeGameVarReset(v.group, v.name)
            else if (!MachlatorJni.nativeGameVarSet(op.group, op.name, op.type, op.mode, op.value)) missing++
        }
        return missing
    }

    /** The saved levels of the groups that apply at the start, "name=value name=value" (RunnerConfig::start_vars). */
    fun startVars(live: LiveSettings, profileId: String): String =
        groupsFor(profileId).filter { it.atStart }.flatMap { it.levels[live.gfxLevel(it)].ops }.joinToString(" ") { "${it.name}=${it.value.toInt()}" }

    /**
     * Applies the saved level of every group of the running game ([profileId]). False while the game is not ready
     * for it; true at once for a game without groups, or with none but those that apply at the start.
     */
    fun applyAll(live: LiveSettings, profileId: String): Boolean {
        val mine = groupsFor(profileId).filter { !it.atStart }
        if (mine.isEmpty()) return true
        if (!MachlatorJni.nativeGameVarsReady()) return false
        for (g in mine) {
            val level = live.gfxLevel(g)
            if (level != g.ultra) apply(g, level)
        }
        if (GameProfiles.hasPopulation(profileId) && live.population != 100) applyPopulation(live.population)
        return true
    }
}
