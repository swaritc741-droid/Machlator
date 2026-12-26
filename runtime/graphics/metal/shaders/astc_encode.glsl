// ASTC 4x4 LDR encoder of one block, for bcn_decode.comp: on a GPU without BC (Mali) the RGBA8 BC formats (BC1, BC2,
// BC3, BC7) are stored as ASTC 4x4 instead of RGBA8 when the driver samples ASTC: 1 byte a texel instead of 4, the
// size of BC2 / BC3 / BC7 and twice that of BC1, so textures take a quarter of the memory and of the bandwidth they
// took decoded. The decoded block (g_tex, RGBA8) is re-encoded; written for this runtime from the format description
// (Khronos Data Format Specification, ASTC).
//
// One partition, one 4x4 weight grid. Candidates, the one with the smallest squared error is kept:
//   all 16 texels equal            -> void-extent block (exact)
//   alpha 255 everywhere           -> RGB (CEM 8): 16 weight levels + endpoints of range 192 (46 bits),
//                                     8 levels + range 256, 4 levels + range 256 (BC1 blocks: its weights 0, 21, 43, 64
//                                     of 64 and its 8-bit endpoints are both representable, so they stay exact)
//   alpha varies                   -> RGBA (CEM 12): 8 levels + range 192, 4 levels + range 256, and two weight
//                                     planes (alpha on its own plane) of 4 levels + range 48
// Endpoints: principal axis of the texels, then one least-squares pass for the quantized weights. A block that BC7
// splits into 2-3 subsets loses detail here (no partitions searched).
// The candidates run through one loop body, and the principal axis is found once for those that share it: as separate
// inlined functions they came to 25000 instructions, which Mesa's Mali compiler needed 100 s for (2026-12-23).

// The 8 bits that five trits (0..2) share in an integer sequence.
uint trit_pack(uint t0, uint t1, uint t2, uint t3, uint t4) {
    const uint c = t2 != 2u ? t0 | (t1 << 2u) | (t2 << 4u) : t1 == 2u ? 12u | t0 : 3u | (t0 << 2u) | (t1 << 4u);
    if (t4 != 2u) return c | (t3 << 5u) | (t4 << 7u);
    return t3 == 2u ? 0x1Cu | (c & 3u) | ((c >> 2u) << 5u) : 0x60u | (t3 << 7u) | c;
}

// Endpoint ranges (codes of the candidates).
const uint kE256 = 0u, kE192 = 1u, kE48 = 2u;

// Quantized endpoint `q` in `range` and the value `u` it stands for.
void ep_quant(uint range, vec4 x, out uvec4 q, out uvec4 u) {
    q = uvec4(clamp(x + 0.5, 0.0, 255.0));
    u = q;
    if (range == kE256) return;
    // A value is a trit and some bits; the lowest bit mirrors the lower half of the scale (v -> 255 - v). In the lower
    // half: range 192 has 4 x + trit (every fourth value is missing: the next one is taken, below 127), range 48
    // (65 x + 22 trit) / 4 (the nearest: the k-th of 24, k = 3 x + trit).
    const uvec4 upper = q >> 7u;
    const uvec4 v = q ^ (upper * 255u);
    if (range == kE192) {
        const uvec4 n = min(v + (((v & 3u) + 1u) >> 2u), uvec4(126u));
        q = ((n & 3u) << 6u) | ((n >> 2u) << 1u) | upper;
        u = n;
    } else {
        const uvec4 k = ((v * 189u + 530u) >> 10u) + uvec4(equal(v, uvec4(62u)));
        const uvec4 x = (k * 11u) >> 5u, trit = k - 3u * x;
        q = (trit << 4u) | (x << 1u) | upper;
        u = (65u * x + 22u * trit) >> 2u;
    }
    u ^= upper * 255u;
}
uvec4 ep_unq48(uvec4 q) { return ((65u * ((q >> 1u) & 7u) + 22u * (q >> 4u)) >> 2u) ^ ((q & 1u) * 255u); }

// Unquantized weight (of 64) of a weight of `wbits` bits (2, 3 or 4: bit replication to 6 bits, +1 above 32).
uint w_unq(uint wbits, uint q) {
    uint v = wbits == 2u ? q * 21u : wbits == 3u ? q * 9u : (q << 2u) | (q >> 2u);
    return v > 32u ? v + 1u : v;
}
// Nearest quantized weight of `t` (0..1).
uint w_quant(uint wbits, float t) {
    const uint top = (1u << wbits) - 1u;
    const float x = clamp(t, 0.0, 1.0), w = x * 64.0;
    const uint q = uint(x * float(top) + 0.5);
    const float d = abs(float(w_unq(wbits, q)) - w);
    const float below = q > 0u ? abs(float(w_unq(wbits, q - 1u)) - w) : 1e9;
    const float above = q < top ? abs(float(w_unq(wbits, q + 1u)) - w) : 1e9;
    return above < min(d, below) ? q + 1u : below < d ? q - 1u : q;
}

// The 8-bit value an ASTC decoder gives for endpoints e0, e1 (8-bit) and weight w (of 64): the endpoints are widened to
// 16 bits (e * 257), interpolated, and the top 8 bits are the UNORM8 / sRGB value.
ivec3 lerp8(uvec3 e0, uvec3 e1, uint w) { return ivec3(((e0 * (64u - w) + e1 * w) * 257u + 32u) >> 14u); }
int lerp8(uint e0, uint e1, uint w) { return int(((e0 * (64u - w) + e1 * w) * 257u + 32u) >> 14u); }

vec4 texel(uint t) {
    const uint c = g_tex[t];
    return vec4(float(c & 0xFFu), float((c >> 8u) & 0xFFu), float((c >> 16u) & 0xFFu), float(c >> 24u));
}

// The first 128 - 64 bits of a block: mode at bit 0, endpoint mode at bit 13, endpoint values r0 r1 g0 g1 b0 b1 (a0 a1)
// as an integer sequence of `range` from bit 17.
uvec4 put_endpoints(uint range, uvec4 q0, uvec4 q1, bool alpha) {
    if (range == kE256) {
        const uint a = q0.r | (q1.r << 8u) | (q0.g << 16u) | (q1.g << 24u);
        const uint b = q0.b | (q1.b << 8u) | (alpha ? (q0.a << 16u) | (q1.a << 24u) : 0u);
        return uvec4(a << 17u, (a >> 15u) | (b << 17u), b >> 15u, 0u);
    }
    // Five values share the 8 bits T of their trits: m0, T[1:0], m1, T[3:2], m2, T[4], m3, T[6:5], m4, T[7]. The second
    // group holds b1 (a0 a1) and stops behind its last value: 8 bits of it without alpha, up to T[4] with it.
    const uint n = range == kE192 ? 6u : 4u, mask = (1u << n) - 1u;
    if (!alpha) q0.a = q1.a = 0u;
    const uint T0 = trit_pack(q0.r >> n, q1.r >> n, q0.g >> n, q1.g >> n, q0.b >> n);
    const uint T1 = trit_pack(q1.b >> n, q0.a >> n, q1.a >> n, 0u, 0u);
    const uvec2 T = uvec2(T0, T1);
    const uvec2 first = (uvec2(q0.r, q1.b) & mask) | ((T & 3u) << n) | ((uvec2(q1.r, q0.a) & mask) << (n + 2u)) |
                        (((T >> 2u) & 3u) << (2u * n + 2u)) | ((uvec2(q0.g, q1.a) & mask) << (2u * n + 4u)) |
                        (((T >> 4u) & 1u) << (3u * n + 4u));
    const uint rest = (q1.g & mask) | (((T0 >> 5u) & 3u) << n) | ((q0.b & mask) << (n + 2u)) | ((T0 >> 7u) << (2u * n + 2u));
    const uint second = alpha ? first.y : first.y & ((1u << (n + 2u)) - 1u);
    const uint at = 5u * n - 7u;  // the second group's first bit, in word 1
    return uvec4(first.x << 17u, (first.x >> 15u) | (rest << (3u * n - 10u)) | (second << at), second >> (32u - at), 0u);
}

// The ends of the texels' extent along their principal axis. cov: columns of the covariance matrix; span: the box
// around the texels; flat_axis: the direction taken when there is none.
void texel_line(mat4 cov, vec4 mean, vec4 span, vec4 flat_axis, out vec4 e0, out vec4 e1) {
    vec4 axis = span;
    if (dot(axis, axis) < 1e-6) {
        axis = flat_axis;
    } else {
        [[dont_unroll]] for (int i = 0; i < 6; ++i) {
            const vec4 v = cov * axis;
            const float l = length(v);
            if (l < 1e-6) break;
            axis = v / l;
        }
        axis = normalize(axis);
    }
    float tmin = 1e9, tmax = -1e9;
    [[unroll]] for (uint t = 0u; t < 16u; ++t) {
        const float p = dot(texel(t) - mean, axis);
        tmin = min(tmin, p);
        tmax = max(tmax, p);
    }
    e0 = clamp(mean + axis * tmin, 0.0, 255.0);
    e1 = clamp(mean + axis * tmax, 0.0, 255.0);
}

// The compiler must not see that the texels stay the same (pc.pad is always 0): it would keep all 64 channels as floats
// from the first loop to the last, more than there are registers.
void hide_texels() {
    [[unroll]] for (uint t = 0u; t < 16u; ++t) g_tex[t] ^= pc.pad;
}

// Encodes g_tex[0..15] (RGBA8) into one ASTC 4x4 block.
uvec4 astc_encode_block() {
    uint all = 0xFFFFFFFFu, differ = 0u, rb = 0u, ga = 0u;
    [[unroll]] for (uint t = 0u; t < 16u; ++t) {
        const uint c = g_tex[t];
        all &= c;
        differ |= c ^ g_tex[0];
        rb += c & 0xFF00FFu;
        ga += (c >> 8u) & 0xFF00FFu;
    }
    if (differ == 0u) {  // void extent: no extent given, the colour as UNORM16
        const uint c = g_tex[0];
        const uint r = (c & 0xFFu) * 257u, g = ((c >> 8u) & 0xFFu) * 257u, b = ((c >> 16u) & 0xFFu) * 257u,
                   a = (c >> 24u) * 257u;
        return uvec4(0xFFFFFDFCu, 0xFFFFFFFFu, r | (g << 16u), b | (a << 16u));
    }
    const bool opaque = (all >> 24u) == 255u;  // alpha 255 everywhere: every alpha difference below is 0
    const vec4 mean = vec4(float(rb & 0xFFFFu), float(ga & 0xFFFFu), float(rb >> 16u), float(ga >> 16u)) / 16.0;

    // Endpoints before quantization: one line for the candidates with a single weight plane, one for the third
    // candidate of a block with alpha (RGB alone; alpha from its smallest to its largest value).
    vec4 line, line_d;
    uvec2 dual_ends = uvec2(0u);  // quantized (range 48), RGBA8
    {
        vec4 cr = vec4(0.0);  // covariance of the channels (symmetric)
        vec3 cg = vec3(0.0);
        vec2 cb = vec2(0.0);
        float ca = 0.0;
        vec4 lo = vec4(255.0), hi = vec4(0.0);
        [[unroll]] for (uint t = 0u; t < 16u; ++t) {
            const vec4 p = texel(t), d = p - mean;
            cr += d * d.r;
            cg += d.gba * d.g;
            cb += d.ba * d.b;
            ca += d.a * d.a;
            lo = min(lo, p);
            hi = max(hi, p);
        }
        const vec4 grey = vec4(0.57735, 0.57735, 0.57735, 0.0);
        vec4 e0, e1;
        hide_texels();
        if (!opaque) {
            texel_line(mat4(vec4(cr.rgb, 0.0), vec4(cr.g, cg.xy, 0.0), vec4(cr.b, cg.y, cb.x, 0.0), vec4(0.0)), mean,
                       vec4(hi.rgb - lo.rgb, 0.0), grey, e0, e1);
            uvec4 q0, q1, u;
            ep_quant(kE48, vec4(e0.rgb, lo.a), q0, u);
            ep_quant(kE48, vec4(e1.rgb, hi.a), q1, u);
            dual_ends = uvec2(q0.r | (q0.g << 8u) | (q0.b << 16u) | (q0.a << 24u),
                              q1.r | (q1.g << 8u) | (q1.b << 16u) | (q1.a << 24u));
            hide_texels();
        }
        texel_line(mat4(cr, vec4(cr.g, cg), vec4(cr.b, cg.y, cb), vec4(cr.a, cg.z, cb.y, ca)), mean, hi - lo,
                   opaque ? grey : vec4(0.5), e0, e1);
        line = e0;
        line_d = e1 - e0;
    }

    uvec4 best = uvec4(0u);
    uint best_err = 0xFFFFFFFFu;
    [[dont_unroll]] for (uint k = 0u; k < 3u; ++k) {
        const bool dual = !opaque && k == 2u;  // alpha on a weight plane of its own: 4 levels each, range 48
        const uint wbits = opaque ? 4u - k : k == 0u ? 3u : 2u;
        const uint range = k == 0u ? kE192 : dual ? kE48 : kE256;
        uvec4 q0, q1, u0, u1;
        if (dual) {
            q0 = (dual_ends.xxxx >> uvec4(0u, 8u, 16u, 24u)) & 0xFFu;
            q1 = (dual_ends.yyyy >> uvec4(0u, 8u, 16u, 24u)) & 0xFFu;
            u0 = ep_unq48(q0);
            u1 = ep_unq48(q1);
        } else {
            // Least squares for the weights the endpoints give (quantized as they will be stored).
            hide_texels();
            const float dd = dot(line_d, line_d);
            float A = 0.0, B = 0.0, C = 0.0;
            vec4 X = vec4(0.0), Y = vec4(0.0);
            [[unroll]] for (uint t = 0u; t < 16u; ++t) {
                const vec4 p = texel(t);
                const float w = dd > 0.0 ? float(w_unq(wbits, w_quant(wbits, dot(p - line, line_d) / dd))) / 64.0 : 0.0;
                A += (1.0 - w) * (1.0 - w);
                B += (1.0 - w) * w;
                C += w * w;
                X += (1.0 - w) * p;
                Y += w * p;
            }
            const float det = A * C - B * B;
            const bool solved = abs(det) > 1e-3;
            ep_quant(range, solved ? clamp((C * X - B * Y) / det, 0.0, 255.0) : line, q0, u0);
            ep_quant(range, solved ? clamp((A * Y - B * X) / det, 0.0, 255.0) : line + line_d, q1, u1);
        }
        hide_texels();
        // The decoder swaps the endpoints and applies blue contraction when the second endpoint's RGB sum is the smaller.
        if (u1.r + u1.g + u1.b < u0.r + u0.g + u0.b) {
            const uvec4 tq = q0, tu = u0;
            q0 = q1;
            q1 = tq;
            u0 = u1;
            u1 = tu;
        }
        if (opaque) u0.a = u1.a = 255u;
        uvec4 blk = put_endpoints(range, q0, q1, !opaque);
        // 4x4 weight grid of 16 / 8 / 4 levels in one plane, or two planes of 4; endpoint mode 8 (RGB) or 12 (RGBA).
        blk.x |= (dual ? 1090u : wbits == 4u ? 578u : wbits == 3u ? 83u : 66u) | ((opaque ? 8u : 12u) << 13u);
        if (dual) blk.y |= 3u << 30u;  // colour component selector: alpha (below the 64 weight bits)

        const vec4 base = vec4(u0);
        vec4 d = vec4(u1) - base;
        const float da = d.a;
        if (dual) d.a = 0.0;
        const float dd = dot(d, d);
        const uint bits_each = dual ? 4u : wbits;  // two planes: RGB weight in the low two bits, alpha above it
        uint err = 0u;
        uvec2 ws = uvec2(0u);  // weight i at bit i * bits_each, so the last one goes in first
        [[unroll]] for (int t = 15; t >= 0; --t) {
            const vec4 p = texel(uint(t)), o = p - base;
            const uint wq = dd > 0.0 ? w_quant(wbits, dot(o, d) / dd) : 0u;
            const uint w = w_unq(wbits, wq);
            uint v = wq, wa = w;
            if (dual) {
                const uint aq = da != 0.0 ? w_quant(2u, o.a / da) : 0u;
                v |= aq << 2u;
                wa = w_unq(2u, aq);
            }
            ws = uvec2((ws.x << bits_each) | v, (ws.y << bits_each) | (ws.x >> (32u - bits_each)));
            const uint c = g_tex[t];
            const ivec3 e = lerp8(u0.rgb, u1.rgb, w) - ivec3(c & 0xFFu, (c >> 8u) & 0xFFu, (c >> 16u) & 0xFFu);
            const int ea = lerp8(u0.a, u1.a, wa) - int(c >> 24u);
            err += uint(e.r * e.r + e.g * e.g + e.b * e.b + ea * ea);
        }
        if (err < best_err) {
            best_err = err;
            // The weight stream is stored bit-reversed from bit 127 down.
            best = uvec4(blk.xy, blk.z | bitfieldReverse(ws.y), bitfieldReverse(ws.x));
        }
        if (best_err == 0u) break;
    }
    return best;
}
