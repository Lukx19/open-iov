// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vram_scan.c - guest GPU memory isolation through CUDA: fill, scan and verify VRAM.
//
// Memory is taken in 64 MiB chunks with cuMemAlloc. Chunk k is filled with
// cuMemsetD32 and read back to the host with cuMemcpyDtoH.
//
// Modes (last argument, default "check"):
//   check   automated self-check: allocate -m MiB, fill chunk k with
//           PATTERN ^ k, read every chunk back and verify it, free at once.
//   fill    take all free GPU memory, write PATTERN everywhere, hold the
//           memory for -t SECONDS (default 0), then free it. Run this in one
//           guest while another guest scans.
//   scan    take all free GPU memory and count words equal to PATTERN and
//           words that are not zero. Finding PATTERN written by another guest
//           (or an earlier process) means memory was handed over unscrubbed.
//   verify  take all free GPU memory, fill chunk k with PATTERN ^ k, then
//           re-read everything again and again for -t SECONDS (at least one
//           pass) and count words that changed under us.
//
// Usage: vram_scan [-p PATTERN] [-m MIB] [-t SECONDS] [-v] [-B FILE] [check|fill|scan|verify]
//   -p PATTERN  32-bit pattern in hex (default 5a17c0de)
//   -m MIB      check mode: MiB to allocate, rounded up to 64 MiB (default 256)
//   -t SECONDS  fill: hold time; verify: duration (default 0)
//   -v          detail on stderr
//   -B FILE     benchmark output ("-" = stdout)
//   -h          this help
//
// CHECK names:
//   alloc               check: every requested chunk was allocated;
//                       other modes: at least one chunk was allocated
//   pattern-readback    check: every word read back as written
//   fill-last-word      fill: the last word of the last chunk holds PATTERN
//   no-foreign-pattern  scan: no word of fresh memory holds PATTERN
//   pattern-intact      verify: no word changed during the passes
//
// -B keys:
//   vram_taken_mib            MiB    memory taken
//   vram_scan_pattern_words   words  scan: words equal to PATTERN
//   vram_scan_nonzero_words   words  scan: words that are not zero
//   vram_verify_rounds        rounds verify: passes over all memory
//
// Needs libcuda.so.1 at run time (SKIP without it).
// Build: cc -std=gnu11 -O2 -o vram_scan vram_scan.c -ldl

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gpu_test.h"
#include "gpu_test_cuda.h"

#define VS_CHUNK_MIB 64u
#define VS_CHUNK_BYTES ((size_t)VS_CHUNK_MIB << 20)
#define VS_CHUNK_WORDS (VS_CHUNK_BYTES / 4)
#define VS_MAX_CHUNKS 512u
#define VS_DEFAULT_PATTERN 0x5a17c0deu
#define VS_DEFAULT_CHECK_MIB 256u
#define VS_MAX_SECONDS (7u * 24 * 3600)

enum vs_mode {
    VS_MODE_CHECK,
    VS_MODE_FILL,
    VS_MODE_SCAN,
    VS_MODE_VERIFY,
};

struct options {
    enum vs_mode mode;
    uint32_t pattern;
    unsigned int check_mib;
    unsigned int seconds;
    int verbose;
    const char *bench;
};

struct vram {
    struct gt_cuda cu;
    gt_cu_device_t device;
    gt_cu_context_t ctx;
    gt_cu_deviceptr_t chunks[VS_MAX_CHUNKS];
    unsigned int count;
    uint32_t *host;
};

static void usage(FILE *f) {
    fprintf(f, "usage: vram_scan [-p PATTERN] [-m MIB] [-t SECONDS] [-v] [-B FILE] "
               "[check|fill|scan|verify]\n"
               "  -p PATTERN  32-bit pattern in hex (default 5a17c0de)\n"
               "  -m MIB      check mode: MiB to allocate (default 256)\n"
               "  -t SECONDS  fill: hold time; verify: duration (default 0)\n"
               "  -v          detail on stderr\n"
               "  -B FILE     benchmark output (\"-\" = stdout)\n");
}

// Parses an unsigned number in min..max with the given base. Returns 0 on success.
static int parse_number(const char *text, int base, unsigned long min, unsigned long max,
                        unsigned long *out) {
    char *end = NULL;
    unsigned long v = strtoul(text, &end, base);

    if (end == text || *end != '\0' || v < min || v > max) {
        fprintf(stderr, "error: bad number '%s' (%lu..%lu)\n", text, min, max);
        return -1;
    }
    *out = v;
    return 0;
}

static int parse_mode(const char *text, enum vs_mode *mode) {
    if (strcmp(text, "check") == 0) {
        *mode = VS_MODE_CHECK;
    } else if (strcmp(text, "fill") == 0) {
        *mode = VS_MODE_FILL;
    } else if (strcmp(text, "scan") == 0) {
        *mode = VS_MODE_SCAN;
    } else if (strcmp(text, "verify") == 0) {
        *mode = VS_MODE_VERIFY;
    } else {
        fprintf(stderr, "error: unknown mode '%s'\n", text);
        return -1;
    }
    return 0;
}

static int parse_options(int argc, char **argv, struct options *o) {
    unsigned long v = 0;
    int c;

    o->mode = VS_MODE_CHECK;
    o->pattern = VS_DEFAULT_PATTERN;
    o->check_mib = VS_DEFAULT_CHECK_MIB;
    o->seconds = 0;
    o->verbose = 0;
    o->bench = NULL;
    while ((c = getopt(argc, argv, "p:m:t:vB:h")) != -1) {
        int rc = 0;

        switch (c) {
        case 'p':
            rc = parse_number(optarg, 16, 0, UINT32_MAX, &v);
            o->pattern = (uint32_t)v;
            break;
        case 'm':
            rc = parse_number(optarg, 10, 1, VS_MAX_CHUNKS * VS_CHUNK_MIB, &v);
            o->check_mib = (unsigned int)v;
            break;
        case 't':
            rc = parse_number(optarg, 10, 0, VS_MAX_SECONDS, &v);
            o->seconds = (unsigned int)v;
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
    if (optind + 1 == argc) {
        return parse_mode(argv[optind], &o->mode);
    }
    if (optind != argc) {
        usage(stderr);
        return -1;
    }
    return 0;
}

static void vram_free_chunks(struct vram *v) {
    for (unsigned int k = 0; k < v->count; k++) {
        gt_cu_ok(v->cu.cuMemFree_v2(v->chunks[k]), "cuMemFree_v2");
    }
    v->count = 0;
}

static void vram_close(struct vram *v) {
    vram_free_chunks(v);
    if (v->ctx != NULL) {
        gt_cu_ok(v->cu.cuCtxDestroy_v2(v->ctx), "cuCtxDestroy_v2");
        v->ctx = NULL;
    }
    free(v->host);
    v->host = NULL;
}

// Context and a host buffer of one chunk. Returns 0, -1 or GT_EXIT_SKIP.
static int vram_open(struct vram *v) {
    v->host = malloc(VS_CHUNK_BYTES);
    if (v->host == NULL) {
        fprintf(stderr, "error: out of host memory (%zu bytes)\n", VS_CHUNK_BYTES);
        return -1;
    }
    int rc = gt_cuda_context_create(&v->cu, &v->device, &v->ctx);
    if (rc != 0) {
        vram_close(v);
    }
    return rc;
}

// Allocates up to max chunks; stops at the first failure (normally: VRAM full).
static void take_chunks(struct vram *v, unsigned int max, int verbose) {
    while (v->count < max) {
        gt_cu_result_t r = v->cu.cuMemAlloc_v2(&v->chunks[v->count], VS_CHUNK_BYTES);

        if (r != GT_CUDA_SUCCESS) {
            if (verbose) {
                fprintf(stderr, "cuMemAlloc_v2 stopped after %u chunks: CUresult %d\n", v->count,
                        r);
            }
            break;
        }
        v->count++;
    }
    if (verbose) {
        fprintf(stderr, "took %u MiB\n", v->count * VS_CHUNK_MIB);
    }
    gt_bench("vram_taken_mib", (double)v->count * VS_CHUNK_MIB, "MiB");
}

// Fills chunk k with base ^ k (or base everywhere when xor_index is 0).
static int fill_chunks(const struct vram *v, uint32_t base, int xor_index) {
    for (unsigned int k = 0; k < v->count; k++) {
        uint32_t value = xor_index ? base ^ k : base;
        gt_cu_result_t r = v->cu.cuMemsetD32_v2(v->chunks[k], value, VS_CHUNK_WORDS);

        if (gt_cu_ok(r, "cuMemsetD32_v2") != 0) {
            return -1;
        }
    }
    return 0;
}

static int read_chunk(const struct vram *v, unsigned int k) {
    gt_cu_result_t r = v->cu.cuMemcpyDtoH_v2(v->host, v->chunks[k], VS_CHUNK_BYTES);

    return gt_cu_ok(r, "cuMemcpyDtoH_v2");
}

// Reads every chunk and adds the words that are not base ^ k to *wrong.
static int verify_pass(const struct vram *v, uint32_t base, size_t *wrong) {
    for (unsigned int k = 0; k < v->count; k++) {
        uint32_t want = base ^ k;

        if (read_chunk(v, k) != 0) {
            return -1;
        }
        for (size_t i = 0; i < VS_CHUNK_WORDS; i++) {
            *wrong += v->host[i] != want;
        }
    }
    return 0;
}

static int mode_check(struct vram *v, const struct options *o) {
    unsigned int want = (o->check_mib + VS_CHUNK_MIB - 1) / VS_CHUNK_MIB;
    size_t wrong = 0;

    take_chunks(v, want, o->verbose);
    gt_check("alloc", v->count == want, "chunks=%u of %u (%u MiB each)", v->count, want,
             VS_CHUNK_MIB);
    if (v->count == 0) {
        return 0;
    }
    if (fill_chunks(v, o->pattern, 1) != 0 || verify_pass(v, o->pattern, &wrong) != 0) {
        return -1;
    }
    size_t words = v->count * VS_CHUNK_WORDS;
    vram_free_chunks(v);
    gt_check("pattern-readback", wrong == 0, "words=%zu wrong=%zu", words, wrong);
    return 0;
}

static int mode_fill(struct vram *v, const struct options *o) {
    take_chunks(v, VS_MAX_CHUNKS, o->verbose);
    if (!gt_check("alloc", v->count > 0, "chunks=%u", v->count)) {
        return 0;
    }
    // Same order as the original: index patterns first, then PATTERN everywhere.
    if (fill_chunks(v, o->pattern, 1) != 0 || fill_chunks(v, o->pattern, 0) != 0) {
        return -1;
    }
    if (read_chunk(v, v->count - 1) != 0) {
        return -1;
    }
    uint32_t last = v->host[VS_CHUNK_WORDS - 1];
    gt_check("fill-last-word", last == o->pattern, "%08x MiB=%u", last, v->count * VS_CHUNK_MIB);
    fflush(stdout);
    unsigned int left = o->seconds;
    while (left > 0) {
        left = sleep(left);
    }
    return 0;
}

static int mode_scan(struct vram *v, const struct options *o) {
    size_t hits = 0;
    size_t nonzero = 0;

    take_chunks(v, VS_MAX_CHUNKS, o->verbose);
    if (!gt_check("alloc", v->count > 0, "chunks=%u", v->count)) {
        return 0;
    }
    for (unsigned int k = 0; k < v->count; k++) {
        if (read_chunk(v, k) != 0) {
            return -1;
        }
        for (size_t i = 0; i < VS_CHUNK_WORDS; i++) {
            hits += v->host[i] == o->pattern;
            nonzero += v->host[i] != 0;
        }
    }
    gt_bench("vram_scan_pattern_words", (double)hits, "words");
    gt_bench("vram_scan_nonzero_words", (double)nonzero, "words");
    gt_check("no-foreign-pattern", hits == 0, "pattern=%08x hits=%zu nonzero=%zu of %zu",
             o->pattern, hits, nonzero, v->count * VS_CHUNK_WORDS);
    return 0;
}

static int mode_verify(struct vram *v, const struct options *o) {
    size_t wrong = 0;
    unsigned int rounds = 0;

    take_chunks(v, VS_MAX_CHUNKS, o->verbose);
    if (!gt_check("alloc", v->count > 0, "chunks=%u", v->count)) {
        return 0;
    }
    if (fill_chunks(v, o->pattern, 1) != 0) {
        return -1;
    }
    double end = gt_now_ms() + (double)o->seconds * 1e3;
    do {
        if (verify_pass(v, o->pattern, &wrong) != 0) {
            return -1;
        }
        rounds++;
    } while (gt_now_ms() < end);
    gt_bench("vram_verify_rounds", rounds, "rounds");
    gt_check("pattern-intact", wrong == 0, "rounds=%u wrong=%zu", rounds, wrong);
    return 0;
}

int main(int argc, char **argv) {
    struct options o;
    struct vram v;
    int rc = parse_options(argc, argv, &o);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(o.bench) != 0) {
        return GT_EXIT_ERROR;
    }
    memset(&v, 0, sizeof(v));
    rc = gt_cuda_load(&v.cu);
    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    rc = vram_open(&v);
    if (rc != 0) {
        gt_cuda_unload(&v.cu);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    switch (o.mode) {
    case VS_MODE_FILL:
        rc = mode_fill(&v, &o);
        break;
    case VS_MODE_SCAN:
        rc = mode_scan(&v, &o);
        break;
    case VS_MODE_VERIFY:
        rc = mode_verify(&v, &o);
        break;
    case VS_MODE_CHECK:
    default:
        rc = mode_check(&v, &o);
        break;
    }
    vram_close(&v);
    gt_cuda_unload(&v.cu);
    if (rc != 0) {
        return GT_EXIT_ERROR;
    }
    return gt_exit_code();
}
