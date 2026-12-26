#version 450
// SPDX-License-Identifier: MIT
// vkg6_rect.vert with gl_Layer = rect layer - layer_base: one layered pass (cube map faces, array layers).
#extension GL_ARB_shader_viewport_layer_array : require
layout(std430, set = 0, binding = 0) readonly buffer Rects { uvec4 r[]; } rects;
layout(push_constant) uniform PC { vec2 scale; uint layer_base; uint pad; } pc;
layout(location = 0) flat out uint v_color;
void main()
{
    uint i = uint(gl_InstanceIndex);
    uvec4 a = rects.r[2u * i];
    uvec4 b = rects.r[2u * i + 1u];
    uint v = uint(gl_VertexIndex);
    bool right = v == 1u || v == 4u || v == 5u;
    bool down = v == 2u || v == 3u || v == 5u;
    float x = float(right ? a.z : a.x);
    float y = float(down ? a.w : a.y);
    gl_Position = vec4(x * pc.scale.x - 1.0, y * pc.scale.y - 1.0, uintBitsToFloat(b.x), 1.0);
    gl_Layer = int(b.z - pc.layer_base);
    v_color = b.y;
}
