// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_compr: compressed video memory keeps its contents. Each round draws a
// pattern into a color and a depth image: a whole-image clear (a fast clear
// that the GPU may keep in the compression bits only, when the value is in
// the ZBC table) and rectangles cleared to other values (compressed
// writes). The pattern is read back and checked three times: right away,
// after a pause and once more. A host that moves the guest's video memory
// between its pools in the pause (the vGPU host's gddr6_demote_all debug
// switch does that on purpose) must copy the memory through the kind it
// was compressed with; a copy that does not decompress loses the fast
// clears and the compressed tiles, and the checks fail. Half of the rounds
// draw over the previous round's pattern, so memory that moved is written
// again. Passes trivially on a GPU or host without compression.
//
// Options: -r ROUNDS (default 6), -s PAUSE_MS (default 1500), -n SIZE
// (image width and height, default 2048), -B FILE (bench output).

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"

#define RECTS 24u

struct img {
    VkImage image;
    VkDeviceMemory memory;
};

struct ctx {
    struct gt_vk vk;
    uint32_t size;
    struct img color;
    struct img depth;
    VkRenderPass pass;
    VkImageView color_view;
    VkImageView depth_view;
    VkFramebuffer fb;
    struct gt_vk_buffer readback;
    uint32_t *want_color;
    float *want_depth;
    uint64_t seed;
};

static uint32_t rnd(struct ctx *c) {
    c->seed = c->seed * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t)(c->seed >> 33);
}

static void img_destroy(struct ctx *c, struct img *im) {
    if (im->image != VK_NULL_HANDLE) {
        vkDestroyImage(c->vk.device, im->image, NULL);
    }
    if (im->memory != VK_NULL_HANDLE) {
        vkFreeMemory(c->vk.device, im->memory, NULL);
    }
    memset(im, 0, sizeof(*im));
}

static int img_create(struct ctx *c, VkFormat format, VkImageUsageFlags usage, struct img *im) {
    VkMemoryRequirements req;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {c->size, c->size, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    memset(im, 0, sizeof(*im));
    if (gt_vk_ok(vkCreateImage(c->vk.device, &ici, NULL, &im->image), "vkCreateImage") != 0) {
        im->image = VK_NULL_HANDLE;
        return -1;
    }
    vkGetImageMemoryRequirements(c->vk.device, im->image, &req);
    uint32_t type =
        gt_vk_memory_type(&c->vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no device-local memory type for the image\n");
        img_destroy(c, im);
        return -1;
    }
    VkMemoryDedicatedAllocateInfo dai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = im->image,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &dai,
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    };
    if (gt_vk_ok(vkAllocateMemory(c->vk.device, &mai, NULL, &im->memory), "vkAllocateMemory") !=
        0) {
        im->memory = VK_NULL_HANDLE;
        img_destroy(c, im);
        return -1;
    }
    if (gt_vk_ok(vkBindImageMemory(c->vk.device, im->image, im->memory, 0), "vkBindImageMemory") !=
        0) {
        img_destroy(c, im);
        return -1;
    }
    return 0;
}

static int view_create(struct ctx *c, VkImage image, VkFormat format, VkImageAspectFlags aspect,
                       VkImageView *out) {
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = format,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    };

    if (gt_vk_ok(vkCreateImageView(c->vk.device, &vci, NULL, out), "vkCreateImageView") != 0) {
        *out = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// A render pass that keeps both attachments (LOAD/STORE) in their attachment layouts.
static int pass_create(struct ctx *c) {
    VkAttachmentDescription att[2] = {
        {
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        },
        {
            .format = VK_FORMAT_D32_SFLOAT,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        },
    };
    VkAttachmentReference cref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference dref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1,
        .pColorAttachments = &cref,
        .pDepthStencilAttachment = &dref,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 2,
        .pAttachments = att,
        .subpassCount = 1,
        .pSubpasses = &sub,
    };
    VkImageView views[2] = {c->color_view, c->depth_view};
    VkFramebufferCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .attachmentCount = 2,
        .pAttachments = views,
        .width = c->size,
        .height = c->size,
        .layers = 1,
    };

    if (gt_vk_ok(vkCreateRenderPass(c->vk.device, &rpci, NULL, &c->pass), "vkCreateRenderPass") !=
        0) {
        c->pass = VK_NULL_HANDLE;
        return -1;
    }
    fci.renderPass = c->pass;
    if (gt_vk_ok(vkCreateFramebuffer(c->vk.device, &fci, NULL, &c->fb), "vkCreateFramebuffer") !=
        0) {
        c->fb = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static void barrier(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect,
                    VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = from,
        .newLayout = to,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    };

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, NULL, 0, NULL, 1, &b);
}

static uint32_t pack(const float v[4]) {
    uint32_t p = 0;

    for (int i = 0; i < 4; i++) {
        p |= (uint32_t)(v[i] * 255.0f + 0.5f) << (8 * i);
    }
    return p;
}

// One round: a whole-image clear (unless @over) and RECTS rectangles, recorded in the
// expected images as well.
static int draw(struct ctx *c, int round, int over) {
    VkCommandBuffer cb;
    uint32_t n = c->size;
    // Each round leaves both images in TRANSFER_SRC layout for check().
    VkImageLayout from =
        round == 0 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

    if (gt_vk_cmd_begin(&c->vk, &cb) != 0) {
        return -1;
    }
    if (!over) {
        // Values a ZBC table holds by default: these clears may be kept in compbits only.
        VkClearColorValue cv = {.float32 = {0, 0, 0, 0}};
        VkClearDepthStencilValue dv = {.depth = 1.0f};
        VkImageSubresourceRange cr = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageSubresourceRange dr = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};

        if (round & 2) {
            cv.float32[0] = cv.float32[1] = cv.float32[2] = cv.float32[3] = 1.0f;
            dv.depth = 0.0f;
        }
        barrier(cb, c->color.image, VK_IMAGE_ASPECT_COLOR_BIT, from,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        barrier(cb, c->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, from,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cb, c->color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &cr);
        vkCmdClearDepthStencilImage(cb, c->depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv,
                                    1, &dr);
        barrier(cb, c->color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        barrier(cb, c->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        for (size_t i = 0; i < (size_t)n * n; i++) {
            c->want_color[i] = pack(cv.float32);
            c->want_depth[i] = dv.depth;
        }
    } else {
        barrier(cb, c->color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        barrier(cb, c->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }

    VkRenderPassBeginInfo rbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = c->pass,
        .framebuffer = c->fb,
        .renderArea = {{0, 0}, {n, n}},
    };
    vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    for (uint32_t r = 0; r < RECTS; r++) {
        uint32_t w = 16u + rnd(c) % (n / 2u);
        uint32_t h = 16u + rnd(c) % (n / 2u);
        uint32_t x = rnd(c) % (n - w);
        uint32_t y = rnd(c) % (n - h);
        // Multiples of 1/255 and 1/1024: exact in UNORM8 and in D32_SFLOAT.
        float col[4] = {(float)(rnd(c) % 256u) / 255.0f, (float)(rnd(c) % 256u) / 255.0f,
                        (float)(rnd(c) % 256u) / 255.0f, (float)(rnd(c) % 256u) / 255.0f};
        float depth = (float)(rnd(c) % 1025u) / 1024.0f;
        VkClearAttachment ca[2] = {
            {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0},
            {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT},
        };
        VkClearRect rect = {{{(int32_t)x, (int32_t)y}, {w, h}}, 0, 1};
        uint32_t p = pack(col);

        memcpy(ca[0].clearValue.color.float32, col, sizeof(col));
        ca[1].clearValue.depthStencil.depth = depth;
        vkCmdClearAttachments(cb, 2, ca, 1, &rect);
        for (uint32_t yy = y; yy < y + h; yy++) {
            for (uint32_t xx = x; xx < x + w; xx++) {
                c->want_color[(size_t)yy * n + xx] = p;
                c->want_depth[(size_t)yy * n + xx] = depth;
            }
        }
    }
    vkCmdEndRenderPass(cb);
    barrier(cb, c->color.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(cb, c->depth.image, VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    return gt_vk_cmd_submit_wait(&c->vk, 0, cb);
}

// Copies both images (in TRANSFER_SRC layout) to the readback buffer and compares them.
static int check(struct ctx *c, int round, const char *when) {
    VkCommandBuffer cb;
    size_t px = (size_t)c->size * c->size;
    VkBufferImageCopy cc = {
        .bufferOffset = 0,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {c->size, c->size, 1},
    };
    VkBufferImageCopy dc = {
        .bufferOffset = px * 4u,
        .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
        .imageExtent = {c->size, c->size, 1},
    };
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    const uint32_t *got_c;
    const float *got_d;
    size_t bad_c = 0, bad_d = 0, first_c = 0, first_d = 0;
    char name[96];

    if (gt_vk_cmd_begin(&c->vk, &cb) != 0) {
        return -1;
    }
    memset(c->readback.map, 0xa5, c->readback.size);
    vkCmdCopyImageToBuffer(cb, c->color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->readback.buffer, 1, &cc);
    vkCmdCopyImageToBuffer(cb, c->depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->readback.buffer, 1, &dc);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb,
                         0, NULL, 0, NULL);
    if (gt_vk_cmd_submit_wait(&c->vk, 0, cb) != 0) {
        return -1;
    }
    got_c = c->readback.map;
    got_d = (const float *)((const uint8_t *)c->readback.map + px * 4u);
    for (size_t i = 0; i < px; i++) {
        if (got_c[i] != c->want_color[i] && bad_c++ == 0) {
            first_c = i;
        }
        if (got_d[i] != c->want_depth[i] && bad_d++ == 0) {
            first_d = i;
        }
    }
    snprintf(name, sizeof(name), "round %d %s: color", round, when);
    gt_check(name, bad_c == 0, "%zu of %zu pixels wrong, first at (%zu,%zu): 0x%08x, want 0x%08x",
             bad_c, px, first_c % c->size, first_c / c->size, got_c[first_c],
             c->want_color[first_c]);
    snprintf(name, sizeof(name), "round %d %s: depth", round, when);
    gt_check(name, bad_d == 0, "%zu of %zu pixels wrong, first at (%zu,%zu): %g, want %g", bad_d,
             px, first_d % c->size, first_d / c->size, (double)got_d[first_d],
             (double)c->want_depth[first_d]);
    return 0;
}

static void pause_ms(unsigned int ms) {
    struct timespec ts = {ms / 1000u, (long)(ms % 1000u) * 1000000L};

    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static void ctx_fini(struct ctx *c) {
    if (c->vk.device != VK_NULL_HANDLE) {
        gt_vk_idle_or_exit(c->vk.device);
        if (c->fb != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(c->vk.device, c->fb, NULL);
        }
        if (c->pass != VK_NULL_HANDLE) {
            vkDestroyRenderPass(c->vk.device, c->pass, NULL);
        }
        if (c->color_view != VK_NULL_HANDLE) {
            vkDestroyImageView(c->vk.device, c->color_view, NULL);
        }
        if (c->depth_view != VK_NULL_HANDLE) {
            vkDestroyImageView(c->vk.device, c->depth_view, NULL);
        }
        img_destroy(c, &c->color);
        img_destroy(c, &c->depth);
        gt_vk_buffer_destroy(&c->vk, &c->readback);
    }
    gt_vk_fini(&c->vk);
    free(c->want_color);
    free(c->want_depth);
}

int main(int argc, char **argv) {
    struct gt_vk_config cfg = {.app_name = "vk_compr", .queue_count = 1};
    struct ctx c;
    int rounds = 6, opt, rc;
    unsigned int pause = 1500;
    double t0;

    memset(&c, 0, sizeof(c));
    c.size = 2048;
    while ((opt = getopt(argc, argv, "r:s:n:B:")) != -1) {
        switch (opt) {
        case 'r':
            rounds = atoi(optarg);
            break;
        case 's':
            pause = (unsigned int)strtoul(optarg, NULL, 0);
            break;
        case 'n':
            c.size = (uint32_t)strtoul(optarg, NULL, 0);
            break;
        case 'B':
            if (gt_bench_open(optarg) != 0) {
                return GT_EXIT_ERROR;
            }
            break;
        default:
            fprintf(stderr, "usage: %s [-r rounds] [-s pause_ms] [-n size] [-B bench]\n", argv[0]);
            return GT_EXIT_ERROR;
        }
    }
    if (rounds < 1 || c.size < 64u || c.size > 8192u) {
        fprintf(stderr, "error: bad -r or -n\n");
        return GT_EXIT_ERROR;
    }
    c.seed = 0x5eedc0de;
    rc = gt_vk_init(&c.vk, &cfg);
    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    c.want_color = calloc((size_t)c.size * c.size, sizeof(*c.want_color));
    c.want_depth = calloc((size_t)c.size * c.size, sizeof(*c.want_depth));
    if (c.want_color == NULL || c.want_depth == NULL ||
        img_create(&c, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   &c.color) != 0 ||
        img_create(&c, VK_FORMAT_D32_SFLOAT,
                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                   &c.depth) != 0 ||
        view_create(&c, c.color.image, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT,
                    &c.color_view) != 0 ||
        view_create(&c, c.depth.image, VK_FORMAT_D32_SFLOAT, VK_IMAGE_ASPECT_DEPTH_BIT,
                    &c.depth_view) != 0 ||
        pass_create(&c) != 0 ||
        gt_vk_buffer_create(
            &c.vk, (VkDeviceSize)c.size * c.size * 8u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &c.readback) != 0) {
        ctx_fini(&c);
        return GT_EXIT_ERROR;
    }

    t0 = gt_now_ms();
    for (int r = 0; r < rounds; r++) {
        if (draw(&c, r, r % 2) != 0 || check(&c, r, "now") != 0) {
            ctx_fini(&c);
            return GT_EXIT_ERROR;
        }
        pause_ms(pause);
        if (check(&c, r, "after the pause") != 0 || check(&c, r, "again") != 0) {
            ctx_fini(&c);
            return GT_EXIT_ERROR;
        }
    }
    gt_bench("compr_rounds_ms", gt_now_ms() - t0, "ms");
    ctx_fini(&c);
    gt_bench_close();
    return gt_exit_code();
}
