// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_raster.c - headless Vulkan rasterization throughput on an offscreen target.
//
// One device (the first discrete GPU, else the first GPU; it must support Vulkan 1.2, as the
// shaders are SPIR-V 1.5) and its first graphics queue family with time stamps. Every submit
// records the test's command buffer anew: a time stamp, the work, a time stamp, then a copy of a
// few probe pixels into a host-visible buffer. Each test submits 2 warm-up plus REPS times and
// waits for each submit with a fence. The rate uses the median GPU time between the two time
// stamps, so submit and wake-up latency are excluded; the median wall time of submit plus wait
// is reported next to it. The probe pixels of every submit, warm-up included, are compared with
// the values computed on the CPU.
//
// Every layer, draw or clear gets its own color (depth, texture shift) from its index and a seed
// that changes with every submit: the colors of one command buffer are all different (a bijection
// on 24 bits), so a probe shows which layer or draw wrote it last, and a stale probe copy from
// the previous submit does not match.
//
// Checkpoints: in fill, fill16f, depth, tex, msaa and clear, layers (clears) 0, about COUNT / 3,
// about 2 * COUNT / 3 and the last one are checkpoints. The layers after checkpoint j leave out
// column WIDTH - 1 - j (one more scissor column after each checkpoint), and clear copies that
// column's probe pixel right after checkpoint clear j, so a probe per checkpoint fails when work
// before it did not run, not only the last layer. The validation is sampled: work dropped
// between two checkpoints (or, in blend above 255 layers, between two counted layers) is not
// seen. Rates count the work submitted, the pixels the layers cover, not work shown to have run.
// clear: each early probe copy, with its two layout transitions, lies between two extra time
// stamps, and that time is left out of its GPU time, so raster_clear_gb_s times the same clears
// as without checkpoints. Execution dependencies order every time stamp against the work after
// it: the copy and the next clear wait for the time stamps before them, as does the readback.
//
// Tests (target WIDTHxHEIGHT, default 3840x2160; COUNT layers per command buffer):
//   fill     COUNT fullscreen quads (two triangles each, less the checkpoint columns) into
//            R8G8B8A8_UNORM, no blending, one render pass (load clear). Gpixel/s
//   blend    as fill with blending: the color with constant alpha 0.5 (constant alpha, one minus
//            constant alpha), the alpha added (one, one). Each layer adds 1/255 to the alpha, so
//            the alpha counts the layers (above 255 layers every count/255-th layer, rounded
//            up). The probes must hold the CPU's blended color within 2 levels and the exact
//            count. Gpixel/s
//   fill16f  as fill into R16G16B16A16_SFLOAT. Gpixel/s
//   depth    depth only: D32_SFLOAT, no color attachment and no fragment shader, depth test
//            always with writes. Gpixel/s
//   tex      fullscreen quads into R8G8B8A8_UNORM, each pixel averages TEX_TAPS bilinear samples
//            of a TEXSIZE x TEXSIZE R8G8B8A8_UNORM texture (default 4096, random texels) within
//            a few texels of its own, shifted by up to 255 texels per layer, so the filtering
//            units limit the rate. The CPU brackets the result over every sample position the
//            device's subTexelPrecisionBits allow. Gtexel/s (one bilinear sample = one texel)
//   tris     an indexed grid of 2x2-pixel cells, two triangles each (1 to 3 pixels per triangle),
//            covering at most 1024x1024 pixels, from device-local vertex and index buffers,
//            drawn COUNT times. Mtriangles/s
//   clear    COUNT vkCmdClearColorImage of the whole R8G8B8A8_UNORM target, ordered by
//            barriers. GB/s of target written (the driver may clear compressed tiles only)
//   msaa     as fill into a 4x multisampled target, resolved into the single-sample target at
//            the end of the render pass. One more layer, not counted in the rate, writes only
//            sample 3 (sample mask), so the resolved probes hold the mean of all four samples.
//            Gpixel/s (pixels, not samples)
//   draws    DRAWS draw calls of one 8x8-pixel quad each, cycling through a grid of up to
//            64x64 cells, with a push-constant change (cell and color) before every draw.
//            Mdraws/s
// Default COUNT: fill, blend, fill16f, depth, clear 64; msaa, tris 32; tex 16. These are sized
// for a few ms of GPU time per submit at 3840x2160 on an RTX A4000 class GPU, so the default
// run of all tests stays within a few seconds including device and texture setup.
//
// Usage: vk_raster [-t TEST[,TEST...]] [-s WIDTHxHEIGHT] [-n COUNT] [-d DRAWS] [-S SLICES]
//                  [-T TEXSIZE] [-k REPS] [-v] [-B FILE] [-h]
//   -t TESTS    comma-separated tests or "all" (default all); may be repeated
//   -s WxH      target size (default 3840x2160, at least 64x64)
//   -n COUNT    layers (tris: grid draws, clear: clears) per command buffer for every test but
//               draws (default per test, see above)
//   -d DRAWS    draw calls per command buffer of the draws test (default 20000)
//   -S SLICES   draws only: a bottom-of-pipe time stamp after each of SLICES - 1 equal slices
//               of the draws (2-16 and at most DRAWS, default off), to see whether the GPU
//               time per draw is even along the stream. Each time stamp waits for the draws
//               before it, so the draws GPU time and rate of such a run include those waits
//   -T TEXSIZE  texture side of the tex test (default 4096)
//   -k REPS     measured submits per test after the 2 warm-up submits (default 9)
//   -v          device, sizes and the GPU and wall time of each test on stderr
//   -B FILE     benchmark lines "KEY value unit" to FILE ("-" = stdout)
//
// CHECK names, for each test T that ran: T-runs (every submit and wait succeeded) and T-pixels
// (the probe pixels of every submit held the expected value, the checkpoints included; for tris
// and draws also pixels outside the grid, which must keep the clear color). A median GPU time
// below one time-stamp tick is too short to measure: T-runs still passes, says so, and no rate
// is written (raise -n, -d or -s). A test that this device cannot run (format or sample count
// unsupported) prints nothing on stdout and a note on stderr; when no selected test can run the
// program exits with SKIP. No time stamp on any graphics queue family, or a device below Vulkan
// 1.2, is a SKIP.
//
// -B keys, for each test T whose two checks passed: raster_T_gpu_ms and raster_T_wall_ms (median
// per submit, ms) and the rate: raster_fill_gpix_s, raster_blend_gpix_s, raster_fill16f_gpix_s,
// raster_depth_gpix_s, raster_msaa_gpix_s (Gpixel/s), raster_tex_gtex_s (Gtexel/s),
// raster_tris_mtri_s (Mtriangles/s), raster_clear_gb_s (GB/s), raster_draws_mdraws_s
// (Mdraws/s). With -S also raster_draws_slice_first_ns, raster_draws_slice_min_ns and
// raster_draws_slice_max_ns: GPU ns per draw of the first, the fastest and the slowest slice
// (median over the submits; the first slice also holds the start of the render pass).

#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"
#include "vk_raster_color_frag_spv.h"
#include "vk_raster_tex_frag_spv.h"
#include "vk_raster_vert_spv.h"

#define DEFAULT_WIDTH 3840u
#define DEFAULT_HEIGHT 2160u
#define MIN_SIZE 64u
#define MAX_SIZE 16384u
#define DEFAULT_TEX_SIZE 4096u
#define MIN_TEX_SIZE 16u
#define DEFAULT_REPS 9u
#define MAX_REPS 1000u
#define MAX_COUNT 100000u
#define DEFAULT_DRAWS 20000u
#define MAX_DRAWS 10000000u
#define WARMUP_SUBMITS 2u

#define TEX_TAPS 8u // samples per pixel in vk_raster_tex.frag
#define TRIS_CELL 2u
#define TRIS_REGION 1024u
#define DRAW_CELL 8u
#define DRAW_GRID 64u

#define MAX_PROBES 8u
#define MAX_MARKS 4u // checkpoint layers or clears, see probes_marks()
#define PROBE_STRIDE 16u
#define READBACK_BYTES (MAX_PROBES * PROBE_STRIDE)
#define MAX_SLICES 16u // draws -S: time stamps across the draw stream
// Start and end of the work, then the start and end of each early clear probe copy, or for draws
// with -S the end of every slice but the last.
#define TIMESTAMPS_MARKS (2u + 2u * (MAX_MARKS - 1u))
#define TIMESTAMPS_SLICES (2u + MAX_SLICES - 1u)
#define TIMESTAMPS (TIMESTAMPS_MARKS > TIMESTAMPS_SLICES ? TIMESTAMPS_MARKS : TIMESTAMPS_SLICES)
#define MAX_DEVICES 16u
#define MAX_FAMILIES 16u
#define WAIT_NS (10ull * 1000 * 1000 * 1000)
#define NAME_LEN 64

#define COLOR_FORMAT VK_FORMAT_R8G8B8A8_UNORM
#define HALF_FORMAT VK_FORMAT_R16G16B16A16_SFLOAT
#define DEPTH_FORMAT VK_FORMAT_D32_SFLOAT
#define MSAA_SAMPLES VK_SAMPLE_COUNT_4_BIT // == 4
#define MSAA_LAST_MASK 0x8u                // the extra msaa layer covers sample 3 only
// Alpha of the extra msaa layer: the mean of 255, 255, 255 and 3 is 192, while a resolve that
// leaves out any sample gives 255, 3, 129 or 171.
#define MSAA_LAST_ALPHA (3.0f / 255.0f)
#define CLEAR_DEPTH 1.0f
#define BLEND_ALPHA 0.5f // blend constant: weight of the layer's color
#define BLEND_MARKS 255u // the blend alpha counts up to this many marked layers

// Layer codes: CODE_BITS for colors (MAX_DRAWS and MAX_COUNT distinct codes per command buffer),
// DEPTH_BITS for depths, spaced 2^-18 apart, well above TOL_DEPTH. TEX_SHIFT_BITS: a texel shift
// of up to 255 in x and y per tex layer.
#define CODE_BITS 24u
#define DEPTH_BITS 17u
#define TEX_SHIFT_BITS 16u
_Static_assert(MAX_DRAWS <= 1u << CODE_BITS && MAX_COUNT < 1u << CODE_BITS, "color codes");
_Static_assert(MAX_COUNT <= 1u << DEPTH_BITS, "depth codes");

// Exact for 8-bit UNORM: the stored value must round to the same level.
#define TOL_EXACT8 (0.5f / 255.0f)
// Blend: rounding after each layer may differ from the CPU's by a level, and halving the
// difference with every later layer keeps the sum below 2 levels. The alpha count is exact.
#define BLEND_SLACK (2.0f / 255.0f)
// The resolve may round the mean of the samples either way.
#define TOL_RESOLVE (1.0f / 255.0f)
// Around the CPU's bracket of the tex result: the conversion to 8 bits and the precision of the
// filter arithmetic.
#define TOL_TEX (1.5f / 255.0f)
#define TOL_DEPTH 1e-6f
// Largest error, in texels, of the device's texture coordinate before it is snapped to the
// sub-texel grid: fp32 coordinates below MAX_SIZE + 512 texels, divided and multiplied by the
// texture size, are off by less than 0.004 texel.
#define TEX_COORD_ERR (1.0 / 128.0)

enum test_kind {
    TEST_FILL,
    TEST_BLEND,
    TEST_FILL16F,
    TEST_DEPTH,
    TEST_TEX,
    TEST_TRIS,
    TEST_CLEAR,
    TEST_MSAA,
    TEST_DRAWS,
    TEST_KINDS,
};

struct test_desc {
    const char *name;
    const char *metric; // -B key suffix of the rate
    const char *unit;
    double scale;       // work units per reported unit
    uint32_t count;     // default layers, draws or clears per command buffer
    const char *counts; // what count counts, for the CHECK detail
};

static const struct test_desc test_descs[TEST_KINDS] = {
    [TEST_FILL] = {"fill", "gpix_s", "Gpixel/s", 1e9, 64, "layers"},
    [TEST_BLEND] = {"blend", "gpix_s", "Gpixel/s", 1e9, 64, "layers"},
    [TEST_FILL16F] = {"fill16f", "gpix_s", "Gpixel/s", 1e9, 64, "layers"},
    [TEST_DEPTH] = {"depth", "gpix_s", "Gpixel/s", 1e9, 64, "layers"},
    [TEST_TEX] = {"tex", "gtex_s", "Gtexel/s", 1e9, 16, "layers"},
    [TEST_TRIS] = {"tris", "mtri_s", "Mtriangles/s", 1e6, 32, "grid draws"},
    [TEST_CLEAR] = {"clear", "gb_s", "GB/s", 1e9, 64, "clears"},
    [TEST_MSAA] = {"msaa", "gpix_s", "Gpixel/s", 1e9, 32, "layers"},
    [TEST_DRAWS] = {"draws", "mdraws_s", "Mdraws/s", 1e6, DEFAULT_DRAWS, "draws"},
};

struct raster_opts {
    unsigned int tests; // bit per enum test_kind
    uint32_t width;
    uint32_t height;
    uint32_t count; // 0 = per-test default
    uint32_t draws;
    uint32_t tex_size;
    uint32_t reps;
    uint32_t slices; // draws: 0 or 2..MAX_SLICES slices timed apart
    int verbose;
};

// Push constants of vk_raster.vert and the fragment shaders.
struct raster_push {
    float color[4]; // tex: xy texel shift of the layer
    float xform[4]; // position * xy + zw
    float param[4]; // x depth, yz 1 / texture size
};

struct raster {
    struct gt_vk vk;
    double ts_period_ns;
    uint64_t ts_mask;
    struct gt_vk_buffer quad;     // unit quad: 4 vertices, then 6 indices; device-local
    struct gt_vk_buffer readback; // probe texels, host-visible
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout layout;
    VkShaderModule vert;
    VkShaderModule frag_color;
    VkShaderModule frag_tex;
    VkCommandBuffer cb;
    VkFence fence;
    VkQueryPool queries;
};

struct image {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
};

enum read_format {
    READ_RGBA8,
    READ_RGBA16F,
    READ_D32,
};

#define PROBE_CLEAR UINT32_MAX

struct probe {
    uint32_t x;
    uint32_t y;
    uint32_t layer; // the layer, draw or clear that wrote it last (blend: unused)
    float lo[4];    // expected value range of the current submit, from expect()
    float hi[4];
};

struct test_ctx {
    enum test_kind kind;
    uint32_t width;
    uint32_t height;
    uint32_t count;
    uint32_t tex_size;
    struct image target; // single-sample image that is read back
    struct image msaa;
    struct image tex;
    VkRenderPass pass;
    VkFramebuffer fb;
    VkPipeline pipeline;
    VkPipeline last_pipeline; // msaa: the extra layer, sample 3 only
    VkSampler sampler;
    VkDescriptorPool dpool;
    VkDescriptorSet set;
    struct gt_vk_buffer verts; // tris grid
    struct gt_vk_buffer indices;
    uint32_t index_count;
    uint32_t draw_cols;
    uint32_t draw_rows;
    enum read_format read;
    uint32_t mark_count; // checkpoints; the last one is layer or clear count - 1
    uint32_t marks[MAX_MARKS];
    uint32_t early_probes; // clear: probes 0 to early_probes - 1 are read right after their clear
    uint32_t probe_count;
    struct probe probes[MAX_PROBES];
    uint32_t slices; // draws: slices timed apart (0: none), the last one takes the remainder
    float tolerance;
    double work; // pixels, texels, triangles, bytes or draws per command buffer
};

struct test_result {
    double *gpu_ms;  // reps
    double *wall_ms; // reps
    // Draws with -S, per submit: GPU ns per draw of the first, fastest and slowest slice.
    double *slice_first_ns;
    double *slice_min_ns;
    double *slice_max_ns;
    uint32_t samples;
    uint32_t submits; // all submits, warm-up included
    uint32_t wrong;   // submits with a wrong probe
    int error;
};

// ---- expected values ----

// Code of layer, draw or clear i of the submit with this seed: a bijection on bits bits of
// i + seed * odd, so the layers of one command buffer all get different codes (i < 2^bits) and
// the same layer of consecutive submits does too.
static uint32_t layer_code(uint32_t seed, uint32_t i, uint32_t bits) {
    const uint32_t mask = (1u << bits) - 1;
    uint32_t x = (i + seed * 0x5bd1e995u) & mask;

    // Multiplying by an odd number and xor with a right shift are bijections modulo 2^bits;
    // they spread consecutive indices over all channels.
    x = (x * 0x2c1b3c6du) & mask;
    x ^= x >> (bits / 2);
    x = (x * 0x297a2d39u) & mask;
    return x;
}

// 8-bit color of layer or draw i; never the clear color (alpha 0).
static void color8(uint32_t seed, uint32_t i, float c[4]) {
    uint32_t code = layer_code(seed, i, CODE_BITS);

    for (int k = 0; k < 3; k++) {
        c[k] = (float)((code >> (8 * k)) & 255u) / 255.0f;
    }
    c[3] = 1.0f;
}

// Half-float color of fill16f layer i; every value (a multiple of 1/64 below 4) is exact.
static void color16(uint32_t seed, uint32_t i, float c[4]) {
    uint32_t code = layer_code(seed, i, CODE_BITS);

    for (int k = 0; k < 3; k++) {
        c[k] = (float)((code >> (8 * k)) & 255u) / 64.0f;
    }
    c[3] = 1.0f;
}

// Depth of layer i in [0.25, 0.75), exact in 32-bit float.
static float layer_depth(uint32_t seed, uint32_t i) {
    return 0.25f + (float)layer_code(seed, i, DEPTH_BITS) / (float)(1u << (DEPTH_BITS + 1));
}

// Texel shift (0 to 255 in x and y) of tex layer i.
static void tex_shift(uint32_t seed, uint32_t i, uint32_t *sx, uint32_t *sy) {
    uint32_t code = layer_code(seed, i, TEX_SHIFT_BITS);

    *sx = code & 255u;
    *sy = code >> 8;
}

// 1 when blend layer i of count adds one level to the target's alpha: every layer when count is
// at most BLEND_MARKS, else every count / BLEND_MARKS-th (rounded up) one. The colors blend with
// a constant weight, so the RGB of the target only shows the last few layers; the alpha shows
// how many ran.
static int blend_marked(uint32_t i, uint32_t count) {
    const uint32_t every = (count + BLEND_MARKS - 1) / BLEND_MARKS;

    return i % every == every - 1;
}

// Target value after count blend layers, rounded to 8 bits after each one as the ROPs store it.
static void blend_expected(uint32_t seed, uint32_t count, float want[4]) {
    const double a = BLEND_ALPHA;
    double d[3] = {0, 0, 0};
    uint32_t marks = 0;

    for (uint32_t i = 0; i < count; i++) {
        float c[4];

        color8(seed, i, c);
        for (int k = 0; k < 3; k++) {
            d[k] = round((c[k] * a + d[k] * (1.0 - a)) * 255.0) / 255.0;
        }
        marks += (uint32_t)blend_marked(i, count);
    }
    for (int k = 0; k < 3; k++) {
        want[k] = (float)d[k];
    }
    want[3] = (float)marks / 255.0f;
}

// Resolved msaa value: samples 0 to 2 hold the last counted layer, sample 3 the extra layer.
static void msaa_expected(uint32_t seed, uint32_t count, float want[4]) {
    float full[4];
    float last[4];

    color8(seed, count - 1, full);
    color8(seed, count, last);
    last[3] = MSAA_LAST_ALPHA;
    for (int k = 0; k < 4; k++) {
        want[k] = (3.0f * full[k] + last[k]) / 4.0f;
    }
}

// Random texel (R in the low byte); the texture must not compress.
static uint32_t tex_texel(uint32_t x, uint32_t y) {
    uint32_t h = x * 0x9e3779b1u ^ (y * 0x85ebca77u + 0x165667b1u);

    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    h *= 0x297a2d39u;
    h ^= h >> 15;
    return h;
}

// Snapped bilinear weight range around fraction f: the device snaps the sample position to
// 1 / steps of a texel and may round either way.
static void tex_weights(double f, double steps, double w[2]) {
    w[0] = floor((f - TEX_COORD_ERR) * steps) / steps;
    w[1] = ceil((f + TEX_COORD_ERR) * steps) / steps;
}

// Range of what vk_raster_tex.frag writes at pixel (px, py) for a layer shifted by (sx, sy)
// texels: the mean of TEX_TAPS bilinear samples with repeat addressing. Each tap may use any
// weight the device's sub-texel snapping (bits, at least 4 on a conforming device) allows. A
// bilinear sample is linear in each weight, so its extremes are at the corners of that range.
// The tap offsets keep every position at least 0.1 texel off a texel center, so the four texels
// of each tap are known.
static void tex_reference(uint32_t size, uint32_t bits, uint32_t sx, uint32_t sy, uint32_t px,
                          uint32_t py, float lo[4], float hi[4]) {
    const double steps = ldexp(1.0, (int)bits);
    double sum_lo[4] = {0, 0, 0, 0};
    double sum_hi[4] = {0, 0, 0, 0};

    for (uint32_t i = 0; i < TEX_TAPS; i++) {
        double tu = (double)px + sx + (double)i * 0.75 + 0.1;
        double tv = (double)py + sy + (double)(i & 3u) * 0.6 + 0.3;
        uint32_t u0 = (uint32_t)floor(tu);
        uint32_t v0 = (uint32_t)floor(tv);
        double wu[2];
        double wv[2];
        uint32_t texel[2][2];

        tex_weights(tu - u0, steps, wu);
        tex_weights(tv - v0, steps, wv);
        for (uint32_t dy = 0; dy < 2; dy++) {
            for (uint32_t dx = 0; dx < 2; dx++) {
                texel[dy][dx] = tex_texel((u0 + dx) % size, (v0 + dy) % size);
            }
        }
        for (int c = 0; c < 4; c++) {
            double t00 = (double)((texel[0][0] >> (8 * c)) & 255u) / 255.0;
            double t01 = (double)((texel[0][1] >> (8 * c)) & 255u) / 255.0;
            double t10 = (double)((texel[1][0] >> (8 * c)) & 255u) / 255.0;
            double t11 = (double)((texel[1][1] >> (8 * c)) & 255u) / 255.0;
            double min = INFINITY;
            double max = -INFINITY;

            for (int j = 0; j < 4; j++) {
                double a = wu[j & 1];
                double b = wv[j >> 1];
                double v =
                    (1 - a) * (1 - b) * t00 + a * (1 - b) * t01 + (1 - a) * b * t10 + a * b * t11;

                min = v < min ? v : min;
                max = v > max ? v : max;
            }
            sum_lo[c] += min;
            sum_hi[c] += max;
        }
    }
    for (int c = 0; c < 4; c++) {
        lo[c] = (float)(sum_lo[c] / TEX_TAPS);
        hi[c] = (float)(sum_hi[c] / TEX_TAPS);
    }
}

static float half_to_float(uint16_t h) {
    uint32_t exponent = (h >> 10) & 31u;
    uint32_t mantissa = h & 1023u;
    float v;

    if (exponent == 0) {
        v = ldexpf((float)mantissa, -24);
    } else if (exponent == 31) {
        v = mantissa != 0 ? NAN : INFINITY;
    } else {
        v = ldexpf((float)(mantissa | 1024u), (int)exponent - 25);
    }
    return (h & 0x8000u) != 0 ? -v : v;
}

// Six probes spread over the target (corners, center, one off-center) of the last layer.
static void probes_spread(struct test_ctx *t) {
    const uint32_t w = t->width;
    const uint32_t h = t->height;
    const uint32_t xy[6][2] = {
        {0, 0}, {w - 1, 0}, {0, h - 1}, {w - 1, h - 1}, {w / 2, h / 2}, {w / 3, 2 * h / 3},
    };

    t->probe_count = 6;
    for (uint32_t i = 0; i < t->probe_count; i++) {
        t->probes[i].x = xy[i][0];
        t->probes[i].y = xy[i][1];
        t->probes[i].layer = t->count - 1;
    }
}

// layer: the layer or draw whose color the probe must hold, or PROBE_CLEAR.
static void probe_add(struct test_ctx *t, uint32_t x, uint32_t y, uint32_t layer) {
    struct probe *p = &t->probes[t->probe_count++];

    p->x = x;
    p->y = y;
    p->layer = layer;
}

// Checkpoints of fill, fill16f, depth, tex, msaa and clear: layers (clears) 0, about count / 3,
// about 2 * count / 3 and count - 1, or every one when count is below MAX_MARKS. Checkpoint j
// keeps its value in column width - 1 - j: the layers after it skip that column (scissor), and
// its pixel there is read right after a checkpoint clear. A probe of each such column, and four
// probes of the last layer elsewhere, so earlier work that did not run shows too.
static void probes_marks(struct test_ctx *t) {
    const uint32_t w = t->width;
    const uint32_t h = t->height;
    const uint32_t last = t->count - 1;
    const uint32_t n = t->count < MAX_MARKS ? t->count : MAX_MARKS;

    t->mark_count = n;
    t->probe_count = 0;
    for (uint32_t j = 0; j < n; j++) {
        t->marks[j] = n > 1 ? (uint32_t)((uint64_t)j * last / (n - 1)) : last;
        probe_add(t, w - 1 - j, n > 1 ? j * (h - 1) / (n - 1) : h / 2, t->marks[j]);
    }
    t->early_probes = t->kind == TEST_CLEAR ? n - 1 : 0;
    probe_add(t, 0, 0, last);
    probe_add(t, 0, h - 1, last);
    probe_add(t, w / 2, h / 2, last);
    probe_add(t, w / 3, 2 * h / 3, last);
}

// Pixels the count layers of probes_marks() cover: one column less after each checkpoint.
static double mark_pixels(const struct test_ctx *t) {
    double layer_cols = 0;
    uint32_t first = 0;

    for (uint32_t j = 0; j < t->mark_count; j++) {
        layer_cols += (double)(t->marks[j] - first + 1) * (t->width - j);
        first = t->marks[j] + 1;
    }
    return layer_cols * t->height;
}

// The expected range of every probe for the submit with this seed.
static void expect(const struct raster *r, struct test_ctx *t, uint32_t seed) {
    float common[4] = {0, 0, 0, 0};

    if (t->kind == TEST_BLEND) {
        blend_expected(seed, t->count, common);
    } else if (t->kind == TEST_MSAA) {
        msaa_expected(seed, t->count, common);
    }
    for (uint32_t i = 0; i < t->probe_count; i++) {
        struct probe *p = &t->probes[i];
        float want[4] = {0, 0, 0, 0};
        uint32_t sx;
        uint32_t sy;

        switch (t->kind) {
        case TEST_BLEND:
            memcpy(want, common, sizeof(want));
            break;
        case TEST_MSAA:
            // A checkpoint column before the last one holds that layer in every sample.
            if (p->layer == t->count - 1) {
                memcpy(want, common, sizeof(want));
            } else {
                color8(seed, p->layer, want);
            }
            break;
        case TEST_FILL16F:
            color16(seed, p->layer, want);
            break;
        case TEST_DEPTH:
            want[0] = layer_depth(seed, p->layer);
            break;
        case TEST_TEX:
            tex_shift(seed, p->layer, &sx, &sy);
            tex_reference(t->tex_size, r->vk.properties.limits.subTexelPrecisionBits, sx, sy, p->x,
                          p->y, p->lo, p->hi);
            continue;
        default:
            if (p->layer != PROBE_CLEAR) {
                color8(seed, p->layer, want);
            }
            break;
        }
        memcpy(p->lo, want, sizeof(p->lo));
        memcpy(p->hi, want, sizeof(p->hi));
        for (int c = 0; c < 3 && t->kind == TEST_BLEND; c++) {
            p->lo[c] -= BLEND_SLACK;
            p->hi[c] += BLEND_SLACK;
        }
    }
}

// ---- device and shared objects ----

static void raster_fini(struct raster *r) {
    VkDevice d = r->vk.device;

    if (d != VK_NULL_HANDLE) {
        gt_vk_idle_or_exit(d);
        vkDestroyQueryPool(d, r->queries, NULL);
        vkDestroyFence(d, r->fence, NULL);
        if (r->cb != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(d, r->vk.pool, 1, &r->cb);
        }
        vkDestroyShaderModule(d, r->frag_tex, NULL);
        vkDestroyShaderModule(d, r->frag_color, NULL);
        vkDestroyShaderModule(d, r->vert, NULL);
        vkDestroyPipelineLayout(d, r->layout, NULL);
        vkDestroyDescriptorSetLayout(d, r->set_layout, NULL);
        gt_vk_buffer_destroy(&r->vk, &r->readback);
        gt_vk_buffer_destroy(&r->vk, &r->quad);
    }
    gt_vk_fini(&r->vk);
    memset(r, 0, sizeof(*r));
}

// The first discrete GPU, else the first one; SKIP below Vulkan 1.2.
static int raster_pick_physical(struct raster *r) {
    VkPhysicalDevice list[MAX_DEVICES];
    uint32_t count = MAX_DEVICES;
    VkResult res = vkEnumeratePhysicalDevices(r->vk.instance, &count, list);

    if (res != VK_SUCCESS && res != VK_INCOMPLETE) {
        return gt_vk_ok(res, "vkEnumeratePhysicalDevices");
    }
    if (count == 0) {
        return gt_skip("no Vulkan GPU");
    }
    r->vk.physical = list[0];
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties p;

        vkGetPhysicalDeviceProperties(list[i], &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            r->vk.physical = list[i];
            break;
        }
    }
    vkGetPhysicalDeviceProperties(r->vk.physical, &r->vk.properties);
    vkGetPhysicalDeviceMemoryProperties(r->vk.physical, &r->vk.memory);
    // The shaders are SPIR-V 1.5, which a Vulkan 1.1 device must not be given.
    if (r->vk.properties.apiVersion < VK_API_VERSION_1_2) {
        fprintf(stderr, "%s supports Vulkan %u.%u only\n", r->vk.properties.deviceName,
                VK_API_VERSION_MAJOR(r->vk.properties.apiVersion),
                VK_API_VERSION_MINOR(r->vk.properties.apiVersion));
        return gt_skip("the Vulkan device does not support Vulkan 1.2");
    }
    return 0;
}

// The first graphics family with time stamps.
static int raster_pick_family(struct raster *r) {
    VkQueueFamilyProperties families[MAX_FAMILIES];
    uint32_t count = MAX_FAMILIES;
    int graphics = 0;

    vkGetPhysicalDeviceQueueFamilyProperties(r->vk.physical, &count, families);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t bits = families[i].timestampValidBits;

        if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) {
            continue;
        }
        graphics = 1;
        if (bits == 0) {
            continue;
        }
        r->vk.queue_family = i;
        r->vk.queue_count = 1;
        r->ts_mask = bits >= 64 ? UINT64_MAX : (1ull << bits) - 1;
        r->ts_period_ns = (double)r->vk.properties.limits.timestampPeriod;
        return 0;
    }
    return gt_skip(graphics ? "no Vulkan graphics queue family has time stamps"
                            : "no Vulkan graphics queue");
}

// Instance, device, queue and command pool in r->vk, so the gt_vk_* helpers work on them.
// Returns 0, -1 or GT_EXIT_SKIP.
static int raster_device(struct raster *r) {
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vk_raster",
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
    };
    VkResult res = vkCreateInstance(&ici, NULL, &r->vk.instance);
    int rc;

    if (res == VK_ERROR_INCOMPATIBLE_DRIVER || res == VK_ERROR_INITIALIZATION_FAILED) {
        r->vk.instance = VK_NULL_HANDLE;
        return gt_skip("no Vulkan driver");
    }
    if (gt_vk_ok(res, "vkCreateInstance") != 0) {
        r->vk.instance = VK_NULL_HANDLE;
        return -1;
    }
    rc = raster_pick_physical(r);
    if (rc == 0) {
        rc = raster_pick_family(r);
    }
    if (rc != 0) {
        return rc;
    }
    qci.queueFamilyIndex = r->vk.queue_family;
    res = vkCreateDevice(r->vk.physical, &dci, NULL, &r->vk.device);
    if (gt_vk_ok(res, "vkCreateDevice") != 0) {
        r->vk.device = VK_NULL_HANDLE;
        return -1;
    }
    vkGetDeviceQueue(r->vk.device, r->vk.queue_family, 0, &r->vk.queues[0]);
    pci.queueFamilyIndex = r->vk.queue_family;
    res = vkCreateCommandPool(r->vk.device, &pci, NULL, &r->vk.pool);
    if (gt_vk_ok(res, "vkCreateCommandPool") != 0) {
        r->vk.pool = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// A device-local buffer holding size bytes of data, copied through a staging buffer.
static int buffer_upload(const struct raster *r, const void *data, VkDeviceSize size,
                         VkBufferUsageFlags usage, struct gt_vk_buffer *out) {
    const VkMemoryPropertyFlags host =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    struct gt_vk_buffer staging;
    VkBufferCopy region = {.size = size};
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
    };
    VkCommandBuffer cb;
    int rc = -1;

    memset(out, 0, sizeof(*out));
    if (gt_vk_buffer_create(&r->vk, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host, &staging) != 0) {
        return -1;
    }
    memcpy(staging.map, data, (size_t)size);
    if (gt_vk_buffer_create(&r->vk, size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, out) != 0) {
        goto out;
    }
    if (gt_vk_cmd_begin(&r->vk, &cb) != 0) {
        goto out;
    }
    vkCmdCopyBuffer(cb, staging.buffer, out->buffer, 1, &region);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         1, &mb, 0, NULL, 0, NULL);
    rc = gt_vk_cmd_submit_wait(&r->vk, 0, cb);
out:
    gt_vk_buffer_destroy(&r->vk, &staging);
    if (rc != 0) {
        gt_vk_buffer_destroy(&r->vk, out);
    }
    return rc;
}

static int raster_quad(struct raster *r) {
    struct {
        float verts[4][2];
        uint32_t indices[6];
    } quad = {
        .verts = {{0.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}, {1.0f, 1.0f}},
        .indices = {0, 1, 2, 2, 1, 3},
    };

    return buffer_upload(r, &quad, sizeof(quad),
                         VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                         &r->quad);
}

static int raster_layout(struct raster *r) {
    VkDevice d = r->vk.device;
    VkDescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    VkDescriptorSetLayoutCreateInfo dslci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &binding,
    };
    VkPushConstantRange range = {
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
        .offset = 0,
        .size = sizeof(struct raster_push),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    VkResult res;

    res = vkCreateDescriptorSetLayout(d, &dslci, NULL, &r->set_layout);
    if (gt_vk_ok(res, "vkCreateDescriptorSetLayout") != 0) {
        r->set_layout = VK_NULL_HANDLE;
        return -1;
    }
    plci.pSetLayouts = &r->set_layout;
    res = vkCreatePipelineLayout(d, &plci, NULL, &r->layout);
    if (gt_vk_ok(res, "vkCreatePipelineLayout") != 0) {
        r->layout = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static int raster_shaders(struct raster *r) {
    if (gt_vk_shader(&r->vk, vk_raster_vert_spv, sizeof(vk_raster_vert_spv), &r->vert) != 0) {
        r->vert = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_shader(&r->vk, vk_raster_color_frag_spv, sizeof(vk_raster_color_frag_spv),
                     &r->frag_color) != 0) {
        r->frag_color = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_shader(&r->vk, vk_raster_tex_frag_spv, sizeof(vk_raster_tex_frag_spv),
                     &r->frag_tex) != 0) {
        r->frag_tex = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static int raster_sync(struct raster *r) {
    VkDevice d = r->vk.device;
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = r->vk.pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkQueryPoolCreateInfo qpci = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = TIMESTAMPS,
    };

    if (gt_vk_ok(vkAllocateCommandBuffers(d, &cai, &r->cb), "vkAllocateCommandBuffers") != 0) {
        r->cb = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkCreateFence(d, &fci, NULL, &r->fence), "vkCreateFence") != 0) {
        r->fence = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkCreateQueryPool(d, &qpci, NULL, &r->queries), "vkCreateQueryPool") != 0) {
        r->queries = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// Returns 0, -1 on an error or GT_EXIT_SKIP. On failure everything is released.
static int raster_init(struct raster *r, int verbose) {
    const VkMemoryPropertyFlags host =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int rc;

    memset(r, 0, sizeof(*r));
    rc = raster_device(r);
    if (rc != 0) {
        goto fail;
    }
    if (verbose) {
        fprintf(stderr,
                "device: %s, queue family %u, time stamp period %.3f ns, sub-texel bits %u\n",
                r->vk.properties.deviceName, r->vk.queue_family, r->ts_period_ns,
                r->vk.properties.limits.subTexelPrecisionBits);
    }
    rc = -1;
    if (gt_vk_buffer_create(&r->vk, READBACK_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host,
                            &r->readback) != 0) {
        goto fail;
    }
    if (raster_quad(r) != 0 || raster_layout(r) != 0 || raster_shaders(r) != 0 ||
        raster_sync(r) != 0) {
        goto fail;
    }
    return 0;
fail:
    raster_fini(r);
    return rc;
}

// ---- per-test objects ----

static void image_destroy(const struct raster *r, struct image *img) {
    VkDevice d = r->vk.device;

    vkDestroyImageView(d, img->view, NULL);
    vkDestroyImage(d, img->image, NULL);
    vkFreeMemory(d, img->memory, NULL);
    memset(img, 0, sizeof(*img));
}

static int image_create(const struct raster *r, uint32_t w, uint32_t h, VkFormat format,
                        VkSampleCountFlagBits samples, VkImageUsageFlags usage, struct image *img) {
    const VkImageUsageFlags view_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_SAMPLED_BIT;
    VkDevice d = r->vk.device;
    VkImageAspectFlags aspect =
        format == DEPTH_FORMAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkMemoryRequirements req;
    VkResult res;

    memset(img, 0, sizeof(*img));
    if (gt_vk_ok(vkCreateImage(d, &ici, NULL, &img->image), "vkCreateImage") != 0) {
        img->image = VK_NULL_HANDLE;
        return -1;
    }
    vkGetImageMemoryRequirements(d, img->image, &req);
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex =
            gt_vk_memory_type(&r->vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    if (mai.memoryTypeIndex == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no device-local memory type for an image\n");
        goto fail;
    }
    if (gt_vk_ok(vkAllocateMemory(d, &mai, NULL, &img->memory), "vkAllocateMemory") != 0) {
        img->memory = VK_NULL_HANDLE;
        goto fail;
    }
    if (gt_vk_ok(vkBindImageMemory(d, img->image, img->memory, 0), "vkBindImageMemory") != 0) {
        goto fail;
    }
    // A view needs a usage that views are made for (VUID-VkImageViewCreateInfo-image-04441);
    // the clear test's target is a transfer-only image.
    if ((usage & view_usage) == 0) {
        return 0;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img->image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    };
    res = vkCreateImageView(d, &vci, NULL, &img->view);
    if (gt_vk_ok(res, "vkCreateImageView") != 0) {
        img->view = VK_NULL_HANDLE;
        goto fail;
    }
    return 0;
fail:
    image_destroy(r, img);
    return -1;
}

// One subpass: a depth attachment for DEPTH_FORMAT, else a color attachment, multisampled and
// resolved into a second one when samples > 1. The attachment that is read back ends in
// TRANSFER_SRC_OPTIMAL. Every render pass begins from UNDEFINED with a clear.
static int render_pass_create(const struct raster *r, VkFormat format,
                              VkSampleCountFlagBits samples, VkRenderPass *out) {
    const int depth = format == DEPTH_FORMAT;
    const int msaa = samples != VK_SAMPLE_COUNT_1_BIT;
    const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    const VkAccessFlags writes =
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    VkAttachmentDescription att[2] = {
        {
            .format = format,
            .samples = samples,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        },
        {
            .format = format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        },
    };
    VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference resolve_ref = {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depth_ref = {0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS};
    // In: the previous submit's probe copy read the image. Out: this submit's copy reads it.
    VkSubpassDependency deps[2] = {
        {
            .srcSubpass = VK_SUBPASS_EXTERNAL,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
            .dstStageMask = stages,
            .srcAccessMask = 0,
            .dstAccessMask = writes | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,
        },
        {
            .srcSubpass = 0,
            .dstSubpass = VK_SUBPASS_EXTERNAL,
            .srcStageMask = stages,
            .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
            .srcAccessMask = writes,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        },
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = msaa ? 2 : 1,
        .pAttachments = att,
        .subpassCount = 1,
        .pSubpasses = &sub,
        .dependencyCount = 2,
        .pDependencies = deps,
    };

    if (depth) {
        sub.pDepthStencilAttachment = &depth_ref;
    } else {
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &color_ref;
        sub.pResolveAttachments = msaa ? &resolve_ref : NULL;
    }
    if (gt_vk_ok(vkCreateRenderPass(r->vk.device, &rpci, NULL, out), "vkCreateRenderPass") != 0) {
        *out = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

struct pipeline_opts {
    VkRenderPass pass;
    VkShaderModule frag; // VK_NULL_HANDLE: depth only
    VkSampleCountFlagBits samples;
    VkSampleMask sample_mask; // 0: every sample
    int blend;
};

static int pipeline_create(const struct raster *r, const struct pipeline_opts *p, VkPipeline *out) {
    const int depth = p->frag == VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_VERTEX_BIT,
            .module = r->vert,
            .pName = "main",
        },
        {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
            .module = p->frag,
            .pName = "main",
        },
    };
    VkVertexInputBindingDescription binding = {
        .binding = 0,
        .stride = 2 * sizeof(float),
        .inputRate = VK_VERTEX_INPUT_RATE_VERTEX,
    };
    VkVertexInputAttributeDescription attribute = {
        .location = 0,
        .binding = 0,
        .format = VK_FORMAT_R32G32_SFLOAT,
        .offset = 0,
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = 1,
        .pVertexBindingDescriptions = &binding,
        .vertexAttributeDescriptionCount = 1,
        .pVertexAttributeDescriptions = &attribute,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL,
        .cullMode = VK_CULL_MODE_NONE,
        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = p->samples,
        .pSampleMask = p->sample_mask != 0 ? &p->sample_mask : NULL,
    };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = depth ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = depth ? VK_TRUE : VK_FALSE,
        .depthCompareOp = VK_COMPARE_OP_ALWAYS,
    };
    VkPipelineColorBlendAttachmentState blend = {
        .blendEnable = p->blend ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                          VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = depth ? 0 : 1,
        .pAttachments = &blend,
        .blendConstants = {0.0f, 0.0f, 0.0f, BLEND_ALPHA},
    };
    VkDynamicState dynamic[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 2,
        .pDynamicStates = dynamic,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = depth ? 1 : 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = r->layout,
        .renderPass = p->pass,
        .subpass = 0,
    };
    VkResult res = vkCreateGraphicsPipelines(r->vk.device, VK_NULL_HANDLE, 1, &gpci, NULL, out);

    if (gt_vk_ok(res, "vkCreateGraphicsPipelines") != 0) {
        *out = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static void test_cleanup(const struct raster *r, struct test_ctx *t) {
    VkDevice d = r->vk.device;

    // After a timed-out submit the GPU may still render into the target.
    gt_vk_idle_or_exit(d);
    vkDestroyPipeline(d, t->last_pipeline, NULL);
    vkDestroyPipeline(d, t->pipeline, NULL);
    vkDestroyFramebuffer(d, t->fb, NULL);
    vkDestroyRenderPass(d, t->pass, NULL);
    vkDestroyDescriptorPool(d, t->dpool, NULL);
    vkDestroySampler(d, t->sampler, NULL);
    gt_vk_buffer_destroy(&r->vk, &t->indices);
    gt_vk_buffer_destroy(&r->vk, &t->verts);
    image_destroy(r, &t->tex);
    image_destroy(r, &t->msaa);
    image_destroy(r, &t->target);
    t->pipeline = VK_NULL_HANDLE;
    t->last_pipeline = VK_NULL_HANDLE;
    t->fb = VK_NULL_HANDLE;
    t->pass = VK_NULL_HANDLE;
    t->dpool = VK_NULL_HANDLE;
    t->sampler = VK_NULL_HANDLE;
}

// 1 when format supports features with optimal tiling.
static int format_ok(const struct raster *r, VkFormat format, VkFormatFeatureFlags features) {
    VkFormatProperties fp;

    vkGetPhysicalDeviceFormatProperties(r->vk.physical, format, &fp);
    return (fp.optimalTilingFeatures & features) == features;
}

// Target image (plus the multisampled image), render pass, framebuffer and pipeline.
static int target_setup(const struct raster *r, struct test_ctx *t, VkFormat format,
                        VkSampleCountFlagBits samples, VkShaderModule frag, int blend) {
    const int depth = format == DEPTH_FORMAT;
    const VkImageUsageFlags usage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
               : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    VkImageView views[2];
    uint32_t nviews = 0;
    struct pipeline_opts po = {.frag = frag, .samples = samples, .blend = blend};

    if (samples != VK_SAMPLE_COUNT_1_BIT) {
        if (image_create(r, t->width, t->height, format, samples,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, &t->msaa) != 0) {
            return -1;
        }
        views[nviews++] = t->msaa.view;
    }
    if (image_create(r, t->width, t->height, format, VK_SAMPLE_COUNT_1_BIT, usage, &t->target) !=
        0) {
        return -1;
    }
    views[nviews++] = t->target.view;
    if (render_pass_create(r, format, samples, &t->pass) != 0) {
        return -1;
    }
    VkFramebufferCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = t->pass,
        .attachmentCount = nviews,
        .pAttachments = views,
        .width = t->width,
        .height = t->height,
        .layers = 1,
    };
    if (gt_vk_ok(vkCreateFramebuffer(r->vk.device, &fci, NULL, &t->fb), "vkCreateFramebuffer") !=
        0) {
        t->fb = VK_NULL_HANDLE;
        return -1;
    }
    po.pass = t->pass;
    return pipeline_create(r, &po, &t->pipeline);
}

// Writes the random texels straight into the mapped staging buffer.
static int texture_upload(const struct raster *r, struct test_ctx *t) {
    const uint32_t size = t->tex_size;
    const VkMemoryPropertyFlags host =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier ib = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->tex.image,
        .subresourceRange = range,
    };
    VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {size, size, 1},
    };
    struct gt_vk_buffer staging;
    VkCommandBuffer cb;
    uint8_t *p;
    int rc = -1;

    if (gt_vk_buffer_create(&r->vk, (VkDeviceSize)size * size * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            host, &staging) != 0) {
        return -1;
    }
    p = staging.map;
    for (uint32_t y = 0; y < size; y++) {
        for (uint32_t x = 0; x < size; x++, p += 4) {
            uint32_t h = tex_texel(x, y);

            p[0] = (uint8_t)h;
            p[1] = (uint8_t)(h >> 8);
            p[2] = (uint8_t)(h >> 16);
            p[3] = (uint8_t)(h >> 24);
        }
    }
    if (gt_vk_cmd_begin(&r->vk, &cb) != 0) {
        goto out;
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &ib);
    vkCmdCopyBufferToImage(cb, staging.buffer, t->tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &region);
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, NULL, 0, NULL, 1, &ib);
    rc = gt_vk_cmd_submit_wait(&r->vk, 0, cb);
out:
    gt_vk_buffer_destroy(&r->vk, &staging);
    return rc;
}

// Texture, sampler and the descriptor set of the tex test.
static int texture_setup(const struct raster *r, struct test_ctx *t) {
    VkDevice d = r->vk.device;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .maxLod = 0.0f,
    };
    VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &size,
    };
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorSetCount = 1,
        .pSetLayouts = &r->set_layout,
    };
    VkDescriptorImageInfo info = {.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstBinding = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &info,
    };

    if (image_create(r, t->tex_size, t->tex_size, COLOR_FORMAT, VK_SAMPLE_COUNT_1_BIT,
                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &t->tex) != 0) {
        return -1;
    }
    if (texture_upload(r, t) != 0) {
        return -1;
    }
    if (gt_vk_ok(vkCreateSampler(d, &sci, NULL, &t->sampler), "vkCreateSampler") != 0) {
        t->sampler = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkCreateDescriptorPool(d, &dpci, NULL, &t->dpool), "vkCreateDescriptorPool") !=
        0) {
        t->dpool = VK_NULL_HANDLE;
        return -1;
    }
    dsai.descriptorPool = t->dpool;
    if (gt_vk_ok(vkAllocateDescriptorSets(d, &dsai, &t->set), "vkAllocateDescriptorSets") != 0) {
        return -1;
    }
    info.sampler = t->sampler;
    info.imageView = t->tex.view;
    write.dstSet = t->set;
    vkUpdateDescriptorSets(d, 1, &write, 0, NULL);
    return 0;
}

// The tris grid: cells of TRIS_CELL x TRIS_CELL pixels, two triangles each, vertices on pixel
// corners, in NDC of the whole target. Probes inside expect the last draw's color, probes
// outside the clear color.
static int tris_setup(const struct raster *r, struct test_ctx *t) {
    const uint32_t last = t->count - 1;
    uint32_t rw = (t->width < TRIS_REGION ? t->width : TRIS_REGION) / TRIS_CELL * TRIS_CELL;
    uint32_t rh = (t->height < TRIS_REGION ? t->height : TRIS_REGION) / TRIS_CELL * TRIS_CELL;
    uint32_t cols = rw / TRIS_CELL;
    uint32_t rows = rh / TRIS_CELL;
    size_t nverts = (size_t)(cols + 1) * (rows + 1);
    float(*verts)[2] = malloc(nverts * sizeof(*verts));
    uint32_t *idx = malloc((size_t)cols * rows * 6 * sizeof(*idx));
    uint32_t *ip = idx;
    int rc = -1;

    if (verts == NULL || idx == NULL) {
        perror("malloc");
        goto out;
    }
    for (uint32_t i = 0; i <= rows; i++) {
        for (uint32_t j = 0; j <= cols; j++) {
            verts[i * (cols + 1) + j][0] = 2.0f * (float)(j * TRIS_CELL) / (float)t->width - 1.0f;
            verts[i * (cols + 1) + j][1] = 2.0f * (float)(i * TRIS_CELL) / (float)t->height - 1.0f;
        }
    }
    for (uint32_t i = 0; i < rows; i++) {
        for (uint32_t j = 0; j < cols; j++) {
            uint32_t v00 = i * (cols + 1) + j;
            uint32_t v01 = v00 + cols + 1;

            *ip++ = v00;
            *ip++ = v00 + 1;
            *ip++ = v01;
            *ip++ = v01;
            *ip++ = v00 + 1;
            *ip++ = v01 + 1;
        }
    }
    t->index_count = cols * rows * 6;
    if (buffer_upload(r, verts, nverts * sizeof(*verts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                      &t->verts) != 0 ||
        buffer_upload(r, idx, (size_t)t->index_count * sizeof(*idx),
                      VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &t->indices) != 0) {
        goto out;
    }
    t->work = (double)cols * rows * 2 * t->count;
    t->probe_count = 0;
    probe_add(t, 0, 0, last);
    probe_add(t, rw - 1, 0, last);
    probe_add(t, 0, rh - 1, last);
    probe_add(t, rw - 1, rh - 1, last);
    probe_add(t, rw / 2, rh / 2, last);
    probe_add(t, rw / 3 + 1, rh / 3, last);
    if (rw < t->width) {
        probe_add(t, t->width - 1, 0, PROBE_CLEAR);
    }
    if (rh < t->height) {
        probe_add(t, 0, t->height - 1, PROBE_CLEAR);
    }
    rc = 0;
out:
    free(verts);
    free(idx);
    return rc;
}

// Probes the centers of the last draw's cell, cell 0 and the last cell, and a pixel outside the
// grid when there is one. As every draw has its own color, a cell shows which draw was the last
// to reach it.
static void draws_setup(struct test_ctx *t) {
    uint32_t cells;
    uint32_t probe_cells[3];

    t->draw_cols = t->width / DRAW_CELL < DRAW_GRID ? t->width / DRAW_CELL : DRAW_GRID;
    t->draw_rows = t->height / DRAW_CELL < DRAW_GRID ? t->height / DRAW_CELL : DRAW_GRID;
    cells = t->draw_cols * t->draw_rows;
    probe_cells[0] = (t->count - 1) % cells;
    probe_cells[1] = 0;
    probe_cells[2] = cells - 1;
    t->probe_count = 0;
    for (uint32_t i = 0; i < 3; i++) {
        uint32_t c = probe_cells[i];
        uint32_t x = (c % t->draw_cols) * DRAW_CELL + DRAW_CELL / 2;
        uint32_t y = (c / t->draw_cols) * DRAW_CELL + DRAW_CELL / 2;

        probe_add(t, x, y, c > t->count - 1 ? PROBE_CLEAR : c + (t->count - 1 - c) / cells * cells);
    }
    if (t->draw_cols * DRAW_CELL < t->width || t->draw_rows * DRAW_CELL < t->height) {
        probe_add(t, t->width - 1, t->height - 1, PROBE_CLEAR);
    }
    t->work = t->count;
}

// Creates what test t->kind needs and fills in its probes and work.
// Returns 0, 1 when this device cannot run the test, -1 on an error.
static int test_setup(const struct raster *r, struct test_ctx *t) {
    const VkFormatFeatureFlags color_features =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    const VkFormatFeatureFlags depth_features =
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
    const double pixels = (double)t->width * t->height * t->count;
    struct pipeline_opts po = {.frag = r->frag_color, .samples = MSAA_SAMPLES};

    t->read = READ_RGBA8;
    t->tolerance = TOL_EXACT8;
    t->work = pixels;
    switch (t->kind) {
    case TEST_FILL:
        probes_marks(t);
        t->work = mark_pixels(t);
        return target_setup(r, t, COLOR_FORMAT, VK_SAMPLE_COUNT_1_BIT, r->frag_color, 0);
    case TEST_CLEAR:
        probes_marks(t);
        t->work = pixels * 4;
        return image_create(r, t->width, t->height, COLOR_FORMAT, VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            &t->target);
    case TEST_BLEND:
        if (!format_ok(r, COLOR_FORMAT, VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
            return 1;
        }
        probes_spread(t);
        return target_setup(r, t, COLOR_FORMAT, VK_SAMPLE_COUNT_1_BIT, r->frag_color, 1);
    case TEST_FILL16F:
        if (!format_ok(r, HALF_FORMAT, color_features)) {
            return 1;
        }
        probes_marks(t);
        t->work = mark_pixels(t);
        t->read = READ_RGBA16F;
        t->tolerance = 0.0f;
        return target_setup(r, t, HALF_FORMAT, VK_SAMPLE_COUNT_1_BIT, r->frag_color, 0);
    case TEST_DEPTH:
        if (!format_ok(r, DEPTH_FORMAT, depth_features)) {
            return 1;
        }
        probes_marks(t);
        t->work = mark_pixels(t);
        t->read = READ_D32;
        t->tolerance = TOL_DEPTH;
        return target_setup(r, t, DEPTH_FORMAT, VK_SAMPLE_COUNT_1_BIT, VK_NULL_HANDLE, 0);
    case TEST_TEX:
        probes_marks(t);
        t->tolerance = TOL_TEX;
        t->work = mark_pixels(t) * TEX_TAPS;
        if (target_setup(r, t, COLOR_FORMAT, VK_SAMPLE_COUNT_1_BIT, r->frag_tex, 0) != 0) {
            return -1;
        }
        return texture_setup(r, t);
    case TEST_TRIS:
        if (target_setup(r, t, COLOR_FORMAT, VK_SAMPLE_COUNT_1_BIT, r->frag_color, 0) != 0) {
            return -1;
        }
        return tris_setup(r, t);
    case TEST_MSAA:
        if ((r->vk.properties.limits.framebufferColorSampleCounts & MSAA_SAMPLES) == 0) {
            return 1;
        }
        probes_marks(t);
        t->work = mark_pixels(t);
        t->tolerance = TOL_RESOLVE;
        if (target_setup(r, t, COLOR_FORMAT, MSAA_SAMPLES, r->frag_color, 0) != 0) {
            return -1;
        }
        po.pass = t->pass;
        po.sample_mask = MSAA_LAST_MASK;
        return pipeline_create(r, &po, &t->last_pipeline);
    case TEST_DRAWS:
        draws_setup(t);
        return target_setup(r, t, COLOR_FORMAT, VK_SAMPLE_COUNT_1_BIT, r->frag_color, 0);
    default:
        return -1;
    }
}

// ---- recording ----

static void push(const struct raster *r, VkCommandBuffer cb, const struct raster_push *p) {
    vkCmdPushConstants(cb, r->layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                       sizeof(*p), p);
}

static void begin_pass(const struct test_ctx *t, VkCommandBuffer cb) {
    VkClearValue clear[2];
    VkViewport viewport = {0.0f, 0.0f, (float)t->width, (float)t->height, 0.0f, 1.0f};
    VkRect2D scissor = {{0, 0}, {t->width, t->height}};
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = t->pass,
        .framebuffer = t->fb,
        .renderArea = scissor,
        .clearValueCount = 2,
        .pClearValues = clear,
    };

    memset(clear, 0, sizeof(clear));
    if (t->kind == TEST_DEPTH) {
        clear[0].depthStencil.depth = CLEAR_DEPTH;
    }
    vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, t->pipeline);
    vkCmdSetViewport(cb, 0, 1, &viewport);
    vkCmdSetScissor(cb, 0, 1, &scissor);
}

static void bind_quad(const struct raster *r, VkCommandBuffer cb) {
    VkDeviceSize offset = 0;

    vkCmdBindVertexBuffers(cb, 0, 1, &r->quad.buffer, &offset);
    vkCmdBindIndexBuffer(cb, r->quad.buffer, 8 * sizeof(float), VK_INDEX_TYPE_UINT32);
}

// fill, blend, fill16f, depth, tex, msaa: count fullscreen quads (msaa: plus one on sample 3).
// After each checkpoint layer but the last, the scissor leaves out one more column on the right.
static void record_layers(const struct raster *r, const struct test_ctx *t, uint32_t seed,
                          VkCommandBuffer cb) {
    struct raster_push p = {.xform = {2.0f, 2.0f, -1.0f, -1.0f}};
    VkRect2D scissor = {{0, 0}, {t->width, t->height}};
    uint32_t m = 0;

    begin_pass(t, cb);
    bind_quad(r, cb);
    if (t->kind == TEST_TEX) {
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, r->layout, 0, 1, &t->set, 0,
                                NULL);
        p.param[1] = p.param[2] = 1.0f / (float)t->tex_size;
    }
    for (uint32_t i = 0; i < t->count; i++) {
        uint32_t sx;
        uint32_t sy;

        switch (t->kind) {
        case TEST_BLEND:
            color8(seed, i, p.color);
            p.color[3] = blend_marked(i, t->count) ? 1.0f / 255.0f : 0.0f;
            break;
        case TEST_FILL16F:
            color16(seed, i, p.color);
            break;
        case TEST_DEPTH:
            p.param[0] = layer_depth(seed, i);
            break;
        case TEST_TEX:
            tex_shift(seed, i, &sx, &sy);
            p.color[0] = (float)sx;
            p.color[1] = (float)sy;
            break;
        default:
            color8(seed, i, p.color);
            break;
        }
        push(r, cb, &p);
        vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
        if (m + 1 < t->mark_count && i == t->marks[m]) {
            m++;
            scissor.extent.width = t->width - m;
            vkCmdSetScissor(cb, 0, 1, &scissor);
        }
    }
    if (t->kind == TEST_MSAA) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, t->last_pipeline);
        color8(seed, t->count, p.color);
        p.color[3] = MSAA_LAST_ALPHA;
        push(r, cb, &p);
        vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
    }
    vkCmdEndRenderPass(cb);
}

static void record_tris(const struct raster *r, const struct test_ctx *t, uint32_t seed,
                        VkCommandBuffer cb) {
    struct raster_push p = {.xform = {1.0f, 1.0f, 0.0f, 0.0f}};
    VkDeviceSize offset = 0;

    begin_pass(t, cb);
    vkCmdBindVertexBuffers(cb, 0, 1, &t->verts.buffer, &offset);
    vkCmdBindIndexBuffer(cb, t->indices.buffer, 0, VK_INDEX_TYPE_UINT32);
    for (uint32_t i = 0; i < t->count; i++) {
        color8(seed, i, p.color);
        push(r, cb, &p);
        vkCmdDrawIndexed(cb, t->index_count, 1, 0, 0, 0);
    }
    vkCmdEndRenderPass(cb);
}

static void record_draws(const struct raster *r, const struct test_ctx *t, uint32_t seed,
                         VkCommandBuffer cb) {
    const uint32_t cells = t->draw_cols * t->draw_rows;
    const float sx = 2.0f * DRAW_CELL / (float)t->width;
    const float sy = 2.0f * DRAW_CELL / (float)t->height;
    struct raster_push p = {.xform = {sx, sy, 0.0f, 0.0f}};

    const uint32_t per_slice = t->slices ? t->count / t->slices : 0;

    begin_pass(t, cb);
    bind_quad(r, cb);
    for (uint32_t i = 0; i < t->count; i++) {
        uint32_t c = i % cells;

        color8(seed, i, p.color);
        p.xform[2] = (float)(c % t->draw_cols) * sx - 1.0f;
        p.xform[3] = (float)(c / t->draw_cols) * sy - 1.0f;
        push(r, cb, &p);
        vkCmdDrawIndexed(cb, 6, 1, 0, 0, 0);
        // End of slice k (all but the last): time stamp 2 + k.
        if (per_slice && (i + 1) % per_slice == 0 && (i + 1) / per_slice < t->slices) {
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->queries,
                                2 + (i + 1) / per_slice - 1);
        }
    }
    vkCmdEndRenderPass(cb);
}

// Execution dependency: transfers recorded after it start once every command before it, a time
// stamp write included, is done. A bottom-of-pipe time stamp does not hold later work by itself.
static void exec_after_timestamp(VkCommandBuffer cb) {
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 0, NULL);
}

// The copy of probe i of the target into its slot of the readback buffer.
static VkBufferImageCopy probe_region(const struct test_ctx *t, uint32_t i) {
    VkBufferImageCopy region = {
        .bufferOffset = (VkDeviceSize)i * PROBE_STRIDE,
        .imageSubresource =
            {
                .aspectMask =
                    t->read == READ_D32 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                .layerCount = 1,
            },
        .imageOffset = {(int32_t)t->probes[i].x, (int32_t)t->probes[i].y, 0},
        .imageExtent = {1, 1, 1},
    };

    return region;
}

// count clears, each ordered after the one before; the image ends in TRANSFER_SRC_OPTIMAL. Right
// after each checkpoint clear but the last, its probe is copied out (the later clears overwrite
// it).
static void record_clears(const struct raster *r, const struct test_ctx *t, uint32_t seed,
                          VkCommandBuffer cb) {
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier ib = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->target.image,
        .subresourceRange = range,
    };
    VkMemoryBarrier waw = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    uint32_t m = 0;

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 0, NULL, 1, &ib);
    for (uint32_t i = 0; i < t->count; i++) {
        VkClearColorValue value;

        color8(seed, i, value.float32);
        vkCmdClearColorImage(cb, t->target.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1,
                             &range);
        if (m < t->early_probes && i == t->marks[m]) {
            // Left out of the GPU time: time stamps 2 + 2 * m and 3 + 2 * m.
            VkImageMemoryBarrier to_src = ib;
            VkImageMemoryBarrier to_dst = ib;
            VkBufferImageCopy region = probe_region(t, m);

            to_src.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            to_src.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            to_dst.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_dst.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            // The clear is done before the first time stamp, and the transition after it
            // waits for that time stamp (all commands before it, the time stamp included).
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->queries, 2 + 2 * m);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_src);
            vkCmdCopyImageToBuffer(cb, t->target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   r->readback.buffer, 1, &region);
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &to_dst);
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->queries, 3 + 2 * m);
            // The next clear starts after the second time stamp.
            exec_after_timestamp(cb);
            m++;
        } else if (i + 1 < t->count) {
            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 1, &waw, 0, NULL, 0, NULL);
        }
    }
    ib.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 0, NULL, 1, &ib);
}

// Probe pixels of the target into the readback buffer, one per PROBE_STRIDE bytes; the early
// probes of clear are already there.
static void record_readback(const struct raster *r, const struct test_ctx *t, VkCommandBuffer cb) {
    VkBufferImageCopy regions[MAX_PROBES];
    uint32_t n = 0;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };

    for (uint32_t i = t->early_probes; i < t->probe_count; i++) {
        regions[n++] = probe_region(t, i);
    }
    vkCmdCopyImageToBuffer(cb, t->target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           r->readback.buffer, n, regions);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb,
                         0, NULL, 0, NULL);
}

// The command buffer of the submit with this seed: time stamp, work, time stamp, readback; clear
// brackets its early probe copies with time stamps 2 and up (gpu_time_ms()).
static int record_test(const struct raster *r, const struct test_ctx *t, uint32_t seed) {
    VkCommandBuffer cb = r->cb;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

    if (gt_vk_ok(vkResetCommandBuffer(cb, 0), "vkResetCommandBuffer") != 0 ||
        gt_vk_ok(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    vkCmdResetQueryPool(cb, r->queries, 0, TIMESTAMPS);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, r->queries, 0);
    switch (t->kind) {
    case TEST_TRIS:
        record_tris(r, t, seed, cb);
        break;
    case TEST_DRAWS:
        record_draws(r, t, seed, cb);
        break;
    case TEST_CLEAR:
        record_clears(r, t, seed, cb);
        break;
    default:
        record_layers(r, t, seed, cb);
        break;
    }
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r->queries, 1);
    // The readback is not timed: it starts after the closing time stamp.
    exec_after_timestamp(cb);
    record_readback(r, t, cb);
    return gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer");
}

// ---- running ----

static void decode_texel(const struct test_ctx *t, const uint8_t *p, float got[4]) {
    uint16_t h[4];

    memset(got, 0, 4 * sizeof(got[0]));
    switch (t->read) {
    case READ_RGBA16F:
        memcpy(h, p, sizeof(h));
        for (int c = 0; c < 4; c++) {
            got[c] = half_to_float(h[c]);
        }
        break;
    case READ_D32:
        memcpy(&got[0], p, sizeof(got[0]));
        break;
    default:
        for (int c = 0; c < 4; c++) {
            got[c] = (float)p[c] / 255.0f;
        }
        break;
    }
}

// Number of probes that do not hold their expected value; the first is described on stderr
// when report is set.
static uint32_t verify(const struct raster *r, const struct test_ctx *t, int report) {
    const uint8_t *map = r->readback.map;
    const int channels = t->read == READ_D32 ? 1 : 4;
    uint32_t wrong = 0;

    for (uint32_t i = 0; i < t->probe_count; i++) {
        const struct probe *p = &t->probes[i];
        float got[4];
        int ok = 1;

        decode_texel(t, map + (size_t)i * PROBE_STRIDE, got);
        for (int c = 0; c < channels; c++) {
            ok = ok && got[c] >= p->lo[c] - t->tolerance && got[c] <= p->hi[c] + t->tolerance;
        }
        if (ok) {
            continue;
        }
        if (report && wrong == 0) {
            fprintf(stderr,
                    "%s: pixel (%u,%u) is (%.4f %.4f %.4f %.4f), expected (%.4f %.4f %.4f %.4f) "
                    "to (%.4f %.4f %.4f %.4f) +- %.6f\n",
                    test_descs[t->kind].name, p->x, p->y, got[0], got[1], got[2], got[3], p->lo[0],
                    p->lo[1], p->lo[2], p->lo[3], p->hi[0], p->hi[1], p->hi[2], p->hi[3],
                    t->tolerance);
        }
        wrong++;
    }
    return wrong;
}

// GPU time of the work from the time stamps: first to second, less each early probe copy.
static double gpu_time_ms(const struct raster *r, const struct test_ctx *t, const uint64_t *ts) {
    uint64_t ticks = (ts[1] - ts[0]) & r->ts_mask;

    for (uint32_t m = 0; m < t->early_probes; m++) {
        uint64_t copy = (ts[3 + 2 * m] - ts[2 + 2 * m]) & r->ts_mask;

        ticks = copy < ticks ? ticks - copy : 0;
    }
    return (double)ticks * r->ts_period_ns / 1e6;
}

// GPU ns per draw of the first, fastest and slowest slice of a draws submit with -S.
static void slice_times(const struct raster *r, const struct test_ctx *t, const uint64_t *ts,
                        double out[3]) {
    const uint32_t per = t->count / t->slices;
    uint64_t prev = ts[0];

    for (uint32_t k = 0; k < t->slices; k++) {
        uint64_t end = k + 1 < t->slices ? ts[2 + k] : ts[1];
        uint32_t draws = k + 1 < t->slices ? per : t->count - per * (t->slices - 1);
        double ns = (double)((end - prev) & r->ts_mask) * r->ts_period_ns / draws;

        if (k == 0) {
            out[0] = out[1] = out[2] = ns;
        }
        out[1] = ns < out[1] ? ns : out[1];
        out[2] = ns > out[2] ? ns : out[2];
        prev = end;
    }
}

// One submit and wait; the GPU time from the time stamps, and for draws with -S the slice times
// (slice may be NULL otherwise).
static int submit_once(struct raster *r, const struct test_ctx *t, double *gpu_ms, double *wall_ms,
                       double slice[3]) {
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &r->cb,
    };
    uint64_t ts[TIMESTAMPS];
    const uint32_t n_ts = 2 + 2 * t->early_probes + (t->slices ? t->slices - 1 : 0);
    double start = gt_now_ms();
    VkResult res;

    if (gt_vk_ok(vkQueueSubmit(r->vk.queues[0], 1, &si, r->fence), "vkQueueSubmit") != 0) {
        return -1;
    }
    res = vkWaitForFences(r->vk.device, 1, &r->fence, VK_TRUE, WAIT_NS);
    *wall_ms = gt_now_ms() - start;
    if (gt_vk_ok(res, "vkWaitForFences") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkResetFences(r->vk.device, 1, &r->fence), "vkResetFences") != 0) {
        return -1;
    }
    res = vkGetQueryPoolResults(r->vk.device, r->queries, 0, n_ts, n_ts * sizeof(ts[0]), ts,
                                sizeof(ts[0]), VK_QUERY_RESULT_64_BIT);
    if (gt_vk_ok(res, "vkGetQueryPoolResults") != 0) {
        return -1;
    }
    *gpu_ms = gpu_time_ms(r, t, ts);
    if (t->slices && slice) {
        slice_times(r, t, ts, slice);
    }
    return 0;
}

// Submit i uses seed i, so every submit expects other probe values.
static void run_test(struct raster *r, const struct raster_opts *o, struct test_ctx *t,
                     struct test_result *res) {
    for (uint32_t i = 0; i < WARMUP_SUBMITS + o->reps; i++) {
        double gpu_ms;
        double wall_ms;
        double slice[3] = {0, 0, 0};

        if (record_test(r, t, i) != 0 || submit_once(r, t, &gpu_ms, &wall_ms, slice) != 0) {
            res->error = 1;
            return;
        }
        res->submits++;
        expect(r, t, i);
        if (verify(r, t, res->wrong == 0) != 0) {
            res->wrong++;
        }
        if (i >= WARMUP_SUBMITS) {
            res->gpu_ms[res->samples] = gpu_ms;
            res->wall_ms[res->samples] = wall_ms;
            res->slice_first_ns[res->samples] = slice[0];
            res->slice_min_ns[res->samples] = slice[1];
            res->slice_max_ns[res->samples] = slice[2];
            res->samples++;
        }
    }
}

// ---- report ----

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

// Sorts v.
static double median(double *v, uint32_t n) {
    qsort(v, n, sizeof(v[0]), cmp_double);
    return (v[(n - 1) / 2] + v[n / 2]) / 2.0;
}

static void bench_key(const struct test_desc *d, const char *what, double value, const char *unit) {
    char key[NAME_LEN];

    snprintf(key, sizeof(key), "raster_%s_%s", d->name, what);
    gt_bench(key, value, unit);
}

static void report_test(const struct raster_opts *o, const struct test_ctx *t,
                        struct test_result *res) {
    const struct test_desc *d = &test_descs[t->kind];
    char name[NAME_LEN];
    double gpu = 0;
    double wall = 0;
    double rate = 0;
    const char *note = "";
    int ok;

    if (res->samples > 0) {
        gpu = median(res->gpu_ms, res->samples);
        wall = median(res->wall_ms, res->samples);
        rate = gpu > 0 ? t->work / (gpu / 1e3) / d->scale : 0;
    }
    if (res->error) {
        note = ", Vulkan error, see stderr";
    } else if (gpu <= 0) {
        // The work fit within one time stamp tick: a correct run, but too short to measure.
        note = ", GPU time below one time stamp tick, no rate (raise -n, -d or -s)";
    }
    snprintf(name, sizeof(name), "%s-runs", d->name);
    ok = gt_check(name, !res->error && res->samples == o->reps, "%u submits of %u %s%s",
                  res->submits, t->count, d->counts, note);
    snprintf(name, sizeof(name), "%s-pixels", d->name);
    ok &= gt_check(name, res->submits > 0 && res->wrong == 0,
                   "%u of %u submits wrong, %u probes each", res->wrong, res->submits,
                   t->probe_count);
    if (res->samples == 0) {
        return;
    }
    if (o->verbose) {
        fprintf(stderr,
                "%s: %ux%u, %u %s, GPU median %.3f ms (min %.3f, max %.3f), wall median %.3f ms, "
                "%.3f %s\n",
                d->name, t->width, t->height, t->count, d->counts, gpu, res->gpu_ms[0],
                res->gpu_ms[res->samples - 1], wall, rate, d->unit);
    }
    // Numbers of a failed test are not published.
    if (!ok) {
        return;
    }
    bench_key(d, "gpu_ms", gpu, "ms");
    bench_key(d, "wall_ms", wall, "ms");
    if (gpu > 0) {
        bench_key(d, d->metric, rate, d->unit);
    }
    if (t->slices) {
        double first = median(res->slice_first_ns, res->samples);
        double fast = median(res->slice_min_ns, res->samples);
        double slow = median(res->slice_max_ns, res->samples);

        if (o->verbose) {
            fprintf(stderr,
                    "%s: %u slices, GPU ns per draw: first %.1f, fastest %.1f, slowest %.1f\n",
                    d->name, t->slices, first, fast, slow);
        }
        bench_key(d, "slice_first_ns", first, "ns");
        bench_key(d, "slice_min_ns", fast, "ns");
        bench_key(d, "slice_max_ns", slow, "ns");
    }
}

// ---- options ----

static void usage(FILE *out) {
    fprintf(out,
            "usage: vk_raster [-t TEST[,TEST...]] [-s WIDTHxHEIGHT] [-n COUNT] [-d DRAWS]\n"
            "                 [-S SLICES] [-T TEXSIZE] [-k REPS] [-v] [-B FILE] [-h]\n"
            "  -t TESTS    fill, blend, fill16f, depth, tex, tris, clear, msaa, draws or all\n"
            "              (default all; comma-separated, may be repeated)\n"
            "  -s WxH      target size (default %ux%u)\n"
            "  -n COUNT    layers, grid draws or clears per command buffer (default per test)\n"
            "  -d DRAWS    draw calls per command buffer of the draws test (default %u)\n"
            "  -S SLICES   draws: time 2-%u (at most DRAWS) slices apart (default off)\n"
            "  -T TEXSIZE  texture side of the tex test (default %u)\n"
            "  -k REPS     measured submits per test after %u warm-up submits (default %u)\n"
            "  -v          device and per-test times on stderr\n"
            "  -B FILE     benchmark lines to FILE (- = stdout)\n"
            "Rates count the work submitted. The probes of fill, fill16f, depth, tex, msaa and\n"
            "clear check the first, about 1/3, about 2/3 and the last layer or clear only, so\n"
            "work dropped between two of them is not seen.\n",
            DEFAULT_WIDTH, DEFAULT_HEIGHT, DEFAULT_DRAWS, MAX_SLICES, DEFAULT_TEX_SIZE,
            WARMUP_SUBMITS, DEFAULT_REPS);
}

static int parse_u32(const char *arg, uint32_t min, uint32_t max, const char *what, uint32_t *out) {
    char *end = NULL;
    unsigned long v;

    errno = 0;
    v = strtoul(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0' || arg[0] == '-' || v < min || v > max) {
        fprintf(stderr, "error: %s must be in %u..%u\n", what, min, max);
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_size(const char *arg, uint32_t *w, uint32_t *h) {
    char buf[32];
    char *x;

    if (strlen(arg) >= sizeof(buf)) {
        fprintf(stderr, "error: size must be WIDTHxHEIGHT\n");
        return -1;
    }
    strcpy(buf, arg);
    x = strchr(buf, 'x');
    if (x == NULL) {
        fprintf(stderr, "error: size must be WIDTHxHEIGHT\n");
        return -1;
    }
    *x = '\0';
    if (parse_u32(buf, MIN_SIZE, MAX_SIZE, "WIDTH", w) != 0 ||
        parse_u32(x + 1, MIN_SIZE, MAX_SIZE, "HEIGHT", h) != 0) {
        return -1;
    }
    return 0;
}

static int parse_tests(const char *arg, unsigned int *tests) {
    const char *p = arg;

    while (*p != '\0') {
        size_t len = strcspn(p, ",");
        int found = 0;

        if (len == 3 && strncmp(p, "all", len) == 0) {
            *tests |= (1u << TEST_KINDS) - 1;
            found = 1;
        }
        for (int i = 0; i < TEST_KINDS && !found; i++) {
            if (strlen(test_descs[i].name) == len && strncmp(p, test_descs[i].name, len) == 0) {
                *tests |= 1u << i;
                found = 1;
            }
        }
        if (!found) {
            fprintf(stderr, "error: unknown test '%.*s'\n", (int)len, p);
            return -1;
        }
        p += len;
        if (*p == ',') {
            p++;
        }
    }
    return 0;
}

// Returns 0, 1 after -h, -1 on bad usage.
static int parse_args(int argc, char **argv, struct raster_opts *o, const char **bench) {
    int opt;

    memset(o, 0, sizeof(*o));
    o->width = DEFAULT_WIDTH;
    o->height = DEFAULT_HEIGHT;
    o->draws = DEFAULT_DRAWS;
    o->tex_size = DEFAULT_TEX_SIZE;
    o->reps = DEFAULT_REPS;
    while ((opt = getopt(argc, argv, "t:s:n:d:S:T:k:vB:h")) != -1) {
        int rc = 0;

        switch (opt) {
        case 't':
            rc = parse_tests(optarg, &o->tests);
            break;
        case 's':
            rc = parse_size(optarg, &o->width, &o->height);
            break;
        case 'n':
            rc = parse_u32(optarg, 1, MAX_COUNT, "COUNT", &o->count);
            break;
        case 'd':
            rc = parse_u32(optarg, 1, MAX_DRAWS, "DRAWS", &o->draws);
            break;
        case 'S':
            rc = parse_u32(optarg, 2, MAX_SLICES, "SLICES", &o->slices);
            break;
        case 'T':
            rc = parse_u32(optarg, MIN_TEX_SIZE, MAX_SIZE, "TEXSIZE", &o->tex_size);
            break;
        case 'k':
            rc = parse_u32(optarg, 1, MAX_REPS, "REPS", &o->reps);
            break;
        case 'v':
            o->verbose = 1;
            break;
        case 'B':
            *bench = optarg;
            break;
        case 'h':
            usage(stdout);
            return 1;
        default:
            usage(stderr);
            return -1;
        }
        if (rc != 0) {
            return -1;
        }
    }
    if (optind != argc) {
        usage(stderr);
        return -1;
    }
    if (o->tests == 0) {
        o->tests = (1u << TEST_KINDS) - 1;
    }
    if (o->slices > o->draws && (o->tests & (1u << TEST_DRAWS)) != 0) {
        fprintf(stderr, "error: -S %u needs at least %u draws (-d %u)\n", o->slices, o->slices,
                o->draws);
        return -1;
    }
    return 0;
}

// The sizes must fit this device's limits.
static int check_limits(const struct raster *r, const struct raster_opts *o) {
    const VkPhysicalDeviceLimits *l = &r->vk.properties.limits;
    uint32_t max_w = l->maxFramebufferWidth < l->maxImageDimension2D ? l->maxFramebufferWidth
                                                                     : l->maxImageDimension2D;
    uint32_t max_h = l->maxFramebufferHeight < l->maxImageDimension2D ? l->maxFramebufferHeight
                                                                      : l->maxImageDimension2D;

    if (o->width > max_w || o->height > max_h) {
        fprintf(stderr, "error: target %ux%u exceeds the device limit %ux%u\n", o->width, o->height,
                max_w, max_h);
        return -1;
    }
    if ((o->tests & (1u << TEST_TEX)) != 0 && o->tex_size > l->maxImageDimension2D) {
        fprintf(stderr, "error: texture side %u exceeds the device limit %u\n", o->tex_size,
                l->maxImageDimension2D);
        return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    struct raster_opts o;
    struct raster r;
    struct test_result res;
    const char *bench = NULL;
    double *samples;
    uint32_t ran = 0;
    uint32_t unsupported = 0;
    int rc = parse_args(argc, argv, &o, &bench);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(bench) != 0) {
        return GT_EXIT_ERROR;
    }
    samples = malloc(5 * (size_t)o.reps * sizeof(*samples));
    if (samples == NULL) {
        perror("malloc");
        gt_bench_close();
        return GT_EXIT_ERROR;
    }
    rc = raster_init(&r, o.verbose);
    if (rc == 0 && check_limits(&r, &o) != 0) {
        raster_fini(&r);
        rc = -1;
    }
    if (rc != 0) {
        free(samples);
        gt_bench_close();
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    for (int k = 0; k < TEST_KINDS; k++) {
        const struct test_desc *d = &test_descs[k];
        struct test_ctx t;

        if ((o.tests & (1u << k)) == 0) {
            continue;
        }
        memset(&t, 0, sizeof(t));
        t.kind = (enum test_kind)k;
        t.width = o.width;
        t.height = o.height;
        t.tex_size = o.tex_size;
        t.count = k == TEST_DRAWS ? o.draws : (o.count > 0 ? o.count : d->count);
        if (k == TEST_DRAWS) {
            t.slices = o.slices; // 0 or 2..MAX_SLICES, at most o.draws (parse_args)
        }
        rc = test_setup(&r, &t);
        if (rc > 0) {
            fprintf(stderr, "%s: not supported by this device, skipped\n", d->name);
            unsupported++;
            test_cleanup(&r, &t);
            continue;
        }
        memset(&res, 0, sizeof(res));
        res.gpu_ms = samples;
        res.wall_ms = samples + o.reps;
        res.slice_first_ns = samples + 2 * (size_t)o.reps;
        res.slice_min_ns = samples + 3 * (size_t)o.reps;
        res.slice_max_ns = samples + 4 * (size_t)o.reps;
        res.error = rc != 0;
        if (rc == 0) {
            run_test(&r, &o, &t, &res);
        }
        report_test(&o, &t, &res);
        ran++;
        test_cleanup(&r, &t);
        if (rc == 0 && res.error) {
            // A submit failed or timed out: the fence or queue may be unusable, so the
            // remaining tests are not run.
            break;
        }
    }
    raster_fini(&r);
    free(samples);
    if (ran == 0 && unsupported > 0) {
        gt_bench_close();
        return gt_skip("no selected test is supported by this device");
    }
    return gt_exit_code();
}
