// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_bigalloc.c - the first GPU jobs after a large allocation must not stall.
//
// A program that allocates a lot of fresh device memory after an idle time
// must get its next GPU jobs back quickly. Each round:
//   1. waits QUIET_MS with no GPU work,
//   2. allocates COUNT device-local buffers of SIZE_MB each,
//   3. times a tiny job that does not touch the new buffers (a 4-byte fill of
//      a small buffer, copied to the host and checked),
//   4. times one job that fills every new buffer whole and copies sample
//      words of each to the host, which are checked.
// The buffers of every round stay allocated until the end, so each round
// gets device memory this run has not used before: a vGPU host may keep
// state per guest page, so memory that was already used once (by an earlier
// round or an earlier program in the same boot) can hide a stall. Run it
// early after the guest boots, before other programs; the rounds need
// ROUNDS x COUNT x SIZE_MB of free device memory (1.5 GiB by default). When
// that is more than 3/4 of the device-local heap, fewer rounds run (a note on
// stderr says so); when not even one round fits, the test SKIPs.
// Bare metal runs both jobs in a few milliseconds. A vGPU host that does slow
// work on the submit path when new memory appears (for example one
// synchronous TLB invalidate per few pages) makes them take seconds. Every
// job has to finish within BUDGET_MS, so that shows up as a failed check in
// every round, also where the guest itself would not notice. On Windows a job
// past the 2 s engine timeout ends in VK_ERROR_DEVICE_LOST, which fails the
// test as well.
//
// After the rounds, a footprint phase allocates one more SIZE_MB buffer at a
// time and fills it, until FILL_PCT of the device-local heap is allocated (or
// 64 buffers are): a host that can mirror only part of the guest's memory
// hangs or faults the job that touches the rest. An allocation the driver
// refuses ends the phase early; the CHECK detail says how far it got.
//
// Usage: vk_bigalloc [-n ROUNDS] [-q QUIET_MS] [-m SIZE_MB] [-k COUNT]
//                    [-t BUDGET_MS] [-f FILL_PCT] [-v] [-B FILE]
//   -n ROUNDS     rounds (default 3)
//   -q QUIET_MS   idle time before each allocation (default 3000)
//   -m SIZE_MB    size of each new buffer in MiB (default 256)
//   -k COUNT      new buffers per round (default 2)
//   -t BUDGET_MS  longest allowed job, from command-buffer end to fence
//                 (default 1000, at most 4000: the fence wait gives up at 5 s)
//   -f FILL_PCT   footprint phase target, percent of the device-local heap
//                 (default 75, 0 = no footprint phase)
//   -v            per-round detail on stderr
//   -B FILE       benchmark output ("-" = stdout)
//   -h            this help
//
// CHECK names:
//   baseline-jobs     every tiny job before the first round wrote its value
//   first-job-budget  every tiny job right after an allocation wrote its value
//                     and finished within BUDGET_MS
//   fill-job-budget   every fill of the new buffers finished within BUDGET_MS
//   fresh-memory      every sampled word of every new buffer held the fill value
//   footprint-fill    every footprint buffer was filled within BUDGET_MS and
//                     held the fill value (not printed with -f 0)
//
// -B keys:
//   bigalloc_base_ms   ms  slowest tiny job before the first round
//   bigalloc_alloc_ms  ms  slowest allocation of the buffers of one round
//   bigalloc_first_ms  ms  slowest tiny job right after an allocation
//   bigalloc_fill_ms   ms  slowest fill job
//   bigalloc_footprint_mib  MiB  device memory allocated at the end
//
// Build: cc -std=gnu11 -O2 -o vk_bigalloc vk_bigalloc.c -lvulkan

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"

#define BA_DEFAULT_ROUNDS 3
#define BA_DEFAULT_QUIET_MS 3000
#define BA_DEFAULT_SIZE_MB 256
#define BA_DEFAULT_COUNT 2
#define BA_DEFAULT_BUDGET_MS 1000
#define BA_DEFAULT_FILL_PCT 75
#define BA_MAX_FILL_PCT 90u
#define BA_MAX_QUIET_MS 600000u
#define BA_MAX_SIZE_MB 65536u
#define BA_MAX_COUNT 16u
#define BA_MAX_BUFFERS 64u
// below the 5 s fence wait of gt_vk_cmd_submit_wait()
#define BA_MAX_BUDGET_MS 4000u
#define BA_BASELINE_JOBS 20
#define BA_SAMPLES 16
#define BA_SMALL_BYTES 4096

struct options {
    unsigned int rounds;
    unsigned int quiet_ms;
    unsigned int size_mb;
    unsigned int count;
    unsigned int budget_ms;
    unsigned int fill_pct;
    VkDeviceSize heap; // largest device-local heap, set by fit_rounds()
    int verbose;
    const char *bench;
};

struct bigalloc {
    struct gt_vk_buffer small; // device-local target of the tiny job
    struct gt_vk_buffer host;  // host-visible readback: tiny word, then samples
    struct gt_vk_buffer big[BA_MAX_BUFFERS];
};

static void usage(FILE *f) {
    fprintf(f,
            "usage: vk_bigalloc [-n ROUNDS] [-q QUIET_MS] [-m SIZE_MB] [-k COUNT] [-t BUDGET_MS] "
            "[-f FILL_PCT] [-v] [-B FILE]\n"
            "  -n ROUNDS     rounds (default 3)\n"
            "  -q QUIET_MS   idle time before each allocation (default 3000)\n"
            "  -m SIZE_MB    size of each new buffer in MiB (default 256)\n"
            "  -k COUNT      new buffers per round (default 2)\n"
            "  -t BUDGET_MS  longest allowed job, command-buffer end to fence (default 1000,\n"
            "                at most 4000)\n"
            "  -f FILL_PCT   footprint phase target in %% of the device-local heap (default 75,\n"
            "                0 = off)\n"
            "  -v            per-round detail on stderr\n"
            "  -B FILE       benchmark output (\"-\" = stdout)\n");
}

// Parses a number in min..max. Returns 0 on success.
static int parse_number(const char *text, unsigned int min, unsigned int max, unsigned int *out) {
    char *end = NULL;
    unsigned long v;

    // strtoul() takes "-1" as ULONG_MAX, which a 32-bit unsigned long can wrap into range.
    if (strchr(text, '-') != NULL) {
        fprintf(stderr, "error: bad number '%s' (%u..%u)\n", text, min, max);
        return -1;
    }
    v = strtoul(text, &end, 0);
    if (end == text || *end != '\0' || v < min || v > max) {
        fprintf(stderr, "error: bad number '%s' (%u..%u)\n", text, min, max);
        return -1;
    }
    *out = (unsigned int)v;
    return 0;
}

static int parse_options(int argc, char **argv, struct options *o) {
    int c;

    o->rounds = BA_DEFAULT_ROUNDS;
    o->quiet_ms = BA_DEFAULT_QUIET_MS;
    o->size_mb = BA_DEFAULT_SIZE_MB;
    o->count = BA_DEFAULT_COUNT;
    o->budget_ms = BA_DEFAULT_BUDGET_MS;
    o->fill_pct = BA_DEFAULT_FILL_PCT;
    o->heap = 0;
    o->verbose = 0;
    o->bench = NULL;
    while ((c = getopt(argc, argv, "n:q:m:k:t:f:vB:h")) != -1) {
        int rc = 0;

        switch (c) {
        case 'n':
            rc = parse_number(optarg, 1, BA_MAX_BUFFERS, &o->rounds);
            break;
        case 'q':
            rc = parse_number(optarg, 0, BA_MAX_QUIET_MS, &o->quiet_ms);
            break;
        case 'm':
            rc = parse_number(optarg, 1, BA_MAX_SIZE_MB, &o->size_mb);
            break;
        case 'k':
            rc = parse_number(optarg, 1, BA_MAX_COUNT, &o->count);
            break;
        case 't':
            rc = parse_number(optarg, 1, BA_MAX_BUDGET_MS, &o->budget_ms);
            break;
        case 'f':
            rc = parse_number(optarg, 0, BA_MAX_FILL_PCT, &o->fill_pct);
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
    if ((unsigned long)o->rounds * o->count > BA_MAX_BUFFERS) {
        fprintf(stderr, "error: ROUNDS x COUNT is at most %u\n", BA_MAX_BUFFERS);
        return -1;
    }
    return 0;
}

// Sleeps ms milliseconds without GPU work.
static void quiet(unsigned int ms) {
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};

    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

// Makes transfer writes to buf visible to the host.
static void barrier_to_host(VkCommandBuffer cb, VkBuffer buf) {
    VkBufferMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buf,
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL,
                         1, &b, 0, NULL);
}

// Orders a transfer write to buf before a later transfer read of it.
static void barrier_transfer(VkCommandBuffer cb, VkBuffer buf) {
    VkBufferMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buf,
        .offset = 0,
        .size = VK_WHOLE_SIZE,
    };

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 1, &b, 0, NULL);
}

// Fills the small buffer with value, copies it to the host and checks it.
// Returns 0 when the word arrived, 1 when it is wrong, -1 on a Vulkan error.
static int tiny_job(const struct gt_vk *vk, struct bigalloc *ba, uint32_t value, double *ms) {
    VkCommandBuffer cb;
    VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = 4};
    uint32_t *word = ba->host.map;
    double t0;

    *word = ~value;
    if (gt_vk_cmd_begin(vk, &cb) != 0) {
        return -1;
    }
    vkCmdFillBuffer(cb, ba->small.buffer, 0, 4, value);
    barrier_transfer(cb, ba->small.buffer);
    vkCmdCopyBuffer(cb, ba->small.buffer, ba->host.buffer, 1, &region);
    barrier_to_host(cb, ba->host.buffer);
    t0 = gt_now_ms();
    if (gt_vk_cmd_submit_wait(vk, 0, cb) != 0) {
        *ms = gt_now_ms() - t0;
        return -1;
    }
    *ms = gt_now_ms() - t0;
    return *word == value ? 0 : 1;
}

// Fills every new buffer whole with value and copies BA_SAMPLES words of
// each, spread over the buffer, to the host. Returns the number of wrong
// samples, or -1 on a Vulkan error.
static int fill_job(const struct gt_vk *vk, struct bigalloc *ba, unsigned int first,
                    unsigned int count, VkDeviceSize size, uint32_t value, double *ms) {
    VkBufferCopy regions[BA_SAMPLES];
    uint32_t *words = (uint32_t *)ba->host.map + 1;
    VkCommandBuffer cb;
    int bad = 0;
    double t0;

    for (unsigned int i = 0; i < count * BA_SAMPLES; i++) {
        words[i] = ~value;
    }
    if (gt_vk_cmd_begin(vk, &cb) != 0) {
        return -1;
    }
    for (unsigned int k = 0; k < count; k++) {
        vkCmdFillBuffer(cb, ba->big[first + k].buffer, 0, VK_WHOLE_SIZE, value);
        barrier_transfer(cb, ba->big[first + k].buffer);
        for (unsigned int s = 0; s < BA_SAMPLES; s++) {
            VkDeviceSize off = (size / BA_SAMPLES) * s + ((size / BA_SAMPLES) - 4) * (s & 1);

            regions[s].srcOffset = off & ~(VkDeviceSize)3;
            regions[s].dstOffset = (VkDeviceSize)(1 + k * BA_SAMPLES + s) * 4;
            regions[s].size = 4;
        }
        vkCmdCopyBuffer(cb, ba->big[first + k].buffer, ba->host.buffer, BA_SAMPLES, regions);
    }
    barrier_to_host(cb, ba->host.buffer);
    t0 = gt_now_ms();
    if (gt_vk_cmd_submit_wait(vk, 0, cb) != 0) {
        *ms = gt_now_ms() - t0;
        return -1;
    }
    *ms = gt_now_ms() - t0;
    for (unsigned int i = 0; i < count * BA_SAMPLES; i++) {
        bad += words[i] != value;
    }
    return bad;
}

static void free_big(const struct gt_vk *vk, struct bigalloc *ba) {
    for (unsigned int k = 0; k < BA_MAX_BUFFERS; k++) {
        gt_vk_buffer_destroy(vk, &ba->big[k]);
    }
}

// Allocates count device-local buffers of size bytes from big[first] on.
// Returns 0 or -1.
static int alloc_big(const struct gt_vk *vk, struct bigalloc *ba, unsigned int first,
                     unsigned int count, VkDeviceSize size) {
    const VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;

    for (unsigned int k = 0; k < count; k++) {
        if (gt_vk_buffer_create(vk, size, usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                &ba->big[first + k]) != 0) {
            fprintf(stderr,
                    "error: cannot allocate %u more x %llu MiB of device memory (try -m or -n)\n",
                    count - k, (unsigned long long)(size >> 20));
            return -1;
        }
    }
    return 0;
}

// The small buffers used by every round. Returns 0 or -1.
static int bigalloc_init(const struct gt_vk *vk, struct bigalloc *ba, unsigned int count) {
    const VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const VkMemoryPropertyFlags host_props =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VkDeviceSize host_bytes = (VkDeviceSize)(1 + count * BA_SAMPLES) * 4;

    if (gt_vk_buffer_create(vk, BA_SMALL_BYTES, usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                            &ba->small) != 0) {
        return -1;
    }
    if (gt_vk_buffer_create(vk, host_bytes, usage, host_props, &ba->host) != 0) {
        gt_vk_buffer_destroy(vk, &ba->small);
        return -1;
    }
    return 0;
}

static void bigalloc_fini(const struct gt_vk *vk, struct bigalloc *ba) {
    if (vk->device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(vk->device);
    }
    free_big(vk, ba);
    gt_vk_buffer_destroy(vk, &ba->host);
    gt_vk_buffer_destroy(vk, &ba->small);
}

// The footprint phase: one more SIZE_MB buffer at a time from big[first] on,
// each filled and sampled, until FILL_PCT of the heap is allocated or every
// buffer slot is used. The check fails when a job failed or was slow, and
// when the driver refused the first buffer of the phase, which then tested
// nothing. Returns 0, or -1 when a job failed.
static int footprint(const struct gt_vk *vk, struct bigalloc *ba, const struct options *o,
                     unsigned int first) {
    const VkBufferUsageFlags usage =
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkDeviceSize size = (VkDeviceSize)o->size_mb << 20;
    VkDeviceSize goal = o->heap * o->fill_pct / 100;
    VkDeviceSize total = size * first;
    unsigned int k, n = 0, slow = 0;
    int bad = 0, rc = 0;
    double max_ms = 0;
    char stop[64] = "";
    bool refused = false;

    for (k = first; k < BA_MAX_BUFFERS && total + size <= goal; k++) {
        double ms = 0;
        int j;

        if (gt_vk_buffer_create(vk, size, usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                &ba->big[k]) != 0) {
            snprintf(stop, sizeof(stop), ", the driver refused more memory");
            refused = true;
            break;
        }
        total += size;
        j = fill_job(vk, ba, k, 1, size, 0xf0000000u | k, &ms);
        if (ms > max_ms) {
            max_ms = ms;
        }
        if (j < 0) {
            fprintf(stderr,
                    "footprint: fill of buffer %u (%llu MiB allocated) failed after %.1f ms\n", k,
                    (unsigned long long)(total >> 20), ms);
            snprintf(stop, sizeof(stop), ", stopped at buffer %u: fill job failed", k);
            rc = -1;
            break;
        }
        n++;
        bad += j;
        slow += ms > o->budget_ms;
        if (o->verbose) {
            fprintf(stderr, "footprint %u: %llu MiB allocated, fill %.1f ms, %d bad\n", k,
                    (unsigned long long)(total >> 20), ms, j);
        }
    }
    gt_check("footprint-fill", rc == 0 && bad == 0 && slow == 0 && !(refused && n == 0),
             "%u buffers filled, %llu MiB of the %llu MiB heap allocated, %u over %u ms, slowest "
             "%.1f ms, %d wrong samples%s",
             n, (unsigned long long)(total >> 20), (unsigned long long)(o->heap >> 20), slow,
             o->budget_ms, max_ms, bad, stop);
    gt_bench("bigalloc_footprint_mib", (double)(total >> 20), "MiB");
    return rc;
}

// The rounds. Returns 0 when every job ran (whatever the checks found), -1
// when a Vulkan call or an allocation failed.
static int run_rounds(const struct gt_vk *vk, struct bigalloc *ba, const struct options *o) {
    VkDeviceSize size = (VkDeviceSize)o->size_mb << 20;
    double base_max = 0, alloc_max = 0, first_max = 0, fill_max = 0;
    int base_bad = 0, first_bad = 0, fill_slow = 0, mem_bad = 0, rc = 0;
    char stop[64] = "";
    unsigned int r;

    for (unsigned int i = 0; i < BA_BASELINE_JOBS; i++) {
        double ms = 0;
        int j = tiny_job(vk, ba, 0x5b000000u | i, &ms);

        if (j < 0) {
            gt_check("baseline-jobs", 0, "job %u: Vulkan error", i);
            return -1;
        }
        base_bad += j;
        if (ms > base_max) {
            base_max = ms;
        }
    }
    gt_check("baseline-jobs", base_bad == 0, "%d of %d wrong, slowest %.1f ms", base_bad,
             BA_BASELINE_JOBS, base_max);

    for (r = 0; r < o->rounds; r++) {
        double t0, alloc_ms, first_ms = 0, fill_ms = 0;
        int j;

        quiet(o->quiet_ms);
        t0 = gt_now_ms();
        j = alloc_big(vk, ba, r * o->count, o->count, size);
        alloc_ms = gt_now_ms() - t0;
        if (alloc_ms > alloc_max) {
            alloc_max = alloc_ms;
        }
        if (j != 0) {
            snprintf(stop, sizeof(stop), ", stopped in round %u: allocation failed", r);
            rc = -1;
            break;
        }
        j = tiny_job(vk, ba, 0x5a000000u | r, &first_ms);
        if (first_ms > first_max) {
            first_max = first_ms;
        }
        if (j < 0) {
            fprintf(stderr, "round %u: tiny job after the allocation failed after %.1f ms\n", r,
                    first_ms);
            snprintf(stop, sizeof(stop), ", stopped in round %u: tiny job failed", r);
            rc = -1;
            break;
        }
        first_bad += j != 0 || first_ms > o->budget_ms;
        j = fill_job(vk, ba, r * o->count, o->count, size, 0xa5000000u | r, &fill_ms);
        if (fill_ms > fill_max) {
            fill_max = fill_ms;
        }
        if (j < 0) {
            fprintf(stderr, "round %u: fill job failed after %.1f ms\n", r, fill_ms);
            snprintf(stop, sizeof(stop), ", stopped in round %u: fill job failed", r);
            rc = -1;
            break;
        }
        mem_bad += j;
        fill_slow += fill_ms > o->budget_ms;
        if (o->verbose) {
            fprintf(stderr, "round %u: alloc %.1f ms, first job %.1f ms, fill %.1f ms, %d bad\n", r,
                    alloc_ms, first_ms, fill_ms, j);
        }
    }
    // A round that stopped early counts as run.
    r += rc != 0;
    gt_check("first-job-budget", first_bad == 0 && rc == 0,
             "%d of %u rounds over %u ms or wrong, slowest %.1f ms%s", first_bad, r, o->budget_ms,
             first_max, stop);
    gt_check("fill-job-budget", fill_slow == 0 && rc == 0,
             "%d of %u rounds over %u ms, slowest %.1f ms (%u x %u MiB)%s", fill_slow, r,
             o->budget_ms, fill_max, o->count, o->size_mb, stop);
    gt_check("fresh-memory", mem_bad == 0 && rc == 0, "%d wrong samples%s", mem_bad, stop);
    gt_bench("bigalloc_base_ms", base_max, "ms");
    gt_bench("bigalloc_alloc_ms", alloc_max, "ms");
    gt_bench("bigalloc_first_ms", first_max, "ms");
    gt_bench("bigalloc_fill_ms", fill_max, "ms");
    if (rc == 0 && o->fill_pct != 0) {
        rc = footprint(vk, ba, o, r * o->count);
    }
    return rc;
}

// Size of the heap the big buffers come from: the heap of the memory type
// gt_vk_buffer_create() picks for them. 0 when there is none.
static VkDeviceSize device_local_heap(const struct gt_vk *vk) {
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = 4096,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkMemoryRequirements req;
    VkBuffer probe;
    uint32_t type;

    if (vkCreateBuffer(vk->device, &bci, NULL, &probe) != VK_SUCCESS) {
        return 0;
    }
    vkGetBufferMemoryRequirements(vk->device, probe, &req);
    vkDestroyBuffer(vk->device, probe, NULL);
    type = gt_vk_memory_type(vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == GT_VK_NO_MEMORY_TYPE) {
        return 0;
    }
    return vk->memory.memoryHeaps[vk->memory.memoryTypes[type].heapIndex].size;
}

// Cuts the rounds to what fits in 3/4 of that heap. Returns 0, or -1 when not
// even one round fits.
static int fit_rounds(const struct gt_vk *vk, struct options *o) {
    VkDeviceSize round = ((VkDeviceSize)o->size_mb << 20) * o->count;
    VkDeviceSize usable, fit;

    o->heap = device_local_heap(vk);
    usable = o->heap / 4 * 3;
    fit = round ? usable / round : 0;
    if (fit == 0) {
        return -1;
    }
    if (fit < o->rounds) {
        fprintf(stderr,
                "note: %u rounds of %u x %u MiB do not fit in 3/4 of the %llu MiB device-local "
                "heap; running %llu\n",
                o->rounds, o->count, o->size_mb, (unsigned long long)(o->heap >> 20),
                (unsigned long long)fit);
        o->rounds = (unsigned int)fit;
    }
    return 0;
}

int main(int argc, char **argv) {
    struct options o;
    struct gt_vk vk;
    struct bigalloc ba;
    struct gt_vk_config cfg = {.app_name = "vk_bigalloc", .queue_count = 1};
    int rc = parse_options(argc, argv, &o);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (o.bench != NULL && gt_bench_open(o.bench) != 0) {
        return GT_EXIT_ERROR;
    }
    memset(&ba, 0, sizeof(ba));
    rc = gt_vk_init(&vk, &cfg);
    if (rc != 0) {
        gt_bench_close();
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if (fit_rounds(&vk, &o) != 0) {
        rc = gt_skip("one round does not fit in 3/4 of the device-local heap (try -m or -k)");
        gt_vk_fini(&vk);
        gt_bench_close();
        return rc;
    }
    if (bigalloc_init(&vk, &ba, o.count) != 0) {
        gt_vk_fini(&vk);
        gt_bench_close();
        return GT_EXIT_ERROR;
    }
    rc = run_rounds(&vk, &ba, &o);
    bigalloc_fini(&vk, &ba);
    gt_vk_fini(&vk);
    if (rc != 0) {
        gt_bench_close();
        return GT_EXIT_FAIL;
    }
    return gt_exit_code();
}
