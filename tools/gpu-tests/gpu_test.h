// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// gpu_test.h - result and benchmark reporting shared by the guest GPU tests.
//
// Every test prints one line per assertion on stdout:
//
//     CHECK <name> PASS|FAIL [detail]
//
// and exits with gt_exit_code(): 0 when every check passed, 1 when one failed.
// A test that cannot run on this machine (no GPU, no CUDA, missing extension)
// exits with GT_EXIT_SKIP (77, the Automake convention) after printing
// "SKIP <reason>". Usage and setup errors exit with GT_EXIT_ERROR.
//
// Benchmark numbers are optional. They are written only when the test was
// started with "-B FILE" ("-B -" means stdout), one "KEY value unit" line per
// metric, so a plain run prints nothing but the CHECK lines.

#ifndef _GPU_TEST_H_
#define _GPU_TEST_H_

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// mingw-w64 (Windows builds) checks printf formats against the C99 printf it
// provides with __USE_MINGW_ANSI_STDIO, which is "gnu_printf" there.
#ifdef __MINGW32__
#define GT_PRINTF_FORMAT(fmt, args) __attribute__((format(gnu_printf, fmt, args)))
#else
#define GT_PRINTF_FORMAT(fmt, args) __attribute__((format(printf, fmt, args)))
#endif

#define GT_EXIT_PASS 0
#define GT_EXIT_FAIL 1
#define GT_EXIT_ERROR 2
#define GT_EXIT_SKIP 77

struct gt_report {
    unsigned int checks;
    unsigned int failed;
    FILE *bench;
    int bench_owned;
};

static struct gt_report gt_report_state;

// Monotonic time in milliseconds.
static inline double gt_now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

// Opens the benchmark output named by -B. Returns 0 on success.
static inline int gt_bench_open(const char *path) {
    if (path == NULL) {
        return 0;
    }
    if (strcmp(path, "-") == 0) {
        gt_report_state.bench = stdout;
        gt_report_state.bench_owned = 0;
        return 0;
    }
    gt_report_state.bench = fopen(path, "a");
    if (gt_report_state.bench == NULL) {
        perror(path);
        return -1;
    }
    gt_report_state.bench_owned = 1;
    return 0;
}

static inline int gt_bench_enabled(void) {
    return gt_report_state.bench != NULL;
}

// Writes one "KEY value unit" line when benchmark output is enabled.
static inline void gt_bench(const char *key, double value, const char *unit) {
    if (gt_report_state.bench == NULL) {
        return;
    }
    fprintf(gt_report_state.bench, "%s %.3f %s\n", key, value, unit);
    fflush(gt_report_state.bench);
}

// Records one assertion and prints its CHECK line. Returns ok.
GT_PRINTF_FORMAT(3, 4)
static inline int gt_check(const char *name, int ok, const char *detail_fmt, ...) {
    gt_report_state.checks++;
    if (!ok) {
        gt_report_state.failed++;
    }
    printf("CHECK %s %s", name, ok ? "PASS" : "FAIL");
    if (detail_fmt != NULL && detail_fmt[0] != '\0') {
        va_list ap;

        va_start(ap, detail_fmt);
        putchar(' ');
        vprintf(detail_fmt, ap);
        va_end(ap);
    }
    putchar('\n');
    fflush(stdout);
    return ok;
}

// Prints the SKIP line; the caller then returns GT_EXIT_SKIP.
static inline int gt_skip(const char *reason) {
    printf("SKIP %s\n", reason);
    fflush(stdout);
    return GT_EXIT_SKIP;
}

// Closes the benchmark output; for exits that do not end in gt_exit_code()
// (SKIP, usage and setup errors).
static inline void gt_bench_close(void) {
    if (gt_report_state.bench_owned) {
        fclose(gt_report_state.bench);
    }
    gt_report_state.bench = NULL;
    gt_report_state.bench_owned = 0;
}

// Closes the benchmark output and returns the process exit code.
static inline int gt_exit_code(void) {
    gt_bench_close();
    if (gt_report_state.checks == 0) {
        printf("CHECK ran-checks FAIL no assertion was made\n");
        return GT_EXIT_FAIL;
    }
    return gt_report_state.failed == 0 ? GT_EXIT_PASS : GT_EXIT_FAIL;
}

#endif // _GPU_TEST_H_
