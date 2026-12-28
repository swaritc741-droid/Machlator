// For bcn_decode.comp built with BCN_SMALL: BC4 -> EAC R11, BC5 -> EAC RG11 and unsigned BC6H -> ASTC 4x4 HDR, one block for
// one block, instead of the R8, RG8 and RGBA16F the decoder makes of them: a half, a half and an eighth of the memory. A
// Mali-G720 held 126 MiB in 16 cube maps and panoramas of Resident Evil Village that way. Written for this runtime from the
// format descriptions (Khronos Data Format Specification, ETC2 / EAC and ASTC).

// --- EAC (one channel, 64 bits) ---------------------------------------------------------------------------------------
// A block is a base of 8 bits, a multiplier (0..15, 0 = an eighth), one of 16 tables and three bits a texel: base * 8 + 4 +
// modifier * multiplier * 8 of 2047, or base * 8 + modifier * multiplier * 8 of 1023 with a sign. The first half of a table
// is the second one mirrored: -(m + 1). Of the tables the four here give 49 to 51 dB on photos and normal maps, all sixteen
// 0.4 dB more.
const uint kEacTables = 0x01090B07u;  // their numbers: 7, 11, 9, 1
ivec4 eac_table(uint i) {
    return i == 0u ? ivec4(2, 4, 7, 10) : i == 1u ? ivec4(1, 4, 6, 9) : i == 2u ? ivec4(1, 4, 7, 9) : ivec4(2, 6, 9, 12);
}
uint big_endian(uint v) {
    v = ((v & 0x00FF00FFu) << 8u) | ((v >> 8u) & 0x00FF00FFu);
    return (v << 16u) | (v >> 16u);
}
float max4(vec4 v) { return max(max(v.x, v.y), max(v.z, v.w)); }
float min4(vec4 v) { return min(min(v.x, v.y), min(v.z, v.w)); }

// `w`: a BC4 block. Its eight colours are worked out unrounded, and each is given its place in the EAC block.
uvec2 eac_encode(uvec2 w, bool is_signed) {
    float a0 = float(w.x & 0xFFu), a1 = float((w.x >> 8u) & 0xFFu);
    if (is_signed) {
        a0 = float(max(sext(w.x & 0xFFu, 8u), -127));
        a1 = float(max(sext((w.x >> 8u) & 0xFFu, 8u), -127));
    }
    const float top = is_signed ? 1023.0 : 2047.0, bottom = is_signed ? -1023.0 : 0.0, zero = is_signed ? 0.0 : 4.0;
    const float unit = top / (is_signed ? 127.0 : 255.0);
    a0 *= unit;
    a1 *= unit;
    // Colours 0..3 and 4..7.
    vec4 lo, hi;
    if (a0 > a1) {
        lo = vec4(a0, a1, (6.0 * a0 + a1) / 7.0, (5.0 * a0 + 2.0 * a1) / 7.0);
        hi = vec4(4.0 * a0 + 3.0 * a1, 3.0 * a0 + 4.0 * a1, 2.0 * a0 + 5.0 * a1, a0 + 6.0 * a1) / 7.0;
    } else {
        lo = vec4(a0, a1, (4.0 * a0 + a1) / 5.0, (3.0 * a0 + 2.0 * a1) / 5.0);
        hi = vec4((2.0 * a0 + 3.0 * a1) / 5.0, (a0 + 4.0 * a1) / 5.0, bottom, top);
    }
    const uint i0 = (w.x >> 16u) | (w.y << 16u), i1 = w.y >> 8u;  // 24 index bits each: texels 0..7 and 8..15
    vec4 nlo = vec4(0.0), nhi = vec4(0.0);  // texels of each colour
    [[unroll]] for (uint t = 0u; t < 16u; ++t) {
        const uint i = ((t < 8u ? i0 : i1) >> (3u * (t & 7u))) & 7u;
        nlo += vec4(equal(uvec4(i), uvec4(0u, 1u, 2u, 3u)));
        nhi += vec4(equal(uvec4(i), uvec4(4u, 5u, 6u, 7u)));
    }
    const vec4 ulo = min(nlo, 1.0), uhi = min(nhi, 1.0);
    const float low = min(min4(mix(vec4(1e9), lo, ulo)), min4(mix(vec4(1e9), hi, uhi)));
    const float high = max(max4(mix(vec4(-1e9), lo, ulo)), max4(mix(vec4(-1e9), hi, uhi)));
    const bool at_bottom = low <= bottom, at_top = high >= top;  // what lies beyond is cut off: it may reach over

    float best_err = 1e30;
    uint best = 0u;       // base | multiplier and table << 8
    uint best_map = 0u;   // the index each colour gets, three bits a colour
    [[dont_unroll]] for (uint k = 0u; k < 4u; ++k) {  // four tables, three bases each
        const ivec4 m = eac_table(k);
        const float span = float(2 * m.w + 1);
        const float exact = (high - low) / (8.0 * span);
        const float mult = clamp(at_bottom || at_top ? ceil(exact) : floor(exact + 0.5), 0.0, 15.0);
        const float step_ = mult == 0.0 ? 1.0 : mult * 8.0;
        // The middle of the table is half a step below the base. A side that is cut off gets what is too much.
        const float middle = at_bottom == at_top ? 0.5 * (low + high) + 0.5 * step_
                             : at_bottom         ? high - float(m.w) * step_
                                                 : low + float(m.w + 1) * step_;
        const float base0 = floor((middle - zero) / 8.0 + 0.5);
        [[dont_unroll]] for (int o = -1; o <= 1; ++o) {
            const float base = clamp(base0 + float(o), is_signed ? -127.0 : 0.0, is_signed ? 127.0 : 255.0);
            const float at = base * 8.0 + zero;
            const vec4 up = clamp(at + vec4(m) * step_, bottom, top), down = clamp(at - vec4(m + 1) * step_, bottom, top);
            float err = 0.0;
            uint map = 0u;
            [[unroll]] for (int c = 7; c >= 0; --c) {
                const float v = c < 4 ? lo[c & 3] : hi[c & 3], n = c < 4 ? nlo[c & 3] : nhi[c & 3];
                const bool above = v >= at - 0.5 * step_;
                const vec4 d = abs((above ? up : down) - v);
                const float near = min4(d);
                const uint j = d.x == near ? 0u : d.y == near ? 1u : d.z == near ? 2u : 3u;
                err += n * near * near;
                map = (map << 3u) | j | (above ? 4u : 0u);
            }
            if (err < best_err) {
                best_err = err;
                best = (uint(int(base)) & 0xFFu) | (((uint(mult) << 4u) | ((kEacTables >> (8u * k)) & 0xFu)) << 8u);
                best_map = map;
            }
        }
    }
    // The texels go down the columns, the first in the highest bits.
    uvec2 out_ = uvec2(0u);  // 48 bits: high 16, low 32
    [[unroll]] for (uint n = 0u; n < 16u; ++n) {
        const uint t = (n & 3u) * 4u + (n >> 2u);
        const uint i = ((t < 8u ? i0 : i1) >> (3u * (t & 7u))) & 7u;
        out_ = uvec2((out_.x << 3u) | (out_.y >> 29u), (out_.y << 3u) | ((best_map >> (3u * i)) & 7u));
    }
    const uint high_word = ((best & 0xFFu) << 24u) | ((best >> 8u) << 16u) | (out_.x & 0xFFFFu);
    return uvec2(big_endian(high_word), big_endian(out_.y));
}

// --- ASTC 4x4 HDR -----------------------------------------------------------------------------------------------------
// One partition, endpoint mode 11 (HDR RGB), 12 weight levels, endpoint values of 8 bits: 17 + 58 + 48 of 128 bits. The decoder
// interpolates on a scale close to the logarithm (5 bits exponent, 11 bits mantissa bent a little), 12 bits of it an end; the
// texels are fitted there. BC6H interpolates in the bits of half floats, which is nearly the same scale.

// The 8 bits that five trits (0..2) share in an integer sequence.
uint trits8(uint t0, uint t1, uint t2, uint t3, uint t4) {
    const uint c = t2 != 2u ? t0 | (t1 << 2u) | (t2 << 4u) : t1 == 2u ? 12u | t0 : 3u | (t0 << 2u) | (t1 << 4u);
    if (t4 != 2u) return c | (t3 << 5u) | (t4 << 7u);
    return t3 == 2u ? 0x1Cu | (c & 3u) | ((c >> 2u) << 5u) : 0x60u | (t3 << 7u) | c;
}

// The bits of a half float (finite, not negative) on the decoder's scale of 16 bits.
uint log_scale(uint h) {
    const uint t = (h & 1023u) * 8u + 4u;
    const uint m = t < 1536u ? (t + 1u) / 3u : t < 5632u ? (t + 514u) / 4u : min((t + 2050u) / 5u, 2047u);
    return ((h >> 10u) << 11u) | m;
}
vec3 log_texel(uint t) {  // in units of the 12-bit ends
    return vec3(float(g_tex[t] & 0xFFFFu), float(g_tex[t] >> 16u), float(g_tex_ba[t])) / 16.0;
}

// 0..11: the weight (of 64) and its code in the block.
uint weight12(uint q) {
    const uint l = q < 6u ? q : 11u - q, w = (l * 23u) >> 2u;
    return q < 6u ? w : 64u - w;
}
uint code12(uint q) {
    const uint l = q < 6u ? q : 11u - q, high = l >= 3u ? 1u : 0u;
    return ((l - 3u * high) << 2u) | (high << 1u) | (q < 6u ? 0u : 1u);
}
uint quant12(float t) {  // the nearest of 0..1
    const float x = clamp(t, 0.0, 1.0), w = x * 64.0;
    const uint q = uint(x * 11.0 + 0.5);
    const float d = abs(float(weight12(q)) - w);
    const float below = q > 0u ? abs(float(weight12(q - 1u)) - w) : 1e9;
    const float above = q < 11u ? abs(float(weight12(q + 1u)) - w) : 1e9;
    return above < min(d, below) ? q + 1u : below < d ? q - 1u : q;
}

float max3(vec3 v) { return max(max(v.x, v.y), v.z); }

// The six values of endpoint mode 11 for the ends f0 and f1 (12 bits), of which f1 has the largest component; r, g: the ends
// the decoder makes of them. The largest component of f1 is stored whole, the rest as differences; the more bits they need,
// the coarser the unit. The first of eight layouts that holds them is taken; if none does, all are stored with 8 (7) bits.
void hdr_ends(vec3 f0, vec3 f1, out uvec2 v, out vec3 u0, out vec3 u1) {
    const uint largest = f1.r >= max(f1.g, f1.b) ? 0u : f1.g >= f1.b ? 1u : 2u;
    const vec3 g0 = largest == 1u ? f0.grb : largest == 2u ? f0.bgr : f0;
    const vec3 g1 = largest == 1u ? f1.grb : largest == 2u ? f1.bgr : f1;
    [[dont_unroll]] for (int m = 7; m >= 0; --m) {
        const uint shift = (uint(m) >> 1u) ^ 3u;
        const uint bb = (0x67687687u >> (4 * m)) & 15u, cb = (0x77867766u >> (4 * m)) & 15u, db = (0x65656767u >> (4 * m)) & 15u;
        const float unit = float(1u << shift), back = 1.0 / unit;
        const float a = clamp(floor(g1.r * back + 0.5), 0.0, float((1u << (12u - shift)) - 1u));
        const vec2 b = max(floor(a - g1.gb * back + 0.5), 0.0);
        const float c = max(floor(a - g0.r * back + 0.5), 0.0);
        const vec2 d = floor(a - b - c - g0.gb * back + 0.5);
        const float dtop = float(1u << (db - 1u));
        if (max(b.x, b.y) >= float(1u << bb) || c >= float(1u << cb) || max(d.x, d.y) >= dtop || min(d.x, d.y) < -dtop) continue;
        u1 = clamp(vec3(a, a - b), 0.0, 4095.0 * back) * unit;
        u0 = clamp(vec3(a - c, a - b - c - d), 0.0, 4095.0 * back) * unit;
        u0 = largest == 1u ? u0.grb : largest == 2u ? u0.bgr : u0;
        u1 = largest == 1u ? u1.grb : largest == 2u ? u1.bgr : u1;
        const uint A = uint(a), B0 = uint(b.x), B1 = uint(b.y), C = uint(c), D0 = uint(int(d.x)), D1 = uint(int(d.y)), M = uint(m);
        const uint one = 1u << M;
        const uint x0 = (one & 0xA4u) != 0u ? A >> 9u : B0 >> 6u;
        const uint x1 = (one & 0xA0u) != 0u ? A >> 10u : M == 2u ? C >> 6u : B1 >> 6u;
        const uint x2 = M == 3u ? A >> 9u : M >= 6u ? A >> 11u : M == 5u ? C >> 7u : (one & 0x12u) != 0u ? B0 >> 7u : D0 >> 6u;
        const uint x3 = (one & 0xE8u) != 0u ? C >> 6u : (one & 0x12u) != 0u ? B1 >> 7u : D1 >> 6u;
        const uint x4 = (one & 0x50u) != 0u ? A >> 9u : D0 >> 5u;
        const uint x5 = (one & 0x50u) != 0u ? A >> 10u : D1 >> 5u;
        const uint v1 = ((M & 1u) << 7u) | (((A >> 8u) & 1u) << 6u) | (C & 63u);
        const uint v2 = (((M >> 1u) & 1u) << 7u) | ((x0 & 1u) << 6u) | (B0 & 63u);
        const uint v3 = ((M >> 2u) << 7u) | ((x1 & 1u) << 6u) | (B1 & 63u);
        const uint v4 = ((largest & 1u) << 7u) | ((x2 & 1u) << 6u) | ((x4 & 1u) << 5u) | (D0 & 31u);
        const uint v5 = ((largest >> 1u) << 7u) | ((x3 & 1u) << 6u) | ((x5 & 1u) << 5u) | (D1 & 31u);
        v = uvec2((A & 255u) | (v1 << 8u) | (v2 << 16u) | (v3 << 24u), v4 | (v5 << 8u));
        return;
    }
    const uvec3 q0 = uvec3(clamp(floor(f0 / vec3(16.0, 16.0, 32.0) + 0.5), vec3(0.0), vec3(255.0, 255.0, 127.0)));
    const uvec3 q1 = uvec3(clamp(floor(f1 / vec3(16.0, 16.0, 32.0) + 0.5), vec3(0.0), vec3(255.0, 255.0, 127.0)));
    u0 = vec3(q0) * vec3(16.0, 16.0, 32.0);
    u1 = vec3(q1) * vec3(16.0, 16.0, 32.0);
    v = uvec2(q0.r | (q1.r << 8u) | (q0.g << 16u) | (q1.g << 24u), (128u | q0.b) | ((128u | q1.b) << 8u));
}

// Five weight codes (4 bits each, the first in the lowest) as 18 bits of an integer sequence of trits and two bits.
uint weights18(uint c) {
    const uint t = trits8((c >> 2u) & 3u, (c >> 6u) & 3u, (c >> 10u) & 3u, (c >> 14u) & 3u, (c >> 18u) & 3u);
    return (c & 3u) | ((t & 3u) << 2u) | (((c >> 4u) & 3u) << 4u) | (((t >> 2u) & 3u) << 6u) | (((c >> 8u) & 3u) << 8u) |
           (((t >> 4u) & 1u) << 10u) | (((c >> 12u) & 3u) << 11u) | (((t >> 5u) & 3u) << 13u) | (((c >> 16u) & 3u) << 15u) |
           ((t >> 7u) << 17u);
}

// Encodes the half floats in g_tex and g_tex_ba (decode_bc6) into one ASTC 4x4 block.
uvec4 astc_hdr_encode() {
    uint differ = 0u;
    [[unroll]] for (uint t = 0u; t < 16u; ++t) differ |= (g_tex[t] ^ g_tex[0]) | (g_tex_ba[t] ^ g_tex_ba[0]);
    if (differ == 0u) return uvec4(0xFFFFFFFCu, 0xFFFFFFFFu, g_tex[0], (g_tex_ba[0] & 0xFFFFu) | 0x3C000000u);  // one colour, exact

    vec3 mean = vec3(0.0), lo = vec3(1e9), hi = vec3(0.0);
    [[unroll]] for (uint t = 0u; t < 16u; ++t) {
        g_tex[t] = log_scale(g_tex[t] & 0xFFFFu) | (log_scale(g_tex[t] >> 16u) << 16u);
        g_tex_ba[t] = log_scale(g_tex_ba[t] & 0xFFFFu);
        const vec3 p = log_texel(t);
        mean += p;
        lo = min(lo, p);
        hi = max(hi, p);
    }
    mean /= 16.0;
    vec3 cr = vec3(0.0);  // covariance (symmetric): rr rg rb
    vec3 cg = vec3(0.0);  // gg gb bb
    [[unroll]] for (uint t = 0u; t < 16u; ++t) {
        const vec3 d = log_texel(t) - mean;
        cr += d * d.r;
        cg += d.gbb * d.ggb;
    }
    const mat3 cov = mat3(cr, vec3(cr.g, cg.x, cg.y), vec3(cr.b, cg.y, cg.z));
    vec3 axis = normalize(max(hi - lo, vec3(1e-3)));
    [[dont_unroll]] for (int i = 0; i < 6; ++i) {
        const vec3 a = cov * axis;
        const float l = length(a);
        if (l < 1e-6) break;
        axis = a / l;
    }
    float tmin = 1e9, tmax = -1e9;
    [[unroll]] for (uint t = 0u; t < 16u; ++t) {
        const float p = dot(log_texel(t) - mean, axis);
        tmin = min(tmin, p);
        tmax = max(tmax, p);
    }
    vec3 e0 = clamp(mean + axis * tmin, 0.0, 4095.0), e1 = clamp(mean + axis * tmax, 0.0, 4095.0);

    // Least squares for the weights the ends give, twice.
    [[dont_unroll]] for (int round_ = 0; round_ < 2; ++round_) {
        const vec3 line = e1 - e0;
        const float dd = dot(line, line);
        float A = 0.0, B = 0.0, C = 0.0;
        vec3 X = vec3(0.0), Y = vec3(0.0);
        [[unroll]] for (uint t = 0u; t < 16u; ++t) {
            const vec3 p = log_texel(t);
            const float w = dd > 0.0 ? float(weight12(quant12(dot(p - e0, line) / dd))) / 64.0 : 0.0;
            A += (1.0 - w) * (1.0 - w);
            B += (1.0 - w) * w;
            C += w * w;
            X += (1.0 - w) * p;
            Y += w * p;
        }
        const float det = A * C - B * B;
        if (abs(det) < 1e-3) break;
        e0 = clamp((C * X - B * Y) / det, 0.0, 4095.0);
        e1 = clamp((A * Y - B * X) / det, 0.0, 4095.0);
    }
    if (max3(e0) > max3(e1)) {
        const vec3 e = e0;
        e0 = e1;
        e1 = e;
    }
    uvec2 v;
    vec3 u0, u1;
    hdr_ends(e0, e1, v, u0, u1);
    const vec3 line = u1 - u0;
    const float dd = dot(line, line);
    uvec2 codes = uvec2(0u);  // four bits a texel
    [[unroll]] for (uint t = 0u; t < 16u; ++t) {
        const uint q = dd > 0.0 ? quant12(dot(log_texel(t) - u0, line) / dd) : 0u;
        codes[t >> 3u] |= code12(q) << (4u * (t & 7u));
    }
    const uint g0 = weights18(codes.x & 0xFFFFFu), g1 = weights18((codes.x >> 20u) | ((codes.y & 0xFFu) << 12u)),
               g2 = weights18((codes.y >> 8u) & 0xFFFFFu);
    const uvec2 ws = uvec2(g0 | (g1 << 18u), (g1 >> 14u) | (g2 << 4u) | ((codes.y >> 28u) & 3u) << 22u | ((codes.y >> 30u) << 24u));
    // 4x4 weights of 12 levels (593), one partition, endpoint mode 11; the weights lie bit-reversed from bit 127 down.
    return uvec4(593u | (11u << 13u) | (v.x << 17u), (v.x >> 15u) | (v.y << 17u), (v.y >> 15u) | bitfieldReverse(ws.y),
                 bitfieldReverse(ws.x));
}
