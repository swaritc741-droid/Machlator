#pragma once

// Which GPU and which driver the runtime runs on, worked out once from what the driver itself reports
// (VkContext::init), and the choices that follow from it. Everything that depends on the vendor, the GPU's generation
// or the driver asks this instead of comparing vendor numbers and names of its own.
//
// Two rules:
//  - A profile never turns a feature ON that the device did not offer: it may only choose between ways that all work, or
//    keep an offered one out. What the device offers is asked with Vulkan's queries (vk_context.cpp).
//  - A GPU or driver that is not recognised gets kUnknown / kOther and the ways every driver can do.
//
// No Vulkan headers here: the rules are tested on the PC (tests/test_metal_logic/gpu_profile_test.cpp).

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace machlator::gfx::vk {

enum class GpuVendor : uint8_t { kOther, kQualcomm, kArm };

// The vendor alone, from Vulkan's vendorID: for code that may run while there is no VkContext
// (device::gpu_vendor_id() keeps the number for as long as the process lives). Everything else asks VkContext::gpu().
constexpr GpuVendor vendor_of(uint32_t vendor_id) {
    return vendor_id == 0x5143   ? GpuVendor::kQualcomm
           : vendor_id == 0x13B5 ? GpuVendor::kArm
                                 : GpuVendor::kOther;
}

// VkDriverId values of the drivers the runtime tells apart.
enum class GpuDriver : uint8_t { kOther, kQualcomm, kTurnip, kArm, kPanVK };

// The generations Mesa tells apart: the property sets of src/freedreno/common/freedreno_devices.py for Adreno, the
// major number of the architecture (pan_arch) for Mali. k..Other: the family is certain, the generation is not.
enum class GpuArch : uint8_t {
    kUnknown,
    kA6xxGen1,  // 605 - 630 (Mesa's a6xx_gen1_low and a6xx_gen1)
    kA6xxGen2,  // 640, 680
    kA6xxGen3,  // 621, 623, 650
    kA6xxGen4,  // 642L / 643 / 7c+, 644, 660, 663, 690
    kA6xxOther,
    kA702,      // 702, 704: the number says 7, the hardware is an a6xx (CHIP.A6XX in Mesa)
    kA7xxGen1,  // 710, 720, 722, 725, 730
    kA7xxGen2,  // 735, 740, A32, X1
    kA7xxGen3,  // 750
    kA7xxOther,
    kA8xxGen1,  // 810, 812, 825, 830
    kA8xxGen2,  // 829, 840, 845, 850, X2
    kA8xxOther,
    kMidgard,     // v4, v5
    kBifrostV6,   // G71, G72
    kBifrostV7,   // G31, G51, G52, G76
    kValhallV9,   // G57, G68, G77, G78: the last with the Job Manager
    kValhallV10,  // G310, G510, G610, G710: from here on the Command Stream Frontend
    kValhallV11,  // G615, G715
    kFifthGenV12,  // G620, G720
    kFifthGenV13,  // G625, G725, G925
    kFifthGenV14,  // G1
    kMaliNewer,
};

// Where the architecture was read from: the log says so, since a name is the weaker of the two.
enum class ArchSource : uint8_t { kNone, kDeviceId, kName };

// What the driver reports (VkPhysicalDeviceProperties, VkPhysicalDeviceDriverProperties).
struct GpuFacts {
    uint32_t vendor_id = 0;
    uint32_t device_id = 0;
    uint32_t driver_id = 0;  // VkDriverId, 0 = the driver does not say
    uint32_t driver_version = 0;
    std::string device_name;
    std::string driver_name;
    std::string driver_info;
};

struct DriverVersion {
    uint32_t major = 0, minor = 0, patch = 0;  // all 0 = the driver's number has no known form
    bool known() const { return (major | minor | patch) != 0; }
    bool at_least(uint32_t a, uint32_t b = 0, uint32_t c = 0) const {
        return known() && (major != a ? major > a : minor != b ? minor > b : patch >= c);
    }
};

// Mistakes of Arm's own driver, each with the versions it is in, and what the runtime does to keep clear of them. The list was
// compared with the public notes of MaliBridge (facts only, no code of it); the ones that concern ways of drawing or formats
// the runtime does not use are left out. MACHLATOR_ARM_FIXES=0 turns all of them off.
struct ArmDriverFixes {
    // A wait that a signal interrupts answers with an error it may not give (patient_waits.hpp). Every version.
    bool retry_waits = false;
    // Dynamic depth, stencil and culling state that was set before a pipeline was bound is lost at the next draw. Arm 3809538.
    bool resend_state = false;
    // vkCmdBindVertexBuffers2 with several bindings takes the strides of the wrong ones.
    bool single_vertex_bindings = false;
    // The dynamic cull mode leaves out points and lines too.
    bool no_cull_of_lines = false;
    // Bit operations on integer vectors put together of parts or constants come out wrong. Arm 3843237.
    bool scalar_bit_ops = false;
    // min / max with zero of a value picked from constants becomes the other one. Arm 3779215.
    bool fold_zero_limits = false;
    bool any() const {
        return retry_waits || resend_state || single_vertex_bindings || no_cull_of_lines || scalar_bit_ops || fold_zero_limits;
    }
};

// Choices that depend on whose GPU or driver it is and not on what it offers: each only keeps something out or picks
// between ways that work.
struct GpuPolicy {
    // robustBufferAccess where offered: a bad read on a Mali ends the whole queue (Arm's driver and PanVK alike), and
    // its buffer descriptors are checked by the hardware anyway.
    bool robust_buffers = false;
    // Constant buffers as push-descriptor UBOs. Qualcomm's driver and Mali gain by it; on Turnip it was measured slower
    // (vk_context.cpp has the numbers), so there it needs its Debug switch.
    bool ubo_cbuffers = false;
    // ... and bound at the buffer's own address (metal_shaders.hpp set_ubo_cbuffers_exact).
    bool ubo_cbuffers_exact = false;
    // Ray queries stay out unless a marker asks for them: both Mali runs with them lost the device.
    bool ray_query_needs_marker = false;
    ArmDriverFixes arm;
};

struct GpuProfile {
    GpuVendor vendor = GpuVendor::kOther;
    GpuArch arch = GpuArch::kUnknown;
    GpuDriver driver = GpuDriver::kOther;
    ArchSource arch_source = ArchSource::kNone;
    // The number in the product's name: 825, 740, 615; 0 = none is known (A32, X1, G1, another vendor).
    uint32_t model = 0;
    DriverVersion version;
    // Mesa: a build of the development branch. Its number is one step BEHIND the name: vk_get_driver_version() makes
    // 26.99.99 of "27.0.0-devel".
    bool mesa_devel = false;
    std::string driver_build;  // one line: Mesa's version and commit, Qualcomm's compiler and date, Arm's rXXpY
    GpuPolicy policy;

    bool adreno() const { return vendor == GpuVendor::kQualcomm; }
    bool mali() const { return vendor == GpuVendor::kArm; }
    bool turnip() const { return driver == GpuDriver::kTurnip; }
    bool panvk() const { return driver == GpuDriver::kPanVK; }
    bool qualcomm_driver() const { return driver == GpuDriver::kQualcomm; }
    bool arm_driver() const { return driver == GpuDriver::kArm; }
    bool mesa() const { return turnip() || panvk(); }

    bool a6xx() const { return arch >= GpuArch::kA6xxGen1 && arch <= GpuArch::kA702; }  // the 702 is one
    bool a7xx() const { return arch >= GpuArch::kA7xxGen1 && arch <= GpuArch::kA7xxOther; }
    bool a8xx() const { return arch >= GpuArch::kA8xxGen1 && arch <= GpuArch::kA8xxOther; }
    bool mali_csf() const { return arch >= GpuArch::kValhallV10 && arch <= GpuArch::kMaliNewer; }
};

namespace profile_detail {

struct AdrenoId {
    uint32_t id;
    uint32_t mask;
    uint16_t model;
    GpuArch arch;
};

// KGSL chip ids, 0x<core><major><minor><patch>. Turnip reports the low 32 bits of the chip id as deviceID
// (tu_device.cc: props->deviceID = dev_id.chip_id). Qualcomm's own driver reported the same number on the 825
// (0x44030000, several versions); for the rest of its GPUs that is not confirmed, hence the name as second source.
// The patch level is left out (Mesa compares it, but only revisions of one GPU differ in it), except where it is all
// that tells two GPUs apart. Source: freedreno_devices.py of Mesa 26.2.4; 722, 825, 845, 850 and 0x44030a00 are what
// KGSL reports according to the community builds that carry them, 812 is in newer Mesa.
inline constexpr AdrenoId kAdrenoIds[] = {
    {0x06000500, 0xffffff00, 605, GpuArch::kA6xxGen1},
    {0x06000800, 0xffffff00, 608, GpuArch::kA6xxGen1},
    {0x06010000, 0xffffff00, 610, GpuArch::kA6xxGen1},
    {0x06010200, 0xffffff00, 612, GpuArch::kA6xxGen1},
    {0x06010300, 0xffffff00, 613, GpuArch::kA6xxGen1},
    {0x06010500, 0xffffff00, 615, GpuArch::kA6xxGen1},
    {0x06010600, 0xffffff00, 616, GpuArch::kA6xxGen1},
    {0x06010800, 0xffffff00, 618, GpuArch::kA6xxGen1},
    {0x06010900, 0xffffff00, 619, GpuArch::kA6xxGen1},
    {0x06020000, 0xffffff00, 620, GpuArch::kA6xxGen1},
    {0x06020100, 0xffffff00, 621, GpuArch::kA6xxGen3},
    {0x06020300, 0xffffff00, 623, GpuArch::kA6xxGen3},
    {0x06030000, 0xffffff00, 630, GpuArch::kA6xxGen1},
    {0x06030500, 0xffffff00, 0, GpuArch::kA6xxGen4},  // 642L, 643, 7c+ Gen 3, 8c Gen 3: the fuse bits tell them apart
    {0x06040000, 0xffffff00, 640, GpuArch::kA6xxGen2},
    {0x06050000, 0xffffff00, 650, GpuArch::kA6xxGen3},
    {0x06060000, 0xffffff00, 660, GpuArch::kA6xxGen4},
    {0x06060200, 0xffffff00, 644, GpuArch::kA6xxGen4},
    {0x06060300, 0xffffff00, 663, GpuArch::kA6xxGen4},
    {0x06080000, 0xffffff00, 680, GpuArch::kA6xxGen2},
    {0x06090000, 0xffffff00, 690, GpuArch::kA6xxGen4},
    {0x07000200, 0xffffff00, 702, GpuArch::kA702},
    {0x07000400, 0xffffff00, 704, GpuArch::kA702},
    {0x07002000, 0xffffff00, 702, GpuArch::kA702},
    {0x07030001, 0xffffffff, 730, GpuArch::kA7xxGen1},
    {0x07030002, 0xffffffff, 725, GpuArch::kA7xxGen1},
    {0x43020100, 0xffffff00, 722, GpuArch::kA7xxGen1},
    {0x43030b00, 0xffffff00, 735, GpuArch::kA7xxGen2},
    {0x43030c00, 0xffffff00, 0, GpuArch::kA7xxGen2},  // X1-45
    {0x43050a00, 0xffffffff, 0, GpuArch::kA7xxGen2},  // A32 (G3x Gen 2)
    {0x43050a01, 0xffffffff, 740, GpuArch::kA7xxGen2},
    {0x43050b00, 0xffffff00, 740, GpuArch::kA7xxGen2},  // Quest 3
    {0x43050c00, 0xffffff00, 0, GpuArch::kA7xxGen2},    // X1-85
    {0x43051400, 0xffffff00, 750, GpuArch::kA7xxGen3},
    {0x44010000, 0xffffff00, 810, GpuArch::kA8xxGen1},
    {0x44010200, 0xffffff00, 812, GpuArch::kA8xxGen1},
    {0x44030000, 0xffffff00, 825, GpuArch::kA8xxGen1},
    {0x44030a00, 0xffffff00, 829, GpuArch::kA8xxGen2},
    {0x44041400, 0xffffff00, 845, GpuArch::kA8xxGen2},
    {0x44050000, 0xffffff00, 830, GpuArch::kA8xxGen1},
    {0x44050a00, 0xffffff00, 840, GpuArch::kA8xxGen2},
    {0x44051400, 0xffffff00, 850, GpuArch::kA8xxGen2},
    {0x44070000, 0xffffff00, 0, GpuArch::kA8xxGen2},  // X2-85, X2-90
};

struct ModelArch {
    uint16_t model;
    GpuArch arch;
};

// By name only, for a chip id the table above does not hold. 710 and 720 are here alone: they are gen1 in Mesa since
// 2026-09-23 (4db0b15c), but no source at hand gives their chip ids.
inline constexpr ModelArch kAdrenoNames[] = {{710, GpuArch::kA7xxGen1}, {720, GpuArch::kA7xxGen1},
                                             {642, GpuArch::kA6xxGen4}, {643, GpuArch::kA6xxGen4}};

// Mali by name, for an id that says nothing: Mesa's docs/drivers/panfrost.rst and pan_model.c; G77, G78, G510, G620,
// G625, G710 and G925, which Mesa does not list, from the PanVK-on-kbase project's table of architectures.
inline constexpr ModelArch kMaliNames[] = {
    {71, GpuArch::kBifrostV6},    {72, GpuArch::kBifrostV6},    {31, GpuArch::kBifrostV7},
    {51, GpuArch::kBifrostV7},    {52, GpuArch::kBifrostV7},    {76, GpuArch::kBifrostV7},
    {57, GpuArch::kValhallV9},    {68, GpuArch::kValhallV9},    {77, GpuArch::kValhallV9},
    {78, GpuArch::kValhallV9},    {310, GpuArch::kValhallV10},  {510, GpuArch::kValhallV10},
    {610, GpuArch::kValhallV10},  {710, GpuArch::kValhallV10},  {615, GpuArch::kValhallV11},
    {715, GpuArch::kValhallV11},  {620, GpuArch::kFifthGenV12}, {720, GpuArch::kFifthGenV12},
    {625, GpuArch::kFifthGenV13}, {725, GpuArch::kFifthGenV13}, {925, GpuArch::kFifthGenV13},
};

// The digits right after `from` in `s` (at most four), 0 = none.
inline uint32_t number_at(std::string_view s, size_t from) {
    uint32_t v = 0;
    for (size_t i = from; i < s.size() && i < from + 4 && s[i] >= '0' && s[i] <= '9'; ++i) {
        v = v * 10 + static_cast<uint32_t>(s[i] - '0');
    }
    return v;
}

// "Adreno (TM) 825", "Turnip Adreno (TM) 750", "Adreno642L", "FD740": 825, 750, 642, 740. "Adreno X1-85": 0.
// "Adreno 7c+ Gen 3" has no number of its own either.
inline uint32_t adreno_number(std::string_view name) {
    const auto model = [](uint32_t n) { return n >= 100 ? n : 0; };
    size_t p = name.find("Adreno");
    if (p != std::string_view::npos) {
        p += 6;
        while (p < name.size() && name[p] == ' ') ++p;
        if (name.substr(p, 4) == "(TM)") p += 4;
        while (p < name.size() && name[p] == ' ') ++p;
        return model(number_at(name, p));
    }
    p = name.find("FD");
    return p == std::string_view::npos ? 0 : model(number_at(name, p + 2));
}

// "Mali-G615 MC6", "Immortalis-G720": 615, 720.
inline uint32_t mali_number(std::string_view name) {
    const size_t p = name.find("-G");
    return p == std::string_view::npos ? 0 : number_at(name, p + 2);
}

inline void adreno_arch(const GpuFacts& f, GpuProfile& p) {
    const uint32_t number = adreno_number(f.device_name);
    for (const AdrenoId& e : kAdrenoIds) {
        if ((f.device_id & e.mask) != e.id) continue;
        p.arch = e.arch;
        p.arch_source = ArchSource::kDeviceId;
        p.model = e.model ? e.model : number;
        return;
    }
    p.model = number;
    if (number != 0) {
        for (const ModelArch& e : kAdrenoNames) {
            if (e.model == number) p.arch = e.arch;
        }
        for (const AdrenoId& e : kAdrenoIds) {
            if (p.arch == GpuArch::kUnknown && e.model == number) p.arch = e.arch;
        }
        if (p.arch != GpuArch::kUnknown) {
            p.arch_source = ArchSource::kName;
            return;
        }
    }
    // A GPU newer than the table: the family from the core number. Core 7 with major 0 is the 702's kind.
    switch (f.device_id >> 24) {
        case 0x06: p.arch = GpuArch::kA6xxOther; break;
        case 0x07: p.arch = ((f.device_id >> 16) & 0xff) == 0 ? GpuArch::kA702 : GpuArch::kA7xxOther; break;
        case 0x43: p.arch = GpuArch::kA7xxOther; break;
        case 0x44: p.arch = GpuArch::kA8xxOther; break;
        default:
            if (number >= 600 && number < 900) {
                p.arch = number < 700 ? GpuArch::kA6xxOther : number < 800 ? GpuArch::kA7xxOther : GpuArch::kA8xxOther;
                p.arch_source = ArchSource::kName;
            }
            return;
    }
    p.arch_source = ArchSource::kDeviceId;
}

// deviceID is the GPU_ID register with PanVK (panvk_physical_device.c) and with Arm's driver: a Mali-G68 gave
// 0x92041010 on r44p1, r49p1 and two builds of PanVK. The top four bits are the architecture; Midgard's product ids came
// before that layout (pan_model.h, pan_arch).
inline void mali_arch(const GpuFacts& f, GpuProfile& p) {
    p.model = mali_number(f.device_name);
    const uint32_t product = f.device_id >> 16;
    switch (product) {
        case 0x600: case 0x620: case 0x720: case 0x750: case 0x820: case 0x830: case 0x860: case 0x880:
            p.arch = GpuArch::kMidgard;
            p.arch_source = ArchSource::kDeviceId;
            return;
        default: break;
    }
    static constexpr GpuArch kByMajor[] = {GpuArch::kBifrostV6,   GpuArch::kBifrostV7,   GpuArch::kUnknown,
                                           GpuArch::kValhallV9,   GpuArch::kValhallV10,  GpuArch::kValhallV11,
                                           GpuArch::kFifthGenV12, GpuArch::kFifthGenV13, GpuArch::kFifthGenV14,
                                           GpuArch::kMaliNewer};
    const uint32_t major = f.device_id >> 28;
    if (major >= 6 && kByMajor[major - 6] != GpuArch::kUnknown) {
        p.arch = kByMajor[major - 6];
        p.arch_source = ArchSource::kDeviceId;
        return;
    }
    for (const ModelArch& e : kMaliNames) {
        if (e.model == p.model) p.arch = e.arch;
    }
    if (f.device_name.find("Mali-G1-") != std::string::npos) {
        p.arch = GpuArch::kFifthGenV14;
        p.model = 0;
    }
    if (p.arch != GpuArch::kUnknown) p.arch_source = ArchSource::kName;
}

// The text after `key` up to the end of its line.
inline std::string field(std::string_view info, std::string_view key) {
    size_t p = info.find(key);
    if (p == std::string_view::npos) return {};
    p += key.size();
    while (p < info.size() && info[p] == ' ') ++p;
    return std::string(info.substr(p, info.find_first_of("\r\n", p) - p));
}

inline void driver_version(const GpuFacts& f, GpuProfile& p) {
    // VK_MAKE_VERSION with every driver seen here: Mesa 26.2.4 = 0x06802004 (vk_get_driver_version), Qualcomm
    // 512.800.77 = 0x8032004d, Arm r49p1 = 0x0c401000.
    const DriverVersion v{f.driver_version >> 22, (f.driver_version >> 12) & 0x3ff, f.driver_version & 0xfff};
    const std::string_view info = f.driver_info;
    const std::string first = field(info, "");
    char buf[96];
    switch (p.driver) {
        case GpuDriver::kTurnip:
        case GpuDriver::kPanVK:
            p.version = v;
            // The text is the builder's: a PanVK build named itself "Mesa 27.0.0" with the number 26.99.99.
            p.mesa_devel = v.patch == 99 || info.find("-devel") != std::string_view::npos;
            p.driver_build = first;
            break;
        case GpuDriver::kQualcomm: {
            // 512.<release>.<build>; players know a driver by the last two ("891.9"). Another first number: a form that
            // was never seen, the version stays unknown.
            if (v.major == 512) p.version = v;
            const std::string compiler = field(info, "Compiler Version:"), date = field(info, "Date:");
            p.driver_build = compiler.empty() ? first : "compiler " + compiler;
            if (!date.empty()) p.driver_build += ", " + date;
            break;
        }
        case GpuDriver::kArm:
            p.version = v;
            std::snprintf(buf, sizeof(buf), "r%up%u", v.major, v.minor);
            p.driver_build = buf;
            break;
        case GpuDriver::kOther:
            p.driver_build = first;
            break;
    }
}

// `csf`: the GPU takes command streams (v10 and newer), not jobs. An unknown version gets the first one only.
inline ArmDriverFixes arm_fixes_for(const DriverVersion& v, bool csf) {
    ArmDriverFixes f;
    f.retry_waits = true;
    if (!v.known()) return f;
    f.resend_state = !v.at_least(44, 1) || (!csf && v.at_least(46) && !v.at_least(51));
    f.single_vertex_bindings = !v.at_least(48);
    f.no_cull_of_lines = !v.at_least(52);
    f.scalar_bit_ops = v.at_least(18) && !v.at_least(53);
    f.fold_zero_limits = v.at_least(38, 1) && !v.at_least(51);  // r49 without it, but for its beta: the change is exact
    return f;
}

}  // namespace profile_detail

inline GpuProfile make_gpu_profile(const GpuFacts& f) {
    GpuProfile p;
    p.vendor = vendor_of(f.vendor_id);
    switch (f.driver_id) {
        case 8: p.driver = GpuDriver::kQualcomm; break;  // VK_DRIVER_ID_QUALCOMM_PROPRIETARY
        case 9: p.driver = GpuDriver::kArm; break;       // VK_DRIVER_ID_ARM_PROPRIETARY
        case 18: p.driver = GpuDriver::kTurnip; break;   // VK_DRIVER_ID_MESA_TURNIP
        case 20: p.driver = GpuDriver::kPanVK; break;    // VK_DRIVER_ID_MESA_PANVK
        default: break;
    }
    if (p.adreno()) profile_detail::adreno_arch(f, p);
    if (p.mali()) profile_detail::mali_arch(f, p);
    profile_detail::driver_version(f, p);
    p.policy.robust_buffers = p.mali();
    p.policy.ubo_cbuffers = p.qualcomm_driver() || p.mali();
    p.policy.ubo_cbuffers_exact = p.mali();
    p.policy.ray_query_needs_marker = p.mali();
    if (p.arm_driver()) p.policy.arm = profile_detail::arm_fixes_for(p.version, p.mali_csf());
    return p;
}

inline const char* arch_name(GpuArch a) {
    switch (a) {
        case GpuArch::kA6xxGen1: return "a6xx gen1";
        case GpuArch::kA6xxGen2: return "a6xx gen2";
        case GpuArch::kA6xxGen3: return "a6xx gen3";
        case GpuArch::kA6xxGen4: return "a6xx gen4";
        case GpuArch::kA6xxOther: return "a6xx, generation unknown";
        case GpuArch::kA702: return "a702 (an a6xx)";
        case GpuArch::kA7xxGen1: return "a7xx gen1";
        case GpuArch::kA7xxGen2: return "a7xx gen2";
        case GpuArch::kA7xxGen3: return "a7xx gen3";
        case GpuArch::kA7xxOther: return "a7xx, generation unknown";
        case GpuArch::kA8xxGen1: return "a8xx gen1";
        case GpuArch::kA8xxGen2: return "a8xx gen2";
        case GpuArch::kA8xxOther: return "a8xx, generation unknown";
        case GpuArch::kMidgard: return "Midgard";
        case GpuArch::kBifrostV6: return "Bifrost v6";
        case GpuArch::kBifrostV7: return "Bifrost v7";
        case GpuArch::kValhallV9: return "Valhall v9";
        case GpuArch::kValhallV10: return "Valhall v10";
        case GpuArch::kValhallV11: return "Valhall v11";
        case GpuArch::kFifthGenV12: return "5th gen v12";
        case GpuArch::kFifthGenV13: return "5th gen v13";
        case GpuArch::kFifthGenV14: return "5th gen v14";
        case GpuArch::kMaliNewer: return "Mali newer than v14";
        case GpuArch::kUnknown: break;
    }
    return "unknown architecture";
}

inline const char* driver_title(GpuDriver d) {
    switch (d) {
        case GpuDriver::kQualcomm: return "Qualcomm's driver";
        case GpuDriver::kTurnip: return "Turnip";
        case GpuDriver::kArm: return "Arm's driver";
        case GpuDriver::kPanVK: return "PanVK";
        case GpuDriver::kOther: break;
    }
    return "another driver";
}

// "a8xx gen1 | Turnip 26.99.99 (Mesa 27.0.0-devel (git-3d8cf514ed))"
inline std::string profile_text(const GpuProfile& p) {
    std::string s = arch_name(p.arch);
    if (p.arch_source == ArchSource::kName) s += " (by its name, the id is not known)";
    s += " | ";
    s += driver_title(p.driver);
    if (p.version.known()) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), " %u.%u.%u", p.version.major, p.version.minor, p.version.patch);
        s += buf;
    }
    if (!p.driver_build.empty()) s += " (" + p.driver_build + ")";
    return s;
}

// "interrupted waits, state after a pipeline"; "" = none.
inline std::string arm_fixes_text(const ArmDriverFixes& f) {
    std::string s;
    const auto add = [&s](bool on, const char* what) {
        if (on) s += (s.empty() ? "" : ", ") + std::string(what);
    };
    add(f.retry_waits, "interrupted waits");
    add(f.resend_state, "state after a pipeline");
    add(f.single_vertex_bindings, "vertex strides");
    add(f.no_cull_of_lines, "culled lines");
    add(f.scalar_bit_ops, "bit operations on vectors");
    add(f.fold_zero_limits, "limits of zero");
    return s;
}

// What translated shaders and the runtime cannot do without, as the device offers it.
struct GpuOffers {
    uint32_t api_major = 0, api_minor = 0;
    // Capabilities every translated shader declares (air_lower.cpp), so a driver without one refuses all of them.
    bool int64 = false, int16 = false, int8 = false;
    bool buffer_address = false;
    bool runtime_array = false, sampled_non_uniform = false;
    // The bindless texture set (metal_runtime_core_bindless.inl) is made with these binding flags.
    bool partially_bound = false, sampled_after_bind = false, storage_after_bind = false;
};

// The numbers are the launcher's too (GpuProblem in GpuProblem.kt): the most telling one first.
enum class GpuProblem : uint32_t {
    kNone = 0,
    kNoDevice = 1,      // no Vulkan device, or the driver refused to make one
    kNoInt64 = 2,       // no 64-bit integers in shaders
    kNoBindless = 3,    // no buffer addresses or descriptor arrays, 8- or 16-bit integers
    kOldVulkan = 4,     // below 1.3: no dynamic depth, stencil and culling state
    kNoWindow = 5,      // the chosen driver cannot draw into the game's window: the phone's own is in use
};

// What the player can do about it, in the launcher's numbers.
enum class GpuAdvice : uint32_t {
    kNone = 0,
    kTurnip = 1,
    kPanVK = 2,
    kOtherBuild = 3,
    kGpuTooOld = 4,
    kNoconform = 5,  // the launcher's Turnip flag of that name
};

struct GpuVerdict {
    GpuProblem problem = GpuProblem::kNone;
    std::string missing;  // Vulkan's names, for the log
};

inline GpuVerdict check_offers(const GpuOffers& o) {
    GpuVerdict v;
    const auto need = [&v](bool have, const char* name, GpuProblem problem) {
        if (have) return;
        v.missing += v.missing.empty() ? "" : ", ";
        v.missing += name;
        if (v.problem == GpuProblem::kNone) v.problem = problem;
    };
    need(o.int64, "shaderInt64", GpuProblem::kNoInt64);
    need(o.buffer_address, "bufferDeviceAddress", GpuProblem::kNoBindless);
    need(o.runtime_array, "runtimeDescriptorArray", GpuProblem::kNoBindless);
    need(o.sampled_non_uniform, "shaderSampledImageArrayNonUniformIndexing", GpuProblem::kNoBindless);
    need(o.partially_bound, "descriptorBindingPartiallyBound", GpuProblem::kNoBindless);
    need(o.sampled_after_bind, "descriptorBindingSampledImageUpdateAfterBind", GpuProblem::kNoBindless);
    need(o.storage_after_bind, "descriptorBindingStorageImageUpdateAfterBind", GpuProblem::kNoBindless);
    need(o.int16, "shaderInt16", GpuProblem::kNoBindless);
    need(o.int8, "shaderInt8", GpuProblem::kNoBindless);
    need(o.api_major > 1 || (o.api_major == 1 && o.api_minor >= 3), "Vulkan 1.3", GpuProblem::kOldVulkan);
    return v;
}

inline GpuAdvice advice_for(const GpuProfile& p) {
    // PanVK before v9 says Vulkan 1.0 and cannot update descriptors after binding; the 702 runs waves of 32 at most.
    if (p.arch == GpuArch::kA702 || (p.arch >= GpuArch::kMidgard && p.arch <= GpuArch::kBifrostV7)) {
        return GpuAdvice::kGpuTooOld;
    }
    // Turnip says Vulkan 1.0 on the 605 - 613, which have no hardware multiview, and 1.3 with TU_DEBUG=noconform
    // (tu_has_multiview in tu_device.cc; asked of Mesa 26.2.4 for a 610). The runtime uses no multiview.
    if (p.turnip() && p.arch == GpuArch::kA6xxGen1 && p.model != 0 && p.model < 615) return GpuAdvice::kNoconform;
    if (p.mesa()) return GpuAdvice::kOtherBuild;
    if (p.adreno()) return GpuAdvice::kTurnip;
    if (p.mali()) return GpuAdvice::kPanVK;
    return GpuAdvice::kNone;
}

inline const char* advice_text(GpuAdvice a) {
    switch (a) {
        case GpuAdvice::kTurnip: return "a Turnip driver has what is missing";
        case GpuAdvice::kPanVK: return "a PanVK driver may have what is missing";
        case GpuAdvice::kOtherBuild: return "try another build of this driver";
        case GpuAdvice::kGpuTooOld: return "no driver known gives it to this GPU";
        case GpuAdvice::kNoconform: return "Turnip gives it with its flag noconform (TU_DEBUG)";
        case GpuAdvice::kNone: break;
    }
    return "a newer driver is needed";
}

// One number for the launcher: the problem in the low byte, the advice above it. 0 = nothing to say.
inline uint32_t problem_code(GpuProblem problem, GpuAdvice advice) {
    return problem == GpuProblem::kNone ? 0u : static_cast<uint32_t>(problem) | (static_cast<uint32_t>(advice) << 8);
}

}  // namespace machlator::gfx::vk