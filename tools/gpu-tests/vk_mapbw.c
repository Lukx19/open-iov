// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_mapbw.c - CPU read and write bandwidth of every host-visible Vulkan memory type.
//
// For every memory type with HOST_VISIBLE the test allocates one block of memory,
// maps it with vkMapMemory and times memcpy from host memory into the mapping
// (write) and from the mapping back into host memory (read). The best of several
// repeats counts. It then checks that the bytes read back equal the bytes
// written. A type whose allocation fails (for example a heap that is too small)
// is reported on stderr and not tested, as in the original tool.
//
// Usage: vk_mapbw [-m MIB] [-r REPEATS] [-v] [-B FILE] [-h]
//   -m MIB      size of the mapped block in MiB (default 1; the original used 8)
//   -r REPEATS  timed copies per direction, the fastest counts (default 4)
//   -v          print the device and one summary line per memory type on stderr
//   -B FILE     append benchmark lines to FILE ("-" = stdout)
//   -h          show this help
//
// CHECK lines (N = memory type index, detail = its flags):
//   type<N>-map         the allocation of memory type N could be mapped
//   type<N>-readback    the bytes read from the mapping equal the bytes written
//   host-visible-types  at least one host-visible memory type was tested
//
// -B keys (MB = 2^20 bytes, as in the original):
//   type<N>_write       MB/s  fastest memcpy host memory -> mapping
//   type<N>_read        MB/s  fastest memcpy mapping -> host memory
//   type<N>_read_8mib   ms    time to read 8 MiB at the read rate

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"

#define DEFAULT_MIB 1ul
#define MAX_MIB 1024ul
#define DEFAULT_REPEATS 4ul
#define MAX_REPEATS 1000ul
#define BYTES_PER_MIB (1024.0 * 1024.0)
#define READ_REFERENCE_MIB 8.0
#define NAME_LEN 64
#define FLAGS_LEN 32
#define PATTERN_MULTIPLIER 2654435761u

struct options {
    size_t size;
    int repeats;
    int verbose;
    const char *bench_path;
};

static void usage(FILE *out) {
    fprintf(out, "usage: vk_mapbw [-m MIB] [-r REPEATS] [-v] [-B FILE] [-h]\n"
                 "  -m MIB      size of the mapped block in MiB (default 1)\n"
                 "  -r REPEATS  timed copies per direction (default 4)\n"
                 "  -v          per-type summary on stderr\n"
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

    opt->size = DEFAULT_MIB * 1024ul * 1024ul;
    opt->repeats = (int)DEFAULT_REPEATS;
    opt->verbose = 0;
    opt->bench_path = NULL;
    while ((c = getopt(argc, argv, "m:r:vB:h")) != -1) {
        switch (c) {
        case 'm':
            if (parse_number(optarg, 1, MAX_MIB, &value) != 0) {
                fprintf(stderr, "error: -m must be 1..%lu\n", MAX_MIB);
                return -1;
            }
            opt->size = value * 1024ul * 1024ul;
            break;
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

static void append_flag(char *buf, size_t len, int set, const char *name) {
    size_t used = strlen(buf);

    if (!set || used >= len) {
        return;
    }
    snprintf(buf + used, len - used, "%s%s", used > 0 ? " " : "", name);
}

// Writes the flags the original printed (DL HV HC CACHED) into buf.
static void flag_text(VkMemoryPropertyFlags flags, char *buf, size_t len) {
    buf[0] = '\0';
    append_flag(buf, len, (flags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0, "DL");
    append_flag(buf, len, (flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0, "HV");
    append_flag(buf, len, (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0, "HC");
    append_flag(buf, len, (flags & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0, "CACHED");
}

// Fills words with a pattern that differs per memory type (seed).
static void fill_pattern(uint32_t *words, size_t count, uint32_t seed) {
    for (size_t i = 0; i < count; i++) {
        words[i] = ((uint32_t)i * PATTERN_MULTIPLIER) ^ seed;
    }
}

// Copies size bytes from src to dst repeats times; returns the best rate in MB/s.
static double best_mbps(void *dst, const void *src, size_t size, int repeats) {
    double best = 0.0;

    for (int r = 0; r < repeats; r++) {
        double t0 = gt_now_ms();

        memcpy(dst, src, size);
        double ms = gt_now_ms() - t0;
        if (ms <= 0.0) {
            continue;
        }
        double mbps = (double)size / BYTES_PER_MIB / (ms / 1e3);
        if (mbps > best) {
            best = mbps;
        }
    }
    return best;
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

// Time in ms to read 8 MiB at read_mbps, the figure the original printed.
static double read_8mib_ms(double read_mbps) {
    return READ_REFERENCE_MIB * 1024.0 / (read_mbps > 0.0 ? read_mbps : 1.0);
}

static void bench_type(uint32_t type, double write_mbps, double read_mbps) {
    char key[NAME_LEN];

    snprintf(key, sizeof(key), "type%u_write", type);
    gt_bench(key, write_mbps, "MB/s");
    snprintf(key, sizeof(key), "type%u_read", type);
    gt_bench(key, read_mbps, "MB/s");
    snprintf(key, sizeof(key), "type%u_read_8mib", type);
    gt_bench(key, read_8mib_ms(read_mbps), "ms");
}

// Times and checks one host-visible memory type. Returns 1 when the type was
// tested (its CHECK lines were printed), 0 when it could not be allocated.
static int test_type(const struct gt_vk *vk, uint32_t type, const struct options *opt,
                     uint32_t *src, uint32_t *dst) {
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = opt->size,
        .memoryTypeIndex = type,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void *map = NULL;
    size_t words = opt->size / sizeof(uint32_t);
    char name[NAME_LEN];
    char flags[FLAGS_LEN];
    VkResult r;

    flag_text(vk->memory.memoryTypes[type].propertyFlags, flags, sizeof(flags));
    r = vkAllocateMemory(vk->device, &ai, NULL, &mem);
    if (r != VK_SUCCESS) {
        fprintf(stderr, "type %u %s: allocation of %zu bytes failed (VkResult %d), not tested\n",
                type, flags, opt->size, (int)r);
        return 0;
    }
    r = vkMapMemory(vk->device, mem, 0, VK_WHOLE_SIZE, 0, &map);
    snprintf(name, sizeof(name), "type%u-map", type);
    if (!gt_check(name, r == VK_SUCCESS, "%s", flags)) {
        fprintf(stderr, "type %u %s: vkMapMemory failed (VkResult %d)\n", type, flags, (int)r);
        vkFreeMemory(vk->device, mem, NULL);
        return 1;
    }

    fill_pattern(src, words, type + 1u);
    memset(dst, 0, opt->size);
    double write_mbps = best_mbps(map, src, opt->size, opt->repeats);
    double read_mbps = best_mbps(dst, map, opt->size, opt->repeats);
    size_t bad = first_mismatch(dst, src, words);

    snprintf(name, sizeof(name), "type%u-readback", type);
    if (bad == words) {
        gt_check(name, 1, "%s, %zu bytes", flags, opt->size);
    } else {
        gt_check(name, 0, "%s, word %zu is 0x%08x, wrote 0x%08x", flags, bad, dst[bad], src[bad]);
    }
    bench_type(type, write_mbps, read_mbps);
    if (opt->verbose) {
        fprintf(stderr, "type %u %s: write %.0f MB/s, read %.0f MB/s (8 MiB read %.2f ms)\n", type,
                flags, write_mbps, read_mbps, read_8mib_ms(read_mbps));
    }
    vkUnmapMemory(vk->device, mem);
    vkFreeMemory(vk->device, mem, NULL);
    return 1;
}

int main(int argc, char **argv) {
    struct gt_vk_config cfg = {
        .app_name = "vk_mapbw",
        .queue_count = 1,
    };
    struct options opt;
    struct gt_vk vk;
    uint32_t *src = NULL;
    uint32_t *dst = NULL;
    uint32_t visible = 0;
    uint32_t tested = 0;
    int rc;

    rc = parse_options(argc, argv, &opt);
    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    src = malloc(opt.size);
    dst = malloc(opt.size);
    if (src == NULL || dst == NULL) {
        fprintf(stderr, "error: out of memory for two %zu byte buffers\n", opt.size);
        free(src);
        free(dst);
        return GT_EXIT_ERROR;
    }
    rc = gt_vk_init(&vk, &cfg);
    if (rc != 0) {
        free(src);
        free(dst);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if (gt_bench_open(opt.bench_path) != 0) {
        gt_vk_fini(&vk);
        free(src);
        free(dst);
        return GT_EXIT_ERROR;
    }
    if (opt.verbose) {
        fprintf(stderr, "DEVICE %s\n", vk.properties.deviceName);
    }
    for (uint32_t t = 0; t < vk.memory.memoryTypeCount; t++) {
        VkMemoryPropertyFlags flags = vk.memory.memoryTypes[t].propertyFlags;

        if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0) {
            continue;
        }
        visible++;
        tested += (uint32_t)test_type(&vk, t, &opt, src, dst);
    }
    gt_check("host-visible-types", tested > 0, "tested %u of %u", tested, visible);

    gt_vk_fini(&vk);
    free(src);
    free(dst);
    return gt_exit_code();
}
