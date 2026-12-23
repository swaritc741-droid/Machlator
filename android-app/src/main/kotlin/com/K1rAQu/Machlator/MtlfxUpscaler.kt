package com.K1rAQu.Machlator

/**
 * What runs the game's own MetalFX upscaler (its "MetalFX" resolution scaling): the player's choice, FSR 3.1 unless
 * another one was saved. The ids are the runtime's (set_mtlfx_upscaler in metal_api.hpp) and what is stored; the order
 * the choices are shown in is [choices]. Android-free: tests/test_overlay runs it on a PC.
 */
object MtlfxUpscaler {
    /** Snapdragon Game Super Resolution 2 (Qualcomm). */
    const val SGSR2 = 1
    /** AMD FidelityFX Super Resolution 3.1. */
    const val FSR3 = 2
    /** FSR 3.1 followed by the port's INT8 network: no longer offered, a stored one runs as FSR 3.1. */
    const val FSR4 = 3
    /** AMD's FSR 4.1.2 INT8 network (runtime/graphics/fsr4lite), on the GPU. */
    const val FSR4_LITE = 5
    /** The same with its network on the phone's NPU: needs the files of [NpuFiles], runs on the GPU without them. */
    const val FSR4_LITE_NPU = 6
    /**
     * Off: no temporal upscaler. The game still draws at its lower render size and asks for a bigger picture, so the
     * runtime enlarges each frame on its own in one light pass (kImplOff): no history, no ghosting, a softer picture.
     */
    const val OFF = 7

    /** The ids in the order they are offered. Where the Lite's network runs is a switch below them. */
    fun choices(): List<Int> = listOf(FSR3, SGSR2, FSR4_LITE, OFF)

    fun isLite(id: Int): Boolean = id == FSR4_LITE || id == FSR4_LITE_NPU

    /** The place of a chosen id in [choices]. */
    fun indexIn(choices: List<Int>, id: Int): Int = choices.indexOf(if (isLite(id)) FSR4_LITE else id).coerceAtLeast(0)

    fun label(id: Int): String = when (id) {
        SGSR2 -> "SGSR 2"
        FSR3 -> "FSR 3.1"
        FSR4 -> "FSR 4"
        FSR4_LITE -> "FSR 4 Lite"
        FSR4_LITE_NPU -> "FSR 4 Lite (NPU)"
        OFF -> str(R.string.off_2)
        // No choice: the runtime's own simple passes, when neither FSR 3.1 nor SGSR 2 can run for the game's scaler.
        else -> str(R.string.a_simple_upscaler)
    }

    /**
     * A stored value: nothing, or an id that is no longer offered (0 was the port's own upscaler, 3 the old FSR 4 with
     * the port's network), means FSR 3.1.
     */
    fun stored(value: Int?): Int = if (value != null && (value == SGSR2 || value == FSR3 || isLite(value) || value == OFF)) value else FSR3

    /** The one that runs for a stored choice (an old FSR 4 that was kept in memory runs as FSR 3.1). */
    fun inUse(saved: Int): Int = if (saved == FSR4) FSR3 else saved

    // What FSR 4 Lite does (MachlatorJni.nativeGetFsr4Lite, kLite* in metal_api.hpp).
    const val LITE_OFF = 0
    const val LITE_GPU = 1
    const val LITE_NPU = 2
    const val LITE_BUILDING = 3
    const val LITE_FAILED = 4

    /**
     * One line about a running FSR 4 Lite: where its network runs and what it costs, or why FSR 3.1 stands in for it.
     * [text] is the runtime's: why it cannot run, or what the NPU does ("compiling", "standby", "ready" or a fault).
     */
    fun liteLine(state: Int, gpuUs: Int, npuUs: Int, text: String, wantsNpu: Boolean): String {
        fun ms(us: Int) = String.format(java.util.Locale.US, "%.1f ", us / 1000.0) + str(R.string.ms_2)
        val gpu = if (gpuUs > 0) "GPU ${ms(gpuUs)}" else "GPU"
        return when (state) {
            LITE_GPU -> gpu + when {
                !wantsNpu -> ""
                text == "compiling" || text == "standby" || text == "ready" ->
                    str(R.string.the_npu_is_being_prepared)
                else -> str(R.string.no_npu) + text
            }
            LITE_NPU -> gpu + " + " + if (npuUs > 0) "NPU ${ms(npuUs)}" else "NPU"
            LITE_BUILDING -> str(R.string.being_prepared_fsr_3_1_meanwhile)
            LITE_FAILED -> str(R.string.not_possible_fsr_3_1_runs) + text
            else -> str(R.string.waiting_for_the_game_s_metalfx)
        }
    }
}
