// metal_runtime.cpp, part: Skinning, LRZ stencil and compute threadgroup statistics.
// skin_stats, lrz_stats, cs_tg_stats: counted per draw / dispatch, one log line each every 10 s.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Vertices drawn by skinned vertex shaders (spirv_vs_skinned) against all others, by kind of pass: G-buffer (depth
// and three or more colour targets), depth-only (shadows, depth prepass) and the rest. Counted per encoder and added
// once per pass; one log line every 10 s with per-frame averages. It tells whether skinning the characters once per
// frame and reusing the result in the later passes could pay: only the vertices of the second and later passes of a
// mesh would be saved.
namespace skin_stats {
std::atomic<uint64_t> g_skin_v[3], g_static_v[3], g_skin_d[3];
inline void count_draw(MlrMTLRenderCommandEncoder* enc, uint64_t verts) {
    const MlrMTLFunction* vs = enc->active_pso ? enc->active_pso->vertex_fn : nullptr;
    if (vs && vs->skinned) {
        enc->skin_verts += verts;
        ++enc->skin_draws;
    } else {
        enc->static_verts += verts;
    }
}
inline void add_pass(const MlrMTLRenderCommandEncoder* enc) {
    const int k = enc->pass_kind < 3 ? enc->pass_kind : 0;
    if (enc->skin_verts) g_skin_v[k].fetch_add(enc->skin_verts, std::memory_order_relaxed);
    if (enc->static_verts) g_static_v[k].fetch_add(enc->static_verts, std::memory_order_relaxed);
    if (enc->skin_draws) g_skin_d[k].fetch_add(enc->skin_draws, std::memory_order_relaxed);
}
// Called from the present path under its statistics lock, once per game frame (generated frames are not counted).
void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    uint64_t sv[3], st[3], sd[3];
    for (int k = 0; k < 3; ++k) {
        sv[k] = g_skin_v[k].exchange(0, std::memory_order_relaxed);
        st[k] = g_static_v[k].exchange(0, std::memory_order_relaxed);
        sd[k] = g_skin_d[k].exchange(0, std::memory_order_relaxed);
    }
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    MLR_LOGI(kTag, "Skinning %.1fs, per game frame: skinned vertices G-buffer %.0fk (%.0f draws), depth-only %.0fk "
             "(%.0f draws), other %.0fk (%.0f draws); static vertices G-buffer %.0fk, depth-only %.0fk, other %.0fk",
             secs, sv[1] / frames / 1e3, sd[1] / frames, sv[2] / frames / 1e3, sd[2] / frames, sv[0] / frames / 1e3,
             sd[0] / frames, st[1] / frames / 1e3, st[2] / frames / 1e3, st[0] / frames / 1e3);
}
}  // namespace skin_stats

// G-buffer draws frame by frame (0.4.45, Death Stranding: big rocks blink in and out while the player stands still;
// occlusion culling, memory budget and synchronisation ruled out). The G-buffer passes of each game frame (depth and
// three or more colour targets, pass_kind 1) are summed: draws, instances of the direct draws, vertex invocations,
// indirect draws. One "GBUF" line a second lists the draws of every frame of that second and the range of the others:
// draws that come and go while the view stays put = the game does not submit the objects in some frames (a CPU-side
// decision); steady numbers = they are submitted and lost on the GPU.
// 0.4.50: each frame entry also tells the draw calls the game made in those passes (recorded or not) and the parallel
// sub-encoders: made / drawn in / with a recorded draw. Draws the game makes on a sub-encoder that no longer records
// (after its endEncoding or its parallel encoder's) and sub-encoders made with no recording target are counted run-wide.
// Only with performance diagnostics since 0.5.83: nothing but these lines reads any of it.
namespace gbuf_log {
std::mutex g_mtx;  // a leaf
uint64_t g_draws = 0, g_inst = 0, g_verts = 0, g_indirect = 0, g_passes = 0;  // this frame's, under g_mtx
uint64_t g_calls = 0, g_subs = 0, g_subs_called = 0, g_subs_drew = 0;       // this frame's, under g_mtx
// Draws dropped this frame: made on a sub-encoder that records nothing any more, or put off (pipeline not ready) and
// found their pass no longer recording when replayed (record_postponed).
std::atomic<uint32_t> g_lost{0};
std::atomic<uint32_t> g_subs_unrecorded{0};  // sub-encoders made without a recording target (this frame)
// Top of every draw entry: one call the game made, whatever becomes of it.
inline void note_call(MlrMTLRenderCommandEncoder* enc) {
    if (!enc) return;
    ++enc->prof_calls;
    if (enc->parallel_child &&
        (!enc->rec || enc->rec->cmd == VK_NULL_HANDLE || enc->rec->committed || !enc->in_render_pass)) {
        g_lost.fetch_add(1, std::memory_order_relaxed);
    }
}
// 0.4.51: the G-buffer draws one by one. A frame with many more draws than the one before it (or many fewer) is
// compared with it draw by draw ("GBUF diff" lines): which draws only the fuller frame has (shaders, mesh, instances,
// sub-encoder and call number), whether the shorter one has draws of its own instead (another LOD), and whether the
// same draws were missing before. Identity of a draw: kind, both shaders, index (or argument) buffer, offset, count,
// base vertex; instance count, base instance and the argument buffer address are shown but not compared.
struct DrawRec {
    uint64_t vs = 0, fs = 0;    // first 8 bytes of the shaders' hashes (printed as their hex, as in "vs:" tags)
    const void* buf = nullptr;  // index buffer (indexed kinds), argument buffer (drawIndirect), null otherwise
    uint64_t off = 0;           // index-buffer offset / first vertex / argument offset (drawIndirect)
    uint64_t off2 = 0;          // argument offset of drawIndexedIndirect
    uint64_t ab = 0;            // device address bound at vertex buffer index 2 (the shader converter's top-level table)
    uint32_t count = 0, inst = 0, base_inst = 0;
    int32_t base_vertex = 0;
    uint16_t sub = 0, pos = 0;  // sub-encoder (1-based, 0 = plain encoder) and the draw call's number on it
    uint8_t kind = 0, pass = 0; // kind: 0 draw, 1 patches, 2 indexed, 3 indirect, 4 indexed indirect
};
std::vector<DrawRec> g_frame;  // this frame's, under g_mtx
inline uint64_t fn_hash8(const MlrMTLFunction* fn) {
    if (!fn) return 0;
    uint64_t h = 0;
    for (int i = 0; i < 8; ++i) h = (h << 8) | fn->meta.hash[i];
    return h;
}
// After each recorded draw.
inline void note_draw(MlrMTLRenderCommandEncoder* enc, uint8_t kind, const void* buf, uint64_t off, uint64_t off2,
                      uint64_t count, uint64_t inst, int64_t base_vertex, uint64_t base_inst) {
    if (!g_perf_diag) return;
    const MlrMTLRenderCommandEncoder* pk = enc->parallel_child && enc->parallel_root ? enc->parallel_root : enc;
    if (pk->pass_kind != 1) return;
    if (!enc->gbuf_draws) enc->gbuf_draws = new std::vector<DrawRec>();
    if (enc->gbuf_draws->size() >= 8192) return;
    DrawRec r;
    r.vs = fn_hash8(enc->active_pso ? enc->active_pso->vertex_fn : nullptr);
    r.fs = fn_hash8(enc->active_pso ? enc->active_pso->fragment_fn : nullptr);
    r.buf = buf;
    r.off = off;
    r.off2 = off2;
    r.ab = enc->vs_buf_base[2];
    r.count = static_cast<uint32_t>(count);
    r.inst = static_cast<uint32_t>(inst);
    r.base_inst = static_cast<uint32_t>(base_inst);
    r.base_vertex = static_cast<int32_t>(base_vertex);
    r.sub = static_cast<uint16_t>(enc->parallel_idx);
    r.pos = static_cast<uint16_t>(std::min<uint32_t>(enc->prof_calls, 0xFFFFu));
    r.kind = kind;
    enc->gbuf_draws->push_back(r);
}
// Parallel encoder's endEncoding, sub-encoders in their order.
inline void fold_sub(MlrMTLRenderCommandEncoder* root, MlrMTLRenderCommandEncoder* sub) {
    if (!sub->gbuf_draws) return;
    if (root) {
        if (!root->gbuf_draws) root->gbuf_draws = new std::vector<DrawRec>();
        root->gbuf_draws->insert(root->gbuf_draws->end(), sub->gbuf_draws->begin(), sub->gbuf_draws->end());
    }
    delete sub->gbuf_draws;
    sub->gbuf_draws = nullptr;
}
struct DrawKey {
    uint64_t vs, fs, off;
    const void* buf;
    uint32_t count;
    int32_t base_vertex;
    uint8_t kind;
    bool operator==(const DrawKey& o) const {
        return vs == o.vs && fs == o.fs && off == o.off && buf == o.buf && count == o.count &&
               base_vertex == o.base_vertex && kind == o.kind;
    }
};
struct DrawKeyHash {
    size_t operator()(const DrawKey& k) const {
        uint64_t h = k.vs * 0x9E3779B97F4A7C15ull;
        h ^= k.fs + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2);
        h ^= k.off * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
        h ^= reinterpret_cast<uintptr_t>(k.buf) + (h << 6) + (h >> 2);
        h ^= (static_cast<uint64_t>(k.count) << 8 | k.kind) + (static_cast<uint64_t>(static_cast<uint32_t>(k.base_vertex)) << 40) +
             (h << 6) + (h >> 2);
        return static_cast<size_t>(h);
    }
};
inline DrawKey key_of(const DrawRec& r) { return {r.vs, r.fs, r.off, r.buf, r.count, r.base_vertex, r.kind}; }
constexpr const char* kKindName[5] = {"draw", "patches", "indexed", "indirect", "idx-indirect"};
// Draws of one side grouped by shaders and kind: "kind vs:.. fs:.. xN (instances a..b)", the largest groups first.
inline std::string group_line(const std::vector<DrawRec>& v, const std::vector<uint32_t>& idx, size_t top) {
    struct G {
        uint32_t n = 0, imin = ~0u, imax = 0;
    };
    std::map<std::tuple<uint8_t, uint64_t, uint64_t>, G> g;
    for (uint32_t i : idx) {
        G& e = g[{v[i].kind, v[i].vs, v[i].fs}];
        ++e.n;
        e.imin = std::min(e.imin, v[i].inst);
        e.imax = std::max(e.imax, v[i].inst);
    }
    std::vector<std::pair<std::tuple<uint8_t, uint64_t, uint64_t>, G>> s(g.begin(), g.end());
    std::sort(s.begin(), s.end(), [](const auto& a, const auto& b) { return a.second.n > b.second.n; });
    std::string out;
    for (size_t i = 0; i < s.size() && i < top; ++i) {
        char b[112];
        std::snprintf(b, sizeof(b), "%s%s vs:%012llx fs:%012llx x%u (inst %u..%u)", out.empty() ? "" : " | ",
                      kKindName[std::get<0>(s[i].first) % 5],
                      static_cast<unsigned long long>(std::get<1>(s[i].first) >> 16),
                      static_cast<unsigned long long>(std::get<2>(s[i].first) >> 16), s[i].second.n, s[i].second.imin,
                      s[i].second.imax);
        out += b;
    }
    if (s.size() > top) out += " | ...";
    return out;
}
// Per pass / sub-encoder of one side: "p0s2 110/100 @1..110" = draws there / of them only on this side, call numbers
// of those.
inline std::string sub_line(const std::vector<DrawRec>& v, const std::vector<uint32_t>& only) {
    struct S {
        uint32_t n = 0, only = 0, pmin = ~0u, pmax = 0;
    };
    std::map<uint32_t, S> m;
    for (const DrawRec& r : v) ++m[static_cast<uint32_t>(r.pass) << 16 | r.sub].n;
    for (uint32_t i : only) {
        S& e = m[static_cast<uint32_t>(v[i].pass) << 16 | v[i].sub];
        ++e.only;
        e.pmin = std::min<uint32_t>(e.pmin, v[i].pos);
        e.pmax = std::max<uint32_t>(e.pmax, v[i].pos);
    }
    std::string out;
    size_t shown = 0;
    for (const auto& [k, e] : m) {
        if (++shown > 24) {
            out += " ...";
            break;
        }
        char b[64];
        int n = std::snprintf(b, sizeof(b), "%sp%us%u %u/%u", out.empty() ? "" : " ", k >> 16, k & 0xFFFFu, e.n, e.only);
        if (e.only) std::snprintf(b + n, sizeof(b) - n, " @%u..%u", e.pmin, e.pmax);
        out += b;
    }
    return out;
}
inline std::string examples_line(const std::vector<DrawRec>& v, const std::vector<uint32_t>& idx, size_t top) {
    std::string out;
    for (size_t i = 0; i < idx.size() && i < top; ++i) {
        const DrawRec& r = v[idx[i]];
        char b[200];
        std::snprintf(b, sizeof(b), "%sp%us%u#%u %s vs:%012llx fs:%012llx buf %p +%llu n=%u i=%u bv=%d bi=%u%s ab=0x%llx",
                      out.empty() ? "" : " | ", r.pass, r.sub, r.pos, kKindName[r.kind % 5],
                      static_cast<unsigned long long>(r.vs >> 16), static_cast<unsigned long long>(r.fs >> 16), r.buf,
                      static_cast<unsigned long long>(r.off), r.count, r.inst, r.base_vertex, r.base_inst,
                      r.kind == 4 ? (" args+" + std::to_string(r.off2)).c_str() : "",
                      static_cast<unsigned long long>(r.ab));
        out += b;
    }
    if (idx.size() > top) out += " | ...";
    return out;
}
// How many of `v` (places in the frame before, in this frame's order) are out of order: all but the longest rising run.
inline uint32_t moved(const std::vector<uint32_t>& v) {
    std::vector<uint32_t> tail;
    for (uint32_t x : v) {
        auto it = std::lower_bound(tail.begin(), tail.end(), x);
        if (it == tail.end()) tail.push_back(x);
        else *it = x;
    }
    return static_cast<uint32_t>(v.size() - tail.size());
}
// Compares this frame's draws with the frame before's when their numbers differ by a quarter and 20 or more.
inline void diff_frames(const std::vector<DrawRec>& cur, const std::vector<DrawRec>& prev, uint64_t fno, int64_t now_ns) {
    static int64_t s_last_ns = 0;
    static uint32_t s_reports = 0;
    static std::unordered_set<DrawKey, DrawKeyHash> s_seen;  // draws found only in the fuller frame in earlier reports
    const size_t a = cur.size(), b = prev.size();
    const size_t hi = std::max(a, b), lo = std::min(a, b);
    // 0.4.52: neighbours of about the same size too (within 5 %), shorter: do the instance counts change between two
    // full (or two short) frames as well, or only between a full and a short one?
    const bool big_change = hi >= lo + 20 && hi * 4 >= lo * 5;
    if (!big_change) {
        static int64_t s_same_ns = 0;
        static uint32_t s_same = 0;
        if (lo < 100 || hi * 20 > lo * 21 || s_same >= 60 || now_ns - s_same_ns < 2'000'000'000LL) return;
        s_same_ns = now_ns;
        ++s_same;
        std::unordered_map<DrawKey, std::vector<uint32_t>, DrawKeyHash> keys;
        keys.reserve(prev.size());
        for (uint32_t i = 0; i < prev.size(); ++i) keys[key_of(prev[i])].push_back(i);
        uint32_t both = 0, diff = 0, more = 0;
        std::vector<uint32_t> only_cur, places;
        for (uint32_t i = 0; i < cur.size(); ++i) {
            const DrawRec& r = cur[i];
            auto it = keys.find(key_of(r));
            if (it == keys.end() || it->second.empty()) {
                only_cur.push_back(i);
                continue;
            }
            // Of several draws of one mesh the one with as many instances, else the first left.
            std::vector<uint32_t>& c = it->second;
            auto same = std::find_if(c.begin(), c.end(), [&](uint32_t j) { return prev[j].inst == r.inst; });
            if (same == c.end()) same = c.begin();
            const DrawRec& o = prev[*same];
            places.push_back(*same);
            c.erase(same);
            ++both;
            if (o.inst != r.inst) ++diff;
            if (r.inst > o.inst) ++more;
        }
        MLR_LOGI(kTag, "GBUF same-size #%u at frame %llu: this frame %zu draws, the one before %zu -> only in this %u, "
                 "only in the one before %zu, in both %u (instance count differs in %u: more in this %u, fewer %u; %u of them "
                 "drawn at another place in the order)%s%s",
                 s_same, static_cast<unsigned long long>(fno), a, b, static_cast<uint32_t>(only_cur.size()), b - both, both,
                 diff, more, diff - more, moved(places), only_cur.empty() ? "" : " | only in this: ",
                 examples_line(cur, only_cur, 6).c_str());
        return;
    }
    if (s_reports >= 80 || now_ns - s_last_ns < 1'000'000'000LL) return;
    s_last_ns = now_ns;
    ++s_reports;
    const bool cur_full = a >= b;
    const std::vector<DrawRec>& big = cur_full ? cur : prev;
    const std::vector<DrawRec>& small = cur_full ? prev : cur;
    std::unordered_map<DrawKey, std::vector<uint32_t>, DrawKeyHash> by_key;
    by_key.reserve(small.size());
    for (uint32_t i = 0; i < small.size(); ++i) by_key[key_of(small[i])].push_back(i);
    std::vector<uint32_t> only_big, only_small;
    uint32_t both = 0, inst_diff = 0, inst_more = 0;
    for (uint32_t i = 0; i < big.size(); ++i) {
        auto it = by_key.find(key_of(big[i]));
        if (it == by_key.end() || it->second.empty()) {
            only_big.push_back(i);
            continue;
        }
        const uint32_t j = it->second.back();
        it->second.pop_back();
        ++both;
        if (small[j].inst != big[i].inst) ++inst_diff;
        if (big[i].inst > small[j].inst) ++inst_more;
    }
    for (const auto& [k, v] : by_key) only_small.insert(only_small.end(), v.begin(), v.end());
    std::sort(only_small.begin(), only_small.end());
    uint32_t seen_before = 0;
    for (uint32_t i : only_big) {
        const DrawKey k = key_of(big[i]);
        if (s_seen.count(k)) ++seen_before;
        else if (s_seen.size() < 20000) s_seen.insert(k);
    }
    MLR_LOGI(kTag, "GBUF diff #%u at frame %llu: this frame %zu draws, the one before %zu -> only in the fuller (%s) %zu, "
             "only in the shorter %zu, in both %u (instance count differs in %u: more instances in the fuller %u, fewer "
             "%u); of the fuller's own draws %u were missing in an earlier report too | fuller by pass/sub-encoder "
             "(draws/only there @call numbers): %s | shorter: %s", s_reports, static_cast<unsigned long long>(fno), a, b,
             cur_full ? "this" : "before", only_big.size(), only_small.size(), both, inst_diff, inst_more,
             inst_diff - inst_more, seen_before, sub_line(big, only_big).c_str(),
             sub_line(small, only_small).c_str());
    MLR_LOGI(kTag, "GBUF diff #%u only in the fuller, by shaders: %s", s_reports, group_line(big, only_big, 14).c_str());
    MLR_LOGI(kTag, "GBUF diff #%u only in the fuller, first draws: %s", s_reports, examples_line(big, only_big, 10).c_str());
    if (!only_small.empty()) {
        MLR_LOGI(kTag, "GBUF diff #%u only in the shorter, by shaders: %s | first draws: %s", s_reports,
                 group_line(small, only_small, 8).c_str(), examples_line(small, only_small, 6).c_str());
    }
}
inline void add_pass(MlrMTLRenderCommandEncoder* enc) {
    if (!g_perf_diag || enc->pass_kind != 1) return;
    std::lock_guard l(g_mtx);
    if (enc->gbuf_draws) {
        const uint8_t pass = static_cast<uint8_t>(std::min<uint64_t>(g_passes, 255));
        for (DrawRec& r : *enc->gbuf_draws) r.pass = pass;
        if (g_frame.size() < 32768) g_frame.insert(g_frame.end(), enc->gbuf_draws->begin(), enc->gbuf_draws->end());
        delete enc->gbuf_draws;
        enc->gbuf_draws = nullptr;
    }
    g_calls += enc->prof_calls;
    g_subs += enc->par_subs;
    g_subs_called += enc->par_subs_called;
    g_subs_drew += enc->par_subs_drew;
    g_draws += enc->prof_draws;
    g_inst += enc->prof_inst;
    g_verts += enc->prof_verts;
    g_indirect += enc->prof_indirect;
    ++g_passes;
}
// Once per game frame, from the present path (as skin_stats::maybe_log).
void on_frame(int64_t now_ns) {
    if (!g_perf_diag) return;
    static int64_t s_start_ns = 0;
    static std::string s_seq;
    static uint32_t s_frames = 0, s_shown = 0;
    static uint64_t s_inst_min = ~0ull, s_inst_max = 0, s_v_min = ~0ull, s_v_max = 0, s_ind_max = 0, s_pass_max = 0;
    uint64_t d, in, v, ind, ps, calls, subs, subs_called, subs_drew;
    static std::vector<DrawRec> s_cur, s_prev;
    const uint64_t fno = g_present_count.load(std::memory_order_relaxed);  // as in the CULL lines
    {
        std::lock_guard l(g_mtx);
        s_cur.swap(g_frame);
        g_frame.clear();
        d = g_draws;
        in = g_inst;
        v = g_verts;
        ind = g_indirect;
        ps = g_passes;
        calls = g_calls;
        subs = g_subs;
        subs_called = g_subs_called;
        subs_drew = g_subs_drew;
        g_draws = g_inst = g_verts = g_indirect = g_passes = 0;
        g_calls = g_subs = g_subs_called = g_subs_drew = 0;
    }
    const uint32_t lost = g_lost.exchange(0, std::memory_order_relaxed);
    const uint32_t unrec = g_subs_unrecorded.exchange(0, std::memory_order_relaxed);
    static uint64_t s_lost_run = 0, s_unrec_run = 0;
    s_lost_run += lost;
    s_unrec_run += unrec;
    if (ps == 0 && s_frames == 0) return;  // no G-buffer pass seen (menus, other games before their first one)
    // In the culling kernel's watch windows every frame's G-buffer draws, to set next to its CULL lines.
    if (cull_watch::window_now()) {
        MLR_LOGI(kTag, "GBUF frame %llu: %llu draws, %llu sub-encoders", static_cast<unsigned long long>(fno),
                 static_cast<unsigned long long>(d), static_cast<unsigned long long>(subs));
    }
    if (!s_cur.empty() && !s_prev.empty()) diff_frames(s_cur, s_prev, fno, now_ns);
    s_prev.swap(s_cur);
    s_cur.clear();
    if (s_start_ns == 0) s_start_ns = now_ns;
    if (s_shown < 48) {
        char b[96];
        int k = std::snprintf(b, sizeof(b), "%s%llu/%llu@%llu/%llu/%llu", s_shown ? " " : "",
                              static_cast<unsigned long long>(d), static_cast<unsigned long long>(calls),
                              static_cast<unsigned long long>(subs), static_cast<unsigned long long>(subs_called),
                              static_cast<unsigned long long>(subs_drew));
        if (lost || unrec) std::snprintf(b + k, sizeof(b) - k, "!%u/%u", lost, unrec);
        s_seq += b;
        ++s_shown;
    }
    ++s_frames;
    s_inst_min = std::min(s_inst_min, in);
    s_inst_max = std::max(s_inst_max, in);
    s_v_min = std::min(s_v_min, v);
    s_v_max = std::max(s_v_max, v);
    s_ind_max = std::max(s_ind_max, ind);
    s_pass_max = std::max(s_pass_max, ps);
    if (now_ns - s_start_ns < 1'000'000'000LL) return;
    MLR_LOGI(kTag, "GBUF %u frames: draws per frame [%s%s] (recorded draws/draw calls@sub-encoders made/drawn in/with "
             "a recorded draw[!draws dropped: on a finished sub-encoder or put off past their pass / sub-encoders "
             "without recording]; run: %llu / %llu) | "
             "instances %llu..%llu, vertex invocations %.0fk..%.0fk, "
             "indirect draws up to %llu, G-buffer passes up to %llu a frame",
             s_frames, s_seq.c_str(), s_frames > s_shown ? " ..." : "", static_cast<unsigned long long>(s_lost_run),
             static_cast<unsigned long long>(s_unrec_run), static_cast<unsigned long long>(s_inst_min),
             static_cast<unsigned long long>(s_inst_max), static_cast<double>(s_v_min) / 1e3,
             static_cast<double>(s_v_max) / 1e3, static_cast<unsigned long long>(s_ind_max),
             static_cast<unsigned long long>(s_pass_max));
    s_start_ns = now_ns;
    s_seq.clear();
    s_frames = s_shown = 0;
    s_inst_min = s_v_min = ~0ull;
    s_inst_max = s_v_max = s_ind_max = s_pass_max = 0;
}
}  // namespace gbuf_log

// Geometry per mesh (0.2.16, performance diagnostics only): Palworld draws ~27 M indices a frame at its Low settings
// (13.7 M in G-buffer passes, 13.7 M depth-only) and is vertex-bound. Each indexed draw is keyed by index buffer +
// offset + index count + vertex shader (one mesh section at one LOD: UE gives every LOD its own index range), counted
// with its instances; every 10 s the top meshes by indices with their pass kinds, and for each one's index buffer the
// other index ranges drawn from it (a buffer drawn with one large count only, near and far alike, suggests LOD 0
// everywhere). Plus the share of instanced draws (foliage / HISM) in the total.
namespace geo_stats {
struct Key {
    const void* ib;
    uint64_t off;
    uint32_t count;
    const void* vs;
    bool operator==(const Key& o) const { return ib == o.ib && off == o.off && count == o.count && vs == o.vs; }
};
struct KeyHash {
    size_t operator()(const Key& k) const {
        uint64_t h = reinterpret_cast<uintptr_t>(k.ib) * 0x9E3779B97F4A7C15ull;
        h ^= (k.off + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2));
        h ^= (static_cast<uint64_t>(k.count) * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2));
        h ^= (reinterpret_cast<uintptr_t>(k.vs) + (h << 6) + (h >> 2));
        return static_cast<size_t>(h);
    }
};
struct Agg {
    uint64_t draws = 0, inst = 0, idx = 0, max_inst = 0;
    uint64_t idx_kind[3]{};
    uint64_t ib_addr = 0;
    std::string vs_tag;
};
std::mutex g_mtx;
std::unordered_map<Key, Agg, KeyHash> g_map;  // guarded by g_mtx; emptied by every log
uint64_t g_dropped = 0;                      // guarded by g_mtx: draws of new keys past kMaxKeys

inline void count_indexed(const MlrMTLRenderCommandEncoder* enc, const MlrMTLBuffer* ib, uint64_t off, uint64_t count,
                          uint64_t inst) {
    if (!g_perf_diag || !ib) return;
    constexpr size_t kMaxKeys = 20000;
    const MlrMTLFunction* vs = enc->active_pso ? enc->active_pso->vertex_fn : nullptr;
    const uint64_t n = std::max<uint64_t>(1, inst);
    const int k = enc->pass_kind < 3 ? enc->pass_kind : 0;
    const Key key{ib, off, static_cast<uint32_t>(count), vs};
    std::lock_guard lk(g_mtx);
    auto it = g_map.find(key);
    if (it == g_map.end()) {
        if (g_map.size() >= kMaxKeys) {
            ++g_dropped;
            return;
        }
        it = g_map.emplace(key, Agg{}).first;
        it->second.ib_addr = ib->vk_buf.device_address;
        it->second.vs_tag = vs ? trace_fn_tag(vs) : std::string("vs:?");
    }
    Agg& a = it->second;
    ++a.draws;
    a.inst += n;
    a.idx += count * n;
    a.idx_kind[k] += count * n;
    a.max_inst = std::max(a.max_inst, n);
}

void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    std::vector<std::pair<Key, Agg>> v;
    uint64_t dropped = 0;
    {
        std::lock_guard lk(g_mtx);
        v.reserve(g_map.size());
        for (auto& [k, a] : g_map) v.emplace_back(k, std::move(a));
        g_map.clear();
        dropped = g_dropped;
        g_dropped = 0;
    }
    if (v.empty() || !g_perf_diag) return;
    uint64_t total = 0, inst_idx = 0, draws = 0, kind[3]{};
    // Per index buffer: its index ranges (count -> draws), to see whether more than one LOD of a mesh is drawn.
    std::unordered_map<const void*, std::map<uint32_t, uint64_t>> per_ib;
    for (const auto& [k, a] : v) {
        total += a.idx;
        draws += a.draws;
        if (a.max_inst > 1) inst_idx += a.idx;
        for (int i = 0; i < 3; ++i) kind[i] += a.idx_kind[i];
        per_ib[k.ib][k.count] += a.draws;
    }
    std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second.idx > y.second.idx; });
    uint64_t top_sum = 0;
    for (size_t i = 0; i < v.size() && i < 16; ++i) top_sum += v[i].second.idx;
    MLR_LOGI(kTag, "Geometry %.1fs, per frame: %.0fk indices in %.0f indexed draws of %zu meshes (index range + vertex "
             "shader) | G-buffer %.0fk, depth-only %.0fk, other %.0fk | instanced draws carry %.0f%% | top 16 meshes "
             "%.0f%% of all%s", secs, total / frames / 1e3, draws / frames, v.size(), kind[1] / frames / 1e3,
             kind[2] / frames / 1e3, kind[0] / frames / 1e3, total ? 100.0 * inst_idx / total : 0.0,
             total ? 100.0 * top_sum / total : 0.0, dropped ? " (some draws not counted: too many meshes)" : "");
    for (size_t i = 0; i < v.size() && i < 16; ++i) {
        const Key& k = v[i].first;
        const Agg& a = v[i].second;
        std::string ranges;
        const auto& r = per_ib[k.ib];
        size_t shown = 0;
        for (auto it = r.rbegin(); it != r.rend() && shown < 8; ++it, ++shown) {
            char item[48];
            std::snprintf(item, sizeof(item), "%s%u:%.1f", ranges.empty() ? "" : " ", it->first, it->second / frames);
            ranges += item;
        }
        if (r.size() > shown) ranges += " ...";
        MLR_LOGI(kTag, "  Geometry top %2zu: %7.0fk indices/frame (%4.1f%%) = %.1f draws x %.1f instances (max %llu) x "
                 "%u indices | %s | index buffer 0x%llx +%llu | G-buffer %.0f%% depth-only %.0f%% | ranges drawn from "
                 "this buffer (indices:draws/frame) %zu: %s", i + 1, a.idx / frames / 1e3,
                 total ? 100.0 * a.idx / total : 0.0, a.draws / frames,
                 a.draws ? static_cast<double>(a.inst) / a.draws : 0.0, static_cast<unsigned long long>(a.max_inst),
                 k.count, a.vs_tag.c_str(), static_cast<unsigned long long>(a.ib_addr),
                 static_cast<unsigned long long>(k.off), a.idx ? 100.0 * a.idx_kind[1] / a.idx : 0.0,
                 a.idx ? 100.0 * a.idx_kind[2] / a.idx : 0.0, r.size(), ranges.c_str());
    }
    // The vertex shaders that carry the geometry are dumped (AIR + SPIR-V), each once: dump_heavy_shaders goes by the
    // passes' names, which list only the first pairs of a pass, and Path of Exile 2 draws 76 % of its 23 M indices a frame
    // with two shaders that never got there. Called on the presenting thread, a few files a run.
    static std::unordered_set<std::string> s_dumped;
    std::map<std::string, uint64_t> per_vs;
    for (const auto& [k, a] : v) per_vs[a.vs_tag] += a.idx;
    for (const auto& [tag, idx] : per_vs) {
        if (idx < total / 20 || idx / frames < 5e5 || s_dumped.size() >= 8 || !s_dumped.insert(tag).second) continue;
        char why[64];
        std::snprintf(why, sizeof(why), "geometry: %.0f%% of the indices", 100.0 * idx / total);
        dump_shader_by_tag(tag, why);
    }
}
}  // namespace geo_stats

// Why Turnip turns LRZ writes off in the G-buffer pass (log 184010: "incompatible stencil writes based on depth test
// in s/r chain or secondary" from about draw 743 of ~1500). tu_lrz.cc keeps LRZ writes on in a render pass with
// depth-dependent stencil writes only while every depth-writing draw "tags" stencil: compare ALWAYS, pass REPLACE,
// depth-fail KEEP on BOTH faces, one write mask for the whole pass (tu_lrz_track_stencil_tag_state, merged across
// secondaries by tu_lrz_merge_stencil_tag_state_at_rp_boundary). Classes per draw, with the same rules
// (tu6_update_simplified_stencil_state, tu6_stencil_written_based_on_depth_test):
//   0 no depth write, no depth-dependent stencil write (neutral)
//   1 depth write without a depth-dependent stencil write (makes a pass with tags incompatible)
//   2 tag on both faces
//   3 tag on the front face only, back faces culled (or the reverse): the culled face's ops cannot matter, so
//     copying the tag onto it would keep LRZ writes without changing any result
//   4 any other depth-dependent stencil write
// One line every 10 s: G-buffer draws per game frame by class, and G-buffer passes with tags, how many of them
// lose LRZ writes, and how many would keep them if class 3 were tagged on both faces.
namespace lrz_stats {
std::atomic<uint64_t> g_cls[5], g_passes, g_tag_passes, g_off_passes, g_fixable_passes, g_mixed_mask_passes;
inline bool face_dep(const StencilFace& f) {
    if ((f.write_mask & 0xFFu) == 0 || (f.fail == 0 && f.depth_fail == 0 && f.pass == 0)) return false;
    if (f.cmp == 7) return f.depth_fail != 0 || f.pass != 0;  // ALWAYS
    if (f.cmp == 0) return f.fail != 0;                       // NEVER
    return true;
}
inline bool face_tag(const StencilFace& f) {
    return f.cmp == 7 && f.pass == 2 /* REPLACE */ && f.depth_fail == 0 && (f.write_mask & 0xFFu) != 0;
}
inline void count_draw(MlrMTLRenderCommandEncoder* enc) {
    if (!vk_format_has_stencil(enc->active_sig.ds)) return;
    const EncoderRasterState& r = enc->raster;
    const DepthStencilValues& ds = r.ds;
    const bool depth_write = vk_format_has_depth(enc->active_sig.ds) && ds.depth_write && ds.depth_cmp != 0;
    const bool test = ds.front.active() || ds.back.active();
    const bool dep = test && (face_dep(ds.front) || face_dep(ds.back));
    uint32_t cls = 0;
    uint8_t mask = 0;
    if (!dep) {
        cls = depth_write ? 1 : 0;
    } else if (face_tag(ds.front) && face_tag(ds.back) &&
               (ds.front.write_mask & 0xFFu) == (ds.back.write_mask & 0xFFu)) {
        cls = 2;
        mask = static_cast<uint8_t>(ds.front.write_mask);
    } else if ((face_tag(ds.front) && r.cull == 2 /* MTLCullModeBack */) ||
               (face_tag(ds.back) && r.cull == 1 /* MTLCullModeFront */)) {
        cls = 3;
        mask = static_cast<uint8_t>(face_tag(ds.front) ? ds.front.write_mask : ds.back.write_mask);
    } else {
        cls = 4;
        // Which stencil states make a G-buffer pass lose LRZ writes (Stray 0.1.94: 71 such draws a frame, 103 of 228
        // passes): the first distinct ones, once each. Ops: 0 Keep 1 Zero 2 Replace 3 IncrClamp 4 DecrClamp 5 Invert
        // 6 IncrWrap 7 DecrWrap; compare 0 Never .. 7 Always (Metal numbering).
        static std::atomic<uint32_t> s_logged{0};
        if (enc->pass_kind == 1 && s_logged.load(std::memory_order_relaxed) < 12) {
            static std::mutex s_mtx;
            static std::unordered_set<uint64_t> s_seen;
            auto pack = [](const StencilFace& f) -> uint64_t {
                return (static_cast<uint64_t>(f.cmp & 7u)) | (static_cast<uint64_t>(f.fail & 7u) << 3) |
                       (static_cast<uint64_t>(f.depth_fail & 7u) << 6) | (static_cast<uint64_t>(f.pass & 7u) << 9) |
                       (static_cast<uint64_t>(f.write_mask & 0xFFu) << 12);
            };
            const uint64_t key = pack(ds.front) | (pack(ds.back) << 20) | (static_cast<uint64_t>(r.cull & 3u) << 40) |
                                 (static_cast<uint64_t>(depth_write) << 42);
            bool fresh = false;
            {
                std::lock_guard lk(s_mtx);
                fresh = s_seen.insert(key).second;
            }
            if (fresh && s_logged.fetch_add(1, std::memory_order_relaxed) < 12) {
                MLR_LOGI(kTag, "LRZ stencil: G-buffer draw state that turns LRZ writes off: front cmp=%u fail=%u "
                         "zfail=%u pass=%u wmask=0x%02x | back cmp=%u fail=%u zfail=%u pass=%u wmask=0x%02x | cull=%u "
                         "depth write=%d | vs=%s fs=%s", ds.front.cmp, ds.front.fail, ds.front.depth_fail,
                         ds.front.pass, ds.front.write_mask & 0xFFu, ds.back.cmp, ds.back.fail, ds.back.depth_fail,
                         ds.back.pass, ds.back.write_mask & 0xFFu, static_cast<unsigned>(r.cull), depth_write ? 1 : 0,
                         enc->active_pso ? trace_fn_tag(enc->active_pso->vertex_fn).c_str() : "-",
                         enc->active_pso ? trace_fn_tag(enc->active_pso->fragment_fn).c_str() : "-");
            }
        }
    }
    ++enc->lrz_cls[cls];
    if (mask != 0) {
        if (enc->lrz_tag_mask == 0) enc->lrz_tag_mask = mask;
        else if (enc->lrz_tag_mask != mask) enc->lrz_mask_mixed = true;
    }
}
inline void merge(MlrMTLRenderCommandEncoder* root, const MlrMTLRenderCommandEncoder* sub) {
    for (int k = 0; k < 5; ++k) root->lrz_cls[k] += sub->lrz_cls[k];
    root->lrz_mask_mixed = root->lrz_mask_mixed || sub->lrz_mask_mixed;
    if (sub->lrz_tag_mask != 0) {
        if (root->lrz_tag_mask == 0) root->lrz_tag_mask = sub->lrz_tag_mask;
        else if (root->lrz_tag_mask != sub->lrz_tag_mask) root->lrz_mask_mixed = true;
    }
}
inline void add_pass(const MlrMTLRenderCommandEncoder* enc) {
    if (enc->pass_kind != 1) return;
    for (int k = 0; k < 5; ++k) {
        if (enc->lrz_cls[k]) g_cls[k].fetch_add(enc->lrz_cls[k], std::memory_order_relaxed);
    }
    g_passes.fetch_add(1, std::memory_order_relaxed);
    const bool tags = enc->lrz_cls[2] + enc->lrz_cls[3] + enc->lrz_cls[4] != 0;
    if (!tags) return;
    g_tag_passes.fetch_add(1, std::memory_order_relaxed);
    if (enc->lrz_mask_mixed) g_mixed_mask_passes.fetch_add(1, std::memory_order_relaxed);
    const bool off_now = enc->lrz_cls[1] != 0 || enc->lrz_cls[3] != 0 || enc->lrz_cls[4] != 0 || enc->lrz_mask_mixed;
    const bool off_fixed = enc->lrz_cls[1] != 0 || enc->lrz_cls[4] != 0 || enc->lrz_mask_mixed;
    if (off_now) g_off_passes.fetch_add(1, std::memory_order_relaxed);
    if (off_now && !off_fixed) g_fixable_passes.fetch_add(1, std::memory_order_relaxed);
}
void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    uint64_t c[5];
    for (int k = 0; k < 5; ++k) c[k] = g_cls[k].exchange(0, std::memory_order_relaxed);
    const uint64_t passes = g_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t tag = g_tag_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t off = g_off_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t fix = g_fixable_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t mixed = g_mixed_mask_passes.exchange(0, std::memory_order_relaxed);
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    if (passes == 0) return;
    MLR_LOGI(kTag, "LRZ stencil %.1fs, G-buffer draws per game frame: no depth write %.0f, depth write without "
             "stencil tag %.0f, tag on both faces %.0f, tag on the front face only with back faces culled %.0f, other "
             "depth-dependent stencil %.0f | G-buffer passes %llu: %llu with stencil tags, %llu of them lose LRZ "
             "writes (%llu would keep them with the front tag copied to the culled face, %llu mix write masks)",
             secs, c[0] / frames, c[1] / frames, c[2] / frames, c[3] / frames, c[4] / frames,
             static_cast<unsigned long long>(passes), static_cast<unsigned long long>(tag),
             static_cast<unsigned long long>(off), static_cast<unsigned long long>(fix),
             static_cast<unsigned long long>(mixed));
}
}  // namespace lrz_stats

// Compute threadgroup-size statistics (docs/optimization-audit-8.md, item 1): Adreno 825 executes 64-lane waves
// (minSubgroupSize = maxSubgroupSize = 64), so a workgroup of < 64 threads (e.g. 32, one Metal SIMD-group) occupies a
// full 64-lane wave with half its lanes idle. Counts dispatches (direct + indirect), groups and threads per game frame
// by threads-per-threadgroup bucket every 10 s, to see whether sub-64 workgroups are worth 2-groups-per-wave packing.
namespace cs_tg_stats {
enum Bucket : uint32_t {
    kB1_16 = 0,
    kB17_31 = 1,
    kB32 = 2,
    kB33_63 = 3,
    kB64 = 4,
    kB65_128 = 5,
    kB129_256 = 6,
    kB257_512 = 7,
    kB513Plus = 8,
    kBuckets = 9
};
constexpr const char* kLabels[kBuckets] = {"<=16", "17..31", "32", "33..63", "64", "65..128", "129..256", "257..512", ">512"};
// Counted per thread (HotStat kHotTgDirect0 / kHotTgIndirect0 / kHotTgGroups0 / kHotTgThreads0 / kHotTgWaves0 +
// bucket), summed by maybe_log.
static_assert(kBuckets == kHotTgBuckets, "HotStat threadgroup ranges must match cs_tg_stats::Bucket");

inline uint64_t tg_threads(MTLSize tg) {
    return std::max<uint64_t>(1, tg.width) * std::max<uint64_t>(1, tg.height) * std::max<uint64_t>(1, tg.depth);
}
inline uint32_t bucket_of(uint64_t t) {
    if (t <= 16) return kB1_16;
    if (t < 32) return kB17_31;
    if (t == 32) return kB32;
    if (t < 64) return kB33_63;
    if (t == 64) return kB64;
    if (t <= 128) return kB65_128;
    if (t <= 256) return kB129_256;
    if (t <= 512) return kB257_512;
    return kB513Plus;
}
inline void count_direct(uint32_t gx, uint32_t gy, uint32_t gz, MTLSize tg) {
    const uint64_t t = tg_threads(tg);
    const uint64_t grp = static_cast<uint64_t>(gx) * gy * gz;
    const uint32_t b = bucket_of(t);
    ThreadStatSlot* s = thread_stat();
    s->add(s->hot[kHotTgDirect0 + b], 1);
    s->add(s->hot[kHotTgGroups0 + b], grp);
    s->add(s->hot[kHotTgThreads0 + b], grp * t);
    s->add(s->hot[kHotTgWaves0 + b], grp * ((t + 63) / 64));
}
inline void count_indirect(MTLSize tg) {
    hot_add(kHotTgIndirect0 + bucket_of(tg_threads(tg)));
}
void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    uint64_t dir[kBuckets], ind[kBuckets], grp[kBuckets], thr[kBuckets], wav[kBuckets];
    uint64_t tot_dir = 0, tot_ind = 0, tot_grp = 0, tot_thr = 0, tot_wav = 0;
    uint64_t sub64_dir = 0, sub64_ind = 0, sub64_grp = 0, sub64_thr = 0;
    // The per-thread counters only grow: the window is the difference to the previous log (was exchange(0) of
    // shared counters up to 0.1.214; the first window still covers everything since the start).
    static uint64_t s_prev[5][kBuckets] = {};
    auto window = [](uint32_t base, uint32_t b, uint64_t& prev) {
        const uint64_t v = hot_sum(base + b);
        const uint64_t d = v - prev;
        prev = v;
        return d;
    };
    for (uint32_t b = 0; b < kBuckets; ++b) {
        dir[b] = window(kHotTgDirect0, b, s_prev[0][b]);
        ind[b] = window(kHotTgIndirect0, b, s_prev[1][b]);
        grp[b] = window(kHotTgGroups0, b, s_prev[2][b]);
        thr[b] = window(kHotTgThreads0, b, s_prev[3][b]);
        wav[b] = window(kHotTgWaves0, b, s_prev[4][b]);
        tot_dir += dir[b];
        tot_ind += ind[b];
        tot_grp += grp[b];
        tot_thr += thr[b];
        tot_wav += wav[b];
        if (b < kB64) {
            sub64_dir += dir[b];
            sub64_ind += ind[b];
            sub64_grp += grp[b];
            sub64_thr += thr[b];
        }
    }
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    if (tot_dir + tot_ind == 0) return;
    std::string by_size;
    for (uint32_t b = 0; b < kBuckets; ++b) {
        if (dir[b] == 0 && ind[b] == 0) continue;
        char item[128];
        std::snprintf(item, sizeof(item), "%s%s: %.1f+%.1f disp, %.0f grp, %.1fk thr",
                      by_size.empty() ? "" : " | ", kLabels[b], dir[b] / frames, ind[b] / frames,
                      grp[b] / frames, thr[b] / frames / 1e3);
        by_size += item;
    }
    const uint64_t wave_lanes = tot_wav * 64;
    const double idle_pct = wave_lanes > tot_thr ? 100.0 * static_cast<double>(wave_lanes - tot_thr) / static_cast<double>(wave_lanes) : 0.0;
    MLR_LOGI(kTag, "Compute threadgroups %.1fs, per frame: dispatches %.1f (%.1f direct, %.1f indirect), direct groups %.1fk, "
             "threads %.0fk, waves64 %.1fk (idle wave lanes %.1f%%; tg<64: %.1f+%.1f disp, %.0f grp, %.1fk thr) | "
             "by tg size (direct+indirect/f, direct grp/f, thr/f): %s",
             secs, (tot_dir + tot_ind) / frames, tot_dir / frames, tot_ind / frames, tot_grp / frames / 1e3,
             tot_thr / frames / 1e3, tot_wav / frames / 1e3, idle_pct, sub64_dir / frames, sub64_ind / frames,
             sub64_grp / frames, sub64_thr / frames / 1e3, by_size.c_str());
}
}  // namespace cs_tg_stats
