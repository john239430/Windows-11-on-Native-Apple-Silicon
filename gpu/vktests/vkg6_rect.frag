#version 450
// SPDX-License-Identifier: MIT
// vkg6: the rectangle's flat RGBA8 colour (R in the low byte); unpackUnorm4x8 gives c / 255, which an UNORM8
// target stores back as c exactly.
layout(location = 0) flat in uint v_color;
layout(location = 0) out vec4 o_color;
void main()
{
    o_color = unpackUnorm4x8(v_color);
}
