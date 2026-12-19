// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_lat.c - round trip of one tiny Vulkan job, submitted and waited for again and again.
//
// Each round records a tiny job (once only for "same"), submits it with a fence and waits:
//   wait  the CPU sleeps in vkWaitForFences until the interrupt
//   poll  the CPU spins on vkGetFenceStatus (reads the fence in memory, no interrupt needed)
// Job kinds:
//   fill  vkCmdFillBuffer of 4 bytes with the round number
//   copy  the CPU writes the round number, vkCmdCopyBuffer moves 4 KiB onto word 0
//   disp  one compute workgroup of vk_flops.comp with n = 0 (writes nothing)
//   nop   an empty command buffer
//   sem   two fills in two submits joined by a binary semaphore; the second one writes word 0
//   same  disp without recording the command buffer again
// fill, copy and sem leave the round number in word 0 of a host-visible buffer, which is
// checked after every round. The first 0.5 s of each mode is warm-up and not sampled.
//
// Usage: vk_lat [-m wait|poll|both] [-j JOB] [-s SECONDS] [-c COUNT] [-v] [-B FILE] [-h]
//   -m MODE     wait, poll or both (default both)
//   -j JOB      fill, copy, disp, nop, sem or same (default fill)
//   -s SECONDS  measured time per mode after the warm-up (default 1; the research tool used 5)
//   -c COUNT    disp and same only: COUNT dispatches in one command buffer, with GPU time stamps
//               from the start to the first dispatch done and to the end (default 0 = one
//               dispatch, no time stamps)
//   -v          the summary line of each mode on stderr
//   -B FILE     benchmark lines "KEY value unit" to FILE ("-" = stdout)
//
// CHECK names, for each mode M: JOB-M-round-trips (every submit and wait succeeded and samples
// were taken) and, for fill, copy and sem, JOB-M-gpu-wrote-value (word 0 held the round number
// after every round).
//
// -B keys, prefix vklat_JOB_M_: jobs (count), mean, median, p99, max (us per round trip),
// over_1_5ms (round trips over 1.5 ms, warm-up included, as in the research tool), and with
// -c: gpu_first, gpu_all (us of GPU time per command buffer).

#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"
#include "vk_flops_spv.h"

#define BUF_BYTES 8192
#define COPY_SRC_OFFSET 4096
#define COPY_SRC_WORD (COPY_SRC_OFFSET / 4)
#define COPY_BYTES 4096
#define FILL_BYTES 4
#define WARM_MS 500.0
#define SLOW_MS 1.5
#define MAX_SAMPLES 2000000u
#define WAIT_NS (10ull * 1000 * 1000 * 1000)
#define POLL_CLOCK_EVERY 4096u
#define TIMESTAMPS 3
#define NAME_LEN 64

#define DEFAULT_SECONDS 1.0
#define MAX_SECONDS 3600.0
#define MAX_COUNT 100000u

enum lat_job {
    JOB_FILL,
    JOB_COPY,
    JOB_DISP,
    JOB_NOP,
    JOB_SEM,
    JOB_SAME,
    JOB_KINDS,
};

enum lat_mode {
    MODE_WAIT = 1u << 0,
    MODE_POLL = 1u << 1,
};

static const char *const job_names[JOB_KINDS] = {"fill", "copy", "disp", "nop", "sem", "same"};

struct lat_opts {
    enum lat_job job;
    unsigned int modes;
    double seconds;
    uint32_t count;
    int verbose;
};

struct flops_push {
    uint64_t address;
    uint32_t n;
    float x;
};

struct lat {
    struct gt_vk vk;
    struct gt_vk_buffer buf; // BUF_BYTES of host-visible coherent memory
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkCommandBuffer cb;
    VkCommandBuffer cb2; // second submit of the sem job
    VkFence fence;
    VkSemaphore sem;
    VkQueryPool queries;
    uint32_t seq; // value of the round; keeps counting across modes
};

struct lat_result {
    float *us;        // MAX_SAMPLES round trips after the warm-up
    uint32_t samples; // taken
    uint32_t rounds;  // all rounds, warm-up included
    uint32_t slow;    // rounds over SLOW_MS
    uint32_t wrong;   // rounds whose value did not arrive
    double gpu_first_us;
    double gpu_all_us;
    uint32_t gpu_samples;
    int error;
};

static int job_is_dispatch(enum lat_job job) {
    return job == JOB_DISP || job == JOB_SAME;
}

static int job_writes_value(enum lat_job job) {
    return job == JOB_FILL || job == JOB_COPY || job == JOB_SEM;
}

// ---- setup ----

static void lat_fini(struct lat *l) {
    VkDevice d = l->vk.device;

    if (d != VK_NULL_HANDLE) {
        (void)gt_vk_ok(vkDeviceWaitIdle(d), "vkDeviceWaitIdle");
        vkDestroyQueryPool(d, l->queries, NULL);
        vkDestroySemaphore(d, l->sem, NULL);
        vkDestroyFence(d, l->fence, NULL);
        vkDestroyPipeline(d, l->pipeline, NULL);
        vkDestroyPipelineLayout(d, l->layout, NULL);
        if (l->cb != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(d, l->vk.pool, 1, &l->cb);
        }
        if (l->cb2 != VK_NULL_HANDLE) {
            vkFreeCommandBuffers(d, l->vk.pool, 1, &l->cb2);
        }
        gt_vk_buffer_destroy(&l->vk, &l->buf);
    }
    gt_vk_fini(&l->vk);
    memset(l, 0, sizeof(*l));
}

static int lat_create_pipeline(struct lat *l) {
    VkShaderModule module = VK_NULL_HANDLE;
    VkPushConstantRange range = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(struct flops_push),
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage =
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .pName = "main",
            },
    };
    VkResult r;

    r = vkCreatePipelineLayout(l->vk.device, &lci, NULL, &l->layout);
    if (gt_vk_ok(r, "vkCreatePipelineLayout") != 0) {
        l->layout = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_shader(&l->vk, vk_flops_spv, sizeof(vk_flops_spv), &module) != 0) {
        return -1;
    }
    cpci.stage.module = module;
    cpci.layout = l->layout;
    r = vkCreateComputePipelines(l->vk.device, VK_NULL_HANDLE, 1, &cpci, NULL, &l->pipeline);
    vkDestroyShaderModule(l->vk.device, module, NULL);
    if (gt_vk_ok(r, "vkCreateComputePipelines") != 0) {
        l->pipeline = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static int lat_create_sync(struct lat *l) {
    VkDevice d = l->vk.device;
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = l->vk.pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphoreCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkQueryPoolCreateInfo qpci = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = TIMESTAMPS,
    };

    if (gt_vk_ok(vkAllocateCommandBuffers(d, &cai, &l->cb), "vkAllocateCommandBuffers") != 0) {
        l->cb = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkAllocateCommandBuffers(d, &cai, &l->cb2), "vkAllocateCommandBuffers") != 0) {
        l->cb2 = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkCreateFence(d, &fci, NULL, &l->fence), "vkCreateFence") != 0) {
        l->fence = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkCreateSemaphore(d, &sci, NULL, &l->sem), "vkCreateSemaphore") != 0) {
        l->sem = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkCreateQueryPool(d, &qpci, NULL, &l->queries), "vkCreateQueryPool") != 0) {
        l->queries = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// Returns 0, -1 on an error or GT_EXIT_SKIP. On failure everything is released.
static int lat_init(struct lat *l) {
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .bufferDeviceAddress = VK_TRUE,
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &f12,
        .features = {.shaderInt64 = VK_TRUE},
    };
    const struct gt_vk_config cfg = {
        .app_name = "vk_lat",
        .queue_count = 1,
        .features_next = &features,
    };
    const VkMemoryPropertyFlags host =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    int rc;

    memset(l, 0, sizeof(*l));
    rc = gt_vk_init(&l->vk, &cfg);
    if (rc != 0) {
        return rc;
    }
    if (gt_vk_buffer_create(&l->vk, BUF_BYTES, usage, host, &l->buf) != 0) {
        goto fail;
    }
    if (lat_create_pipeline(l) != 0) {
        goto fail;
    }
    if (lat_create_sync(l) != 0) {
        goto fail;
    }
    return 0;
fail:
    lat_fini(l);
    return -1;
}

// ---- one round ----

// Transfer writes become visible to the host.
static void barrier_to_host(VkCommandBuffer cb) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb,
                         0, NULL, 0, NULL);
}

// One or count dispatches of an empty workgroup; with count, time stamps at the start, after
// the first dispatch and at the end.
static void record_dispatches(struct lat *l, uint32_t count) {
    struct flops_push push = {.address = 0, .n = 0, .x = 1.0f};
    VkMemoryBarrier between = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
    };
    uint32_t dispatches = count > 0 ? count : 1;

    vkCmdBindPipeline(l->cb, VK_PIPELINE_BIND_POINT_COMPUTE, l->pipeline);
    vkCmdPushConstants(l->cb, l->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    if (count > 0) {
        vkCmdResetQueryPool(l->cb, l->queries, 0, TIMESTAMPS);
        vkCmdWriteTimestamp(l->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, l->queries, 0);
    }
    for (uint32_t i = 0; i < dispatches; i++) {
        vkCmdDispatch(l->cb, 1, 1, 1);
        if (count == 0) {
            continue;
        }
        vkCmdPipelineBarrier(l->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &between, 0, NULL, 0,
                             NULL);
        if (i == 0) {
            vkCmdWriteTimestamp(l->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, l->queries, 1);
        }
    }
    if (count > 0) {
        vkCmdWriteTimestamp(l->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, l->queries, 2);
    }
}

// The sem job's second command buffer writes word 0; the first one writes word 1.
static int record_sem_second(struct lat *l, const VkCommandBufferBeginInfo *bi, uint32_t r) {
    if (gt_vk_ok(vkBeginCommandBuffer(l->cb2, bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    vkCmdFillBuffer(l->cb2, l->buf.buffer, 0, FILL_BYTES, r);
    barrier_to_host(l->cb2);
    return gt_vk_ok(vkEndCommandBuffer(l->cb2), "vkEndCommandBuffer");
}

static int record_round(struct lat *l, const struct lat_opts *o, uint32_t r) {
    volatile uint32_t *w = l->buf.map;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkBufferCopy region = {
        .srcOffset = COPY_SRC_OFFSET,
        .dstOffset = 0,
        .size = COPY_BYTES,
    };

    if (gt_vk_ok(vkBeginCommandBuffer(l->cb, &bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    switch (o->job) {
    case JOB_DISP:
    case JOB_SAME:
        record_dispatches(l, o->count);
        break;
    case JOB_COPY:
        w[COPY_SRC_WORD] = r;
        vkCmdCopyBuffer(l->cb, l->buf.buffer, l->buf.buffer, 1, &region);
        break;
    case JOB_FILL:
        vkCmdFillBuffer(l->cb, l->buf.buffer, 0, FILL_BYTES, r);
        break;
    case JOB_SEM:
        if (record_sem_second(l, &bi, r) != 0) {
            (void)vkEndCommandBuffer(l->cb);
            return -1;
        }
        vkCmdFillBuffer(l->cb, l->buf.buffer, FILL_BYTES, FILL_BYTES, r);
        break;
    default:
        break;
    }
    if (o->job != JOB_NOP) {
        barrier_to_host(l->cb);
    }
    return gt_vk_ok(vkEndCommandBuffer(l->cb), "vkEndCommandBuffer");
}

static int submit_round(struct lat *l, enum lat_job job) {
    VkQueue q = l->vk.queues[0];
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo first = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &l->cb,
    };
    VkSubmitInfo second = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &l->sem,
        .pWaitDstStageMask = &stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &l->cb2,
    };

    if (job != JOB_SEM) {
        return gt_vk_ok(vkQueueSubmit(q, 1, &first, l->fence), "vkQueueSubmit");
    }
    first.signalSemaphoreCount = 1;
    first.pSignalSemaphores = &l->sem;
    if (gt_vk_ok(vkQueueSubmit(q, 1, &first, VK_NULL_HANDLE), "vkQueueSubmit") != 0) {
        return -1;
    }
    return gt_vk_ok(vkQueueSubmit(q, 1, &second, l->fence), "vkQueueSubmit");
}

// Spins on the fence status; looks at the clock only every POLL_CLOCK_EVERY reads.
static int poll_fence(struct lat *l) {
    double limit = gt_now_ms() + (double)WAIT_NS / 1e6;
    uint32_t spins = 0;
    VkResult r;

    while ((r = vkGetFenceStatus(l->vk.device, l->fence)) == VK_NOT_READY) {
        spins++;
        if (spins % POLL_CLOCK_EVERY == 0 && gt_now_ms() > limit) {
            r = VK_TIMEOUT;
            break;
        }
    }
    return gt_vk_ok(r, "vkGetFenceStatus");
}

static int wait_round(struct lat *l, int poll) {
    VkResult r;

    if (poll) {
        return poll_fence(l);
    }
    r = vkWaitForFences(l->vk.device, 1, &l->fence, VK_TRUE, WAIT_NS);
    return gt_vk_ok(r, "vkWaitForFences");
}

static int read_timestamps(struct lat *l, struct lat_result *res) {
    uint64_t ts[TIMESTAMPS];
    double period_us = (double)l->vk.properties.limits.timestampPeriod / 1e3;
    VkResult r = vkGetQueryPoolResults(l->vk.device, l->queries, 0, TIMESTAMPS, sizeof(ts), ts,
                                       sizeof(ts[0]), VK_QUERY_RESULT_64_BIT);

    if (gt_vk_ok(r, "vkGetQueryPoolResults") != 0) {
        return -1;
    }
    res->gpu_first_us += (double)(ts[1] - ts[0]) * period_us;
    res->gpu_all_us += (double)(ts[2] - ts[0]) * period_us;
    res->gpu_samples++;
    return 0;
}

// Runs rounds for the warm-up plus o->seconds; one sample per round after the warm-up.
static void run_mode(struct lat *l, const struct lat_opts *o, int poll, struct lat_result *res) {
    volatile const uint32_t *w = l->buf.map;
    double warm = gt_now_ms() + WARM_MS;
    double end = warm + o->seconds * 1e3;

    while (res->samples < MAX_SAMPLES) {
        uint32_t r = ++l->seq;

        if ((o->job != JOB_SAME || res->rounds == 0) && record_round(l, o, r) != 0) {
            break;
        }
        double start = gt_now_ms();

        if (submit_round(l, o->job) != 0) {
            break;
        }
        if (wait_round(l, poll) != 0) {
            break;
        }
        double done = gt_now_ms();

        if (o->count > 0 && read_timestamps(l, res) != 0) {
            break;
        }
        if (gt_vk_ok(vkResetFences(l->vk.device, 1, &l->fence), "vkResetFences") != 0) {
            break;
        }
        res->rounds++;
        if (done - start > SLOW_MS) {
            res->slow++;
        }
        if (job_writes_value(o->job) && w[0] != r) {
            res->wrong++;
        }
        if (done > warm) {
            res->us[res->samples] = (float)((done - start) * 1e3);
            res->samples++;
        }
        if (done > end) {
            return;
        }
    }
    if (res->samples < MAX_SAMPLES) {
        res->error = 1;
    }
}

// ---- report ----

static int cmp_float(const void *a, const void *b) {
    float x = *(const float *)a;
    float y = *(const float *)b;

    return (x > y) - (x < y);
}

static void bench_key(const struct lat_opts *o, const char *mode, const char *what, double value,
                      const char *unit) {
    char key[NAME_LEN];

    snprintf(key, sizeof(key), "vklat_%s_%s_%s", job_names[o->job], mode, what);
    gt_bench(key, value, unit);
}

static void report_mode(const struct lat_opts *o, int poll, struct lat_result *res) {
    const char *mode = poll ? "poll" : "wait";
    const char *job = job_names[o->job];
    char name[NAME_LEN];
    uint32_t k = res->samples;
    double sum = 0;

    snprintf(name, sizeof(name), "%s-%s-round-trips", job, mode);
    gt_check(name, !res->error && k > 0, "%u rounds%s", res->rounds,
             res->error ? ", Vulkan error, see stderr" : "");
    if (job_writes_value(o->job)) {
        snprintf(name, sizeof(name), "%s-%s-gpu-wrote-value", job, mode);
        gt_check(name, res->wrong == 0 && res->rounds > 0, "%u of %u rounds wrong", res->wrong,
                 res->rounds);
    }
    if (k == 0) {
        return;
    }
    qsort(res->us, k, sizeof(res->us[0]), cmp_float);
    for (uint32_t i = 0; i < k; i++) {
        sum += res->us[i];
    }
    bench_key(o, mode, "jobs", k, "count");
    bench_key(o, mode, "mean", sum / k, "us");
    bench_key(o, mode, "median", res->us[k / 2], "us");
    bench_key(o, mode, "p99", res->us[(uint64_t)k * 99 / 100], "us");
    bench_key(o, mode, "max", res->us[k - 1], "us");
    bench_key(o, mode, "over_1_5ms", res->slow, "count");
    if (res->gpu_samples > 0) {
        bench_key(o, mode, "gpu_first", res->gpu_first_us / res->gpu_samples, "us");
        bench_key(o, mode, "gpu_all", res->gpu_all_us / res->gpu_samples, "us");
    }
    if (o->verbose) {
        if (res->gpu_samples > 0) {
            fprintf(stderr, "%u dispatches, GPU time: first %.1f us, all %.1f us; ", o->count,
                    res->gpu_first_us / res->gpu_samples, res->gpu_all_us / res->gpu_samples);
        }
        fprintf(stderr,
                "%s %s: %u jobs, mean %.1f us, median %.1f, p99 %.1f, max %.0f, "
                "over 1.5 ms: %u, wrong %u\n",
                job, mode, k, sum / k, res->us[k / 2], res->us[(uint64_t)k * 99 / 100],
                res->us[k - 1], res->slow, res->wrong);
    }
}

// ---- options ----

static void usage(FILE *out) {
    fprintf(out, "usage: vk_lat [-m wait|poll|both] [-j fill|copy|disp|nop|sem|same] [-s SECONDS]\n"
                 "              [-c COUNT] [-v] [-B FILE] [-h]\n"
                 "  -m MODE     wait, poll or both (default both)\n"
                 "  -j JOB      job kind (default fill)\n"
                 "  -s SECONDS  measured time per mode after 0.5 s warm-up (default 1)\n"
                 "  -c COUNT    disp/same: dispatches per command buffer, GPU time stamps\n"
                 "  -v          summary lines on stderr\n"
                 "  -B FILE     benchmark lines to FILE (- = stdout)\n");
}

static int parse_job(const char *arg, enum lat_job *job) {
    for (int i = 0; i < JOB_KINDS; i++) {
        if (strcmp(arg, job_names[i]) == 0) {
            *job = (enum lat_job)i;
            return 0;
        }
    }
    fprintf(stderr, "error: unknown job '%s'\n", arg);
    return -1;
}

static int parse_modes(const char *arg, unsigned int *modes) {
    if (strcmp(arg, "wait") == 0) {
        *modes = MODE_WAIT;
    } else if (strcmp(arg, "poll") == 0) {
        *modes = MODE_POLL;
    } else if (strcmp(arg, "both") == 0) {
        *modes = MODE_WAIT | MODE_POLL;
    } else {
        fprintf(stderr, "error: unknown mode '%s'\n", arg);
        return -1;
    }
    return 0;
}

static int parse_seconds(const char *arg, double *seconds) {
    char *end = NULL;

    errno = 0;
    *seconds = strtod(arg, &end);
    if (errno != 0 || end == arg || *end != '\0' || !(*seconds > 0) || *seconds > MAX_SECONDS) {
        fprintf(stderr, "error: SECONDS must be in (0, %.0f]\n", MAX_SECONDS);
        return -1;
    }
    return 0;
}

static int parse_count(const char *arg, uint32_t *count) {
    char *end = NULL;
    unsigned long v;

    errno = 0;
    v = strtoul(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0' || v > MAX_COUNT) {
        fprintf(stderr, "error: COUNT must be in 0..%u\n", MAX_COUNT);
        return -1;
    }
    *count = (uint32_t)v;
    return 0;
}

// Returns 0, 1 after -h, -1 on bad usage.
static int parse_args(int argc, char **argv, struct lat_opts *o, const char **bench) {
    int opt;

    o->job = JOB_FILL;
    o->modes = MODE_WAIT | MODE_POLL;
    o->seconds = DEFAULT_SECONDS;
    o->count = 0;
    o->verbose = 0;
    while ((opt = getopt(argc, argv, "m:j:s:c:vB:h")) != -1) {
        int rc = 0;

        switch (opt) {
        case 'm':
            rc = parse_modes(optarg, &o->modes);
            break;
        case 'j':
            rc = parse_job(optarg, &o->job);
            break;
        case 's':
            rc = parse_seconds(optarg, &o->seconds);
            break;
        case 'c':
            rc = parse_count(optarg, &o->count);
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
    if (o->count > 0 && !job_is_dispatch(o->job)) {
        fprintf(stderr, "error: -c needs -j disp or -j same\n");
        return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    static const unsigned int modes[] = {MODE_WAIT, MODE_POLL};
    struct lat_opts o;
    struct lat l;
    struct lat_result res;
    const char *bench = NULL;
    float *us;
    int rc = parse_args(argc, argv, &o, &bench);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(bench) != 0) {
        return GT_EXIT_ERROR;
    }
    us = malloc(MAX_SAMPLES * sizeof(*us));
    if (us == NULL) {
        perror("malloc");
        return GT_EXIT_ERROR;
    }
    rc = lat_init(&l);
    if (rc != 0) {
        free(us);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        if ((o.modes & modes[i]) == 0) {
            continue;
        }
        memset(&res, 0, sizeof(res));
        res.us = us;
        run_mode(&l, &o, modes[i] == MODE_POLL, &res);
        report_mode(&o, modes[i] == MODE_POLL, &res);
    }
    lat_fini(&l);
    free(us);
    return gt_exit_code();
}
