// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_churn.c - fresh GPU memory right after a quiet time: allocate, use at once, check, free.
//
// Vulkan and CUDA run in one process. Each round first keeps the GPU lightly
// busy for the quiet time with small jobs (a 4-byte Vulkan fill checked on the
// host, plus a small CUDA memset). Then it allocates new memory of a random
// size (4 KiB .. 64 MiB, sometimes plus up to 512 KiB):
//   Vulkan: a device-local buffer and a host-visible buffer; the GPU fills the
//           device buffer with a random value and copies it to the host buffer,
//           which is checked word by word.
//   CUDA:   device memory and pinned host memory; cuMemsetD32 writes another
//           random value, the copy to the host is checked word by word.
// Odd rounds free the Vulkan buffers before the CUDA allocation, even rounds
// after it, so both allocators see fresh and overlapping requests.
//
// Usage: vk_churn [-n ROUNDS] [-q QUIET_MS] [-S SEED] [-v] [-B FILE]
//   -n ROUNDS    rounds (default 8; the original benchmark used 50)
//   -q QUIET_MS  quiet time before each allocation (default 50; original 150)
//   -S SEED      random seed for sizes and values (default 7)
//   -v           per-round detail on stderr
//   -B FILE      benchmark output ("-" = stdout)
//   -h           this help
//
// CHECK names:
//   small-jobs         every small Vulkan job of the quiet time wrote its value
//   vk-fresh-memory    every word of every fresh Vulkan buffer held the fill value
//   cuda-fresh-memory  every word of every fresh CUDA allocation held the memset value
//
// -B keys:
//   churn_small_jobs  jobs  small jobs run during the quiet times
//
// Needs libcuda.so.1 at run time; without it the whole test is SKIPped.
// Build: cc -std=gnu11 -O2 -o vk_churn vk_churn.c -lvulkan -ldl

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_cuda.h"
#include "gpu_test_vk.h"

#define CH_DEFAULT_ROUNDS 8
#define CH_DEFAULT_QUIET_MS 50
#define CH_DEFAULT_SEED 7
#define CH_MAX_QUIET_MS 3600000u
#define CH_SMALL_BYTES 4096
#define CH_SMALL_CUDA_WORDS 16
#define CH_MIN_BYTES 4096
#define CH_SIZE_SHIFTS 15
#define CH_EXTRA_STEP 65536
#define CH_EXTRA_STEPS 9

struct options {
    unsigned int rounds;
    unsigned int quiet_ms;
    unsigned int seed;
    int verbose;
    const char *bench;
};

// Everything the rounds share besides the Vulkan device.
struct churn {
    VkCommandBuffer cb;
    VkFence fence;
    struct gt_vk_buffer small;
    struct gt_cuda cu;
    gt_cu_device_t cuda_device;
    gt_cu_context_t cuda_ctx;
    gt_cu_deviceptr_t cuda_small;
    unsigned int seed;
    long jobs;
    long bad_small;
    long bad_vk;
    long bad_cuda;
};

static void usage(FILE *f) {
    fprintf(f, "usage: vk_churn [-n ROUNDS] [-q QUIET_MS] [-S SEED] [-v] [-B FILE]\n"
               "  -n ROUNDS    rounds (default 8)\n"
               "  -q QUIET_MS  quiet time before each allocation (default 50)\n"
               "  -S SEED      random seed (default 7)\n"
               "  -v           per-round detail on stderr\n"
               "  -B FILE      benchmark output (\"-\" = stdout)\n");
}

// Parses a number in min..max. Returns 0 on success.
static int parse_number(const char *text, unsigned int min, unsigned int max, unsigned int *out) {
    char *end = NULL;
    unsigned long v = strtoul(text, &end, 0);

    if (end == text || *end != '\0' || v < min || v > max) {
        fprintf(stderr, "error: bad number '%s' (%u..%u)\n", text, min, max);
        return -1;
    }
    *out = (unsigned int)v;
    return 0;
}

static int parse_options(int argc, char **argv, struct options *o) {
    int c;

    o->rounds = CH_DEFAULT_ROUNDS;
    o->quiet_ms = CH_DEFAULT_QUIET_MS;
    o->seed = CH_DEFAULT_SEED;
    o->verbose = 0;
    o->bench = NULL;
    while ((c = getopt(argc, argv, "n:q:S:vB:h")) != -1) {
        int rc = 0;

        switch (c) {
        case 'n':
            rc = parse_number(optarg, 1, UINT32_MAX, &o->rounds);
            break;
        case 'q':
            rc = parse_number(optarg, 0, CH_MAX_QUIET_MS, &o->quiet_ms);
            break;
        case 'S':
            rc = parse_number(optarg, 0, UINT32_MAX, &o->seed);
            break;
        case 'v':
            o->verbose = 1;
            break;
        case 'B':
            o->bench = optarg;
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
    return 0;
}

static void churn_fini(const struct gt_vk *vk, struct churn *ch) {
    if (vk->device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(vk->device);
    }
    if (ch->fence != VK_NULL_HANDLE) {
        vkDestroyFence(vk->device, ch->fence, NULL);
    }
    if (ch->cb != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(vk->device, vk->pool, 1, &ch->cb);
    }
    gt_vk_buffer_destroy(vk, &ch->small);
    if (ch->cuda_small != 0) {
        gt_cu_ok(ch->cu.cuMemFree_v2(ch->cuda_small), "cuMemFree_v2");
    }
    if (ch->cuda_ctx != NULL) {
        gt_cu_ok(ch->cu.cuCtxDestroy_v2(ch->cuda_ctx), "cuCtxDestroy_v2");
    }
    ch->fence = VK_NULL_HANDLE;
    ch->cb = VK_NULL_HANDLE;
    ch->cuda_small = 0;
    ch->cuda_ctx = NULL;
}

// Command buffer, fence and the small buffers of both APIs. Returns 0, -1,
// or GT_EXIT_SKIP (no CUDA device). On failure everything is released.
static int churn_init(const struct gt_vk *vk, struct churn *ch) {
    const VkMemoryPropertyFlags host_props =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    int rc = gt_cuda_context_create(&ch->cu, &ch->cuda_device, &ch->cuda_ctx);

    if (rc != 0) {
        return rc;
    }
    if (gt_cu_ok(ch->cu.cuMemAlloc_v2(&ch->cuda_small, CH_SMALL_BYTES), "cuMemAlloc_v2") != 0) {
        ch->cuda_small = 0;
        goto fail;
    }
    if (gt_vk_ok(vkAllocateCommandBuffers(vk->device, &cai, &ch->cb), "vkAllocateCommandBuffers") !=
        0) {
        ch->cb = VK_NULL_HANDLE;
        goto fail;
    }
    if (gt_vk_ok(vkCreateFence(vk->device, &fci, NULL, &ch->fence), "vkCreateFence") != 0) {
        ch->fence = VK_NULL_HANDLE;
        goto fail;
    }
    if (gt_vk_buffer_create(vk, CH_SMALL_BYTES, usage, host_props, &ch->small) != 0) {
        goto fail;
    }
    return 0;
fail:
    churn_fini(vk, ch);
    return -1;
}

static int cmd_begin(const struct churn *ch) {
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    return gt_vk_ok(vkBeginCommandBuffer(ch->cb, &bi), "vkBeginCommandBuffer");
}

// Makes transfer writes visible to dst_access at dst_stage.
static void cmd_barrier(const struct churn *ch, VkAccessFlags dst_access,
                        VkPipelineStageFlags dst_stage) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = dst_access,
    };

    vkCmdPipelineBarrier(ch->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stage, 0, 1, &mb, 0, NULL, 0,
                         NULL);
}

// Ends, submits and waits for the shared command buffer.
static int cmd_run(const struct gt_vk *vk, const struct churn *ch) {
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &ch->cb,
    };

    if (gt_vk_ok(vkEndCommandBuffer(ch->cb), "vkEndCommandBuffer") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkQueueSubmit(vk->queues[0], 1, &si, ch->fence), "vkQueueSubmit") != 0) {
        return -1;
    }
    VkResult r = vkWaitForFences(vk->device, 1, &ch->fence, VK_TRUE, GT_VK_WAIT_NS);
    if (gt_vk_ok(r, "vkWaitForFences") != 0) {
        return -1;
    }
    return gt_vk_ok(vkResetFences(vk->device, 1, &ch->fence), "vkResetFences");
}

// One small job: a 4-byte Vulkan fill checked on the host, a small CUDA memset.
static int small_job(const struct gt_vk *vk, struct churn *ch) {
    uint32_t value = (uint32_t)ch->jobs;
    const uint32_t *word = ch->small.map;

    if (cmd_begin(ch) != 0) {
        return -1;
    }
    vkCmdFillBuffer(ch->cb, ch->small.buffer, 0, 4, value);
    cmd_barrier(ch, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    if (cmd_run(vk, ch) != 0) {
        return -1;
    }
    ch->bad_small += word[0] != value;
    gt_cu_result_t r = ch->cu.cuMemsetD32_v2(ch->cuda_small, value, CH_SMALL_CUDA_WORDS);
    if (gt_cu_ok(r, "cuMemsetD32_v2") != 0) {
        return -1;
    }
    ch->jobs++;
    return 0;
}

// Runs small jobs until quiet_ms have passed.
static int quiet_time(const struct gt_vk *vk, struct churn *ch, unsigned int quiet_ms) {
    double end = gt_now_ms() + quiet_ms;

    while (gt_now_ms() < end) {
        if (small_job(vk, ch) != 0) {
            return -1;
        }
    }
    return 0;
}

// Random size: 4 KiB << 0..14, plus 0..8 times 64 KiB on half of the rounds.
static size_t pick_size(struct churn *ch) {
    size_t size = (size_t)CH_MIN_BYTES << (rand_r(&ch->seed) % CH_SIZE_SHIFTS);

    if ((rand_r(&ch->seed) & 1) != 0) {
        size += (size_t)CH_EXTRA_STEP * (size_t)(rand_r(&ch->seed) % CH_EXTRA_STEPS);
    }
    return size;
}

// Fresh Vulkan buffers: fill the device buffer, copy it to the host buffer,
// check every word. The caller frees both buffers.
static int vk_fresh(const struct gt_vk *vk, struct churn *ch, size_t size, uint32_t value,
                    struct gt_vk_buffer *dev, struct gt_vk_buffer *host) {
    const VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const VkMemoryPropertyFlags host_props =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = size};

    if (gt_vk_buffer_create(vk, size, usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, dev) != 0) {
        return -1;
    }
    if (gt_vk_buffer_create(vk, size, usage, host_props, host) != 0) {
        return -1;
    }
    if (cmd_begin(ch) != 0) {
        return -1;
    }
    vkCmdFillBuffer(ch->cb, dev->buffer, 0, size, value);
    cmd_barrier(ch, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyBuffer(ch->cb, dev->buffer, host->buffer, 1, &region);
    cmd_barrier(ch, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    if (cmd_run(vk, ch) != 0) {
        return -1;
    }

    const uint32_t *words = host->map;
    long bad = 0;
    for (size_t i = 0; i < size / 4; i++) {
        bad += words[i] != value;
    }
    ch->bad_vk += bad;
    return 0;
}

// Fresh CUDA memory: memset on the device, copy to pinned host memory, check.
static int cuda_fresh(struct churn *ch, size_t size, uint32_t value) {
    const struct gt_cuda *cu = &ch->cu;
    gt_cu_deviceptr_t dev = 0;
    uint32_t *host = NULL;
    long bad = 0;
    int rc = -1;

    if (gt_cu_ok(cu->cuMemAlloc_v2(&dev, size), "cuMemAlloc_v2") != 0) {
        return -1;
    }
    if (gt_cu_ok(cu->cuMemAllocHost_v2((void **)&host, size), "cuMemAllocHost_v2") != 0) {
        host = NULL;
        goto out;
    }
    if (gt_cu_ok(cu->cuMemsetD32_v2(dev, value, size / 4), "cuMemsetD32_v2") != 0) {
        goto out;
    }
    if (gt_cu_ok(cu->cuMemcpyDtoH_v2(host, dev, size), "cuMemcpyDtoH_v2") != 0) {
        goto out;
    }
    for (size_t i = 0; i < size / 4; i++) {
        bad += host[i] != value;
    }
    ch->bad_cuda += bad;
    rc = 0;
out:
    if (host != NULL) {
        gt_cu_ok(cu->cuMemFreeHost(host), "cuMemFreeHost");
    }
    gt_cu_ok(cu->cuMemFree_v2(dev), "cuMemFree_v2");
    return rc;
}

static int churn_round(const struct gt_vk *vk, struct churn *ch, unsigned int round,
                       const struct options *o) {
    struct gt_vk_buffer dev;
    struct gt_vk_buffer host;
    int free_vk_first = (round & 1) != 0;
    int rc = -1;

    memset(&dev, 0, sizeof(dev));
    memset(&host, 0, sizeof(host));
    if (quiet_time(vk, ch, o->quiet_ms) != 0) {
        return -1;
    }

    size_t size = pick_size(ch);
    uint32_t vk_value = (uint32_t)rand_r(&ch->seed);
    uint32_t cuda_value = (uint32_t)rand_r(&ch->seed);

    if (o->verbose) {
        fprintf(stderr, "round %u: %zu bytes, %ld small jobs so far\n", round, size, ch->jobs);
    }
    if (vk_fresh(vk, ch, size, vk_value, &dev, &host) != 0) {
        goto out;
    }
    if (free_vk_first) {
        gt_vk_buffer_destroy(vk, &dev);
        gt_vk_buffer_destroy(vk, &host);
    }
    if (cuda_fresh(ch, size, cuda_value) != 0) {
        goto out;
    }
    rc = 0;
out:
    gt_vk_buffer_destroy(vk, &dev);
    gt_vk_buffer_destroy(vk, &host);
    return rc;
}

int main(int argc, char **argv) {
    const struct gt_vk_config cfg = {
        .app_name = "vk_churn",
        .queue_count = 1,
    };
    struct options o;
    struct churn ch;
    struct gt_vk vk;
    int status = GT_EXIT_ERROR;
    int rc = parse_options(argc, argv, &o);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(o.bench) != 0) {
        return GT_EXIT_ERROR;
    }
    memset(&ch, 0, sizeof(ch));
    ch.seed = o.seed;
    rc = gt_cuda_load(&ch.cu);
    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    rc = gt_vk_init(&vk, &cfg);
    if (rc != 0) {
        gt_cuda_unload(&ch.cu);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    rc = churn_init(&vk, &ch);
    if (rc != 0) {
        status = rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
        goto out_vk;
    }
    for (unsigned int r = 0; r < o.rounds; r++) {
        if (churn_round(&vk, &ch, r, &o) != 0) {
            goto out_churn;
        }
    }
    gt_bench("churn_small_jobs", (double)ch.jobs, "jobs");
    gt_check("small-jobs", ch.bad_small == 0, "jobs=%ld bad=%ld", ch.jobs, ch.bad_small);
    gt_check("vk-fresh-memory", ch.bad_vk == 0, "rounds=%u bad=%ld", o.rounds, ch.bad_vk);
    gt_check("cuda-fresh-memory", ch.bad_cuda == 0, "rounds=%u bad=%ld", o.rounds, ch.bad_cuda);
    status = GT_EXIT_PASS;
out_churn:
    churn_fini(&vk, &ch);
out_vk:
    gt_vk_fini(&vk);
    gt_cuda_unload(&ch.cu);
    if (status != GT_EXIT_PASS) {
        return status;
    }
    return gt_exit_code();
}
