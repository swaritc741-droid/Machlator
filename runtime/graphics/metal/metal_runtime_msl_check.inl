// The compile of a Metal source for its library (newLibraryWithSource:, and before the start for the sources of the last runs).
// Included by metal_runtime_shader_library.inl; tests/test_shaders/shaders_again_test.cpp runs it on a PC.

// MTLDataType of an MSL scalar / vector type name ("float3" -> MTLDataTypeFloat3 5); 0 for any other type.
uint8_t mtl_data_type_of_msl(const std::string& type_name) {
    std::string t = type_name;
    if (t.rfind("packed_", 0) == 0) t.erase(0, 7);
    uint32_t width = 1;
    if (!t.empty() && t.back() >= '2' && t.back() <= '4') {
        width = static_cast<uint32_t>(t.back() - '0');
        t.pop_back();
    }
    static const std::pair<const char*, uint8_t> kBase[] = {
        {"float", 3}, {"half", 16}, {"int", 29}, {"uint", 33}, {"short", 37},
        {"ushort", 41}, {"char", 45}, {"uchar", 49}, {"bool", 53},
    };
    for (const auto& [name, first] : kBase) {
        if (t == name) return static_cast<uint8_t>(first + width - 1);
    }
    return 0;
}

// What the compile of a source for its library gives.
struct CheckedSource {
    bool ok = false;
    std::string err, failed_entry;
    std::vector<msl::MslEntryPoint> entries;
    std::vector<std::vector<StageInAttr>> stage_in_attrs;  // of each entry
    std::vector<MetallibFunction> functions;               // each entry packed (msl::make_msl_function)
};

// Lists the entry points and compiles them, except those the game hardly ever takes (g_entry_habit). `only`: compiles the one
// of that name, for a source that has compiled in an earlier run.
CheckedSource check_source(const std::string& source, const msl::MslOptions& opts, const std::string* only = nullptr) {
    CheckedSource r;
    const std::vector<msl::MslEntryPoint>& entries = r.entries;
    r.ok = msl::list_msl_entry_points(source, opts, r.entries, r.err);
    // A source without any text is a valid one to Metal: a library with no functions (Unity compiles "" for a shader
    // variant without code; Valheim, log 20261210_212527).
    const bool blank = source.find_first_not_of(" \t\r\n") == std::string::npos;
    if (r.ok && entries.empty() && !blank) {
        r.ok = false;
        r.err = "1:1: the source has no vertex / fragment / kernel function";
    }
    for (const msl::MslEntryPoint& e : entries) {
        if (!r.ok || msl::kMeshModulesLowered || (e.stage != ShaderStage::Mesh && e.stage != ShaderStage::Object)) continue;
        r.ok = false;
        r.failed_entry = e.name;
        r.err = "1:1: mesh and object functions made from source are not translated";
    }
    r.stage_in_attrs.resize(entries.size());
    r.functions.resize(entries.size());
    std::vector<bool> compile_now(entries.size(), true);
    // A post-tessellation function's compile gives its stage_in_attrs, which the game may ask for before the function.
    if (r.ok && entries.size() > 1 && !shader_audit_enabled() && source.find("patch_control_point") == std::string::npos) {
        std::vector<std::string> names;
        for (const msl::MslEntryPoint& e : entries) names.push_back(e.name);
        if (!only) compile_now = g_entry_habit.now(names);
        else if (std::find(names.begin(), names.end(), *only) != names.end()) {
            for (size_t i = 0; i < names.size(); ++i) compile_now[i] = names[i] == *only;
        }
    }
    for (size_t i = 0; r.ok && i < entries.size(); ++i) {
        if (!compile_now[i]) {
            msl::make_msl_function(source, opts, entries[i], r.functions[i]);
            if (!only) g_msl_put_off.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        air::AirModule mod;
        MetallibFunction tmp;
        std::vector<msl::FunctionConstantName> constants_read;
        if (!msl::compile_msl_to_air(source, entries[i].name, opts, mod, tmp, r.err, &constants_read)) {
            r.ok = false;
            r.failed_entry = entries[i].name;
        }
        // A post-tessellation vertex function: its control-point fields with their MSL types, in the struct's order.
        for (const auto& ci : mod.patch_cp_inputs) {
            StageInAttr a;
            a.location = static_cast<uint8_t>(std::min<uint32_t>(ci.location, 255));
            a.data_type = mtl_data_type_of_msl(ci.type_name);
            a.role = 1;
            if (a.data_type == 0) {
                MLR_LOGW(kTag, "newLibraryWithSource: control-point field attribute(%u) of %s has type '%s', which has no "
                         "MTLDataType here: stageInputAttributes reports it as none", ci.location,
                         entries[i].name.c_str(), ci.type_name.c_str());
            }
            r.stage_in_attrs[i].push_back(a);
        }
        if (r.ok) {
            msl::make_msl_function(source, opts, entries[i], r.functions[i]);
            msl::keep_checked_function(r.functions[i], std::move(mod), std::move(constants_read));
        }
    }
    return r;
}

// For the next time the game hands this source over, in this run or a later one. Not of a source without functions.
void keep_known_library(const msl::ContentKey& key, const CheckedSource& checked) {
    if (checked.entries.empty()) return;
    std::vector<msl::KnownFunction> known;
    for (size_t i = 0; i < checked.entries.size(); ++i) known.push_back({checked.entries[i], checked.stage_in_attrs[i]});
    keep_known_source(msl::KnownAnswers::kLibrary, key, msl::encode_functions(known));
}
