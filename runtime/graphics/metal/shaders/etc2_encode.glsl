// ETC2 RGB8A1 (punch-through alpha) encoder for one BC1 block (kEtcOut in bcn_decode.comp): the 16 decoded texels in
// g_tex (RGBA8, row-major, alpha 0 or 255) become one 8-byte block, the size of the BC1 block, where ASTC 4x4 needed 16.
// Only the differential mode is written (always valid for RGB8A1: its "diff" bit is the "opaque" bit): two 2x4 or 4x2
// sub-blocks, each a 5-bit base colour (the second within -4..3 of the first) plus one of 8 luminance tables.
// Plain int / uint / bool code with no GLSL-only constructs: tools/etc2_encode_test.cpp compiles this very file on
// the CPU and checks it against a decoder written from the spec.

int e_r[16], e_g[16], e_b[16];
bool e_clear[16];  // transparent texel of a BC1 block (alpha 0)

int etc_mod_a(uint t) { return t == 0u ? 2 : t == 1u ? 5 : t == 2u ? 9 : t == 3u ? 13 : t == 4u ? 18 : t == 5u ? 24 : t == 6u ? 33 : 47; }
int etc_mod_b(uint t) { return t == 0u ? 8 : t == 1u ? 17 : t == 2u ? 29 : t == 3u ? 42 : t == 4u ? 60 : t == 5u ? 80 : t == 6u ? 106 : 183; }
int etc_ext5(int q) { return (q << 3) | (q >> 2); }
int etc_clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

// Modifier of pixel index i (msb * 2 + lsb). A non-opaque block has {0, +b, (transparent), -b}.
int etc_modifier(uint tb, uint i, bool opaque) {
    int a = etc_mod_a(tb), b = etc_mod_b(tb);
    if (opaque) return i == 0u ? a : (i == 1u ? b : (i == 2u ? -a : -b));
    return i == 1u ? b : (i == 3u ? -b : 0);
}

int etc_texel_error(uint t, int br, int bg, int bb, int m) {
    int dr = etc_clamp8(br + m) - e_r[t];
    int dg = etc_clamp8(bg + m) - e_g[t];
    int db = etc_clamp8(bb + m) - e_b[t];
    return dr * dr + dg * dg + db * db;
}

// Best index (0..3) of texel t for the table; index 2 is never used in a non-opaque block (it means transparent).
uint etc_pick(uint t, int br, int bg, int bb, uint tb, bool opaque) {
    int best = 0x7FFFFFFF;
    uint bi = 0u;
    for (uint i = 0u; i < 4u; ++i) {
        if (!opaque && i == 2u) continue;
        int d = etc_texel_error(t, br, bg, bb, etc_modifier(tb, i, opaque));
        if (d < best) { best = d; bi = i; }
    }
    return bi;
}

// Table with the smallest error for the texels of `mask` (bit t = texel t, row-major): error * 8 + table.
int etc_fit(int mask, int br, int bg, int bb, bool opaque) {
    int best = 0x7FFFFFFF;
    for (uint tb = 0u; tb < 8u; ++tb) {
        int err = 0;
        for (uint t = 0u; t < 16u; ++t) {
            if (((mask >> int(t)) & 1) == 0 || e_clear[t]) continue;
            err += etc_texel_error(t, br, bg, bb, etc_modifier(tb, etc_pick(t, br, bg, bb, tb, opaque), opaque));
        }
        best = min(best, err * 8 + int(tb));
    }
    return best;
}

int etc_q5(int sum, int cnt) {
    int avg = (sum + cnt / 2) / cnt;
    return (avg * 31 + 127) / 255;
}

uvec2 etc2_encode_block() {
    bool opaque = true;
    for (uint t = 0u; t < 16u; ++t) {
        uint c = g_tex[t].x;
        e_r[t] = int(c & 255u);
        e_g[t] = int((c >> 8u) & 255u);
        e_b[t] = int((c >> 16u) & 255u);
        e_clear[t] = (c >> 24u) < 128u;
        if (e_clear[t]) opaque = false;
    }
    int best_err = 0x7FFFFFFF;
    uint best_w0 = 0u, best_w1 = 0u;
    for (uint flip = 0u; flip < 2u; ++flip) {
        int m0 = flip == 0u ? 0x3333 : 0x00FF;  // sub-block 1: left 2x4 (flip 0) or top 4x2 (flip 1)
        int m1 = 0xFFFF ^ m0;
        int s0r = 0, s0g = 0, s0b = 0, n0 = 0, s1r = 0, s1g = 0, s1b = 0, n1 = 0;
        for (uint t = 0u; t < 16u; ++t) {
            if (e_clear[t]) continue;
            if (((m0 >> int(t)) & 1) != 0) { s0r += e_r[t]; s0g += e_g[t]; s0b += e_b[t]; ++n0; }
            else { s1r += e_r[t]; s1g += e_g[t]; s1b += e_b[t]; ++n1; }
        }
        int q0r = 0, q0g = 0, q0b = 0, q1r = 0, q1g = 0, q1b = 0;
        if (n0 > 0) { q0r = etc_q5(s0r, n0); q0g = etc_q5(s0g, n0); q0b = etc_q5(s0b, n0); }
        if (n1 > 0) { q1r = etc_q5(s1r, n1); q1g = etc_q5(s1g, n1); q1b = etc_q5(s1b, n1); }
        if (n0 == 0) { q0r = q1r; q0g = q1g; q0b = q1b; }
        if (n1 == 0) { q1r = q0r; q1g = q0g; q1b = q0b; }
        q1r = clamp(q1r, max(q0r - 4, 0), min(q0r + 3, 31));  // the second base is stored as a 3-bit delta
        q1g = clamp(q1g, max(q0g - 4, 0), min(q0g + 3, 31));
        q1b = clamp(q1b, max(q0b - 4, 0), min(q0b + 3, 31));
        int f0 = etc_fit(m0, etc_ext5(q0r), etc_ext5(q0g), etc_ext5(q0b), opaque);
        int f1 = etc_fit(m1, etc_ext5(q1r), etc_ext5(q1g), etc_ext5(q1b), opaque);
        int err = (f0 >> 3) + (f1 >> 3);
        if (err >= best_err) continue;
        best_err = err;
        uint tb0 = uint(f0 & 7), tb1 = uint(f1 & 7);
        uint w0 = uint((q0r << 3) | (q1r - q0r) & 7) | (uint((q0g << 3) | (q1g - q0g) & 7) << 8u) |
                  (uint((q0b << 3) | (q1b - q0b) & 7) << 16u) |
                  ((tb0 << 5u | tb1 << 2u | (opaque ? 2u : 0u) | flip) << 24u);
        uint msb = 0u, lsb = 0u;
        for (uint t = 0u; t < 16u; ++t) {
            bool first = ((m0 >> int(t)) & 1) != 0;
            uint idx = 2u;  // transparent: msb 1, lsb 0
            if (!e_clear[t]) {
                idx = first ? etc_pick(t, etc_ext5(q0r), etc_ext5(q0g), etc_ext5(q0b), tb0, opaque)
                            : etc_pick(t, etc_ext5(q1r), etc_ext5(q1g), etc_ext5(q1b), tb1, opaque);
            }
            uint k = (t & 3u) * 4u + (t >> 2u);  // texels are numbered down the columns in the block
            msb |= (idx >> 1u) << k;
            lsb |= (idx & 1u) << k;
        }
        uint w1 = (msb >> 8u) | ((msb & 255u) << 8u) | ((lsb >> 8u) << 16u) | ((lsb & 255u) << 24u);
        best_w0 = w0;
        best_w1 = w1;
    }
    return uvec2(best_w0, best_w1);
}
