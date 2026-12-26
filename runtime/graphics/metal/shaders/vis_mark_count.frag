#version 450
#extension GL_EXT_buffer_reference : require
layout(early_fragment_tests) in;
layout(buffer_reference, std430, buffer_reference_align = 8) buffer Slot {
    uint visible;
    uint pad;
};
layout(push_constant) uniform OcclPush {
    layout(offset = 248) Slot slot;
} pc;
void main() {
    if (gl_HelperInvocation) {
        return;
    }
    atomicAdd(pc.slot.visible, 1u);
}
