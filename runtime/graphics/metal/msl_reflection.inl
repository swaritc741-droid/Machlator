// Part of msl_to_air.cpp: what pipeline reflection (metal_runtime_reflection.inl) lists for a function of a library made
// from source. Apple's compiler writes it into the AIR metadata; here it is read from the syntax tree, the function's
// body is not compiled. Included at the end of msl_to_air.cpp, inside namespace machlator::gfx::metal::msl.
//
// Kept apart from the parameter metadata of compile(): the lowering decides by some of these fields (unused, arg_align),
// and the reflection of a function must not change its SPIR-V.

// The members of the struct type `st`, nested structs included.
std::vector<AirParamMeta::StructMember> Compiler::reflected_members(int st) {
    std::vector<AirParamMeta::StructMember> out;
    const std::vector<StructInfo::Member> members = structs_[static_cast<size_t>(ty(st).sid)].members;
    const uint32_t sa = air_t(st);
    for (size_t i = 0; i < members.size(); ++i) {
        const bool arr = ty(members[i].type).k == MType::Array && !is_mat(members[i].type) && !is_packed(members[i].type);
        const int et = arr ? ty(members[i].type).elem : members[i].type;
        const MType e = ty(et);
        AirParamMeta::StructMember sm;
        sm.name = members[i].name;
        sm.offset = static_cast<uint32_t>(air_struct_field_offset(m_, sa, static_cast<uint32_t>(i)));
        sm.size = static_cast<uint32_t>(air_type_byte_size(m_, air_t(et)));
        sm.count = arr ? ty(members[i].type).n : 0;
        sm.type = e.k == MType::Texture ? reflected_texture(members[i].decl->type) : type_str(et);
        for (const Attr& a : members[i].decl->attrs) {  // a member of an argument buffer
            if (a.name != "id" || a.args.size() != 1) continue;
            sm.id = static_cast<uint32_t>(const_int(*a.args[0], "argument index"));
            sm.kind = e.k == MType::BufPtr ? "air.buffer" : e.k == MType::Texture ? "air.texture" : e.k == MType::Sampler ? "air.sampler"
                                                                                                                        : "air.indirect_constant";
        }
        if (e.k == MType::Struct) sm.members = reflected_members(et);
        out.push_back(std::move(sm));
    }
    return out;
}

// "texture2d<float, sample>", as air.arg_type_name has it.
std::string Compiler::reflected_texture(const TypeRef& r) {
    std::string s = r.name + "<" + (r.targs.empty() ? std::string("float") : r.targs[0]);
    const std::string access = r.targs.size() > 1 ? r.targs[1] : "access::sample";
    return s + ", " + (access.rfind("access::", 0) == 0 ? access.substr(8) : access) + ">";
}

// The buffers, textures and samplers of the entry point `f`. One whose [[function_constant(c)]] is false does not exist.
void Compiler::reflect(const FunctionDecl& f, std::vector<AirParamMeta>& out) {
    collect_structs();
    collect_globals();
    for (const Param& p : f.params) {
        const Attr* slot = nullptr;
        bool present = true;
        for (const Attr& a : p.attrs) {
            if ((a.name == "buffer" || a.name == "texture" || a.name == "sampler") && a.args.size() == 1) slot = &a;
            if (a.name == "function_constant") present = function_constant_present(a, "a parameter");
        }
        if (!slot || !present) continue;
        const int t = resolve_type(p.type);
        const MType mt = ty(t);
        AirParamMeta meta;
        meta.arg_idx = static_cast<uint32_t>(&p - f.params.data());
        meta.semantic = "air." + slot->name;
        meta.arg_name = p.name;
        meta.location_idx = static_cast<uint32_t>(const_int(*slot->args[0], "binding index"));
        meta.unused = !f.body || !stmt_names(*f.body, p.name);
        if (mt.k == MType::BufRef || mt.k == MType::BufPtr) {
            meta.type_name = type_str(mt.elem);
            meta.access = p.type.addrspace == "constant" || p.type.is_const ? "air.read" : "air.read_write";
            meta.arg_size = static_cast<uint32_t>(air_type_byte_size(m_, air_t(mt.elem)));
            meta.arg_align = p.type.name.rfind("packed_", 0) == 0 ? 4u : static_cast<uint32_t>(air_type_align(m_, air_t(mt.elem)));
            if (ty(mt.elem).k == MType::Struct) meta.struct_members = reflected_members(mt.elem);
            for (const auto& sm : meta.struct_members) {
                if (sm.id != UINT32_MAX) meta.semantic = "air.indirect_buffer";
            }
        } else if (mt.k == MType::Texture) {
            meta.type_name = reflected_texture(p.type);
            const std::string access = p.type.targs.size() > 1 ? p.type.targs[1] : "access::sample";
            meta.access = access == "access::write" ? "air.write" : access == "access::read_write" ? "air.read_write" : "air.read";
        } else {
            meta.type_name = type_str(t);
        }
        out.push_back(std::move(meta));
    }
}

bool msl_function_params(const MetallibFunction& fn, std::vector<air::AirParamMeta>& out, std::string& err) {
    out.clear();
    std::string source, entry;
    MslOptions opts;
    MetallibFunction inner;
    std::vector<FunctionConstantValue> constants;
    const bool specialized = split_specialized_function(fn, &constants, &inner);
    if (!unpack_msl_function(specialized ? inner : fn, source, entry, opts)) {
        err = "packed MSL function is damaged";
        return false;
    }
    opts.constants = std::move(constants);
    const std::shared_ptr<const Program> prog = front_end(source, opts, err);
    if (!prog) return false;
    for (const auto& f : prog->functions) {
        if (f.qualifier.empty() || !f.body || f.name != entry) continue;
        bool listed = false;
        on_deep_stack([&] {
            try {
                air::AirModule mod;
                Compiler(*prog, mod, opts.constants).reflect(f, out);
                listed = true;
            } catch (const CompileError& e) {
                err = loc_str(e.loc) + ": " + e.msg;
                out.clear();
            }
        });
        return listed;
    }
    err = "entry point '" + entry + "' not found";
    return false;
}
