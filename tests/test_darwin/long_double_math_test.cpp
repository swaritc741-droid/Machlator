// runtime/darwin/long_double_math.hpp: every long-double name of Darwin's <math.h>, called through the registration
// table with the double signature an arm64 Mac gives it, against a Mac's own *l function.

#include "../../runtime/darwin/long_double_math.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <math.h>
#include <string>
#include <unordered_map>

namespace {

int g_checks = 0, g_failed = 0;
void check(bool ok, const char* what) {
    ++g_checks;
    if (!ok) {
        ++g_failed;
        std::printf("FAIL: %s\n", what);
    }
}

using ErasedFn = void (*)();
std::unordered_map<std::string, ErasedFn> g_registered;

template <typename R, typename... A>
R call(const char* name, A... args) {
    auto fn = reinterpret_cast<R (*)(A...)>(g_registered.at(name));
    return fn(args...);
}

uint64_t bits(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof(b));
    return b;
}

void check_double(const char* name, double got, long double mac_long) {
    const double mac = static_cast<double>(mac_long);
    ++g_checks;
    if (bits(got) != bits(mac)) {
        ++g_failed;
        std::printf("FAIL: %s: table %a (0x%016llx), Mac %a (0x%016llx)\n", name, got,
                    static_cast<unsigned long long>(bits(got)), mac, static_cast<unsigned long long>(bits(mac)));
    }
}

template <typename T>
void check_value(const char* name, T got, T mac, const char* what) {
    ++g_checks;
    if (got != mac) {
        ++g_failed;
        std::printf("FAIL: %s: %s: table %lld, Mac %lld\n", name, what, static_cast<long long>(got),
                    static_cast<long long>(mac));
    }
}

struct Unary {
    const char* name;
    long double (*mac)(long double);
    double x;
};
struct Binary {
    const char* name;
    long double (*mac)(long double, long double);
    double x, y;
};

const char* const kNames[] = {
    "_acosl", "_asinl", "_atanl", "_atan2l", "_cosl", "_sinl", "_tanl", "_acoshl", "_asinhl", "_atanhl",
    "_coshl", "_sinhl", "_tanhl", "_expl", "_exp2l", "_expm1l", "_logl", "_log10l", "_log2l", "_log1pl",
    "_logbl", "_modfl", "_ldexpl", "_frexpl", "_ilogbl", "_scalbnl", "_scalblnl", "_fabsl", "_cbrtl", "_hypotl",
    "_powl", "_sqrtl", "_erfl", "_erfcl", "_lgammal", "_tgammal", "_ceill", "_floorl", "_nearbyintl", "_rintl",
    "_lrintl", "_llrintl", "_roundl", "_lroundl", "_llroundl", "_truncl", "_fmodl", "_remainderl", "_remquol",
    "_copysignl", "_nanl", "_nextafterl", "_nexttowardl", "_fdiml", "_fmaxl", "_fminl", "_fmal",
};

}  // namespace

int main() {
    if (sizeof(long double) != sizeof(double)) {
        std::printf("this test compares with the Mac's own functions on arm64, where long double is double\n");
        return 2;
    }

    size_t registrations = 0;
    machlator::darwin::register_long_double_math([&](const char* name, auto fn) {
        ++registrations;
        g_registered[name] = reinterpret_cast<ErasedFn>(fn);
    });
    check(registrations == std::size(kNames), "the table has every name once");
    check(g_registered.size() == std::size(kNames), "the table has no duplicate or extra names");
    for (const char* name : kNames) {
        ++g_checks;
        if (!g_registered.count(name)) {
            ++g_failed;
            std::printf("FAIL: %s is not registered\n", name);
        }
    }
    if (g_failed) {
        std::printf("long_double_math: %d checks, %d failed\n", g_checks, g_failed);
        return 1;
    }

    // Values away from every fixed point: the old stub answered x itself, and each answer here differs from it.
    const Unary unary[] = {
        {"_acosl", &::acosl, 0.25},   {"_asinl", &::asinl, 0.25},   {"_atanl", &::atanl, 0.25},
        {"_cosl", &::cosl, 0.25},     {"_sinl", &::sinl, 0.25},     {"_tanl", &::tanl, 0.25},
        {"_acoshl", &::acoshl, 1.25}, {"_asinhl", &::asinhl, 0.25}, {"_atanhl", &::atanhl, 0.25},
        {"_coshl", &::coshl, 0.25},   {"_sinhl", &::sinhl, 0.25},   {"_tanhl", &::tanhl, 0.25},
        {"_expl", &::expl, 0.25},     {"_exp2l", &::exp2l, 0.25},   {"_expm1l", &::expm1l, 0.25},
        {"_logl", &::logl, 0.25},     {"_log10l", &::log10l, 0.25}, {"_log2l", &::log2l, 0.25},
        {"_log1pl", &::log1pl, 0.25}, {"_logbl", &::logbl, 0.25},   {"_fabsl", &::fabsl, -0.25},
        {"_cbrtl", &::cbrtl, 0.25},   {"_sqrtl", &::sqrtl, 0.25},   {"_erfl", &::erfl, 0.25},
        {"_erfcl", &::erfcl, 0.25},   {"_tgammal", &::tgammal, -0.5},
        {"_ceill", &::ceill, 0.25},   {"_floorl", &::floorl, 0.25}, {"_nearbyintl", &::nearbyintl, 0.75},
        {"_rintl", &::rintl, 0.75},   {"_roundl", &::roundl, 0.25}, {"_truncl", &::truncl, 0.75},
    };
    for (const Unary& u : unary) check_double(u.name, call<double, double>(u.name, u.x), u.mac(u.x));

    const Binary binary[] = {
        {"_atan2l", &::atan2l, 5.75, -2.0},     {"_hypotl", &::hypotl, 5.75, -2.0},
        {"_powl", &::powl, 5.75, -2.0},         {"_fmodl", &::fmodl, 5.75, -2.0},
        {"_remainderl", &::remainderl, 5.75, -2.0}, {"_copysignl", &::copysignl, 5.75, -2.0},
        {"_nextafterl", &::nextafterl, 5.75, -2.0}, {"_nexttowardl", &::nexttowardl, 5.75, -2.0},
        {"_fdiml", &::fdiml, 5.75, -2.0},           {"_fmaxl", &::fmaxl, 5.75, -2.0},
        {"_fminl", &::fminl, 5.75, -2.0},
    };
    for (const Binary& b : binary) check_double(b.name, call<double, double, double>(b.name, b.x, b.y), b.mac(b.x, b.y));
    check_double("_fmal", call<double, double, double, double>("_fmal", 5.75, -2.0, 0.25), ::fmal(5.75L, -2.0L, 0.25L));

    {
        double whole_got = 0;
        const double part_got = call<double, double, double*>("_modfl", -5.75, &whole_got);
        long double whole_mac = 0;
        const long double part_mac = ::modfl(-5.75L, &whole_mac);
        check_double("_modfl", part_got, part_mac);
        check_double("_modfl's whole", whole_got, whole_mac);
    }
    check_double("_ldexpl", call<double, double, int>("_ldexpl", 5.75, -2), ::ldexpl(5.75L, -2));
    {
        int exp_got = 0, exp_mac = 0;
        const double got = call<double, double, int*>("_frexpl", 5.75, &exp_got);
        const long double mac = ::frexpl(5.75L, &exp_mac);
        check_double("_frexpl", got, mac);
        check_value("_frexpl", exp_got, exp_mac, "exponent");
    }
    check_value("_ilogbl", call<int, double>("_ilogbl", 5.75), ::ilogbl(5.75L), "answer");
    check_double("_scalbnl", call<double, double, int>("_scalbnl", 5.75, -2), ::scalbnl(5.75L, -2));
    check_double("_scalblnl", call<double, double, long>("_scalblnl", 5.75, -2L), ::scalblnl(5.75L, -2L));
    check_value("_lrintl", call<long, double>("_lrintl", 5.75), ::lrintl(5.75L), "answer");
    check_value("_llrintl", call<long long, double>("_llrintl", 5.75), ::llrintl(5.75L), "answer");
    check_value("_lroundl", call<long, double>("_lroundl", 5.75), ::lroundl(5.75L), "answer");
    check_value("_llroundl", call<long long, double>("_llroundl", 5.75), ::llroundl(5.75L), "answer");
    {
        int quo_got = 0, quo_mac = 0;
        const double got = call<double, double, double, int*>("_remquol", 5.75, -2.0, &quo_got);
        const long double mac = ::remquol(5.75L, -2.0L, &quo_mac);
        check_double("_remquol", got, mac);
        check_value("_remquol", quo_got, quo_mac, "quotient");
    }
    {
        signgam = 0;
        const double got = call<double, double>("_lgammal", -0.5);
        const int sign_got = signgam;
        signgam = 0;
        const long double mac = ::lgammal(-0.5L);
        const int sign_mac = signgam;
        check_double("_lgammal", got, mac);
        check_value("_lgammal", sign_got, sign_mac, "signgam");
    }
    check_double("_nanl", call<double, const char*>("_nanl", "1234"), ::nanl("1234"));

    std::printf("long_double_math: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
