// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_game.c - the costs a Vulkan game pays besides raw shading, one subtest each.
//
//   submit   many small command buffers back to back. "each" submits them one vkQueueSubmit
//            each with a fence only on the last, "one" passes all of them to one vkQueueSubmit.
//            GPU time stamps around every command buffer give the GPU gap between two of them
//            and the span per command buffer. A driver that runs only one submission at a time
//            on the GPU shows here as a large "each" gap.
//   frames   a frame loop: K submits per frame of one compute job each, the last one with the
//            frame fence, FRAMES_IN_FLIGHT frames queued. Reports frames per second and the
//            frame time, against the GPU time of the same jobs in one command buffer.
//   objects  create and destroy times of the objects an engine makes while it runs: fences,
//            semaphores, events, query pools, command and descriptor pools, buffers, device
//            memory of several sizes, images with memory, compute pipelines.
//   vram     device-local memory in 256 MiB chunks up to 85 % of the largest device-local heap;
//            copy bandwidth of each chunk (second pass), checked. A chunk much slower than the
//            others means part of video memory is backed by something slower.
//   overlap  a compute job on queue 0 and a copy, each alone and both at once. "same" runs the
//            copy on a second queue of the compute family (one engine: about 1 natively too),
//            "ce" on the transfer-only family (a copy engine: above 1 when the two overlap).
//            ratio = (alone + alone) / both: about 1 when they run one after the other, up to 2
//            when they run concurrently.
//
// Usage: vk_game [-t TESTS] [-q] [-v] [-B FILE] [-h]
//   -t TESTS  comma-separated list of submit, frames, objects, vram, overlap or all (default all)
//   -q        quick: fewer repetitions (for a smoke run)
//   -v        detail on stderr
//   -B FILE   benchmark lines "KEY value unit" to FILE ("-" = stdout)
//
// CHECK names: submit-each, submit-one (all time stamps written and in order), frames (all
// frames finished), objects (every object was created), vram (every chunk was allocated,
// filled and copied correctly), overlap-same and overlap-ce (all jobs finished; SKIP when the
// device has no second compute queue or no transfer-only family).
//
// -B keys:
//   game_submit_{each,one}_cpu_us         CPU time per submitted command buffer
//   game_submit_{each,one}_gap_median_us  GPU gap from the end of one command buffer to the
//                                         start of the next (median; p90 as _gap_p90_us)
//   game_submit_{each,one}_span_us        GPU span per command buffer
//   game_frames_fps, game_frames_median_ms, game_frames_p99_ms, game_frames_gpu_ms (GPU time
//                                         of one frame's jobs), game_frames_efficiency (gpu/frame)
//   game_obj_KIND_create_us, game_obj_KIND_destroy_us  medians
//   game_vram_chunks, game_vram_min_gbs, game_vram_median_gbs, game_vram_max_gbs,
//   game_vram_slow_mib (offset of the first chunk under half the median, -1 when none)
//   game_overlap_{same,ce}_{compute_ms,copy_ms,both_ms,ratio}
//
// Build: cc -std=gnu11 -O2 -o vk_game vk_game.c -lvulkan -lm

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"
#include "vk_flops_spv.h"

#define SUBMIT_COUNT 1024u
#define SUBMIT_COUNT_QUICK 128u
#define FRAMES 600u
#define FRAMES_QUICK 60u
#define FRAMES_WARM 30u
#define FRAME_SUBMITS 6u
#define FRAMES_IN_FLIGHT 2u
#define FRAME_GROUPS 128u
#define FRAME_ROUNDS 65536u
#define OBJ_REPS 40u
#define OBJ_REPS_QUICK 5u
#define VRAM_CHUNK_MIB 256u
#define VRAM_HEAP_PERCENT 85u
#define VRAM_MAX_CHUNKS 64u
#define OVERLAP_GROUPS 4096u
#define OVERLAP_ROUNDS 8192u
#define OVERLAP_COPY_MIB 512u
#define CHECK_BYTES 4096u
#define OVERLAP_PATTERN 0x0ce0ce00u
#define WAIT_NS (20ull * 1000 * 1000 * 1000)
#define MIB (1024ull * 1024)

struct flops_push {
    uint64_t address;
    uint32_t n;
    float x;
};

struct options {
    unsigned int tests;
    int quick;
    int verbose;
    const char *bench;
};

enum {
    T_SUBMIT = 1u << 0,
    T_FRAMES = 1u << 1,
    T_OBJECTS = 1u << 2,
    T_VRAM = 1u << 3,
    T_OVERLAP = 1u << 4,
    T_ALL = (1u << 5) - 1,
};

// A device-local storage buffer with its device address.
struct dbuf {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkDeviceSize size;
    VkDeviceAddress address;
};

struct game {
    struct gt_vk vk;
    struct options opt;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    struct dbuf out;
    double ts_ns;
    uint64_t ts_mask;
};

// ---- small helpers ----

// Signed time in ns from tick a to tick b, modulo the valid bits of the counter: a counter that
// wraps between the two still gives the right value, and b before a gives a negative one.
static double ts_delta_ns(const struct game *g, uint64_t a, uint64_t b) {
    uint64_t d = (b - a) & g->ts_mask;

    if (d > (g->ts_mask >> 1)) {
        return -((double)(g->ts_mask - d) + 1.0) * g->ts_ns;
    }
    return (double)d * g->ts_ns;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

// The q-quantile (0..1) of n values; sorts v.
static double quantile(double *v, size_t n, double q) {
    if (n == 0) {
        return 0;
    }
    qsort(v, n, sizeof(*v), cmp_double);
    return v[(size_t)(q * (double)(n - 1))];
}

static void dbuf_destroy(const struct game *g, struct dbuf *b) {
    if (b->buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(g->vk.device, b->buffer, NULL);
    }
    if (b->memory != VK_NULL_HANDLE) {
        vkFreeMemory(g->vk.device, b->memory, NULL);
    }
    memset(b, 0, sizeof(*b));
}

// A device-local buffer of size bytes for storage, device addresses and transfers.
static int dbuf_create(const struct game *g, VkDeviceSize size, int quiet, struct dbuf *b) {
    VkDevice d = g->vk.device;
    VkMemoryRequirements req;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags,
    };
    VkBufferDeviceAddressInfo bdai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    VkResult r;

    memset(b, 0, sizeof(*b));
    b->size = size;
    if (gt_vk_ok(vkCreateBuffer(d, &bci, NULL, &b->buffer), "vkCreateBuffer") != 0) {
        b->buffer = VK_NULL_HANDLE;
        return -1;
    }
    vkGetBufferMemoryRequirements(d, b->buffer, &req);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex =
        gt_vk_memory_type(&g->vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no device-local memory type\n");
        dbuf_destroy(g, b);
        return -1;
    }
    r = vkAllocateMemory(d, &mai, NULL, &b->memory);
    if (r != VK_SUCCESS) {
        b->memory = VK_NULL_HANDLE;
        if (!quiet) {
            (void)gt_vk_ok(r, "vkAllocateMemory");
        }
        dbuf_destroy(g, b);
        return -1;
    }
    if (gt_vk_ok(vkBindBufferMemory(d, b->buffer, b->memory, 0), "vkBindBufferMemory") != 0) {
        dbuf_destroy(g, b);
        return -1;
    }
    bdai.buffer = b->buffer;
    b->address = vkGetBufferDeviceAddress(d, &bdai);
    return 0;
}

static VkResult alloc_cbs(const struct game *g, uint32_t n, VkCommandBuffer *cbs) {
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g->vk.pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = n,
    };

    return vkAllocateCommandBuffers(g->vk.device, &cai, cbs);
}

static int begin_cb(VkCommandBuffer cb) {
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

    return gt_vk_ok(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer");
}

// Records one dispatch of groups x 256 invocations; with rounds > 0 it writes output slice slot
// (groups x 256 floats), so dispatches that may run at the same time never write the same bytes.
static void record_flops(const struct game *g, VkCommandBuffer cb, uint32_t groups, uint32_t rounds,
                         uint32_t slot) {
    const VkDeviceSize slice = (VkDeviceSize)groups * 256u * sizeof(float);
    struct flops_push push = {.address = g->out.address + slot * slice, .n = rounds, .x = 1.0f};

    if (rounds > 0 && (slot + 1u) * slice > g->out.size) {
        // A caller bug: never let the shader write past the buffer.
        push.n = 0;
        push.address = g->out.address;
    }

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g->pipeline);
    vkCmdPushConstants(cb, g->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cb, groups, 1, 1);
}

static int query_pool(const struct game *g, uint32_t count, VkQueryPool *qp) {
    VkQueryPoolCreateInfo qpci = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = count,
    };

    if (gt_vk_ok(vkCreateQueryPool(g->vk.device, &qpci, NULL, qp), "vkCreateQueryPool") != 0) {
        *qp = VK_NULL_HANDLE;
        return -1;
    }
    vkResetQueryPool(g->vk.device, *qp, 0, count);
    return 0;
}

// Waits for fence; on a failed wait the device is drained (or the process exits).
static int wait_fence(const struct game *g, VkFence fence) {
    VkResult r = vkWaitForFences(g->vk.device, 1, &fence, VK_TRUE, WAIT_NS);

    if (gt_vk_ok(r, "vkWaitForFences") != 0) {
        gt_vk_idle_or_exit(g->vk.device);
        return -1;
    }
    return 0;
}

// Submits cbs (count) with one submit each, or in one submit; fence on the last.
static int submit_cbs(const struct game *g, uint32_t q, VkCommandBuffer *cbs, uint32_t count,
                      int one, VkFence fence) {
    for (uint32_t i = 0; i < count; i++) {
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = one ? count : 1,
            .pCommandBuffers = &cbs[i],
        };
        int last = one || i + 1 == count;
        VkResult r = vkQueueSubmit(g->vk.queues[q], 1, &si, last ? fence : VK_NULL_HANDLE);

        if (gt_vk_ok(r, "vkQueueSubmit") != 0) {
            gt_vk_idle_or_exit(g->vk.device);
            return -1;
        }
        if (one) {
            break;
        }
    }
    return 0;
}

// ---- submit ----

// One pass of mode "each" (one = 0) or "one"; reports it unless report is 0 (warm-up).
static int submit_mode(struct game *g, VkCommandBuffer *cbs, uint32_t count, VkQueryPool qp,
                       VkFence fence, int one, int report) {
    const char *name = one ? "one" : "each";
    uint64_t *ts = calloc(2u * count, sizeof(*ts));
    double *gap = calloc(count, sizeof(*gap));
    char key[96];
    double t0, cpu_ms;
    uint32_t bad = 0;
    int rc = -1;

    if (ts == NULL || gap == NULL) {
        fprintf(stderr, "error: out of memory\n");
        goto out;
    }
    vkResetQueryPool(g->vk.device, qp, 0, 2u * count);
    if (gt_vk_ok(vkResetFences(g->vk.device, 1, &fence), "vkResetFences") != 0) {
        goto out;
    }
    t0 = gt_now_ms();
    if (submit_cbs(g, 0, cbs, count, one, fence) != 0) {
        goto out;
    }
    cpu_ms = gt_now_ms() - t0;
    if (wait_fence(g, fence) != 0) {
        goto out;
    }
    VkResult r = vkGetQueryPoolResults(g->vk.device, qp, 0, 2u * count, 2u * count * sizeof(*ts),
                                       ts, sizeof(*ts), VK_QUERY_RESULT_64_BIT);
    if (gt_vk_ok(r, "vkGetQueryPoolResults") != 0) {
        goto out;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (ts_delta_ns(g, ts[2u * i], ts[2u * i + 1u]) < 0) {
            bad++;
        }
        // The next start may come before this end (the GPU overlaps them): a negative gap.
        if (i + 1 < count) {
            gap[i] = ts_delta_ns(g, ts[2u * i + 1u], ts[2u * i + 2u]) / 1e3;
        }
    }
    // Batch time: first start to last end, divided by the count (not a per-buffer duration).
    double span_us = ts_delta_ns(g, ts[0], ts[2u * count - 1u]) / 1e3 / count;
    double g50 = quantile(gap, count - 1u, 0.5);
    double g90 = quantile(gap, count - 1u, 0.9);
    if (!report) {
        rc = 0;
        goto out;
    }
    snprintf(key, sizeof(key), "submit-%s", name);
    gt_check(key, bad == 0, "%u command buffers, %u with end before start", count, bad);
    snprintf(key, sizeof(key), "game_submit_%s_cpu_us", name);
    gt_bench(key, cpu_ms * 1e3 / count, "us");
    snprintf(key, sizeof(key), "game_submit_%s_gap_median_us", name);
    gt_bench(key, g50, "us");
    snprintf(key, sizeof(key), "game_submit_%s_gap_p90_us", name);
    gt_bench(key, g90, "us");
    snprintf(key, sizeof(key), "game_submit_%s_span_us", name);
    gt_bench(key, span_us, "us");
    printf("submit %s: %u command buffers, CPU %.2f us each, GPU gap median %.2f p90 %.2f us, "
           "batch time %.2f us per command buffer\n",
           name, count, cpu_ms * 1e3 / count, g50, g90, span_us);
    rc = 0;
out:
    free(ts);
    free(gap);
    return rc;
}

static int test_submit(struct game *g) {
    uint32_t count = g->opt.quick ? SUBMIT_COUNT_QUICK : SUBMIT_COUNT;
    VkCommandBuffer *cbs = calloc(count, sizeof(*cbs));
    VkQueryPool qp = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    int rc = -1;

    if (cbs == NULL) {
        return -1;
    }
    if (gt_vk_ok(alloc_cbs(g, count, cbs), "vkAllocateCommandBuffers") != 0) {
        free(cbs);
        return -1;
    }
    if (query_pool(g, 2u * count, &qp) != 0) {
        goto out;
    }
    if (gt_vk_ok(vkCreateFence(g->vk.device, &fci, NULL, &fence), "vkCreateFence") != 0) {
        fence = VK_NULL_HANDLE;
        goto out;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (begin_cb(cbs[i]) != 0) {
            goto out;
        }
        vkCmdWriteTimestamp(cbs[i], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 2u * i);
        record_flops(g, cbs[i], 1, 0, 0);
        vkCmdWriteTimestamp(cbs[i], VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 2u * i + 1u);
        if (gt_vk_ok(vkEndCommandBuffer(cbs[i]), "vkEndCommandBuffer") != 0) {
            goto out;
        }
    }
    // A warm-up pass of each mode first.
    for (int report = 0; report < 2; report++) {
        if (submit_mode(g, cbs, count, qp, fence, 0, report) != 0 ||
            submit_mode(g, cbs, count, qp, fence, 1, report) != 0) {
            goto out;
        }
    }
    rc = 0;
out:
    if (fence != VK_NULL_HANDLE) {
        vkDestroyFence(g->vk.device, fence, NULL);
    }
    if (qp != VK_NULL_HANDLE) {
        vkDestroyQueryPool(g->vk.device, qp, NULL);
    }
    vkFreeCommandBuffers(g->vk.device, g->vk.pool, count, cbs);
    free(cbs);
    return rc;
}

// ---- frames ----

// GPU time of the FRAME_SUBMITS jobs of one frame recorded into one command buffer, in ms.
static int frame_gpu_ms(struct game *g, double *ms) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkQueryPool qp = VK_NULL_HANDLE;
    uint64_t ts[2];
    int rc = -1;

    if (query_pool(g, 2, &qp) != 0) {
        return -1;
    }
    for (int pass = 0; pass < 2; pass++) {
        if (gt_vk_cmd_begin(&g->vk, &cb) != 0) {
            goto out;
        }
        vkResetQueryPool(g->vk.device, qp, 0, 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
        for (uint32_t k = 0; k < FRAME_SUBMITS; k++) {
            record_flops(g, cb, FRAME_GROUPS, FRAME_ROUNDS, k);
        }
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
        if (gt_vk_cmd_submit_wait(&g->vk, 0, cb) != 0) {
            goto out;
        }
    }
    VkResult r = vkGetQueryPoolResults(g->vk.device, qp, 0, 2, sizeof(ts), ts, sizeof(ts[0]),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (gt_vk_ok(r, "vkGetQueryPoolResults") != 0) {
        goto out;
    }
    *ms = ts_delta_ns(g, ts[0], ts[1]) / 1e6;
    rc = 0;
out:
    vkDestroyQueryPool(g->vk.device, qp, NULL);
    return rc;
}

static int test_frames(struct game *g) {
    const uint32_t ncb = FRAME_SUBMITS * FRAMES_IN_FLIGHT;
    uint32_t frames = g->opt.quick ? FRAMES_QUICK : FRAMES;
    VkCommandBuffer cbs[FRAME_SUBMITS * FRAMES_IN_FLIGHT];
    VkFence fences[FRAMES_IN_FLIGHT] = {VK_NULL_HANDLE};
    VkFenceCreateInfo fci = {
        .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
        .flags = VK_FENCE_CREATE_SIGNALED_BIT,
    };
    double *ft = calloc(frames + FRAMES_WARM, sizeof(*ft));
    double gpu_ms = 0, prev = 0;
    uint32_t done = 0, nft = 0;
    int rc = -1, cbs_ok = 0;

    if (ft == NULL) {
        return -1;
    }
    if (frame_gpu_ms(g, &gpu_ms) != 0) {
        free(ft);
        return -1;
    }
    if (gt_vk_ok(alloc_cbs(g, ncb, cbs), "vkAllocateCommandBuffers") != 0) {
        free(ft);
        return -1;
    }
    cbs_ok = 1;
    for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; i++) {
        if (gt_vk_ok(vkCreateFence(g->vk.device, &fci, NULL, &fences[i]), "vkCreateFence")) {
            fences[i] = VK_NULL_HANDLE;
            goto out;
        }
    }
    for (uint32_t i = 0; i < ncb; i++) {
        if (begin_cb(cbs[i]) != 0) {
            goto out;
        }
        record_flops(g, cbs[i], FRAME_GROUPS, FRAME_ROUNDS, i);
        if (gt_vk_ok(vkEndCommandBuffer(cbs[i]), "vkEndCommandBuffer") != 0) {
            goto out;
        }
    }
    for (uint32_t f = 0; f < frames + FRAMES_WARM; f++) {
        uint32_t slot = f % FRAMES_IN_FLIGHT;
        double now;

        if (wait_fence(g, fences[slot]) != 0) {
            goto out;
        }
        now = gt_now_ms();
        if (f > FRAMES_WARM) {
            ft[nft++] = now - prev;
        }
        prev = now;
        if (gt_vk_ok(vkResetFences(g->vk.device, 1, &fences[slot]), "vkResetFences") != 0) {
            goto out;
        }
        if (submit_cbs(g, 0, &cbs[slot * FRAME_SUBMITS], FRAME_SUBMITS, 0, fences[slot]) != 0) {
            goto out;
        }
        done++;
    }
    if (gt_vk_ok(vkWaitForFences(g->vk.device, FRAMES_IN_FLIGHT, fences, VK_TRUE, WAIT_NS),
                 "vkWaitForFences") != 0) {
        gt_vk_idle_or_exit(g->vk.device);
        goto out;
    }
    double sum = 0;
    for (uint32_t i = 0; i < nft; i++) {
        sum += ft[i];
    }
    double mean = nft ? sum / nft : 0;
    double med = quantile(ft, nft, 0.5);
    double p99 = quantile(ft, nft, 0.99);
    gt_check("frames", done == frames + FRAMES_WARM, "%u of %u frames", done, frames + FRAMES_WARM);
    gt_bench("game_frames_fps", mean > 0 ? 1e3 / mean : 0, "fps");
    gt_bench("game_frames_median_ms", med, "ms");
    gt_bench("game_frames_p99_ms", p99, "ms");
    gt_bench("game_frames_gpu_ms", gpu_ms, "ms");
    gt_bench("game_frames_efficiency", med > 0 ? gpu_ms / med : 0, "ratio");
    printf("frames: %u submits per frame, %u in flight: %.1f fps, frame median %.3f p99 %.3f ms, "
           "GPU work %.3f ms per frame (efficiency %.2f)\n",
           FRAME_SUBMITS, FRAMES_IN_FLIGHT, mean > 0 ? 1e3 / mean : 0, med, p99, gpu_ms,
           med > 0 ? gpu_ms / med : 0);
    rc = 0;
out:
    if (rc != 0) {
        gt_vk_idle_or_exit(g->vk.device);
    }
    for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; i++) {
        if (fences[i] != VK_NULL_HANDLE) {
            vkDestroyFence(g->vk.device, fences[i], NULL);
        }
    }
    if (cbs_ok) {
        vkFreeCommandBuffers(g->vk.device, g->vk.pool, ncb, cbs);
    }
    free(ft);
    return rc;
}

// ---- objects ----

enum obj_kind {
    O_FENCE,
    O_SEMAPHORE,
    O_TIMELINE,
    O_EVENT,
    O_QUERY_POOL,
    O_COMMAND_POOL,
    O_DESCRIPTOR_POOL,
    O_BUFFER,
    O_MEM_64K,
    O_MEM_1M,
    O_MEM_16M,
    O_MEM_256M,
    O_HOST_1M,
    O_IMAGE_1K,
    O_PIPELINE,
    O_COUNT,
};

static const char *const obj_names[O_COUNT] = {
    "fence",       "semaphore",  "timeline_semaphore",
    "event",       "query_pool", "cmd_pool",
    "desc_pool",   "buffer",     "mem_64k",
    "mem_1m",      "mem_16m",    "mem_256m",
    "host_mem_1m", "image_1k",   "compute_pipeline",
};

struct obj {
    uint64_t h1;
    uint64_t h2;
};

static int mem_alloc(const struct game *g, VkDeviceSize size, VkMemoryPropertyFlags want,
                     VkDeviceMemory *mem) {
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = size,
        .memoryTypeIndex = gt_vk_memory_type(&g->vk, UINT32_MAX, want),
    };

    if (mai.memoryTypeIndex == GT_VK_NO_MEMORY_TYPE) {
        return -1;
    }
    return gt_vk_ok(vkAllocateMemory(g->vk.device, &mai, NULL, mem), "vkAllocateMemory");
}

static int image_create(const struct game *g, struct obj *o) {
    VkDevice d = g->vk.device;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkMemoryRequirements req;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {1024, 1024, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};

    if (gt_vk_ok(vkCreateImage(d, &ici, NULL, &img), "vkCreateImage") != 0) {
        return -1;
    }
    vkGetImageMemoryRequirements(d, img, &req);
    mai.allocationSize = req.size;
    mai.memoryTypeIndex =
        gt_vk_memory_type(&g->vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == GT_VK_NO_MEMORY_TYPE ||
        gt_vk_ok(vkAllocateMemory(d, &mai, NULL, &mem), "vkAllocateMemory") != 0) {
        vkDestroyImage(d, img, NULL);
        return -1;
    }
    if (gt_vk_ok(vkBindImageMemory(d, img, mem, 0), "vkBindImageMemory") != 0) {
        vkFreeMemory(d, mem, NULL);
        vkDestroyImage(d, img, NULL);
        return -1;
    }
    o->h1 = (uint64_t)(uintptr_t)img;
    o->h2 = (uint64_t)(uintptr_t)mem;
    return 0;
}

static int pipeline_create(const struct game *g, struct obj *o) {
    VkShaderModule module;
    VkPipeline p;
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage =
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .pName = "main",
            },
        .layout = g->layout,
    };

    if (gt_vk_shader(&g->vk, vk_flops_spv, sizeof(vk_flops_spv), &module) != 0) {
        return -1;
    }
    cpci.stage.module = module;
    VkResult r = vkCreateComputePipelines(g->vk.device, VK_NULL_HANDLE, 1, &cpci, NULL, &p);
    vkDestroyShaderModule(g->vk.device, module, NULL);
    if (gt_vk_ok(r, "vkCreateComputePipelines") != 0) {
        return -1;
    }
    o->h1 = (uint64_t)(uintptr_t)p;
    return 0;
}

// Creates one object of kind k into o. Returns 0 on success.
static int obj_create(const struct game *g, enum obj_kind k, struct obj *o) {
    VkDevice d = g->vk.device;
    const VkMemoryPropertyFlags host =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkResult r = VK_ERROR_UNKNOWN;

    memset(o, 0, sizeof(*o));
    switch (k) {
    case O_FENCE: {
        VkFenceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence h = VK_NULL_HANDLE;
        r = vkCreateFence(d, &ci, NULL, &h);
        if (r == VK_SUCCESS) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        break;
    }
    case O_SEMAPHORE:
    case O_TIMELINE: {
        VkSemaphoreTypeCreateInfo ti = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        };
        VkSemaphoreCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = k == O_TIMELINE ? &ti : NULL,
        };
        VkSemaphore h = VK_NULL_HANDLE;
        r = vkCreateSemaphore(d, &ci, NULL, &h);
        if (r == VK_SUCCESS) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        break;
    }
    case O_EVENT: {
        VkEventCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
        VkEvent h = VK_NULL_HANDLE;
        r = vkCreateEvent(d, &ci, NULL, &h);
        if (r == VK_SUCCESS) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        break;
    }
    case O_QUERY_POOL: {
        VkQueryPoolCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
            .queryType = VK_QUERY_TYPE_TIMESTAMP,
            .queryCount = 64,
        };
        VkQueryPool h = VK_NULL_HANDLE;
        r = vkCreateQueryPool(d, &ci, NULL, &h);
        if (r == VK_SUCCESS) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        break;
    }
    case O_COMMAND_POOL: {
        VkCommandPoolCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = g->vk.queue_family,
        };
        VkCommandPool h = VK_NULL_HANDLE;
        r = vkCreateCommandPool(d, &ci, NULL, &h);
        if (r == VK_SUCCESS) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        break;
    }
    case O_DESCRIPTOR_POOL: {
        VkDescriptorPoolSize size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256};
        VkDescriptorPoolCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 64,
            .poolSizeCount = 1,
            .pPoolSizes = &size,
        };
        VkDescriptorPool h = VK_NULL_HANDLE;
        r = vkCreateDescriptorPool(d, &ci, NULL, &h);
        if (r == VK_SUCCESS) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        break;
    }
    case O_BUFFER: {
        VkBufferCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = MIB,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        VkBuffer h = VK_NULL_HANDLE;
        r = vkCreateBuffer(d, &ci, NULL, &h);
        if (r == VK_SUCCESS) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        break;
    }
    case O_MEM_64K:
    case O_MEM_1M:
    case O_MEM_16M:
    case O_MEM_256M:
    case O_HOST_1M: {
        static const VkDeviceSize sizes[] = {64 * 1024, MIB, 16 * MIB, 256 * MIB, MIB};
        VkDeviceMemory h = VK_NULL_HANDLE;
        int rc = mem_alloc(g, sizes[k - O_MEM_64K],
                           k == O_HOST_1M ? host : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &h);
        if (rc == 0) {
            o->h1 = (uint64_t)(uintptr_t)h;
        }
        return rc;
    }
    case O_IMAGE_1K:
        return image_create(g, o);
    case O_PIPELINE:
        return pipeline_create(g, o);
    case O_COUNT:
        break;
    }
    return gt_vk_ok(r, obj_names[k]);
}

static void obj_destroy(const struct game *g, enum obj_kind k, struct obj *o) {
    VkDevice d = g->vk.device;

    switch (k) {
    case O_FENCE:
        vkDestroyFence(d, (VkFence)(uintptr_t)o->h1, NULL);
        break;
    case O_SEMAPHORE:
    case O_TIMELINE:
        vkDestroySemaphore(d, (VkSemaphore)(uintptr_t)o->h1, NULL);
        break;
    case O_EVENT:
        vkDestroyEvent(d, (VkEvent)(uintptr_t)o->h1, NULL);
        break;
    case O_QUERY_POOL:
        vkDestroyQueryPool(d, (VkQueryPool)(uintptr_t)o->h1, NULL);
        break;
    case O_COMMAND_POOL:
        vkDestroyCommandPool(d, (VkCommandPool)(uintptr_t)o->h1, NULL);
        break;
    case O_DESCRIPTOR_POOL:
        vkDestroyDescriptorPool(d, (VkDescriptorPool)(uintptr_t)o->h1, NULL);
        break;
    case O_BUFFER:
        vkDestroyBuffer(d, (VkBuffer)(uintptr_t)o->h1, NULL);
        break;
    case O_MEM_64K:
    case O_MEM_1M:
    case O_MEM_16M:
    case O_MEM_256M:
    case O_HOST_1M:
        vkFreeMemory(d, (VkDeviceMemory)(uintptr_t)o->h1, NULL);
        break;
    case O_IMAGE_1K:
        vkDestroyImage(d, (VkImage)(uintptr_t)o->h1, NULL);
        vkFreeMemory(d, (VkDeviceMemory)(uintptr_t)o->h2, NULL);
        break;
    case O_PIPELINE:
        vkDestroyPipeline(d, (VkPipeline)(uintptr_t)o->h1, NULL);
        break;
    case O_COUNT:
        break;
    }
}

static int test_objects(struct game *g) {
    uint32_t reps = g->opt.quick ? OBJ_REPS_QUICK : OBJ_REPS;
    double *cr = calloc(reps, sizeof(*cr));
    double *de = calloc(reps, sizeof(*de));
    uint32_t failed = 0, made = 0;
    char key[96];

    if (cr == NULL || de == NULL) {
        free(cr);
        free(de);
        return -1;
    }
    for (int k = 0; k < O_COUNT; k++) {
        // 256 MiB allocations are slow on some drivers: a tenth of the repetitions.
        uint32_t n = k == O_MEM_256M ? (reps + 9u) / 10u : reps;
        uint32_t got = 0;

        for (uint32_t i = 0; i < n; i++) {
            struct obj o;
            double t0 = gt_now_ms();

            if (obj_create(g, (enum obj_kind)k, &o) != 0) {
                failed++;
                break;
            }
            double t1 = gt_now_ms();
            obj_destroy(g, (enum obj_kind)k, &o);
            double t2 = gt_now_ms();
            cr[got] = (t1 - t0) * 1e3;
            de[got] = (t2 - t1) * 1e3;
            got++;
        }
        made += got;
        if (got == 0) {
            continue;
        }
        double c50 = quantile(cr, got, 0.5);
        double d50 = quantile(de, got, 0.5);
        snprintf(key, sizeof(key), "game_obj_%s_create_us", obj_names[k]);
        gt_bench(key, c50, "us");
        snprintf(key, sizeof(key), "game_obj_%s_destroy_us", obj_names[k]);
        gt_bench(key, d50, "us");
        printf("objects: %-18s create %10.1f us  destroy %10.1f us  (median of %u)\n", obj_names[k],
               c50, d50, got);
    }
    gt_check("objects", failed == 0, "%u objects made, %u kinds failed", made, failed);
    free(cr);
    free(de);
    return 0;
}

// ---- vram ----

// Fills the first half of a with value and waits for it; then copies the first half onto the
// second half between time stamps 0 and 1, and copies CHECK_BYTES of the end into host buffer h.
static int vram_round(struct game *g, struct dbuf *a, uint32_t value, VkQueryPool qp,
                      struct gt_vk_buffer *h, double *gbs) {
    VkCommandBuffer cb;
    VkDeviceSize half = a->size / 2;
    VkBufferCopy cp = {.srcOffset = 0, .dstOffset = half, .size = half};
    VkBufferCopy back = {.srcOffset = a->size - CHECK_BYTES, .dstOffset = 0, .size = CHECK_BYTES};
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };
    VkMemoryBarrier to_host = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    uint64_t ts[2];

    // The fill finishes before the timed submission, so the time stamps see only the copy.
    if (gt_vk_cmd_begin(&g->vk, &cb) != 0) {
        return -1;
    }
    vkCmdFillBuffer(cb, a->buffer, 0, half, value);
    if (gt_vk_cmd_submit_wait(&g->vk, 0, cb) != 0) {
        return -1;
    }
    vkResetQueryPool(g->vk.device, qp, 0, 2);
    if (gt_vk_cmd_begin(&g->vk, &cb) != 0) {
        return -1;
    }
    // Makes the fill of the earlier submission visible to the copy.
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                         &mb, 0, NULL, 0, NULL);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
    vkCmdCopyBuffer(cb, a->buffer, a->buffer, 1, &cp);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                         &mb, 0, NULL, 0, NULL);
    vkCmdCopyBuffer(cb, a->buffer, h->buffer, 1, &back);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                         &to_host, 0, NULL, 0, NULL);
    if (gt_vk_cmd_submit_wait(&g->vk, 0, cb) != 0) {
        return -1;
    }
    VkResult r = vkGetQueryPoolResults(g->vk.device, qp, 0, 2, sizeof(ts), ts, sizeof(ts[0]),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (gt_vk_ok(r, "vkGetQueryPoolResults") != 0) {
        return -1;
    }
    double ns = ts_delta_ns(g, ts[0], ts[1]);
    // A copy reads and writes half the chunk.
    *gbs = ns > 0 ? 2.0 * (double)half / ns : 0;
    const uint32_t *w = h->map;
    for (uint32_t i = 0; i < CHECK_BYTES / 4; i++) {
        if (w[i] != value) {
            return 1;
        }
    }
    return 0;
}

static int test_vram(struct game *g) {
    struct dbuf chunks[VRAM_MAX_CHUNKS];
    double gbs[VRAM_MAX_CHUNKS], sorted[VRAM_MAX_CHUNKS];
    struct gt_vk_buffer h;
    VkQueryPool qp = VK_NULL_HANDLE;
    VkDeviceSize heap = 0;
    uint32_t n = 0, want, bad = 0, errors = 0, stop_chunk = 0, mt, nslow = 0;
    int stop_pass = -1, slow_idx = -1;
    double t_start = gt_now_ms();
    const VkMemoryPropertyFlags hostf =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    int rc = -1;

    // The heap of the memory type the chunks are allocated from (dbuf_create's choice).
    mt = gt_vk_memory_type(&g->vk, UINT32_MAX, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == GT_VK_NO_MEMORY_TYPE) {
        gt_skip("vram: no device-local memory type");
        return 0;
    }
    heap = g->vk.memory.memoryHeaps[g->vk.memory.memoryTypes[mt].heapIndex].size;
    want = (uint32_t)(heap / 100u * VRAM_HEAP_PERCENT / (VRAM_CHUNK_MIB * MIB));
    if (want > VRAM_MAX_CHUNKS) {
        want = VRAM_MAX_CHUNKS;
    }
    if (g->opt.quick && want > 4) {
        want = 4;
    }
    if (want == 0) {
        gt_skip("vram: the device-local heap is smaller than one chunk");
        return 0;
    }
    if (gt_vk_buffer_create(&g->vk, CHECK_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, hostf, &h)) {
        return -1;
    }
    if (query_pool(g, 2, &qp) != 0) {
        goto out;
    }
    while (n < want && dbuf_create(g, (VkDeviceSize)VRAM_CHUNK_MIB * MIB, 1, &chunks[n]) == 0) {
        n++;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < n; i++) {
            int r =
                vram_round(g, &chunks[i], 0x5a000000u + i * 2u + (uint32_t)pass, qp, &h, &gbs[i]);

            if (r < 0) {
                errors++;
                stop_chunk = i;
                stop_pass = pass;
                goto report;
            }
            bad += pass == 1 && r > 0;
        }
    }
report:;
    // Rates exist only when both passes measured every chunk (gbs holds the second pass).
    int complete = errors == 0 && n == want;
    double med = 0, top = 0;
    if (complete) {
        memcpy(sorted, gbs, n * sizeof(*gbs));
        med = quantile(sorted, n, 0.5);
        top = sorted[n - 1];
    }
    // A chunk is slow below half the fastest one, so a slowdown of most chunks still shows.
    for (uint32_t i = 0; i < n && complete; i++) {
        if (g->opt.verbose) {
            fprintf(stderr, "vram: chunk %u %.1f GB/s\n", i, gbs[i]);
        }
        if (gbs[i] < top / 2) {
            nslow++;
            if (slow_idx < 0) {
                slow_idx = (int)i;
            }
        }
    }
    if (stop_pass >= 0) {
        // A first touch of fresh memory can be slow; say where and after how long it stopped.
        fprintf(stderr, "vram: stopped at chunk %u (%u MiB) of pass %d, %.0f ms after the start\n",
                stop_chunk, stop_chunk * VRAM_CHUNK_MIB, stop_pass + 1, gt_now_ms() - t_start);
    }
    gt_check("vram", errors == 0 && bad == 0 && n == want,
             "%u of %u chunks of %u MiB (heap %llu MiB), %u with wrong data", n, want,
             VRAM_CHUNK_MIB, (unsigned long long)(heap / MIB), bad);
    if (complete) {
        // Chunks are numbered in allocation order; where the driver placed them is not known,
        // so the index times the chunk size is only a rough position in the heap.
        gt_bench("game_vram_chunks", n, "count");
        gt_bench("game_vram_min_gbs", sorted[0], "GB/s");
        gt_bench("game_vram_median_gbs", med, "GB/s");
        gt_bench("game_vram_max_gbs", top, "GB/s");
        gt_bench("game_vram_slow_chunks", nslow, "count");
        gt_bench("game_vram_first_slow_chunk", slow_idx, "index");
        printf("vram: %u chunks of %u MiB: copy %.1f / %.1f / %.1f GB/s (min/median/max); "
               "%u below half the fastest, the first is chunk %d of the allocation order\n",
               n, VRAM_CHUNK_MIB, sorted[0], med, top, nslow, slow_idx);
    }
    rc = 0;
out:
    for (uint32_t i = 0; i < n; i++) {
        dbuf_destroy(g, &chunks[i]);
    }
    if (qp != VK_NULL_HANDLE) {
        vkDestroyQueryPool(g->vk.device, qp, NULL);
    }
    gt_vk_buffer_destroy(&g->vk, &h);
    return rc;
}

// ---- overlap ----

// A queue with a command pool of its family. Every data step of an overlap pair (fill, clear,
// copy, readback) runs on the pair's copy queue, on buffers of that pair only, so submission order
// on that one queue and overlap_acquire order them; the compute work on queue 0 touches none of
// them.
struct oqueue {
    VkQueue queue;
    VkCommandPool pool;
};

// Makes the transfers of earlier submissions on the same queue visible to the transfers that
// follow (read after write and write after write).
static void overlap_acquire(VkCommandBuffer cb) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
    };

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1,
                         &mb, 0, NULL, 0, NULL);
}

static int overlap_submit(const struct game *g, VkQueue q, VkCommandBuffer cb, VkFence fence) {
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    VkResult r = vkQueueSubmit(q, 1, &si, fence);

    if (gt_vk_ok(r, "vkQueueSubmit") != 0) {
        gt_vk_idle_or_exit(g->vk.device);
        return -1;
    }
    return 0;
}

// Fills buf with value on oq, or (check) copies its last CHECK_BYTES into h and returns 1 unless
// every word there equals value.
static int overlap_data(struct game *g, const struct oqueue *oq, const struct dbuf *buf,
                        uint32_t value, int check, struct gt_vk_buffer *h) {
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = oq->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkBufferCopy back = {.srcOffset = buf->size - CHECK_BYTES, .size = CHECK_BYTES};
    VkMemoryBarrier to_host = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkResult r;
    int rc = -1;

    if (gt_vk_ok(vkAllocateCommandBuffers(g->vk.device, &cai, &cb), "vkAllocateCommandBuffers") !=
        0) {
        return -1;
    }
    if (begin_cb(cb) != 0) {
        goto out;
    }
    overlap_acquire(cb);
    if (check) {
        vkCmdCopyBuffer(cb, buf->buffer, h->buffer, 1, &back);
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                             &to_host, 0, NULL, 0, NULL);
    } else {
        vkCmdFillBuffer(cb, buf->buffer, 0, VK_WHOLE_SIZE, value);
    }
    if (gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer") != 0) {
        goto out;
    }
    if (gt_vk_ok(vkCreateFence(g->vk.device, &fci, NULL, &fence), "vkCreateFence") != 0) {
        fence = VK_NULL_HANDLE;
        goto out;
    }
    if (overlap_submit(g, oq->queue, cb, fence) != 0) {
        goto out;
    }
    r = vkWaitForFences(g->vk.device, 1, &fence, VK_TRUE, WAIT_NS);
    if (gt_vk_ok(r, "vkWaitForFences") != 0) {
        gt_vk_idle_or_exit(g->vk.device);
        goto out;
    }
    rc = 0;
    if (check) {
        const uint32_t *w = h->map;

        for (uint32_t i = 0; i < CHECK_BYTES / 4; i++) {
            if (w[i] != value) {
                rc = 1;
                break;
            }
        }
    }
out:
    if (fence != VK_NULL_HANDLE) {
        vkDestroyFence(g->vk.device, fence, NULL);
    }
    vkFreeCommandBuffers(g->vk.device, oq->pool, 1, &cb);
    return rc;
}

// Runs comp on queue 0 and/or copy on queue cq; wall time in ms.
static int overlap_run(const struct game *g, VkCommandBuffer comp, VkQueue cq, VkCommandBuffer copy,
                       int use_comp, int use_copy, VkFence *fences, double *ms) {
    VkFence list[2];
    uint32_t nf = 0;
    double t0;

    if (gt_vk_ok(vkResetFences(g->vk.device, 2, fences), "vkResetFences") != 0) {
        return -1;
    }
    t0 = gt_now_ms();
    if (use_comp) {
        if (overlap_submit(g, g->vk.queues[0], comp, fences[0]) != 0) {
            return -1;
        }
        list[nf++] = fences[0];
    }
    if (use_copy) {
        if (overlap_submit(g, cq, copy, fences[1]) != 0) {
            return -1;
        }
        list[nf++] = fences[1];
    }
    VkResult r = vkWaitForFences(g->vk.device, nf, list, VK_TRUE, WAIT_NS);
    if (gt_vk_ok(r, "vkWaitForFences") != 0) {
        gt_vk_idle_or_exit(g->vk.device);
        return -1;
    }
    *ms = gt_now_ms() - t0;
    return 0;
}

static int record_copy(VkCommandBuffer cb, const struct dbuf *src, const struct dbuf *dst) {
    VkBufferCopy cp = {.size = src->size};

    if (begin_cb(cb) != 0) {
        return -1;
    }
    overlap_acquire(cb);
    vkCmdCopyBuffer(cb, src->buffer, dst->buffer, 1, &cp);
    return gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer");
}

// Wall-clock speedup of compute and copy submitted together over the two alone, best of three
// rounds each after a warm-up; name is "same" (copy on a second queue of the compute family) or
// "ce" (copy on the transfer-only family). It shows that the work overlapped, not which engines
// ran it. The pair's own dst is cleared first and must hold the source pattern afterwards.
static int overlap_pair(struct game *g, const char *name, VkCommandBuffer comp,
                        const struct oqueue *oq, VkFence *fences) {
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = oq->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    const VkDeviceSize size = (VkDeviceSize)OVERLAP_COPY_MIB * MIB;
    const VkMemoryPropertyFlags hostf =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    double alone_c = 1e30, alone_x = 1e30, both = 1e30, ms;
    struct dbuf src = {0}, dst = {0};
    struct gt_vk_buffer h = {0};
    VkCommandBuffer copy = VK_NULL_HANDLE;
    char key[96];
    int rc = -1, h_ok = 0, data;

    // Only this pair's queue family uses src, dst and h, so they need no ownership transfer.
    if (dbuf_create(g, size, 0, &src) != 0 || dbuf_create(g, size, 0, &dst) != 0) {
        goto out;
    }
    if (gt_vk_buffer_create(&g->vk, CHECK_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, hostf, &h)) {
        goto out;
    }
    h_ok = 1;
    if (gt_vk_ok(vkAllocateCommandBuffers(g->vk.device, &cai, &copy), "vkAllocateCommandBuffers") !=
        0) {
        copy = VK_NULL_HANDLE;
        goto out;
    }
    if (record_copy(copy, &src, &dst) != 0 ||
        overlap_data(g, oq, &src, OVERLAP_PATTERN, 0, &h) != 0 ||
        overlap_data(g, oq, &dst, 0, 0, &h) != 0) {
        goto out;
    }
    for (int round = 0; round < 4; round++) {
        if (overlap_run(g, comp, oq->queue, copy, 1, 0, fences, &ms) != 0) {
            goto out;
        }
        alone_c = round && ms < alone_c ? ms : alone_c;
        if (overlap_run(g, comp, oq->queue, copy, 0, 1, fences, &ms) != 0) {
            goto out;
        }
        alone_x = round && ms < alone_x ? ms : alone_x;
        if (overlap_run(g, comp, oq->queue, copy, 1, 1, fences, &ms) != 0) {
            goto out;
        }
        both = round && ms < both ? ms : both;
    }
    data = overlap_data(g, oq, &dst, OVERLAP_PATTERN, 1, &h);
    if (data < 0) {
        goto out;
    }
    snprintf(key, sizeof(key), "overlap-%s", name);
    gt_check(key, data == 0, "compute %.2f ms, copy %.2f ms, both %.2f ms, copied data %s", alone_c,
             alone_x, both, data == 0 ? "right" : "wrong");
    snprintf(key, sizeof(key), "game_overlap_%s_compute_ms", name);
    gt_bench(key, alone_c, "ms");
    snprintf(key, sizeof(key), "game_overlap_%s_copy_ms", name);
    gt_bench(key, alone_x, "ms");
    snprintf(key, sizeof(key), "game_overlap_%s_both_ms", name);
    gt_bench(key, both, "ms");
    snprintf(key, sizeof(key), "game_overlap_%s_ratio", name);
    gt_bench(key, (alone_c + alone_x) / both, "ratio");
    printf("overlap %s: compute %.2f ms, copy %.2f ms, both at once %.2f ms "
           "(wall-clock speedup %.2f)\n",
           name, alone_c, alone_x, both, (alone_c + alone_x) / both);
    rc = 0;
out:
    if (rc != 0) {
        gt_vk_idle_or_exit(g->vk.device);
    }
    if (copy != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(g->vk.device, oq->pool, 1, &copy);
    }
    if (h_ok) {
        gt_vk_buffer_destroy(&g->vk, &h);
    }
    dbuf_destroy(g, &src);
    dbuf_destroy(g, &dst);
    return rc;
}

static int test_overlap(struct game *g) {
    VkCommandBuffer comp;
    VkFence fences[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    int rc = -1, comp_ok = 0;

    if (g->vk.queue_count < 2 && g->vk.xfer_queue == VK_NULL_HANDLE) {
        gt_skip("overlap: no second queue and no transfer-only queue family");
        return 0;
    }
    if (gt_vk_ok(alloc_cbs(g, 1, &comp), "vkAllocateCommandBuffers") != 0) {
        goto out;
    }
    comp_ok = 1;
    for (int i = 0; i < 2; i++) {
        if (gt_vk_ok(vkCreateFence(g->vk.device, &fci, NULL, &fences[i]), "vkCreateFence")) {
            fences[i] = VK_NULL_HANDLE;
            goto out;
        }
    }
    if (begin_cb(comp) != 0) {
        goto out;
    }
    record_flops(g, comp, OVERLAP_GROUPS, OVERLAP_ROUNDS, 0);
    if (gt_vk_ok(vkEndCommandBuffer(comp), "vkEndCommandBuffer") != 0) {
        goto out;
    }
    if (g->vk.queue_count >= 2) {
        struct oqueue oq = {.queue = g->vk.queues[1], .pool = g->vk.pool};

        if (overlap_pair(g, "same", comp, &oq, fences) != 0) {
            goto out;
        }
    } else {
        gt_skip("overlap same: the compute family has one queue");
    }
    if (g->vk.xfer_queue != VK_NULL_HANDLE) {
        struct oqueue oq = {.queue = g->vk.xfer_queue, .pool = g->vk.xfer_pool};

        if (overlap_pair(g, "ce", comp, &oq, fences) != 0) {
            goto out;
        }
    } else {
        gt_skip("overlap ce: no transfer-only queue family");
    }
    rc = 0;
out:
    if (rc != 0) {
        gt_vk_idle_or_exit(g->vk.device);
    }
    for (int i = 0; i < 2; i++) {
        if (fences[i] != VK_NULL_HANDLE) {
            vkDestroyFence(g->vk.device, fences[i], NULL);
        }
    }
    if (comp_ok) {
        vkFreeCommandBuffers(g->vk.device, g->vk.pool, 1, &comp);
    }
    return rc;
}

// ---- setup ----

static void game_fini(struct game *g) {
    if (g->vk.device != VK_NULL_HANDLE) {
        gt_vk_idle_or_exit(g->vk.device);
        dbuf_destroy(g, &g->out);
        if (g->pipeline != VK_NULL_HANDLE) {
            vkDestroyPipeline(g->vk.device, g->pipeline, NULL);
        }
        if (g->layout != VK_NULL_HANDLE) {
            vkDestroyPipelineLayout(g->vk.device, g->layout, NULL);
        }
    }
    gt_vk_fini(&g->vk);
}

// Returns 0, -1 on an error or GT_EXIT_SKIP.
static int game_init(struct game *g) {
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .bufferDeviceAddress = VK_TRUE,
        .hostQueryReset = VK_TRUE,
        .timelineSemaphore = VK_TRUE,
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &f12,
    };
    const struct gt_vk_config cfg = {
        .app_name = "vk_game",
        .queue_count = 2,
        .features_next = &features,
        .transfer_queue = 1,
    };
    VkPushConstantRange range = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .size = sizeof(struct flops_push),
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    struct obj o;
    int rc = gt_vk_init(&g->vk, &cfg);

    if (rc != 0) {
        return rc;
    }
    g->ts_ns = (double)g->vk.properties.limits.timestampPeriod;
    {
        uint32_t count = 0;
        VkQueueFamilyProperties *fam = gt_vk_families(g->vk.physical, &count);
        uint32_t bits = fam != NULL && g->vk.queue_family < count
                            ? fam[g->vk.queue_family].timestampValidBits
                            : 0;

        free(fam);
        if (bits == 0) {
            game_fini(g);
            return gt_skip("the queue family has no time stamps");
        }
        g->ts_mask = bits >= 64 ? UINT64_MAX : (1ull << bits) - 1;
    }
    if (gt_vk_ok(vkCreatePipelineLayout(g->vk.device, &lci, NULL, &g->layout),
                 "vkCreatePipelineLayout") != 0) {
        g->layout = VK_NULL_HANDLE;
        goto fail;
    }
    if (pipeline_create(g, &o) != 0) {
        goto fail;
    }
    g->pipeline = (VkPipeline)(uintptr_t)o.h1;
    if (dbuf_create(g, (VkDeviceSize)OVERLAP_GROUPS * 256u * sizeof(float), 0, &g->out) != 0) {
        goto fail;
    }
    return 0;
fail:
    game_fini(g);
    return -1;
}

static int parse_tests(const char *s, unsigned int *out) {
    static const struct {
        const char *name;
        unsigned int bit;
    } names[] = {
        {"submit", T_SUBMIT}, {"frames", T_FRAMES},   {"objects", T_OBJECTS},
        {"vram", T_VRAM},     {"overlap", T_OVERLAP}, {"all", T_ALL},
    };
    char buf[128];
    char *save = NULL;

    if (strlen(s) >= sizeof(buf)) {
        return -1;
    }
    strcpy(buf, s);
    *out = 0;
    for (char *t = strtok_r(buf, ",", &save); t != NULL; t = strtok_r(NULL, ",", &save)) {
        unsigned int bit = 0;

        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (strcmp(t, names[i].name) == 0) {
                bit = names[i].bit;
            }
        }
        if (bit == 0) {
            return -1;
        }
        *out |= bit;
    }
    return *out ? 0 : -1;
}

static void usage(FILE *f) {
    fprintf(f, "usage: vk_game [-t submit,frames,objects,vram,overlap|all] [-q] [-v] [-B FILE]\n");
}

int main(int argc, char **argv) {
    struct game g;
    int opt, rc;

    memset(&g, 0, sizeof(g));
    g.opt.tests = T_ALL;
    while ((opt = getopt(argc, argv, "t:qvB:h")) != -1) {
        switch (opt) {
        case 't':
            if (parse_tests(optarg, &g.opt.tests) != 0) {
                usage(stderr);
                return GT_EXIT_ERROR;
            }
            break;
        case 'q':
            g.opt.quick = 1;
            break;
        case 'v':
            g.opt.verbose = 1;
            break;
        case 'B':
            g.opt.bench = optarg;
            break;
        case 'h':
            usage(stdout);
            return GT_EXIT_PASS;
        default:
            usage(stderr);
            return GT_EXIT_ERROR;
        }
    }
    if (gt_bench_open(g.opt.bench) != 0) {
        return GT_EXIT_ERROR;
    }
    rc = game_init(&g);
    if (rc != 0) {
        gt_bench_close();
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    printf("DEVICE %s\n", g.vk.properties.deviceName);
    if ((g.opt.tests & T_SUBMIT) && test_submit(&g) != 0) {
        gt_check("submit", 0, "setup or submission failed");
    }
    if ((g.opt.tests & T_FRAMES) && test_frames(&g) != 0) {
        gt_check("frames", 0, "setup or submission failed");
    }
    if ((g.opt.tests & T_OBJECTS) && test_objects(&g) != 0) {
        gt_check("objects", 0, "setup failed");
    }
    if ((g.opt.tests & T_VRAM) && test_vram(&g) != 0) {
        gt_check("vram", 0, "setup failed");
    }
    if ((g.opt.tests & T_OVERLAP) && test_overlap(&g) != 0) {
        gt_check("overlap", 0, "setup failed");
    }
    game_fini(&g);
    return gt_exit_code();
}
