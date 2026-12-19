// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vram_scan.c - guest GPU memory isolation through CUDA: fill, scan and verify VRAM.
//
// Memory is taken in 64 MiB chunks with cuMemAlloc, at most -m MiB (default
// 256; -m 0 takes all free memory, up to 32 GiB). Chunk k is filled with
// cuMemsetD32 and read back to the host with cuMemcpyDtoH. A "stale" word is
// one that equals PATTERN ^ k for some chunk index k < 512, which covers both
// fill styles; PATTERN must be at least 512, so no stale value is zero.
//
// Modes (last argument, default "check"):
//   check   automated two-client test. A child process (its own CUDA context,
//           so its own client in the guest driver) fills -m MiB with
//           PATTERN ^ k, verifies all of it and exits. Then this process
//           allocates -m MiB and reads it BEFORE writing: fresh memory must
//           be all zero, and stale words mean memory was handed from one
//           client to the next without being cleared. Finally it fills chunk
//           k with PATTERN ^ k and verifies every word.
//   fill    fill -m MiB with PATTERN, hold it for -t SECONDS (default 0), then
//           free it. Run this in one guest or process while another scans.
//   scan    allocate -m MiB and count stale and nonzero words, without
//           writing. Stale words left by another guest or an earlier process
//           mean memory was handed over unscrubbed.
//   verify  fill chunk k of -m MiB with PATTERN ^ k, then re-read everything
//           again and again for -t SECONDS (at least one pass) and count words
//           that changed under us.
//
// Usage: vram_scan [-p PATTERN] [-m MIB] [-t SECONDS] [-v] [-B FILE] [check|fill|scan|verify]
//   -p PATTERN  32-bit pattern in hex, at least 0x200 (default 5a17c0de)
//   -m MIB      MiB to allocate, rounded up to 64 MiB; 0 = all free memory
//               (default 256)
//   -t SECONDS  fill: hold time; verify: duration (default 0)
//   -v          detail on stderr
//   -B FILE     benchmark output ("-" = stdout)
//   -h          this help
//
// CHECK names:
//   prior-client        check: the child allocated, filled and verified every
//                       chunk
//   alloc               every requested chunk was allocated; -m 0: memory ran
//                       out (CUDA_ERROR_OUT_OF_MEMORY) before the 32 GiB cap
//   coverage            check: this process took at least as many chunks as
//                       the child filled
//   no-stale-pattern    check, scan: no word of fresh memory holds a stale
//                       pattern
//   fresh-zero          check, scan: every word of fresh memory is zero
//   pattern-readback    check: every word read back as written
//   fill-last-word      fill: the last word of the last chunk holds PATTERN
//   pattern-intact      verify: no word changed during the passes
//
// -B keys:
//   vram_taken_mib            MiB    memory taken by this process
//   vram_child_mib            MiB    check: memory the child filled
//   vram_stale_words          words  check, scan: stale words in fresh memory
//   vram_nonzero_words        words  check, scan: nonzero words in fresh memory
//   vram_verify_rounds        rounds verify: passes over all memory
//
// Limitation: CUDA does not expose physical addresses. A scan that finds no
// stale words proves nothing about pages it was not given; use -m 0 in both
// clients to cover all free memory.
//
// Needs libcuda.so.1 at run time (SKIP without it).
// Build: cc -std=gnu11 -O2 -o vram_scan vram_scan.c -ldl

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "gpu_test.h"
#include "gpu_test_cuda.h"

#define VS_CHUNK_MIB 64u
#define VS_CHUNK_BYTES ((size_t)VS_CHUNK_MIB << 20)
#define VS_CHUNK_WORDS (VS_CHUNK_BYTES / 4)
#define VS_MAX_CHUNKS 512u
#define VS_DEFAULT_PATTERN 0x5a17c0deu
#define VS_DEFAULT_MIB 256u
#define VS_MAX_SECONDS (7u * 24 * 3600)

// Exit codes of the check-mode child.
#define VS_CHILD_FILLED 0
#define VS_CHILD_PARTIAL 3

enum vs_mode {
    VS_MODE_CHECK,
    VS_MODE_FILL,
    VS_MODE_SCAN,
    VS_MODE_VERIFY,
};

struct options {
    enum vs_mode mode;
    uint32_t pattern;
    unsigned int mib;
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
    gt_cu_result_t stop; // why allocation stopped; SUCCESS: it reached its limit
    uint32_t *host;
};

static void usage(FILE *f) {
    fprintf(f, "usage: vram_scan [-p PATTERN] [-m MIB] [-t SECONDS] [-v] [-B FILE] "
               "[check|fill|scan|verify]\n"
               "  -p PATTERN  32-bit pattern in hex, at least 0x200 (default 5a17c0de)\n"
               "  -m MIB      MiB to allocate; 0 = all free memory (default 256)\n"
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
    o->mib = VS_DEFAULT_MIB;
    o->seconds = 0;
    o->verbose = 0;
    o->bench = NULL;
    while ((c = getopt(argc, argv, "p:m:t:vB:h")) != -1) {
        int rc = 0;

        switch (c) {
        case 'p':
            // PATTERN ^ k must never be zero, which looks like cleared memory.
            rc = parse_number(optarg, 16, VS_MAX_CHUNKS, UINT32_MAX, &v);
            o->pattern = (uint32_t)v;
            break;
        case 'm':
            rc = parse_number(optarg, 10, 0, VS_MAX_CHUNKS * VS_CHUNK_MIB, &v);
            o->mib = (unsigned int)v;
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

// Chunks to take: -m rounded up, or every chunk the driver gives for -m 0.
static unsigned int wanted_chunks(const struct options *o) {
    if (o->mib == 0) {
        return VS_MAX_CHUNKS;
    }
    return (o->mib + VS_CHUNK_MIB - 1) / VS_CHUNK_MIB;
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

// Allocates up to max chunks; stops at the first failure and records it.
// Returns 0 when it stopped at max or for lack of memory, -1 on another error.
static int take_chunks(struct vram *v, unsigned int max, int verbose) {
    v->stop = GT_CUDA_SUCCESS;
    while (v->count < max) {
        gt_cu_result_t r = v->cu.cuMemAlloc_v2(&v->chunks[v->count], VS_CHUNK_BYTES);

        if (r != GT_CUDA_SUCCESS) {
            v->stop = r;
            break;
        }
        v->count++;
    }
    if (verbose) {
        fprintf(stderr, "took %u MiB, stop CUresult %d\n", v->count * VS_CHUNK_MIB, v->stop);
    }
    if (v->stop != GT_CUDA_SUCCESS && v->stop != GT_CUDA_ERROR_OUT_OF_MEMORY) {
        fprintf(stderr, "error: cuMemAlloc_v2 failed after %u chunks: CUresult %d\n", v->count,
                v->stop);
        return -1;
    }
    return 0;
}

// True when the chunks cover what -m asked for: every requested chunk, or
// for -m 0 all memory up to an out-of-memory error.
static int chunks_complete(const struct vram *v, const struct options *o) {
    if (o->mib == 0) {
        return v->count > 0 && v->stop == GT_CUDA_ERROR_OUT_OF_MEMORY;
    }
    return v->count == wanted_chunks(o);
}

// Takes the chunks for -m and reports them. Returns 1 when enough were
// taken, 0 when not, -1 on an allocation error other than out of memory.
static int take_and_check(struct vram *v, const struct options *o) {
    if (take_chunks(v, wanted_chunks(o), o->verbose) != 0) {
        return -1;
    }
    gt_bench("vram_taken_mib", (double)v->count * VS_CHUNK_MIB, "MiB");
    if (o->mib == 0) {
        return gt_check("alloc", chunks_complete(v, o),
                        "chunks=%u (all free memory, %u MiB each, stop CUresult %d)", v->count,
                        VS_CHUNK_MIB, v->stop);
    }
    return gt_check("alloc", chunks_complete(v, o), "chunks=%u of %u (%u MiB each)", v->count,
                    wanted_chunks(o), VS_CHUNK_MIB);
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

// Reads fresh chunks without writing them: no stale pattern, all zero.
static int scan_fresh(const struct vram *v, const struct options *o) {
    size_t stale = 0;
    size_t nonzero = 0;
    size_t words = v->count * VS_CHUNK_WORDS;

    for (unsigned int k = 0; k < v->count; k++) {
        if (read_chunk(v, k) != 0) {
            return -1;
        }
        for (size_t i = 0; i < VS_CHUNK_WORDS; i++) {
            uint32_t w = v->host[i];

            stale += (w ^ o->pattern) < VS_MAX_CHUNKS;
            nonzero += w != 0;
        }
    }
    gt_bench("vram_stale_words", (double)stale, "words");
    gt_bench("vram_nonzero_words", (double)nonzero, "words");
    gt_check("no-stale-pattern", stale == 0, "pattern=%08x stale=%zu of %zu", o->pattern, stale,
             words);
    gt_check("fresh-zero", nonzero == 0, "nonzero=%zu of %zu", nonzero, words);
    return 0;
}

// Check-mode child: its own CUDA client fills -m MiB, verifies all of it,
// writes the chunk count to @fd and exits.
static int child_fill(struct vram *v, const struct options *o, int fd) {
    size_t wrong = 0;
    int rc = vram_open(v);

    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if (take_chunks(v, wanted_chunks(o), o->verbose) != 0) {
        vram_close(v);
        return GT_EXIT_ERROR;
    }
    rc = chunks_complete(v, o) ? VS_CHILD_FILLED : VS_CHILD_PARTIAL;
    if (fill_chunks(v, o->pattern, 1) != 0 || verify_pass(v, o->pattern, &wrong) != 0) {
        rc = GT_EXIT_ERROR;
    } else if (wrong != 0) {
        fprintf(stderr, "child: %zu words read back wrong\n", wrong);
        rc = GT_EXIT_ERROR;
    } else if (o->verbose) {
        fprintf(stderr, "child: filled and verified %u MiB\n", v->count * VS_CHUNK_MIB);
    }
    if (write(fd, &v->count, sizeof(v->count)) != (ssize_t)sizeof(v->count)) {
        rc = GT_EXIT_ERROR;
    }
    vram_close(v);
    return rc;
}

// Runs child_fill() in a new process; its stdout is discarded. Returns its
// exit code and sets *chunks, or returns -1 when it could not run or was killed.
static int run_prior_client(struct vram *v, const struct options *o, unsigned int *chunks) {
    int status = 0;
    int pipe_fd[2];
    pid_t pid;

    *chunks = 0;
    if (pipe(pipe_fd) != 0) {
        perror("pipe");
        return -1;
    }
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid < 0) {
        perror("fork");
        close(pipe_fd[0]);
        close(pipe_fd[1]);
        return -1;
    }
    if (pid == 0) {
        int null_fd = open("/dev/null", O_WRONLY);

        close(pipe_fd[0]);
        if (null_fd < 0 || dup2(null_fd, STDOUT_FILENO) < 0) {
            _exit(GT_EXIT_ERROR);
        }
        close(null_fd);
        // The parent owns the benchmark output.
        gt_report_state.bench = NULL;
        gt_report_state.bench_owned = 0;
        _exit(child_fill(v, o, pipe_fd[1]));
    }
    close(pipe_fd[1]);
    if (read(pipe_fd[0], chunks, sizeof(*chunks)) != (ssize_t)sizeof(*chunks)) {
        *chunks = 0;
    }
    close(pipe_fd[0]);
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            perror("waitpid");
            return -1;
        }
    }
    if (!WIFEXITED(status)) {
        fprintf(stderr, "error: fill client ended with status 0x%x\n", status);
        return -1;
    }
    return WEXITSTATUS(status);
}

static int mode_check(struct vram *v, const struct options *o) {
    unsigned int child_chunks = 0;
    size_t wrong = 0;
    int rc = run_prior_client(v, o, &child_chunks);

    if (rc == GT_EXIT_SKIP) {
        return gt_skip("no CUDA device");
    }
    gt_bench("vram_child_mib", (double)child_chunks * VS_CHUNK_MIB, "MiB");
    if (!gt_check("prior-client", rc == VS_CHILD_FILLED, "exit=%d chunks=%u", rc, child_chunks)) {
        return 0;
    }
    rc = vram_open(v);
    if (rc != 0) {
        return rc;
    }
    rc = take_and_check(v, o);
    if (rc <= 0) {
        return rc;
    }
    if (!gt_check("coverage", v->count >= child_chunks, "chunks=%u child=%u", v->count,
                  child_chunks)) {
        return 0;
    }
    if (scan_fresh(v, o) != 0) {
        return -1;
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
    int rc = take_and_check(v, o);

    if (rc <= 0) {
        return rc;
    }
    if (fill_chunks(v, o->pattern, 0) != 0 || read_chunk(v, v->count - 1) != 0) {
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
    int rc = take_and_check(v, o);

    if (rc <= 0) {
        return rc;
    }
    return scan_fresh(v, o);
}

static int mode_verify(struct vram *v, const struct options *o) {
    size_t wrong = 0;
    unsigned int rounds = 0;
    int rc = take_and_check(v, o);

    if (rc <= 0) {
        return rc;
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
        gt_bench_close();
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    // Check mode forks its first client before this process creates a context.
    if (o.mode != VS_MODE_CHECK) {
        rc = vram_open(&v);
        if (rc != 0) {
            gt_cuda_unload(&v.cu);
            gt_bench_close();
            return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
        }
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
        gt_bench_close();
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    return gt_exit_code();
}
