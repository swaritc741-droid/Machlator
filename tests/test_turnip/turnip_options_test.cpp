#include "../../runtime/game/turnip_options.hpp"

#include <cassert>
#include <cstdlib>
#include <cstdio>

int main() {
    using machlator::game::turnip_options;
    unsetenv("TU_DEBUG");
    unsetenv("TU_AUTOTUNE_ALGO");
    unsetenv("IR3_SHADER_DEBUG");
    auto options_for = [](std::string_view flags, std::string_view algo, bool choice) {
        return turnip_options(flags, algo, "", true, choice);
    };
    const auto fallback = options_for("", "", false);
    assert(fallback.forced_by_runtime && !fallback.trace_passes && fallback.debug == "sysmem");
    assert(options_for("", "", true).debug.empty());
    assert(options_for("perf", "", false).debug == "perf,sysmem");
    assert(options_for("gmem_warmup", "", false).debug == "gmem_warmup,sysmem");
    assert(!options_for("perfc,perfcraw", "", false).trace_passes);
    for (auto algo : {"bandwidth", "profiled", "profiled_imm", "prefer_gmem", "prefer_sysmem"}) {
        const auto automatic = options_for("", algo, false);
        assert(!automatic.forced_by_runtime && automatic.debug.empty());
        const auto trace = options_for("perf", algo, false);
        assert(trace.trace_passes && trace.debug == "perf" && !trace.forced_by_runtime);
        for (auto forced : {"gmem", "sysmem", "perf,gmem", "perfc:sysmem", "gmem perf", ",,sysmem,"}) {
            const auto options = options_for(forced, algo, false);
            assert(!options.forced_by_runtime && options.debug == forced);
            assert(options_for(forced, "", false).debug == forced);
        }
    }
    assert(turnip_options("", "", "", false, false).debug.empty());
    setenv("TU_DEBUG", "perf,gmem", 1);
    setenv("TU_AUTOTUNE_ALGO", "profiled", 1);
    setenv("IR3_SHADER_DEBUG", "thread64", 1);
    const auto env = options_for("", "", false);
    assert(env.trace_passes && env.debug == "perf,gmem" && env.autotune == "profiled" && env.ir3 == "thread64");
    const auto fields = turnip_options("sysmem", "bandwidth", "nopreamble", true, false);
    assert(!fields.trace_passes && fields.debug == "sysmem" && fields.autotune == "bandwidth" && fields.ir3 == "nopreamble");
    const auto system = turnip_options("", "", "", false, false);
    assert(system.debug.empty() && system.autotune.empty() && system.ir3.empty());
    unsetenv("TU_DEBUG");
    assert(options_for("", "", false).debug.empty());
    setenv("MACHLATOR_TURNIP_NOPREAMBLE", "1", 1);
    assert(options_for("", "", false).ir3 == "thread64");
    assert(turnip_options("", "", "nofp16", true, false).ir3 == "nofp16");
    unsetenv("IR3_SHADER_DEBUG");
    assert(options_for("", "", false).ir3 == "nopreamble");
    assert(turnip_options("", "", "", false, false).ir3.empty());
    setenv("MACHLATOR_TURNIP_NOPREAMBLE", "0", 1);
    assert(options_for("", "", false).ir3.empty());
    std::puts("Turnip mode and profiling checks passed.");
}
