// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_raster_tex.frag - vk_raster tex test: TAPS bilinear samples per pixel
// around the pixel's own texel plus the layer's texel shift (color.xy),
// averaged (param.yz = 1 / texture size). The taps stay within a few texels,
// so they hit the texture cache and the filtering units, not memory, limit
// the rate. vk_raster.c computes the same average on the CPU; keep TAPS and
// the offsets in step with TEX_TAPS and tex_reference() there.
#version 450

const int TAPS = 8;

layout(location = 0) out vec4 frag;

layout(set = 0, binding = 0) uniform sampler2D tex;

layout(push_constant) uniform P {
    vec4 color;
    vec4 xform;
    vec4 param;
} pc;

void main() {
    vec4 sum = vec4(0.0);

    for (int i = 0; i < TAPS; i++) {
        vec2 off = vec2(float(i) * 0.75 + 0.1, float(i & 3) * 0.6 + 0.3);

        sum += textureLod(tex, (gl_FragCoord.xy + pc.color.xy + off) * pc.param.yz, 0.0);
    }
    frag = sum * (1.0 / float(TAPS));
}
