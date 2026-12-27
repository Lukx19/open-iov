// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_raster.vert - vertex shader of every vk_raster pipeline. The position
// comes from a vertex buffer, xform scales and moves it (the unit quad of
// the fill tests becomes the whole target or one small cell of the draws
// test) and param.x is the depth of the layer.
#version 450

layout(location = 0) in vec2 pos;

layout(push_constant) uniform P {
    vec4 color;
    vec4 xform;
    vec4 param;
} pc;

void main() {
    gl_Position = vec4(pos * pc.xform.xy + pc.xform.zw, pc.param.x, 1.0);
}
