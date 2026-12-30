// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_alloc.c - cost of small Vulkan allocations, of a map alone and of a new
// command pool.
//
// For each size (64 KiB, 256 KiB, 1 MiB) and each of device-local and
// host-visible coherent memory, the test times vkAllocateMemory and
// vkFreeMemory, REPEATS times each. On one host-visible allocation of each
// size it times vkMapMemory and vkUnmapMemory alone, writes a pattern through
// the first mapping and reads it back through an untimed one after the last.
// Then it times, REPEATS times, vkCreateCommandPool, the first
// vkAllocateCommandBuffers plus vkBeginCommandBuffer plus vkEndCommandBuffer
// on that pool, and vkDestroyCommandPool.
//
// Usage: vk_alloc [-r REPEATS] [-v] [-B FILE] [-h]
//   -r REPEATS  timed calls of each kind (default 20, max 10000)
//   -v          print one line per measurement on stderr
//   -B FILE     append benchmark lines to FILE ("-" = stdout)
//   -h          show this help
//
// CHECK lines:
//   alloc-device    every device-local allocation and free succeeded
//   alloc-host      every host-visible allocation and free succeeded
//   map-readback    bytes written through the first mapping read back later
//   cmdpool         every command pool create, first begin and destroy succeeded
//
// -B keys, all in us (median and max over REPEATS calls):
//   alloc_<kind>_<size>k_median, alloc_<kind>_<size>k_max,
//   free_<kind>_<size>k_median, free_<kind>_<size>k_max
//     (kind device or host; size 64, 256 or 1024)
//   map_<size>k_median, map_<size>k_max, unmap_<size>k_median, unmap_<size>k_max
//   cmdpool_create_median, cmdpool_create_max, cmdpool_first_begin_median,
//   cmdpool_first_begin_max, cmdpool_destroy_median, cmdpool_destroy_max

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"

#define DEFAULT_REPEATS 20ul
#define MAX_REPEATS 10000ul
#define KEY_LEN 64
#define PATTERN_MULTIPLIER 2654435761u

static const VkDeviceSize sizes_kib[] = {64, 256, 1024};
#define SIZE_COUNT (sizeof(sizes_kib) / sizeof(sizes_kib[0]))

struct options {
    int repeats;
    int verbose;
    const char *bench_path;
};

static void usage(FILE *out) {
    fprintf(out, "usage: vk_alloc [-r REPEATS] [-v] [-B FILE] [-h]\n"
                 "  -r REPEATS  timed calls of each kind (default 20)\n"
                 "  -v          one line per measurement on stderr\n"
                 "  -B FILE     benchmark output (\"-\" = stdout)\n");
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

    opt->repeats = (int)DEFAULT_REPEATS;
    opt->verbose = 0;
    opt->bench_path = NULL;
    while ((c = getopt(argc, argv, "r:vB:h")) != -1) {
        switch (c) {
        case 'r':
            if (parse_number(optarg, 1, MAX_REPEATS, &value) != 0) {
                fprintf(stderr, "error: -r must be 1..%lu\n", MAX_REPEATS);
                return -1;
            }
            opt->repeats = (int)value;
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
    return 0;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

// Reports the median and the maximum of ms[0..n) as <key>_median and
// <key>_max, in microseconds. Sorts ms.
static void report(const struct options *opt, const char *key, double *ms, int n) {
    char name[KEY_LEN];

    qsort(ms, (size_t)n, sizeof(*ms), cmp_double);
    double median = n % 2 ? ms[n / 2] : (ms[n / 2 - 1] + ms[n / 2]) / 2;
    snprintf(name, sizeof(name), "%s_median", key);
    gt_bench(name, median * 1000.0, "us");
    snprintf(name, sizeof(name), "%s_max", key);
    gt_bench(name, ms[n - 1] * 1000.0, "us");
    if (opt->verbose) {
        fprintf(stderr, "%-28s median %.1f us, max %.1f us (%d calls)\n", key, median * 1000.0,
                ms[n - 1] * 1000.0, n);
    }
}

// Allocates and frees memory of type @type, @size bytes, opt->repeats times,
// timing each call. Returns 0 when every call succeeded.
static int time_alloc(const struct gt_vk *vk, const struct options *opt, uint32_t type,
                      VkDeviceSize size, const char *kind, double *alloc_ms, double *free_ms) {
    char key[KEY_LEN];

    for (int i = 0; i < opt->repeats; i++) {
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = size,
            .memoryTypeIndex = type,
        };
        VkDeviceMemory mem = VK_NULL_HANDLE;
        double t0 = gt_now_ms();
        VkResult r = vkAllocateMemory(vk->device, &mai, NULL, &mem);
        double t1 = gt_now_ms();

        if (gt_vk_ok(r, "vkAllocateMemory") != 0) {
            return -1;
        }
        vkFreeMemory(vk->device, mem, NULL);
        double t2 = gt_now_ms();
        alloc_ms[i] = t1 - t0;
        free_ms[i] = t2 - t1;
    }
    snprintf(key, sizeof(key), "alloc_%s_%luk", kind, (unsigned long)(size / 1024));
    report(opt, key, alloc_ms, opt->repeats);
    snprintf(key, sizeof(key), "free_%s_%luk", kind, (unsigned long)(size / 1024));
    report(opt, key, free_ms, opt->repeats);
    return 0;
}

// Maps and unmaps one host-visible allocation of @size bytes opt->repeats
// times, timing each call; the first mapping writes a pattern, an untimed
// mapping after the last one reads it back. Returns 0 when the data matched,
// 1 on a mismatch, -1 on an error.
static int time_map(const struct gt_vk *vk, const struct options *opt, uint32_t type,
                    VkDeviceSize size, double *map_ms, double *unmap_ms) {
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = size,
        .memoryTypeIndex = type,
    };
    size_t words = (size_t)(size / sizeof(uint32_t));
    VkDeviceMemory mem = VK_NULL_HANDLE;
    char key[KEY_LEN];
    int rc = 0;

    if (gt_vk_ok(vkAllocateMemory(vk->device, &mai, NULL, &mem), "vkAllocateMemory") != 0) {
        return -1;
    }
    for (int i = 0; i < opt->repeats && rc == 0; i++) {
        void *map = NULL;
        double t0 = gt_now_ms();
        VkResult r = vkMapMemory(vk->device, mem, 0, VK_WHOLE_SIZE, 0, &map);
        double t1 = gt_now_ms();

        if (gt_vk_ok(r, "vkMapMemory") != 0) {
            rc = -1;
            break;
        }
        if (i == 0) {
            uint32_t *w = map;

            for (size_t j = 0; j < words; j++) {
                w[j] = (uint32_t)j * PATTERN_MULTIPLIER + (uint32_t)size;
            }
        }
        double t2 = gt_now_ms();
        vkUnmapMemory(vk->device, mem);
        double t3 = gt_now_ms();
        map_ms[i] = t1 - t0;
        unmap_ms[i] = t3 - t2;
    }
    if (rc == 0) {
        void *map = NULL;

        if (gt_vk_ok(vkMapMemory(vk->device, mem, 0, VK_WHOLE_SIZE, 0, &map), "vkMapMemory") != 0) {
            rc = -1;
        } else {
            const uint32_t *w = map;

            for (size_t j = 0; j < words; j++) {
                if (w[j] != (uint32_t)j * PATTERN_MULTIPLIER + (uint32_t)size) {
                    fprintf(stderr, "error: %lu KiB mapping word %zu is 0x%08x\n",
                            (unsigned long)(size / 1024), j, w[j]);
                    rc = 1;
                    break;
                }
            }
            vkUnmapMemory(vk->device, mem);
        }
    }
    vkFreeMemory(vk->device, mem, NULL);
    if (rc != 0) {
        return rc;
    }
    snprintf(key, sizeof(key), "map_%luk", (unsigned long)(size / 1024));
    report(opt, key, map_ms, opt->repeats);
    snprintf(key, sizeof(key), "unmap_%luk", (unsigned long)(size / 1024));
    report(opt, key, unmap_ms, opt->repeats);
    return 0;
}

// Creates a command pool, allocates, begins and ends its first command
// buffer and destroys the pool, opt->repeats times. Returns 0 when every call
// succeeded.
static int time_cmdpool(const struct gt_vk *vk, const struct options *opt, double *create_ms,
                        double *begin_ms, double *destroy_ms) {
    for (int i = 0; i < opt->repeats; i++) {
        VkCommandPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = vk->queue_family,
        };
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        double t0 = gt_now_ms();

        if (gt_vk_ok(vkCreateCommandPool(vk->device, &pci, NULL, &pool), "vkCreateCommandPool") !=
            0) {
            return -1;
        }
        double t1 = gt_now_ms();
        VkCommandBufferAllocateInfo cai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1,
        };
        int bad = gt_vk_ok(vkAllocateCommandBuffers(vk->device, &cai, &cb),
                           "vkAllocateCommandBuffers") != 0 ||
                  gt_vk_ok(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer") != 0 ||
                  gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer") != 0;
        double t2 = gt_now_ms();
        // Destroying the pool frees its command buffer.
        vkDestroyCommandPool(vk->device, pool, NULL);
        double t3 = gt_now_ms();
        if (bad) {
            return -1;
        }
        create_ms[i] = t1 - t0;
        begin_ms[i] = t2 - t1;
        destroy_ms[i] = t3 - t2;
    }
    report(opt, "cmdpool_create", create_ms, opt->repeats);
    report(opt, "cmdpool_first_begin", begin_ms, opt->repeats);
    report(opt, "cmdpool_destroy", destroy_ms, opt->repeats);
    return 0;
}

int main(int argc, char **argv) {
    struct gt_vk_config cfg = {
        .app_name = "vk_alloc",
        .queue_count = 1,
    };
    const VkMemoryPropertyFlags host_flags =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    struct options opt;
    struct gt_vk vk;
    double *a = NULL;
    double *b = NULL;
    double *c = NULL;
    int rc;

    rc = parse_options(argc, argv, &opt);
    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    a = calloc((size_t)opt.repeats, sizeof(*a));
    b = calloc((size_t)opt.repeats, sizeof(*b));
    c = calloc((size_t)opt.repeats, sizeof(*c));
    if (a == NULL || b == NULL || c == NULL) {
        fprintf(stderr, "error: out of memory for %d timings\n", opt.repeats);
        free(a);
        free(b);
        free(c);
        return GT_EXIT_ERROR;
    }
    rc = gt_vk_init(&vk, &cfg);
    if (rc != 0) {
        free(a);
        free(b);
        free(c);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if (gt_bench_open(opt.bench_path) != 0) {
        gt_vk_fini(&vk);
        free(a);
        free(b);
        free(c);
        return GT_EXIT_ERROR;
    }
    if (opt.verbose) {
        fprintf(stderr, "DEVICE %s\n", vk.properties.deviceName);
    }

    uint32_t dev_type = gt_vk_memory_type(&vk, UINT32_MAX, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    uint32_t host_type = gt_vk_memory_type(&vk, UINT32_MAX, host_flags);
    int dev_ok = dev_type != GT_VK_NO_MEMORY_TYPE;
    int host_ok = host_type != GT_VK_NO_MEMORY_TYPE;
    int map_rc = host_ok ? 0 : -1;

    for (size_t s = 0; s < SIZE_COUNT; s++) {
        VkDeviceSize size = sizes_kib[s] * 1024;

        if (dev_ok) {
            dev_ok = time_alloc(&vk, &opt, dev_type, size, "device", a, b) == 0;
        }
        if (host_ok) {
            host_ok = time_alloc(&vk, &opt, host_type, size, "host", a, b) == 0;
        }
        if (map_rc == 0) {
            map_rc = time_map(&vk, &opt, host_type, size, a, b);
        }
    }
    gt_check("alloc-device", dev_ok, "%d allocations and frees of each of %zu sizes, type %d",
             opt.repeats, SIZE_COUNT, (int)dev_type);
    gt_check("alloc-host", host_ok, "%d allocations and frees of each of %zu sizes, type %d",
             opt.repeats, SIZE_COUNT, (int)host_type);
    gt_check("map-readback", map_rc == 0, "%d maps of each of %zu sizes", opt.repeats, SIZE_COUNT);
    gt_check("cmdpool", time_cmdpool(&vk, &opt, a, b, c) == 0,
             "%d pools created, first command buffer begun, destroyed", opt.repeats);

    gt_vk_fini(&vk);
    free(a);
    free(b);
    free(c);
    return gt_exit_code();
}
