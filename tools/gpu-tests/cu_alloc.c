// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// cu_alloc.c - cost of small CUDA allocations.
//
// Times the first cuInit and the CUDA context creation once, then for each
// size (64 KiB, 256 KiB, 1 MiB, 16 MiB) cuMemAlloc and cuMemFree of device
// memory, and cuMemAllocHost and cuMemFreeHost of pinned host memory, REPEATS
// times each. One device allocation of each size is filled with cuMemsetD32
// and read back with cuMemcpyDtoH; the first word that differs fails the
// check.
//
// Usage: cu_alloc [-r REPEATS] [-v] [-B FILE] [-h]
//   -r REPEATS  timed calls of each kind (default 20, max 10000)
//   -v          print one line per measurement on stderr
//   -B FILE     append benchmark lines to FILE ("-" = stdout)
//   -h          show this help
//
// CHECK lines:
//   alloc-device    every cuMemAlloc and cuMemFree succeeded
//   alloc-host      every cuMemAllocHost and cuMemFreeHost succeeded
//   memset-readback a cuMemsetD32 value read back from each size
//   ctx-destroy     the context was destroyed without an error
//
// -B keys:
//   cuda_init, in ms: the first cuInit (one call)
//   ctx_create, in ms: cuDeviceGet and cuCtxCreate after it (one call)
//   alloc_<kind>_<size>k_median, alloc_<kind>_<size>k_max,
//   free_<kind>_<size>k_median, free_<kind>_<size>k_max
//     (kind device or host; size 64, 256, 1024 or 16384), in us, median and maximum
//     over REPEATS calls
//
// Build: cc -std=gnu11 -O2 -o cu_alloc cu_alloc.c -ldl

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gpu_test.h"
#include "gpu_test_cuda.h"

#define DEFAULT_REPEATS 20ul
#define MAX_REPEATS 10000ul
#define KEY_LEN 64
#define FILL_VALUE 0x5a17c0deu

static const size_t sizes_kib[] = {64, 256, 1024, 16384};
#define SIZE_COUNT (sizeof(sizes_kib) / sizeof(sizes_kib[0]))

struct options {
    int repeats;
    int verbose;
    const char *bench_path;
};

static void usage(FILE *out) {
    fprintf(out, "usage: cu_alloc [-r REPEATS] [-v] [-B FILE] [-h]\n"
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

static void report_pair(const struct options *opt, const char *kind, size_t size, double *alloc_ms,
                        double *free_ms) {
    char key[KEY_LEN];

    snprintf(key, sizeof(key), "alloc_%s_%zuk", kind, size / 1024);
    report(opt, key, alloc_ms, opt->repeats);
    snprintf(key, sizeof(key), "free_%s_%zuk", kind, size / 1024);
    report(opt, key, free_ms, opt->repeats);
}

// Times cuMemAlloc and cuMemFree of @size bytes. Returns 0 when every call
// succeeded.
static int time_device(const struct gt_cuda *cu, const struct options *opt, size_t size,
                       double *alloc_ms, double *free_ms) {
    for (int i = 0; i < opt->repeats; i++) {
        gt_cu_deviceptr_t ptr = 0;
        double t0 = gt_now_ms();

        if (gt_cu_ok(cu->cuMemAlloc_v2(&ptr, size), "cuMemAlloc") != 0) {
            return -1;
        }
        double t1 = gt_now_ms();
        if (gt_cu_ok(cu->cuMemFree_v2(ptr), "cuMemFree") != 0) {
            return -1;
        }
        double t2 = gt_now_ms();
        alloc_ms[i] = t1 - t0;
        free_ms[i] = t2 - t1;
    }
    report_pair(opt, "device", size, alloc_ms, free_ms);
    return 0;
}

// Times cuMemAllocHost and cuMemFreeHost of @size bytes. Returns 0 when every
// call succeeded.
static int time_host(const struct gt_cuda *cu, const struct options *opt, size_t size,
                     double *alloc_ms, double *free_ms) {
    for (int i = 0; i < opt->repeats; i++) {
        void *ptr = NULL;
        double t0 = gt_now_ms();

        if (gt_cu_ok(cu->cuMemAllocHost_v2(&ptr, size), "cuMemAllocHost") != 0) {
            return -1;
        }
        double t1 = gt_now_ms();
        if (gt_cu_ok(cu->cuMemFreeHost(ptr), "cuMemFreeHost") != 0) {
            return -1;
        }
        double t2 = gt_now_ms();
        alloc_ms[i] = t1 - t0;
        free_ms[i] = t2 - t1;
    }
    report_pair(opt, "host", size, alloc_ms, free_ms);
    return 0;
}

// Fills a new allocation of @size bytes with cuMemsetD32 and reads it back.
// Returns 0 when every word matched, 1 on a mismatch, -1 on an error.
static int check_memset(const struct gt_cuda *cu, size_t size) {
    size_t words = size / sizeof(uint32_t);
    gt_cu_deviceptr_t ptr = 0;
    uint32_t *back = malloc(size);
    int rc = -1;

    if (back == NULL) {
        fprintf(stderr, "error: out of memory for a %zu KiB readback\n", size / 1024);
        return -1;
    }
    if (gt_cu_ok(cu->cuMemAlloc_v2(&ptr, size), "cuMemAlloc") != 0) {
        free(back);
        return -1;
    }
    if (gt_cu_ok(cu->cuMemsetD32_v2(ptr, FILL_VALUE, words), "cuMemsetD32") == 0 &&
        gt_cu_ok(cu->cuMemcpyDtoH_v2(back, ptr, size), "cuMemcpyDtoH") == 0) {
        rc = 0;
        for (size_t j = 0; j < words; j++) {
            if (back[j] != FILL_VALUE) {
                fprintf(stderr, "error: %zu KiB allocation word %zu is 0x%08x\n", size / 1024, j,
                        back[j]);
                rc = 1;
                break;
            }
        }
    }
    if (gt_cu_ok(cu->cuMemFree_v2(ptr), "cuMemFree") != 0 && rc == 0) {
        rc = -1;
    }
    free(back);
    return rc;
}

int main(int argc, char **argv) {
    struct options opt;
    struct gt_cuda cu;
    gt_cu_device_t device;
    gt_cu_context_t ctx = NULL;
    double *a = NULL;
    double *b = NULL;
    int rc;

    rc = parse_options(argc, argv, &opt);
    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    a = calloc((size_t)opt.repeats, sizeof(*a));
    b = calloc((size_t)opt.repeats, sizeof(*b));
    if (a == NULL || b == NULL) {
        fprintf(stderr, "error: out of memory for %d timings\n", opt.repeats);
        free(a);
        free(b);
        return GT_EXIT_ERROR;
    }
    rc = gt_cuda_load(&cu);
    if (rc != 0) {
        free(a);
        free(b);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    // The first cuInit alone; gt_cuda_context_create() calls it again (a no-op
    // then). A failed first cuInit ends the run here: SKIP without a device.
    double t0 = gt_now_ms();
    gt_cu_result_t init_r = cu.cuInit(0);
    double t1 = gt_now_ms();
    if (init_r == GT_CUDA_ERROR_NO_DEVICE) {
        rc = gt_skip("no CUDA device");
    } else if (gt_cu_ok(init_r, "cuInit") != 0) {
        rc = -1;
    } else {
        rc = gt_cuda_context_create(&cu, &device, &ctx);
    }
    double t2 = gt_now_ms();
    double init_ms = t1 - t0;
    double ctx_ms = t2 - t1;
    if (rc != 0) {
        gt_cuda_unload(&cu);
        free(a);
        free(b);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if (gt_bench_open(opt.bench_path) != 0) {
        cu.cuCtxDestroy_v2(ctx);
        gt_cuda_unload(&cu);
        free(a);
        free(b);
        return GT_EXIT_ERROR;
    }
    gt_bench("cuda_init", init_ms, "ms");
    gt_bench("ctx_create", ctx_ms, "ms");
    if (opt.verbose) {
        fprintf(stderr, "%-28s %.3f ms\n%-28s %.3f ms\n", "cuda_init", init_ms, "ctx_create",
                ctx_ms);
    }

    int dev_ok = 1;
    int host_ok = 1;
    int fill_rc = 0;

    for (size_t s = 0; s < SIZE_COUNT; s++) {
        size_t size = sizes_kib[s] * 1024;

        if (dev_ok) {
            dev_ok = time_device(&cu, &opt, size, a, b) == 0;
        }
        if (host_ok) {
            host_ok = time_host(&cu, &opt, size, a, b) == 0;
        }
        if (fill_rc == 0) {
            fill_rc = check_memset(&cu, size);
        }
    }
    gt_check("alloc-device", dev_ok, "%d allocations and frees of each of %zu sizes", opt.repeats,
             SIZE_COUNT);
    gt_check("alloc-host", host_ok, "%d allocations and frees of each of %zu sizes", opt.repeats,
             SIZE_COUNT);
    gt_check("memset-readback", fill_rc == 0, "one allocation of each of %zu sizes", SIZE_COUNT);

    gt_check("ctx-destroy", gt_cu_ok(cu.cuCtxDestroy_v2(ctx), "cuCtxDestroy") == 0,
             "context destroyed");
    gt_cuda_unload(&cu);
    free(a);
    free(b);
    return gt_exit_code();
}
