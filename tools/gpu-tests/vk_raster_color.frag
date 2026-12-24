// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_raster_color.frag - vk_raster fill, blend, MSAA, triangle and draw
// tests: every fragment gets the color of its layer or draw.
#version 450

layout(location = 0) out vec4 frag;

layout(push_constant) uniform P {
    vec4 color;
    vec4 xform;
    vec4 param;
} pc;

void main() {
    frag = pc.color;
}
