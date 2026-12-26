#version 450
// Batches of indexed draws from the Anvil engine's own tables (metal_runtime_icb_batches.hpp), before they are drawn: vertex k
// looks through the draws of batch k and gives those without indices no instances either. "0 indices x 4294967295 instances"
// draws nothing on Apple's chips and may stop Adreno with Turnip for seconds (skip_empty_indirect,
// metal_runtime_rec_draw_dispatch.inl); a draw list of a batch has no other way to leave a draw out.
// Run with the indirect arguments of the engine's own encodeEncodeICBs draw (a vertex a batch), as points with
// rasterization off, inside the game's render pass.
//
//   glslc --target-env=vulkan1.1 -O -mfmt=num icb_check.vert -o icb_check.spv.inc
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

layout(buffer_reference, std430, buffer_reference_align = 4) buffer Words { uint w[]; };

layout(push_constant) uniform Params {
    uint64_t heads;  // BatchHead[]: counter address (2 words), most draws, first command
    uint64_t args;   // BatchArgs[]: primitive, index type, index address (2 words), draws' address (2 words)
    uint most;       // the command buffer's maxCommandCount
} pc;

void main() {
    const uint k = uint(gl_VertexIndex);
    Words head = Words(pc.heads + uint64_t(k) * 16u);
    Words args = Words(pc.args + uint64_t(k) * 24u);
    const uint64_t counter = uint64_t(head.w[0]) | (uint64_t(head.w[1]) << 32);
    const uint64_t draws = uint64_t(args.w[4]) | (uint64_t(args.w[5]) << 32);
    uint n = head.w[2];
    if (draws == 0 || n > pc.most) return;  // not drawn from the tables (find_batch)
    if (counter != 0) n = min(n, Words(counter).w[0]);
    for (uint i = 0u; i < n; ++i) {
        Words d = Words(draws + uint64_t(i) * 20u);
        if (d.w[0] == 0u && d.w[1] != 0u) d.w[1] = 0u;
    }
}
