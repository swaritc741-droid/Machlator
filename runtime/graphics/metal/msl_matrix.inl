// Part of msl_to_air.cpp: SIMD-group matrices (simdgroup_half8x8, simdgroup_float8x8), as Apple's compiler writes them:
// <64 x half> values and air.simdgroup_matrix_8x8_* calls (lowered in air_lower_matrix.cpp). Included inside namespace
// machlator::gfx::metal::msl.

// a * b, a * b + c with a third operand, as a matrix of the type `to`.
RVal Compiler::simd_matrix_multiply(int to, const std::vector<RVal>& args, SrcLoc l) {
    const auto sfx = [&](int t) { return std::string(ty(t).s == SK::Half ? ".v64f16" : ".v64f32"); };
    std::string name = std::string("air.simdgroup_matrix_8x8_") + (args.size() == 2 ? "multiply" : "multiply_accumulate") + sfx(to);
    std::vector<uint32_t> av;
    for (const RVal& a : args) {
        if (!is_simd_mat(a.t)) fail(l, "a product of SIMD-group matrices with a " + type_str(a.t));
        name += sfx(a.t);
        av.push_back(a.v);
    }
    return {i_call(name, air_t(to), av), to};
}

// simdgroup_load / simdgroup_store / simdgroup_multiply / simdgroup_multiply_accumulate. Type -1: another name.
RVal Compiler::simd_matrix_call(const std::string& name, const Expr& call, SrcLoc l) {
    const size_t argc = call.kids.size() - 1;
    const RVal none{~0u, t_void()};
    const bool load = name == "simdgroup_load";
    const auto variable = [&](const Expr& e) {
        const LV m = eval(e);
        if (m.k != LV::Mem || m.as != 0 || !is_simd_mat(m.t)) fail(e.loc, name + " needs a SIMD-group matrix variable");
        return m;
    };
    if (name == "simdgroup_multiply" || name == "simdgroup_multiply_accumulate") {
        const size_t want = name == "simdgroup_multiply" ? 3 : 4;
        if (argc != want) fail(l, name + " takes " + std::to_string(want) + " arguments");
        const LV to = variable(*call.kids[1]);
        std::vector<RVal> args;
        for (size_t k = 2; k <= argc; ++k) args.push_back(rv(*call.kids[k]));
        i_store(to.v, simd_matrix_multiply(to.t, args, l).v);
        return none;
    }
    if (!load && name != "simdgroup_store") return {};
    // (matrix, pointer, elements_per_row = 8, ulong2 origin = 0 (column, row), transpose = false). The call takes the size of
    // the memory, the steps between columns and between rows, and the origin; for a transposed matrix each the other way round.
    if (argc < 2 || argc > 5) fail(l, name + " takes a matrix, a pointer, [the row's length, the origin, transpose]");
    const LV to = load ? variable(*call.kids[1]) : LV{};
    const RVal m = load ? RVal{~0u, to.t} : rv(*call.kids[1]);
    if (!is_simd_mat(m.t)) fail(l, name + " of a " + type_str(m.t));
    LV p = eval(*call.kids[2]);
    if (p.k == LV::Mem && p.swz.empty() && ty(p.t).k == MType::Array) {
        p.v = i_gep(p.v, air_t(p.t), {c_i32(0), c_i32(0)});
        p.t = ty(p.t).elem;
        p.k = LV::BufPtr;
    }
    // Halves of 32-bit threadgroup words: the call gets the words' pointer, the halves before the first are in its origin.
    const bool words = p.part_t >= 0;
    if (p.k != LV::BufPtr || p.view_t >= 0 || (words ? p.part_t : p.t) != t_scalar(ty(m.t).s) || p.as == 6) {
        fail(call.kids[2]->loc, name + " needs a pointer to " + sk_name(ty(m.t).s) + "s in device, constant or threadgroup memory");
    }
    const int w = t_scalar(SK::ULong), w2 = t_vec(SK::ULong, 2);
    const auto number = [&](int64_t v) { return RVal{make_scalar_const(SK::ULong, CNum{static_cast<double>(v), v}), w}; };
    const RVal row = argc > 2 ? convert(rv(*call.kids[3]), w, l) : number(8);
    const RVal at = argc > 3 ? convert(rv(*call.kids[4]), w2, l) : splat(number(0), 2);
    const RVal turn = argc > 4 ? to_scalar_bool(rv(*call.kids[5]), l) : RVal{c_bool(false), t_scalar(SK::Bool)};
    const auto either = [&](RVal plain, RVal turned) {
        if (is_const(turn.v)) return cnum(turn.v, SK::Bool).i ? turned.v : plain.v;
        return i_select(splat(turn, 2).v, turned.v, plain.v, air_t(w2));
    };
    const uint32_t size = either(construct(w2, {row, number(8)}, l), construct(w2, {number(8), row}, l));
    const uint32_t step = either(construct(w2, {number(1), row}, l), construct(w2, {row, number(1)}, l));
    uint32_t origin = either(at, swizzle_rv(at, {1, 0}));
    if (words && !p.optv.empty()) {
        const RVal n = convert(p.optv[0], w, l);
        const uint32_t past = either(construct(w2, {n, number(0)}, l), construct(w2, {number(0), n}, l));
        origin = arith("+", {origin, w2}, {past, w2}, l).v;
    }
    const std::string f = ty(m.t).s == SK::Half ? "f16" : "f32";
    const std::string fn = std::string("air.simdgroup_matrix_8x8_") + (load ? "load" : "store") + ".v64" + f + ".p" + std::to_string(p.as) + f;
    if (load) i_store(to.v, i_call(fn, air_t(m.t), {p.v, size, step, origin}));
    else i_call(fn, a_void(), {m.v, p.v, size, step, origin});
    return none;
}
