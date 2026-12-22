// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_upload.c - per-phase timing of a frame-by-frame texture upload.
//
// Each frame uploads four 1920x1080 RGBA textures the way a frame-by-frame
// video sender does: staging allocation and map, memcpy, command recording and
// submit, fence wait, unmap and free. Every phase of every upload is timed. By
// default each upload allocates a fresh staging buffer and reuses one command
// buffer and one fence; the options switch to reused staging buffers, a map and
// unmap per upload, a new command buffer per upload (never freed until the end,
// as the video sender does) or a new fence per upload. After the last frame the
// four textures are copied back and compared with the data that was uploaded.
//
// Usage: vk_upload [-n FRAMES] [-r] [-m] [-c] [-f] [-v] [-B FILE] [-h]
//   -n FRAMES  frames of four uploads (default 5, max 256; the original used 20)
//   -r         reuse one staging buffer per texture (default: fresh per upload)
//   -m         with -r: vkMapMemory/vkUnmapMemory around each upload
//   -c         a new primary command buffer per upload
//   -f         a new fence per upload, destroyed after its wait
//   -v         print the per-phase table on stderr
//   -B FILE    append benchmark lines to FILE ("-" = stdout)
//   -h         show this help
//
// CHECK lines:
//   uploads-complete  every upload of every frame completed
//   upload-data       each texture holds the bytes of its last upload
//
// -B keys, all in ms, for each phase the mode uses (median, p90, max over all
// uploads): alloc, map, cmdbuf_alloc, fence_create, memcpy, record_submit,
// fence_wait, fence_destroy (destroy or reset), unmap, free, texture_total;
// keys are <phase>_median, <phase>_p90 and <phase>_max. Per frame of four
// uploads: frame_mean and frame_max.

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"

#define WIDTH 1920u
#define HEIGHT 1080u
#define TEX_BYTES ((VkDeviceSize)WIDTH * HEIGHT * 4u)
#define TEX_WORDS ((size_t)(TEX_BYTES / sizeof(uint32_t)))
#define TEXTURES 4
#define DEFAULT_FRAMES 5ul
#define MAX_FRAMES 256ul
#define STAMP_MAGIC 0x55504c44u
#define PATTERN_MULTIPLIER 2654435761u
#define KEY_LEN 64

enum phase {
    PH_ALLOC,
    PH_MAP,
    PH_CB,
    PH_FENCE,
    PH_COPY,
    PH_SUBMIT,
    PH_WAIT,
    PH_FENCE_FREE,
    PH_UNMAP,
    PH_FREE,
    PH_TOTAL,
    PH_COUNT
};

// Timestamps taken around the phases of one upload: one more than phases.
#define MARKS (PH_TOTAL + 1)

static const char *const phase_names[PH_COUNT] = {
    "alloc",      "map",           "cmdbuf alloc", "fence create", "memcpy",        "record+submit",
    "fence wait", "fence destroy", "unmap",        "free",         "texture total",
};

static const char *const phase_keys[PH_COUNT] = {
    "alloc",      "map",           "cmdbuf_alloc", "fence_create", "memcpy",        "record_submit",
    "fence_wait", "fence_destroy", "unmap",        "free",         "texture_total",
};

struct options {
    int frames;
    int reuse;
    int map_each;
    int cb_each;
    int fence_each;
    int verbose;
    const char *bench_path;
};

struct upload_ctx {
    struct gt_vk vk;
    VkCommandBuffer cb;
    VkFence fence;
    VkImage images[TEXTURES];
    VkDeviceMemory image_mem[TEXTURES];
    struct gt_vk_buffer kept[TEXTURES];
    struct gt_vk_buffer readback;
    uint32_t *src;
    // samples[phase * sample_cap + upload]
    double *samples;
    int sample_cap;
};

static void usage(FILE *out) {
    fprintf(out, "usage: vk_upload [-n FRAMES] [-r] [-m] [-c] [-f] [-v] [-B FILE] [-h]\n"
                 "  -n FRAMES  frames of four uploads (default 5, max 256)\n"
                 "  -r         reuse staging buffers (default: fresh per upload)\n"
                 "  -m         with -r: map and unmap around each upload\n"
                 "  -c         new command buffer per upload\n"
                 "  -f         new fence per upload\n"
                 "  -v         per-phase table on stderr\n"
                 "  -B FILE    benchmark output (\"-\" = stdout)\n");
}

// Parses a decimal number in [min, max]. Returns 0 on success.
static int parse_number(const char *text, unsigned long min, unsigned long max,
                        unsigned long *out) {
    char *end = NULL;
    unsigned long value;

    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        return -1;
    }
    if (value < min || value > max) {
        return -1;
    }
    *out = value;
    return 0;
}

// Returns 0 to run, 1 when help was printed, -1 on a usage error.
static int parse_options(int argc, char **argv, struct options *opt) {
    unsigned long value;
    int c;

    memset(opt, 0, sizeof(*opt));
    opt->frames = (int)DEFAULT_FRAMES;
    while ((c = getopt(argc, argv, "n:rmcfvB:h")) != -1) {
        switch (c) {
        case 'n':
            if (parse_number(optarg, 1, MAX_FRAMES, &value) != 0) {
                fprintf(stderr, "error: -n must be 1..%lu\n", MAX_FRAMES);
                return -1;
            }
            opt->frames = (int)value;
            break;
        case 'r':
            opt->reuse = 1;
            break;
        case 'm':
            opt->map_each = 1;
            break;
        case 'c':
            opt->cb_each = 1;
            break;
        case 'f':
            opt->fence_each = 1;
            break;
        case 'v':
            opt->verbose = 1;
            break;
        case 'B':
            opt->bench_path = optarg;
            break;
        case 'h':
            usage(stdout);
            return 1;
        default:
            usage(stderr);
            return -1;
        }
    }
    if (optind != argc) {
        usage(stderr);
        return -1;
    }
    if (opt->map_each && !opt->reuse) {
        fprintf(stderr, "error: -m needs -r (fresh staging is always mapped once)\n");
        return -1;
    }
    return 0;
}

// Whether the mode exercises phase p; unused phases are not reported.
static int phase_active(const struct options *o, int p) {
    switch (p) {
    case PH_ALLOC:
    case PH_FREE:
        return !o->reuse;
    case PH_MAP:
    case PH_UNMAP:
        return o->reuse && o->map_each;
    case PH_CB:
        return o->cb_each;
    case PH_FENCE:
        return o->fence_each;
    default:
        return 1;
    }
}

// Host-visible coherent flags for staging-like buffers, cached when available.
static VkMemoryPropertyFlags host_read_flags(const struct gt_vk *vk) {
    const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                         VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

    for (uint32_t i = 0; i < vk->memory.memoryTypeCount; i++) {
        if ((vk->memory.memoryTypes[i].propertyFlags & cached) == cached) {
            return cached;
        }
    }
    return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}

// The staging memory the video sender uses: host-visible, coherent and cached.
static int staging_create(const struct upload_ctx *c, struct gt_vk_buffer *s) {
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

    return gt_vk_buffer_create(&c->vk, TEX_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, want, s);
}

static int create_image(struct upload_ctx *c, int i) {
    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {WIDTH, HEIGHT, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkDevice dev = c->vk.device;
    VkMemoryRequirements req;

    if (gt_vk_ok(vkCreateImage(dev, &ii, NULL, &c->images[i]), "vkCreateImage") != 0) {
        return -1;
    }
    vkGetImageMemoryRequirements(dev, c->images[i], &req);
    uint32_t type =
        gt_vk_memory_type(&c->vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no device-local memory type for the texture\n");
        return -1;
    }
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    };
    if (gt_vk_ok(vkAllocateMemory(dev, &ai, NULL, &c->image_mem[i]), "vkAllocateMemory") != 0) {
        return -1;
    }
    return gt_vk_ok(vkBindImageMemory(dev, c->images[i], c->image_mem[i], 0), "vkBindImageMemory");
}

static int new_cmdbuf(const struct upload_ctx *c, VkCommandBuffer *cb) {
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = c->vk.pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };

    return gt_vk_ok(vkAllocateCommandBuffers(c->vk.device, &cai, cb), "vkAllocateCommandBuffers");
}

static int new_fence(const struct upload_ctx *c, VkFence *fence) {
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    return gt_vk_ok(vkCreateFence(c->vk.device, &fci, NULL, fence), "vkCreateFence");
}

// Allocates the shared command buffer, the shared fence, the textures, the
// reused staging buffers (-r) and the readback buffer.
static int setup(struct upload_ctx *c, const struct options *o) {
    if (new_cmdbuf(c, &c->cb) != 0 || new_fence(c, &c->fence) != 0) {
        return -1;
    }
    for (int t = 0; t < TEXTURES; t++) {
        if (create_image(c, t) != 0) {
            return -1;
        }
    }
    for (int t = 0; o->reuse && t < TEXTURES; t++) {
        if (staging_create(c, &c->kept[t]) != 0) {
            return -1;
        }
        if (o->map_each) {
            vkUnmapMemory(c->vk.device, c->kept[t].memory);
            c->kept[t].map = NULL;
        }
    }
    if (gt_vk_buffer_create(&c->vk, TEX_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            host_read_flags(&c->vk), &c->readback) != 0) {
        return -1;
    }
    c->sample_cap = o->frames * TEXTURES;
    c->samples = calloc((size_t)PH_COUNT * (size_t)c->sample_cap, sizeof(double));
    c->src = malloc(TEX_BYTES);
    if (c->samples == NULL || c->src == NULL) {
        fprintf(stderr, "error: out of memory\n");
        return -1;
    }
    for (size_t i = 0; i < TEX_WORDS; i++) {
        c->src[i] = (uint32_t)i * PATTERN_MULTIPLIER;
    }
    return 0;
}

static void teardown(struct upload_ctx *c) {
    VkDevice dev = c->vk.device;

    if (dev != VK_NULL_HANDLE) {
        VkResult r = vkDeviceWaitIdle(dev);

        gt_vk_ok(r, "vkDeviceWaitIdle");
        for (int t = 0; t < TEXTURES; t++) {
            gt_vk_buffer_destroy(&c->vk, &c->kept[t]);
            vkDestroyImage(dev, c->images[t], NULL);
            vkFreeMemory(dev, c->image_mem[t], NULL);
        }
        gt_vk_buffer_destroy(&c->vk, &c->readback);
        vkDestroyFence(dev, c->fence, NULL);
    }
    // Command buffers, including those of -c, are freed with the pool.
    gt_vk_fini(&c->vk);
    free(c->samples);
    free(c->src);
}

// Marks the source with the frame and texture, so a stale texture is caught.
static void stamp_source(uint32_t *src, int frame, int texture) {
    src[0] = STAMP_MAGIC;
    src[1] = (uint32_t)frame;
    src[2] = (uint32_t)texture;
}

static int record_upload(VkCommandBuffer cb, VkBuffer staging, VkImage img) {
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VkImageMemoryBarrier to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {WIDTH, HEIGHT, 1},
    };

    if (gt_vk_ok(vkResetCommandBuffer(cb, 0), "vkResetCommandBuffer") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_dst);
    vkCmdCopyBufferToImage(cb, staging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    return gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer");
}

// Records and submits the upload of texture t from staging s with fence.
static int record_and_submit(const struct upload_ctx *c, VkCommandBuffer cb,
                             const struct gt_vk_buffer *s, int t, VkFence fence) {
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };

    if (record_upload(cb, s->buffer, c->images[t]) != 0) {
        return -1;
    }
    return gt_vk_ok(vkQueueSubmit(c->vk.queues[0], 1, &si, fence), "vkQueueSubmit");
}

// One upload of texture t, timed phase by phase into phase_ms. On an error
// every object this upload created is released.
static int upload_one(struct upload_ctx *c, const struct options *o, int t, double *phase_ms) {
    VkDevice dev = c->vk.device;
    struct gt_vk_buffer fresh;
    struct gt_vk_buffer *s = o->reuse ? &c->kept[t] : &fresh;
    VkCommandBuffer cb = c->cb;
    VkFence fence = c->fence;
    int fence_created = 0;
    int pending = 0;
    double mark[MARKS];
    int rc = -1;

    memset(&fresh, 0, sizeof(fresh));
    mark[0] = gt_now_ms();
    if (!o->reuse && staging_create(c, &fresh) != 0) {
        goto out;
    }
    mark[1] = gt_now_ms();
    if (o->reuse && o->map_each) {
        VkResult r = vkMapMemory(dev, s->memory, 0, TEX_BYTES, 0, &s->map);

        if (gt_vk_ok(r, "vkMapMemory") != 0) {
            s->map = NULL;
            goto out;
        }
    }
    mark[2] = gt_now_ms();
    if (o->cb_each && new_cmdbuf(c, &cb) != 0) {
        goto out;
    }
    mark[3] = gt_now_ms();
    if (o->fence_each) {
        if (new_fence(c, &fence) != 0) {
            goto out;
        }
        fence_created = 1;
    }
    mark[4] = gt_now_ms();
    memcpy(s->map, c->src, TEX_BYTES);
    mark[5] = gt_now_ms();
    if (record_and_submit(c, cb, s, t, fence) != 0) {
        goto out;
    }
    pending = 1;
    mark[6] = gt_now_ms();
    if (gt_vk_ok(vkWaitForFences(dev, 1, &fence, VK_TRUE, GT_VK_WAIT_NS), "vkWaitForFences") != 0) {
        goto out;
    }
    pending = 0;
    mark[7] = gt_now_ms();
    if (o->fence_each) {
        vkDestroyFence(dev, fence, NULL);
        fence_created = 0;
    } else if (gt_vk_ok(vkResetFences(dev, 1, &fence), "vkResetFences") != 0) {
        goto out;
    }
    mark[8] = gt_now_ms();
    if (o->reuse && o->map_each) {
        vkUnmapMemory(dev, s->memory);
        s->map = NULL;
    }
    mark[9] = gt_now_ms();
    if (!o->reuse) {
        gt_vk_buffer_destroy(&c->vk, &fresh);
    }
    mark[10] = gt_now_ms();

    for (int p = 0; p < PH_TOTAL; p++) {
        phase_ms[p] = mark[p + 1] - mark[p];
    }
    phase_ms[PH_TOTAL] = mark[PH_TOTAL] - mark[0];
    rc = 0;
out:
    if (pending) {
        gt_vk_ok(vkQueueWaitIdle(c->vk.queues[0]), "vkQueueWaitIdle");
    }
    if (fence_created) {
        vkDestroyFence(dev, fence, NULL);
    }
    if (o->reuse && o->map_each && s->map != NULL) {
        vkUnmapMemory(dev, s->memory);
        s->map = NULL;
    }
    gt_vk_buffer_destroy(&c->vk, &fresh);
    return rc;
}

// Uploads frames x TEXTURES textures and times each frame. Returns the number
// of completed uploads; the frame times are valid when all of them completed.
static int run_frames(struct upload_ctx *c, const struct options *o, double *frame_mean,
                      double *frame_max) {
    double frame_sum = 0.0;
    int done = 0;

    *frame_mean = 0.0;
    *frame_max = 0.0;
    for (int f = 0; f < o->frames; f++) {
        double f0 = gt_now_ms();

        for (int t = 0; t < TEXTURES; t++) {
            double phase_ms[PH_COUNT];

            stamp_source(c->src, f, t);
            if (upload_one(c, o, t, phase_ms) != 0) {
                return done;
            }
            for (int p = 0; p < PH_COUNT; p++) {
                c->samples[p * c->sample_cap + done] = phase_ms[p];
            }
            done++;
        }
        double fms = gt_now_ms() - f0;

        frame_sum += fms;
        if (fms > *frame_max) {
            *frame_max = fms;
        }
    }
    *frame_mean = frame_sum / o->frames;
    return done;
}

// Copies texture t into the readback buffer and waits for the copy.
static int read_texture(struct upload_ctx *c, int t) {
    VkImageMemoryBarrier to_src = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = c->images[t],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkBufferMemoryBarrier to_host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = c->readback.buffer,
        .size = VK_WHOLE_SIZE,
    };
    VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {WIDTH, HEIGHT, 1},
    };
    VkCommandBuffer cb;

    if (gt_vk_cmd_begin(&c->vk, &cb) != 0) {
        return -1;
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 0, NULL, 1, &to_src);
    vkCmdCopyImageToBuffer(cb, c->images[t], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->readback.buffer, 1, &region);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL,
                         1, &to_host, 0, NULL);
    return gt_vk_cmd_submit_wait(&c->vk, 0, cb);
}

// Index of the first differing 32-bit word, or count when the buffers match.
static size_t first_mismatch(const uint32_t *a, const uint32_t *b, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (a[i] != b[i]) {
            return i;
        }
    }
    return count;
}

// Reads every texture back and compares it with its last upload.
static void check_data(struct upload_ctx *c, int last_frame) {
    const uint32_t *got = c->readback.map;

    for (int t = 0; t < TEXTURES; t++) {
        if (read_texture(c, t) != 0) {
            gt_check("upload-data", 0, "readback of texture %d failed", t);
            return;
        }
        stamp_source(c->src, last_frame, t);
        size_t bad = first_mismatch(got, c->src, TEX_WORDS);
        if (bad != TEX_WORDS) {
            gt_check("upload-data", 0, "texture %d word %zu is 0x%08x, uploaded 0x%08x", t, bad,
                     got[bad], c->src[bad]);
            return;
        }
    }
    gt_check("upload-data", 1, "%d textures of frame %d", TEXTURES, last_frame);
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

// Sorts each phase's samples and reports median, p90 and max.
static void report(struct upload_ctx *c, const struct options *o, int n, double frame_mean,
                   double frame_max) {
    char key[KEY_LEN];

    if (o->verbose) {
        fprintf(stderr, "%s staging%s%s%s, %d frames x %d textures of %.1f MB:\n",
                o->reuse ? "reused" : "fresh", o->map_each ? ", map per upload" : "",
                o->cb_each ? ", new cmdbuf per upload" : "",
                o->fence_each ? ", new fence per upload" : "", o->frames, TEXTURES,
                (double)TEX_BYTES / 1e6);
    }
    for (int p = 0; p < PH_COUNT; p++) {
        double *v = &c->samples[p * c->sample_cap];

        if (!phase_active(o, p)) {
            continue;
        }
        qsort(v, (size_t)n, sizeof(double), cmp_double);
        double median = v[n / 2];
        double p90 = v[(n * 9) / 10];
        double max = v[n - 1];

        snprintf(key, sizeof(key), "%s_median", phase_keys[p]);
        gt_bench(key, median, "ms");
        snprintf(key, sizeof(key), "%s_p90", phase_keys[p]);
        gt_bench(key, p90, "ms");
        snprintf(key, sizeof(key), "%s_max", phase_keys[p]);
        gt_bench(key, max, "ms");
        if (o->verbose) {
            fprintf(stderr, "  %-14s median %8.3f ms  p90 %8.3f ms  max %8.3f ms\n", phase_names[p],
                    median, p90, max);
        }
    }
    gt_bench("frame_mean", frame_mean, "ms");
    gt_bench("frame_max", frame_max, "ms");
    if (o->verbose) {
        fprintf(stderr, "  frame (4 uploads) mean %.3f ms  max %.3f ms\n", frame_mean, frame_max);
    }
}

int main(int argc, char **argv) {
    struct gt_vk_config cfg = {
        .app_name = "vk_upload",
        .queue_count = 1,
    };
    struct options opt;
    struct upload_ctx c;
    double frame_mean = 0.0;
    double frame_max = 0.0;
    int rc;

    rc = parse_options(argc, argv, &opt);
    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    memset(&c, 0, sizeof(c));
    rc = gt_vk_init(&c.vk, &cfg);
    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if (setup(&c, &opt) != 0 || gt_bench_open(opt.bench_path) != 0) {
        teardown(&c);
        return GT_EXIT_ERROR;
    }

    int total = opt.frames * TEXTURES;
    int done = run_frames(&c, &opt, &frame_mean, &frame_max);

    gt_check("uploads-complete", done == total, "%d of %d uploads", done, total);
    if (done == total) {
        check_data(&c, opt.frames - 1);
        report(&c, &opt, done, frame_mean, frame_max);
    }
    teardown(&c);
    return gt_exit_code();
}
