package com.K1rAQu.Machlator

/**
 * What the player is told when the phone's graphics driver lacks something the games cannot do without
 * (MachlatorJni.nativeGetGpuProblem). The numbers are those of GpuProblem and GpuAdvice in
 * runtime/graphics/vulkan/gpu_profile.hpp: the problem in the low byte, what may help above it.
 */
internal object GpuProblem {
    fun text(code: Int): String? {
        val problem = when (code and 0xff) {
            1 -> str(R.string.gpu_problem_no_device)
            2 -> str(R.string.gpu_problem_no_int64)
            3 -> str(R.string.gpu_problem_no_bindless)
            4 -> str(R.string.gpu_problem_old_vulkan)
            5 -> str(R.string.gpu_problem_no_window)
            else -> return null
        }
        val advice = when (code shr 8) {
            1 -> str(R.string.gpu_advice_turnip)
            2 -> str(R.string.gpu_advice_panvk)
            3 -> str(R.string.gpu_advice_other_build)
            4 -> str(R.string.gpu_advice_too_old)
            5 -> str(R.string.gpu_advice_noconform)
            else -> return problem
        }
        return "$problem $advice"
    }
}
