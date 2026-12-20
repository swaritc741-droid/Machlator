// RGB9E5 (VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: r bits 0-8, g 9-17, b 18-26, shared exponent 27-31) from the two words of
// a decoded BC6H texel (RGBA16F halves: r | g << 16, b | a << 16). Negative and NaN become 0, above 65408 clamps.
uint rgb9e5(uvec2 h) {
    vec3 c = vec3(unpackHalf2x16(h.x), unpackHalf2x16(h.y).x);
    if (any(isnan(c))) c = vec3(0.0);
    c = min(max(c, vec3(0.0)), vec3(65408.0));
    float m = max(max(c.x, c.y), c.z);
    int ex = max(-16, int((floatBitsToUint(m) >> 23u) & 255u) - 127) + 16;  // shared exponent 0..31
    float denom = uintBitsToFloat(uint(ex - 24 + 127) << 23u);              // 2^(ex - 15 - 9)
    if (uint(m / denom + 0.5) == 512u) { ex += 1; denom *= 2.0; }
    uvec3 q = uvec3(c / denom + 0.5);
    return q.x | (q.y << 9u) | (q.z << 18u) | (uint(ex) << 27u);
}
