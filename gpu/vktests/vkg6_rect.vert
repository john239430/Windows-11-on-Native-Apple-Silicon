#version 450
// SPDX-License-Identifier: MIT
// vkg6: one axis-aligned rectangle per instance, two triangles from gl_VertexIndex 0..5, no vertex buffer.
// rects.r[2i] = (x0, y0, x1, y1) in pixels of the full target; rects.r[2i+1] = (depth bits, colour, layer, 0).
// With power-of-two target sizes x * (2 / size) - 1 is exact, so every edge lies on a pixel boundary and no
// pixel centre is ever on an edge: the coverage is exact on any rasteriser.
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
    v_color = b.y;
}
