// The long-double math functions of Darwin's <math.h>, for register_darwin_symbols.
//
// On an arm64 Mac long double is double. On Android's aarch64 it is a 128-bit type, so the host's own *l functions
// cannot be registered: they would take and return twice the bytes the game passes. Every pointer here is to the double
// function instead; result types that are not floating point stay the function's own (ilogb's int, lrint's long, ...).
#pragma once

#include <cmath>

namespace machlator::darwin {

template <typename Reg>
void register_long_double_math(Reg&& reg) {
    reg("_acosl", static_cast<double (*)(double)>(&std::acos));
    reg("_asinl", static_cast<double (*)(double)>(&std::asin));
    reg("_atanl", static_cast<double (*)(double)>(&std::atan));
    reg("_atan2l", static_cast<double (*)(double, double)>(&std::atan2));
    reg("_cosl", static_cast<double (*)(double)>(&std::cos));
    reg("_sinl", static_cast<double (*)(double)>(&std::sin));
    reg("_tanl", static_cast<double (*)(double)>(&std::tan));
    reg("_acoshl", static_cast<double (*)(double)>(&std::acosh));
    reg("_asinhl", static_cast<double (*)(double)>(&std::asinh));
    reg("_atanhl", static_cast<double (*)(double)>(&std::atanh));
    reg("_coshl", static_cast<double (*)(double)>(&std::cosh));
    reg("_sinhl", static_cast<double (*)(double)>(&std::sinh));
    reg("_tanhl", static_cast<double (*)(double)>(&std::tanh));
    reg("_expl", static_cast<double (*)(double)>(&std::exp));
    reg("_exp2l", static_cast<double (*)(double)>(&std::exp2));
    reg("_expm1l", static_cast<double (*)(double)>(&std::expm1));
    reg("_logl", static_cast<double (*)(double)>(&std::log));
    reg("_log10l", static_cast<double (*)(double)>(&std::log10));
    reg("_log2l", static_cast<double (*)(double)>(&std::log2));
    reg("_log1pl", static_cast<double (*)(double)>(&std::log1p));
    reg("_logbl", static_cast<double (*)(double)>(&std::logb));
    reg("_modfl", static_cast<double (*)(double, double*)>(&std::modf));
    reg("_ldexpl", static_cast<double (*)(double, int)>(&std::ldexp));
    reg("_frexpl", static_cast<double (*)(double, int*)>(&std::frexp));
    reg("_ilogbl", static_cast<int (*)(double)>(&std::ilogb));
    reg("_scalbnl", static_cast<double (*)(double, int)>(&std::scalbn));
    reg("_scalblnl", static_cast<double (*)(double, long)>(&std::scalbln));
    reg("_fabsl", static_cast<double (*)(double)>(&std::fabs));
    reg("_cbrtl", static_cast<double (*)(double)>(&std::cbrt));
    reg("_hypotl", static_cast<double (*)(double, double)>(&std::hypot));
    reg("_powl", static_cast<double (*)(double, double)>(&std::pow));
    reg("_sqrtl", static_cast<double (*)(double)>(&std::sqrt));
    reg("_erfl", static_cast<double (*)(double)>(&std::erf));
    reg("_erfcl", static_cast<double (*)(double)>(&std::erfc));
    reg("_lgammal", static_cast<double (*)(double)>(&std::lgamma));
    reg("_tgammal", static_cast<double (*)(double)>(&std::tgamma));
    reg("_ceill", static_cast<double (*)(double)>(&std::ceil));
    reg("_floorl", static_cast<double (*)(double)>(&std::floor));
    reg("_nearbyintl", static_cast<double (*)(double)>(&std::nearbyint));
    reg("_rintl", static_cast<double (*)(double)>(&std::rint));
    reg("_lrintl", static_cast<long (*)(double)>(&std::lrint));
    reg("_llrintl", static_cast<long long (*)(double)>(&std::llrint));
    reg("_roundl", static_cast<double (*)(double)>(&std::round));
    reg("_lroundl", static_cast<long (*)(double)>(&std::lround));
    reg("_llroundl", static_cast<long long (*)(double)>(&std::llround));
    reg("_truncl", static_cast<double (*)(double)>(&std::trunc));
    reg("_fmodl", static_cast<double (*)(double, double)>(&std::fmod));
    reg("_remainderl", static_cast<double (*)(double, double)>(&std::remainder));
    reg("_remquol", static_cast<double (*)(double, double, int*)>(&std::remquo));
    reg("_copysignl", static_cast<double (*)(double, double)>(&std::copysign));
    reg("_nanl", static_cast<double (*)(const char*)>(&std::nan));
    reg("_nextafterl", static_cast<double (*)(double, double)>(&std::nextafter));
    reg("_nexttowardl", static_cast<double (*)(double, double)>(&std::nextafter));
    reg("_fdiml", static_cast<double (*)(double, double)>(&std::fdim));
    reg("_fmaxl", static_cast<double (*)(double, double)>(&std::fmax));
    reg("_fminl", static_cast<double (*)(double, double)>(&std::fmin));
    reg("_fmal", static_cast<double (*)(double, double, double)>(&std::fma));
}

}  // namespace machlator::darwin
