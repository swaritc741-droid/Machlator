// The GPU profile (runtime/graphics/vulkan/gpu_profile.hpp): vendor, architecture and driver from what a driver reports.
// The ids, names and version numbers are those of Mesa 26.2.4 (queried through its drm-shims) and of players' logs.

#include <cstdio>

#include "graphics/vulkan/gpu_profile.hpp"

using namespace machlator::gfx::vk;

namespace {
int g_checks = 0, g_failed = 0;
void check(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s\n", what.c_str());
}

GpuProfile of(uint32_t vendor, uint32_t device, uint32_t driver, const char* name, uint32_t version = 0,
              const char* info = "") {
    GpuFacts f;
    f.vendor_id = vendor;
    f.device_id = device;
    f.driver_id = driver;
    f.driver_version = version;
    f.device_name = name;
    f.driver_info = info;
    return make_gpu_profile(f);
}

constexpr uint32_t kQcom = 0x5143, kArm = 0x13B5;

void families() {
    const GpuProfile turnip = of(kQcom, 0x44050a31, 18, "Turnip Adreno (TM) 840");
    check(turnip.adreno() && turnip.turnip() && turnip.mesa() && !turnip.mali(), "Turnip on an Adreno");
    const GpuProfile qcom = of(kQcom, 0x43050a01, 8, "Adreno (TM) 740");
    check(qcom.adreno() && qcom.qualcomm_driver() && !qcom.mesa(), "Qualcomm's own driver");
    const GpuProfile arm = of(kArm, 0, 9, "Mali-G68");
    check(arm.mali() && arm.arm_driver() && !arm.mesa() && !arm.adreno(), "Arm's own driver");
    const GpuProfile panvk = of(kArm, 0, 20, "Mali-G615");
    check(panvk.mali() && panvk.panvk() && panvk.mesa(), "PanVK");
    const GpuProfile other = of(0x10005, 0x44030000, 13, "llvmpipe (LLVM 21.1.8, 256 bits)", 0x06800008, "Mesa 26.0.8");
    check(!other.mali() && !other.adreno() && other.driver == GpuDriver::kOther, "neither vendor");
    check(other.arch == GpuArch::kUnknown && other.arch_source == ArchSource::kNone && !other.version.known(),
          "another vendor's numbers are not read as an Adreno's");
}

void adreno_ids() {
    struct Row {
        uint32_t id;
        uint32_t model;
        GpuArch arch;
    };
    static constexpr Row kRows[] = {
        {0x060005ff, 605, GpuArch::kA6xxGen1},  {0x06010000, 610, GpuArch::kA6xxGen1},
        {0x060108ff, 618, GpuArch::kA6xxGen1},  {0x060200ff, 620, GpuArch::kA6xxGen1},
        {0x06020100, 621, GpuArch::kA6xxGen3},  {0x06020300, 623, GpuArch::kA6xxGen3},
        {0x060300ff, 630, GpuArch::kA6xxGen1},  {0x06040001, 640, GpuArch::kA6xxGen2},
        {0x06050002, 650, GpuArch::kA6xxGen3},  {0x060600ff, 660, GpuArch::kA6xxGen4},
        {0x06060201, 644, GpuArch::kA6xxGen4},  {0x06060300, 663, GpuArch::kA6xxGen4},
        {0x060800ff, 680, GpuArch::kA6xxGen2},  {0x06090000, 690, GpuArch::kA6xxGen4},
        {0x07002000, 702, GpuArch::kA702},      {0x07000400, 704, GpuArch::kA702},
        {0x07030001, 730, GpuArch::kA7xxGen1},  {0x07030002, 725, GpuArch::kA7xxGen1},
        {0x43020100, 722, GpuArch::kA7xxGen1},  {0x43030B00, 735, GpuArch::kA7xxGen2},
        {0x43050a01, 740, GpuArch::kA7xxGen2},  {0x43050b00, 740, GpuArch::kA7xxGen2},
        {0x43051401, 750, GpuArch::kA7xxGen3},  {0x44010000, 810, GpuArch::kA8xxGen1},
        {0x44010200, 812, GpuArch::kA8xxGen1},  {0x44030000, 825, GpuArch::kA8xxGen1},
        {0x44050000, 830, GpuArch::kA8xxGen1},  {0x44050001, 830, GpuArch::kA8xxGen1},
        {0x44030a00, 829, GpuArch::kA8xxGen2},  {0x44030a20, 829, GpuArch::kA8xxGen2},
        {0x44050a31, 840, GpuArch::kA8xxGen2},  {0x44041430, 845, GpuArch::kA8xxGen2},
        {0x44051431, 850, GpuArch::kA8xxGen2},
    };
    for (const Row& r : kRows) {
        // The id alone decides: no name, and a name that says something else.
        for (const char* name : {"", "Adreno (TM) 999"}) {
            const GpuProfile p = of(kQcom, r.id, 18, name);
            check(p.arch == r.arch && p.model == r.model && p.arch_source == ArchSource::kDeviceId,
                  "Adreno " + std::to_string(r.model) + " by its id");
            check(p.a6xx() + p.a7xx() + p.a8xx() == 1 && !p.mali_csf(), "one family: " + std::to_string(r.model));
            // The runtime's older test for Turnip's helper pixels, (deviceID & 0xff000000) == 0x44000000.
            check(p.a8xx() == ((r.id & 0xff000000u) == 0x44000000u), "a8xx as before: " + std::to_string(r.model));
        }
    }
    const GpuProfile l = of(kQcom, 0x06030500, 18, "Adreno642L");
    check(l.arch == GpuArch::kA6xxGen4 && l.model == 642, "642L: the generation by its id, the number by its name");
    check(of(kQcom, 0x06030500, 18, "Adreno 7c+ Gen 3").model == 0, "7c+ Gen 3 has no number");
    const GpuProfile x = of(kQcom, 0x43050c01, 18, "Adreno X1-85");
    check(x.arch == GpuArch::kA7xxGen2 && x.model == 0, "X1-85");
    check(of(kQcom, 0x43050a00, 18, "FDA32").arch == GpuArch::kA7xxGen2, "A32");
    check(of(kQcom, 0x44070041, 18, "Adreno (TM) X2-90").arch == GpuArch::kA8xxGen2, "X2-90");
}

void adreno_names() {
    // The id is not in the table: the name decides.
    for (const char* name : {"Adreno (TM) 710", "Adreno (TM) 720", "FD720", "Turnip Adreno (TM) 730"}) {
        const GpuProfile p = of(kQcom, 0x43990000, 8, name);
        check(p.arch == GpuArch::kA7xxGen1 && p.arch_source == ArchSource::kName, std::string("by name: ") + name);
    }
    check(of(kQcom, 0, 8, "Adreno (TM) 830").arch == GpuArch::kA8xxGen1, "830 with no id");
    // Neither known: the family only, the number of the name kept.
    const GpuProfile p = of(kQcom, 0x44990000, 18, "Adreno (TM) 899");
    check(p.arch == GpuArch::kA8xxOther && p.a8xx() && p.model == 899, "a newer a8xx");
    check(of(kQcom, 0x43990000, 18, "").arch == GpuArch::kA7xxOther, "a newer a7xx");
    check(of(kQcom, 0x06990000, 18, "").arch == GpuArch::kA6xxOther, "another a6xx");
    check(of(kQcom, 0x07000900, 18, "").arch == GpuArch::kA702, "core 7 with major 0 is the 702's kind");
    check(of(kQcom, 0x07990000, 18, "").arch == GpuArch::kA7xxOther, "core 7 otherwise");
    const GpuProfile nine = of(kQcom, 0x45010000, 18, "Adreno (TM) 910");
    check(nine.arch == GpuArch::kUnknown && nine.arch_source == ArchSource::kNone && nine.model == 910 && !nine.a8xx(),
          "a family nobody knows stays unknown");
    check(of(kQcom, 0, 8, "").arch == GpuArch::kUnknown, "nothing reported");
    check(of(kQcom, 0, 8, "Adreno (TM) ").model == 0, "a name that ends early");
    check(of(kQcom, 0, 8, "Adreno (TM) 99999999999").arch == GpuArch::kUnknown, "a number that is too long");
    check(of(kQcom, 0x05040002, 8, "Adreno (TM) 540").arch == GpuArch::kUnknown, "a5xx is not told apart");
}

void mali() {
    struct Row {
        uint32_t id;
        const char* name;
        uint32_t model;
        GpuArch arch;
    };
    static constexpr Row kRows[] = {
        {0x60000000, "Mali-G71 MC4", 71, GpuArch::kBifrostV6},    {0x62210010, "Mali-G72 MC3", 72, GpuArch::kBifrostV6},
        {0x72110000, "Mali-G76", 76, GpuArch::kBifrostV7},        {0x74021000, "Mali-G52 r1 MC4", 52, GpuArch::kBifrostV7},
        {0x90930010, "Mali-G57 MC2", 57, GpuArch::kValhallV9},    {0x92041010, "Mali-G68 MC4", 68, GpuArch::kValhallV9},
        {0x90800011, "Mali-G77 MC9", 77, GpuArch::kValhallV9},    {0xa8670000, "Mali-G610 MC4", 610, GpuArch::kValhallV10},
        {0xb8a31030, "Mali-G615 MC6", 615, GpuArch::kValhallV11}, {0xc8700000, "Immortalis-G720", 720, GpuArch::kFifthGenV12},
        {0xd8300015, "Mali-G725 MC4", 725, GpuArch::kFifthGenV13}, {0xe8000000, "Mali-G1-Ultra MC4", 1, GpuArch::kFifthGenV14},
    };
    for (const Row& r : kRows) {
        for (const uint32_t driver : {9u, 20u}) {
            const GpuProfile p = of(kArm, r.id, driver, r.name);
            check(p.arch == r.arch && p.arch_source == ArchSource::kDeviceId, std::string("by id: ") + r.name);
            check(p.mali_csf() == (r.id >> 28 >= 10), std::string("frontend: ") + r.name);
            check(r.model == 1 || p.model == r.model, std::string("number: ") + r.name);
            check(!p.a6xx() && !p.a7xx() && !p.a8xx(), std::string("no Adreno: ") + r.name);
        }
        const GpuProfile n = of(kArm, 0, 9, r.name);
        check(n.arch == r.arch && n.arch_source == ArchSource::kName, std::string("by name: ") + r.name);
    }
    check(of(kArm, 0x08600000, 9, "Mali-T860").arch == GpuArch::kMidgard, "Midgard's own ids");
    check(of(kArm, 0x82000000, 9, "").arch == GpuArch::kUnknown, "there is no v8");
    const GpuProfile newer = of(kArm, 0xf8000000, 9, "Mali-G2");
    check(newer.arch == GpuArch::kMaliNewer && newer.mali_csf(), "newer than v14");
    check(of(kArm, 0, 9, "Mali-G9999").arch == GpuArch::kUnknown, "a name nobody knows");
}

void versions() {
    const GpuProfile t = of(kQcom, 0x43050a01, 18, "Turnip Adreno (TM) 740", 0x06802004, "Mesa 26.2.4 (git-96cb431210)");
    check(t.version.major == 26 && t.version.minor == 2 && t.version.patch == 4 && !t.mesa_devel, "Mesa 26.2.4");
    check(t.version.at_least(26, 2, 4) && t.version.at_least(25, 9) && !t.version.at_least(26, 2, 5) &&
              !t.version.at_least(26, 3) && !t.version.at_least(27), "at_least");
    check(profile_text(t) == "a7xx gen2 | Turnip 26.2.4 (Mesa 26.2.4 (git-96cb431210))", profile_text(t));
    const GpuProfile d = of(kQcom, 0x44030000, 18, "Turnip Adreno (TM) 825", 0x06863063, "Mesa 27.0.0-devel (git-3d8cf514ed)");
    check(d.mesa_devel && d.version.major == 26 && d.version.minor == 99, "a development build is one step behind its name");
    const GpuProfile v = of(kArm, 0x92041010, 20, "Mali-G68 MC4", 0x06863063, "FristOneRR v4.0.1 (Mesa 27.0.0)");
    check(v.mesa_devel && v.driver_build == "FristOneRR v4.0.1 (Mesa 27.0.0)", "a build with words of its own");
    const GpuProfile q = of(kQcom, 0x44030000, 8, "Adreno (TM) 825", 0x8032004d,
                            "Driver Build: b8f3a6b392, Ic221864829, 1781166738\nDate: 06/11/26\n"
                            "Compiler Version: E031.47.18.56\nDriver Branch: \n");
    check(q.version.major == 512 && q.version.minor == 800 && q.version.patch == 77, "Qualcomm 512.800.77");
    check(q.driver_build == "compiler E031.47.18.56, 06/11/26", q.driver_build);
    check(profile_text(q).find('\n') == std::string::npos, "one line");
    const GpuProfile q9 = of(kQcom, 0x44030000, 8, "", 0x8037b009, "Driver Build: ab37423821, x");
    check(q9.version.minor == 891 && q9.version.patch == 9 && q9.driver_build == "Driver Build: ab37423821, x", "891.9");
    check(!of(kQcom, 0, 8, "", 0x12345678).version.known(), "a number of Qualcomm's in another form");
    const GpuProfile a = of(kArm, 0x92041010, 9, "Mali-G68", 0x0c401000, "v1.r49p1-04eac0-mbs2v");
    check(a.version.major == 49 && a.version.minor == 1 && a.driver_build == "r49p1", "Arm r49p1");
    check(of(kArm, 0x92041010, 9, "Mali-G68", 0x0b001000).driver_build == "r44p1", "Arm r44p1");
    check(!DriverVersion{}.at_least(0), "an unknown version is not at least anything");
}

void policies() {
    // The choices as the scattered tests made them: Mali by its vendor number, Qualcomm's driver by its id.
    const GpuPolicy t = of(kQcom, 0x44030000, 18, "").policy, q = of(kQcom, 0x44030000, 8, "").policy;
    const GpuPolicy a = of(kArm, 0x92041010, 9, "").policy, p = of(kArm, 0x92041010, 20, "").policy;
    const GpuPolicy o = of(0x10005, 0, 13, "").policy;
    check(!t.robust_buffers && !t.ubo_cbuffers && !t.ubo_cbuffers_exact && !t.ray_query_needs_marker, "Turnip");
    check(!q.robust_buffers && q.ubo_cbuffers && !q.ubo_cbuffers_exact && !q.ray_query_needs_marker, "Qualcomm's driver");
    for (const GpuPolicy& m : {a, p}) {
        check(m.robust_buffers && m.ubo_cbuffers && m.ubo_cbuffers_exact && m.ray_query_needs_marker, "Mali");
    }
    check(!o.robust_buffers && !o.ubo_cbuffers && !o.ubo_cbuffers_exact && !o.ray_query_needs_marker, "others");
}

// Arm's own mistakes: which versions have them, and that no other driver is touched.
void arm_fixes() {
    constexpr uint32_t kCsf = 0xc8700000, kJobs = 0x92041010;  // Immortalis-G720, Mali-G68
    const auto arm = [](uint32_t id, uint32_t major, uint32_t minor) {
        return of(kArm, id, 9, "", major << 22 | minor << 12).policy.arm;
    };
    for (const GpuProfile& p : {of(kQcom, 0x44030000, 18, ""), of(kQcom, 0x44030000, 8, "", 0x8037b009), of(kArm, kCsf, 20, "", 0x06863063),
                                of(0x10005, 0, 13, "")}) {
        check(!p.policy.arm.any() && arm_fixes_text(p.policy.arm).empty(), "only Arm's own driver has Arm's mistakes");
    }
    const ArmDriverFixes r38 = arm(kCsf, 38, 1), r49 = arm(kCsf, 49, 1), r49j = arm(kJobs, 49, 1), r54 = arm(kCsf, 54, 0);
    check(r38.retry_waits && r38.resend_state && r38.single_vertex_bindings && r38.no_cull_of_lines && r38.scalar_bit_ops &&
              r38.fold_zero_limits, "r38p1 has all of them");
    check(!arm(kCsf, 38, 0).fold_zero_limits && !arm(kCsf, 17, 0).scalar_bit_ops && arm(kCsf, 18, 0).scalar_bit_ops, "where two begin");
    check(r49.retry_waits && !r49.resend_state && !r49.single_vertex_bindings && r49.no_cull_of_lines && r49.scalar_bit_ops &&
              r49.fold_zero_limits, "r49p1");
    check(r49j.resend_state && !arm(kJobs, 45, 0).resend_state && !arm(kJobs, 51, 0).resend_state && arm(kJobs, 50, 0).resend_state,
          "the state again: GPUs that take jobs have it once more in r46 - r50");
    check(arm(kCsf, 44, 0).resend_state && !arm(kCsf, 44, 1).resend_state, "until r44p1");
    check(arm(kCsf, 47, 0).single_vertex_bindings && !arm(kCsf, 48, 0).single_vertex_bindings, "strides until r48");
    check(arm(kCsf, 51, 0).no_cull_of_lines && !arm(kCsf, 52, 0).no_cull_of_lines, "lines until r52");
    check(arm(kCsf, 52, 0).scalar_bit_ops && !arm(kCsf, 53, 0).scalar_bit_ops && !arm(kCsf, 51, 0).fold_zero_limits, "where two end");
    check(r54.retry_waits && arm_fixes_text(r54) == "interrupted waits", arm_fixes_text(r54));
    check(arm_fixes_text(r38) == "interrupted waits, state after a pipeline, vertex strides, culled lines, bit operations on vectors, "
                                 "limits of zero", arm_fixes_text(r38));
    const ArmDriverFixes none = of(kArm, kCsf, 9, "").policy.arm;  // a version of 0.0.0
    check(none.retry_waits && !none.resend_state && !none.scalar_bit_ops, "an unknown version");
}

void requirements() {
    GpuOffers all{1, 3, true, true, true, true, true, true, true, true, true};
    check(check_offers(all).problem == GpuProblem::kNone && check_offers(all).missing.empty(), "everything there");
    GpuOffers o = all;
    o.api_minor = 4;
    check(check_offers(o).problem == GpuProblem::kNone, "Vulkan 1.4");
    o = all;
    o.int64 = false;  // Qualcomm 512.676.1 on an Adreno 740
    check(check_offers(o).problem == GpuProblem::kNoInt64 && check_offers(o).missing == "shaderInt64", "no int64");
    o.api_minor = 1;
    check(check_offers(o).problem == GpuProblem::kNoInt64 && check_offers(o).missing == "shaderInt64, Vulkan 1.3",
          "the most telling one first");
    o = all;
    o.api_minor = 0;  // Turnip on a 610 or 702
    check(check_offers(o).problem == GpuProblem::kOldVulkan, "Vulkan 1.0");
    o = all;
    o.partially_bound = o.sampled_after_bind = o.storage_after_bind = false;  // PanVK before v9
    check(check_offers(o).problem == GpuProblem::kNoBindless, "no bindless textures");
    check(check_offers(GpuOffers{}).problem == GpuProblem::kNoInt64, "nothing at all");

    check(advice_for(of(kQcom, 0x43050a01, 8, "")) == GpuAdvice::kTurnip, "Qualcomm's driver: Turnip");
    check(advice_for(of(kQcom, 0x43050a01, 18, "")) == GpuAdvice::kOtherBuild, "Turnip: another build");
    check(advice_for(of(kArm, 0x92041010, 9, "")) == GpuAdvice::kPanVK, "Arm's driver: PanVK");
    check(advice_for(of(kQcom, 0x06010000, 8, "")) == GpuAdvice::kTurnip, "610, Qualcomm's driver");
    check(advice_for(of(kQcom, 0x06010000, 18, "")) == GpuAdvice::kNoconform, "610, Turnip: its flag");
    check(advice_for(of(kQcom, 0x060108ff, 18, "")) == GpuAdvice::kOtherBuild, "618, Turnip");
    check(advice_for(of(kQcom, 0x07002000, 18, "")) == GpuAdvice::kGpuTooOld, "702: no driver helps");
    check(advice_for(of(kArm, 0x74021000, 20, "")) == GpuAdvice::kGpuTooOld, "Bifrost: no driver helps");
    check(advice_for(of(0x10005, 0, 13, "")) == GpuAdvice::kNone, "others: none");
    check(problem_code(GpuProblem::kNoInt64, GpuAdvice::kTurnip) == 0x102, "the launcher's number");
    check(problem_code(GpuProblem::kNone, GpuAdvice::kTurnip) == 0, "no problem, no advice");
    check(problem_code(GpuProblem::kNoWindow, GpuAdvice::kOtherBuild) == 0x305, "the driver that refused the window");
}
}  // namespace

int main() {
    families();
    adreno_ids();
    adreno_names();
    mali();
    versions();
    policies();
    arm_fixes();
    requirements();
    std::printf("gpu_profile: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}