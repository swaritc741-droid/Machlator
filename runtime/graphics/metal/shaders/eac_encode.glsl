// EAC R11 (unsigned) encoder for one BC4 channel (kEacOut in bcn_decode.comp): the 16 decoded values in e_v (0..255,
// row-major) become one 8-byte block, the size of the BC4 block, where R8 needed 16 bytes. BC5 = two of these (R, G).
// Per block: for each of the 16 modifier tables the smallest multiplier that spans the block's value range, a base
// that centres the table on it, then every texel takes the nearest of the 8 levels; the table with the least error wins.
// Plain int / uint code with no GLSL-only constructs: tools/eac_encode_test.cpp compiles this very file on the CPU and
// checks it against a decoder written from the Khronos Data Format Specification (EAC section, table 133).

uint e_v[16];

// Khronos Data Format Specification, EAC modifier tables (index 0..15, 8 values each).
const int kEacMod[128] = {
    -3, -6, -9, -15, 2, 5, 8, 14,    -3, -7, -10, -13, 2, 6, 9, 12,   -2, -5, -8, -13, 1, 4, 7, 12,
    -2, -4, -6, -13, 1, 3, 5, 12,    -3, -6, -8, -12, 2, 5, 7, 11,    -3, -7, -9, -11, 2, 6, 8, 10,
    -4, -7, -8, -11, 3, 6, 7, 10,    -3, -5, -8, -11, 2, 4, 7, 10,    -2, -6, -8, -10, 1, 5, 7, 9,
    -2, -5, -8, -10, 1, 4, 7, 9,     -2, -4, -8, -10, 1, 3, 7, 9,     -2, -5, -7, -10, 1, 4, 6, 9,
    -3, -4, -7, -10, 2, 3, 6, 9,     -1, -2, -3, -10, 0, 1, 2, 9,     -4, -6, -8, -9, 3, 5, 7, 8,
    -3, -5, -7, -9, 2, 4, 6, 8};
int eac_mod(uint tbl, uint i) { return kEacMod[tbl * 8u + i]; }

int eac_clamp11(int v) { return v < 0 ? 0 : (v > 2047 ? 2047 : v); }

// Encodes e_v. Result: two words, bytes in memory order (byte 0 = base codeword, byte 1 = multiplier << 4 | table).
uvec2 eac_encode_block() {
    int vmin = 255, vmax = 0;
    for (uint t = 0u; t < 16u; ++t) {
        int v = int(e_v[t]);
        vmin = v < vmin ? v : vmin;
        vmax = v > vmax ? v : vmax;
    }
    // 11-bit targets: the nearest of v * 2047 / 255.
    const int tmin = (vmin * 2047 + 127) / 255, tmax = (vmax * 2047 + 127) / 255;
    int best_err = 0x7fffffff;
    uint best_base = 0u, best_mult = 0u, best_tbl = 13u;
    uint best_hi = 0u, best_lo = 0u;
    for (uint tbl = 0u; tbl < 16u; ++tbl) {
        const int lo_m = eac_mod(tbl, 0u), hi_m = eac_mod(tbl, 7u);
        const int span = hi_m - lo_m;
        // Smallest multiplier whose step (mult * 8, or 1 for mult 0) lets the table cover the range.
        uint mult = 0u;
        int step = 1;
        if (tmax - tmin > span) {
            mult = uint((tmax - tmin + span * 8 - 1) / (span * 8));
            mult = mult < 1u ? 1u : (mult > 15u ? 15u : mult);
            step = int(mult) * 8;
        }
        // Base centring the table on the range (base * 8 + 4 is the value of modifier 0).
        const int centre = (tmin + tmax) / 2 - ((lo_m + hi_m) * step) / 2;
        int base = centre / 8;  // round((centre - 4) / 8)
        base = base < 0 ? 0 : (base > 255 ? 255 : base);
        const int b11 = base * 8 + 4;
        int err = 0;
        uint hi = 0u, lo = 0u;
        for (uint t = 0u; t < 16u; ++t) {
            const int target = (int(e_v[t]) * 2047 + 127) / 255;
            int be = 0x7fffffff;
            uint bi = 0u;
            for (uint i = 0u; i < 8u; ++i) {
                const int d = eac_clamp11(b11 + eac_mod(tbl, i) * step) - target;
                const int e = d * d;
                if (e < be) { be = e; bi = i; }
            }
            err += be;
            const uint j = (t & 3u) * 4u + (t >> 2u);  // texels are numbered down the columns in the block
            if (j < 8u) hi |= bi << (21u - 3u * j);
            else lo |= bi << (21u - 3u * (j - 8u));
        }
        if (err < best_err) {
            best_err = err;
            best_base = uint(base);
            best_mult = mult;
            best_tbl = tbl;
            best_hi = hi;
            best_lo = lo;
        }
    }
    const uint w0 = best_base | (((best_mult << 4u) | best_tbl) << 8u) | ((best_hi >> 16u) << 16u) |
                    (((best_hi >> 8u) & 255u) << 24u);
    const uint w1 = (best_hi & 255u) | ((best_lo >> 16u) << 8u) | (((best_lo >> 8u) & 255u) << 16u) |
                    ((best_lo & 255u) << 24u);
    return uvec2(w0, w1);
}
