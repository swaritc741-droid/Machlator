// Part of msl_to_air.cpp: the output of mesh functions (mesh<V, P, NV, NP, topology>) and the grid an object function starts
// (mesh_grid_properties), as Apple's compiler writes them: calls of air.set_*_mesh with the mesh parameter and an
// !air.mesh_type_info that names the fields. Included inside namespace machlator::gfx::metal::msl.

// What the members of the vertex or primitive struct `st` are. md: gets the metadata node of each.
std::vector<Compiler::MeshField> Compiler::mesh_fields(int st, bool primitive, std::vector<uint32_t>* md) {
    std::vector<MeshField> out;
    if (st < 0) return out;
    const std::vector<StructInfo::Member> members = structs_[static_cast<size_t>(ty(st).sid)].members;
    uint32_t data = 0;
    for (size_t i = 0; i < members.size(); ++i) {
        if (members[i].gap()) continue;
        const StructMember& mb = *members[i].decl;
        const int t = members[i].type;
        MeshField f;
        f.member = static_cast<uint32_t>(i);
        std::string user = mb.name;
        bool invariant = false;
        for (const Attr& a : mb.attrs) {
            if (!primitive && (a.name == "position" || a.name == "point_size" || a.name == "clip_distance")) {
                f.semantic = "air." + a.name;
            } else if (primitive && (a.name == "primitive_id" || a.name == "primitive_culled" || a.name == "render_target_array_index" ||
                                     a.name == "viewport_array_index")) {
                f.semantic = "air." + a.name;
            } else if (a.name == "user") {
                if (a.args.size() != 1 || a.args[0]->kind != Expr::Ident) fail(a.loc, "user() takes one name");
                user = a.args[0]->name;
            } else if (a.name == "invariant") {
                invariant = true;
            } else if (a.name != "flat" && a.name != "center_perspective" && a.name != "center_no_perspective" &&
                       a.name != "centroid_perspective" && a.name != "centroid_no_perspective" && a.name != "sample_perspective" &&
                       a.name != "sample_no_perspective") {  // interpolation: the fragment input says it
                fail(a.loc, std::string("[[") + a.name + "]] in the " + (primitive ? "primitive" : "vertex") + " struct of a mesh is not supported");
            }
        }
        const MType mt = ty(t);
        const bool clip = f.semantic == "air.clip_distance";
        if (clip ? !(is_num(t) || (mt.k == MType::Array && is_num(mt.elem) && width(mt.elem) == 1)) : !is_num(t)) {
            fail(mb.loc, "mesh output '" + mb.name + "' of type " + type_str(t) + " is not supported");
        }
        if (f.semantic == "air.position" && (sk(t) != SK::Float || width(t) != 4)) fail(mb.loc, "[[position]] must be a float4");
        if (f.semantic.empty()) {
            f.semantic = "data";
            f.index = data++;
        }
        if (md) {
            std::vector<uint32_t> n;
            if (f.semantic == "data") {
                n = {md_str(primitive ? "air.mesh_primitive_data" : "air.mesh_vertex_data"), md_u32(f.index), md_str("user(" + varying_link_name(user) + ")")};
            } else {
                n = {md_str(f.semantic)};
                if (invariant) n.push_back(md_str("air.invariant"));
                if (clip) n.insert(n.end(), {md_str("air.clip_distance_array_size"), md_u32(mt.k == MType::Array ? mt.n : 1)});
            }
            n.insert(n.end(), {md_str("air.arg_type_name"), md_str(type_str(t)), md_str("air.arg_name"), md_str(mb.name)});
            md->push_back(md_list(std::move(n)));
        }
        out.push_back(std::move(f));
    }
    return out;
}

// !{!"air.mesh_type_info", !vertex fields, !primitive fields, i32 max vertices, i32 max primitives, !"air.triangle"}
uint32_t Compiler::mesh_type_info(int t) {
    const MeshInfo m = meshes_[static_cast<size_t>(ty(t).sid)];
    std::vector<uint32_t> v, p;
    const std::vector<MeshField> fields = mesh_fields(m.vertex, false, &v);
    if (std::none_of(fields.begin(), fields.end(), [](const MeshField& f) { return f.semantic == "air.position"; })) {
        fail(cur_loc_, "the vertices of a mesh have no [[position]]");
    }
    mesh_fields(m.primitive, true, &p);
    const uint32_t vl = md_list(std::move(v)), pl = md_list(std::move(p));
    return md_list({md_str("air.mesh_type_info"), vl, pl, md_u32(m.vertices), md_u32(m.primitives), md_str("air." + m.topology)});
}

// A member function of a mesh or a mesh_grid_properties.
RVal Compiler::mesh_call(const LV& obj, const std::string& method, const Expr& call) {
    const SrcLoc l = call.loc;
    if (const_only_) fail(l, "not a constant expression");
    const size_t argc = call.kids.size() - 1;
    const int u = t_scalar(SK::UInt);
    const auto need = [&](size_t n) {
        if (argc != n) fail(l, method + "() takes " + std::to_string(n) + " argument(s)");
    };
    const auto arg = [&](size_t k, int t) { return convert(rv(*call.kids[k + 1]), t, call.kids[k + 1]->loc).v; };
    const RVal none{~0u, t_void()};
    if (ty(obj.t).k == MType::MeshGrid) {
        if (method != "set_threadgroups_per_grid") fail(l, "mesh_grid_properties has no '" + method + "'");
        need(1);
        i_call("air.set_threadgroups_per_grid_mesh_properties", a_void(), {obj.v, arg(0, t_vec(SK::UInt, 3))});
        return none;
    }
    const MeshInfo m = meshes_[static_cast<size_t>(ty(obj.t).sid)];
    if (method == "set_primitive_count") {
        need(1);
        i_call("air.set_primitive_count_mesh", a_void(), {obj.v, arg(0, u)});
        return none;
    }
    if (method == "set_index") {
        need(2);
        const uint32_t at = arg(0, u);
        i_call("air.set_index_mesh", a_void(), {obj.v, at, arg(1, t_scalar(SK::UChar))});
        return none;
    }
    if (method == "set_indices") {
        need(2);
        const uint32_t at = arg(0, u);
        const RVal v = rv(*call.kids[2]);
        if (!is_num(v.t) || (width(v.t) != 2 && width(v.t) != 4) || !is_int_sk(sk(v.t))) fail(l, "set_indices() takes a uchar2 or uchar4");
        const int vt = t_vec(SK::UChar, width(v.t));
        i_call("air.set_indices_mesh." + suffix(vt), a_void(), {obj.v, at, convert(v, vt, l).v});
        return none;
    }
    const bool primitive = method == "set_primitive";
    if (!primitive && method != "set_vertex") fail(l, "mesh has no '" + method + "'");
    need(2);
    const int st = primitive ? m.primitive : m.vertex;
    if (st < 0) fail(l, "set_primitive() on a mesh without primitive data");
    const uint32_t at = arg(0, u);
    const Expr& ve = *call.kids[2];
    RVal v;
    if (ve.kind == Expr::InitList) {
        v = {alloca_of(st), st};
        init_memory(v.v, st, ve);
        v.v = i_load(v.v, st);
    } else {
        v = rv(ve);
    }
    if (v.t != st) fail(ve.loc, method + "() takes a " + type_str(st) + ", not a " + type_str(v.t));
    const std::vector<StructInfo::Member> members = structs_[static_cast<size_t>(ty(st).sid)].members;
    for (const MeshField& f : mesh_fields(st, primitive, nullptr)) {
        const int t = members[f.member].type;
        RVal x{agg_elem(v.v, f.member, air_t(t)), t};
        if (f.semantic == "data") {
            if (sk(t) == SK::Bool) x = convert(x, t_vec(SK::UInt, width(t)), l);
            i_call(std::string(primitive ? "air.set_primitive_data_mesh." : "air.set_vertex_data_mesh.") + suffix(x.t), a_void(), {obj.v, c_i32(f.index), at, x.v});
        } else if (f.semantic == "air.clip_distance") {
            const uint32_t n = ty(t).k == MType::Array ? ty(t).n : width(t);
            for (uint32_t k = 0; k < n; ++k) {
                const RVal d = ty(t).k == MType::Array ? RVal{agg_elem(x.v, k, air_t(ty(t).elem)), ty(t).elem} : swizzle_rv(x, {static_cast<uint8_t>(k)});
                i_call("air.set_clip_distance_mesh", a_void(), {obj.v, c_i32(k), at, convert(d, t_scalar(SK::Float), l).v});
            }
        } else {
            const int want = f.semantic == "air.position"           ? t_vec(SK::Float, 4)
                             : f.semantic == "air.point_size"       ? t_scalar(SK::Float)
                             : f.semantic == "air.primitive_culled" ? t_scalar(SK::Bool)
                                                                    : u;
            i_call("air.set_" + f.semantic.substr(4) + "_mesh", a_void(), {obj.v, at, convert(x, want, l).v});
        }
    }
    return none;
}
