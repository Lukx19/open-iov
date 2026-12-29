// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Open-IOV contributors
//
// clk_policy_test.c - table-driven check of the GPU clock policy and of the
// load-following steps (kernel/include/vgsp_clk.h). Runs in userspace; no
// GPU needed.
//
// Build (from the repository root):
//   cc -std=gnu11 -Wall -Wextra -Werror -I kernel/include
//      -o clk_policy_test tests/unit/clk_policy_test.c
// Exit 0 when every case passes, 1 otherwise.

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64;

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#include "vgsp_clk.h"

static int failures;
static int checks;

static void expect_u64(const char *what, u64 got, u64 want) {
    checks++;
    if (got == want)
        return;
    failures++;
    printf("FAIL %s: got %llu, want %llu\n", what, (unsigned long long)got,
           (unsigned long long)want);
}

// Boards as gsp_phys_clk_policy() describes them.
static const struct vgsp_clk_board a4000 = {.locked_min_ok = true, .board_floor_mhz = 1920};
static const struct vgsp_clk_board rtx3070 = {.locked_min_ok = true};
static const struct vgsp_clk_board rtx3090 = {.locked_min_ok = true};
static const struct vgsp_clk_board rtx4060ti = {.locked_min_ok = true};
static const struct vgsp_clk_board rtx4090 = {.locked_min_ok = true};
static const struct vgsp_clk_board tu104 = {.locked_min_ok = true};
static const struct vgsp_clk_board gb202 = {.locked_min_ok = true};
static const struct vgsp_clk_board gb10b = {
    .gb10b = true, .range_min_mhz = 2418, .range_max_mhz = 3003};
static const struct vgsp_clk_board gb10b_bad = {
    .gb10b = true, .range_min_mhz = 2418, .range_max_mhz = 2000};
static const struct vgsp_clk_board none_board = {0};

struct policy_case {
    const char *name;
    const struct vgsp_clk_board *board;
    int floor_param;
    int idle_param;
    enum vgsp_clk_floor_kind kind;
    u32 floor_mhz;
    u32 idle_ms;
};

static const struct policy_case policies[] = {
    // Defaults: A4000 holds its measured 1920 MHz; every other discrete GPU
    // holds VGSP_CLK_FLOOR_AUTO (VBIOS P0 max); GB10B holds its range lock;
    // load following stays opt-in everywhere.
    {"A4000 default", &a4000, -1, -1, VGSP_CLK_FLOOR_LOCKED_MIN, 1920, 0},
    {"RTX 3070 default (auto P0 max)", &rtx3070, -1, -1, VGSP_CLK_FLOOR_LOCKED_MIN,
     VGSP_CLK_FLOOR_AUTO, 0},
    {"RTX 3090 default (auto P0 max)", &rtx3090, -1, -1, VGSP_CLK_FLOOR_LOCKED_MIN,
     VGSP_CLK_FLOOR_AUTO, 0},
    {"RTX 4060 Ti default (auto P0 max)", &rtx4060ti, -1, -1, VGSP_CLK_FLOOR_LOCKED_MIN,
     VGSP_CLK_FLOOR_AUTO, 0},
    {"RTX 4090 default (auto P0 max)", &rtx4090, -1, -1, VGSP_CLK_FLOOR_LOCKED_MIN,
     VGSP_CLK_FLOOR_AUTO, 0},
    {"TU104 default (auto P0 max)", &tu104, -1, -1, VGSP_CLK_FLOOR_LOCKED_MIN, VGSP_CLK_FLOOR_AUTO,
     0},
    {"GB202 default (auto P0 max)", &gb202, -1, -1, VGSP_CLK_FLOOR_LOCKED_MIN, VGSP_CLK_FLOOR_AUTO,
     0},
    {"GB10B default", &gb10b, -1, -1, VGSP_CLK_FLOOR_RANGE_LOCK, 2418, 0},
    {"no-adapter board default", &none_board, -1, -1, VGSP_CLK_FLOOR_NONE, 0, 0},
    // Parameters.
    {"A4000 no floor", &a4000, 0, -1, VGSP_CLK_FLOOR_LOCKED_MIN, 0, 0},
    {"A4000 held for good", &a4000, -1, 0, VGSP_CLK_FLOOR_LOCKED_MIN, 1920, 0},
    {"A4000 follow opt-in", &a4000, -1, 3000, VGSP_CLK_FLOOR_LOCKED_MIN, 1920, 3000},
    {"A4000 floor capped", &a4000, 9000, -1, VGSP_CLK_FLOOR_LOCKED_MIN, 5000, 0},
    {"A4000 idle capped", &a4000, -1, 900000, VGSP_CLK_FLOOR_LOCKED_MIN, 1920, 600000},
    {"RTX 3090 no floor", &rtx3090, 0, -1, VGSP_CLK_FLOOR_LOCKED_MIN, 0, 0},
    {"RTX 3090 explicit floor", &rtx3090, 1800, -1, VGSP_CLK_FLOOR_LOCKED_MIN, 1800, 0},
    {"TU104 explicit floor", &tu104, 1800, -1, VGSP_CLK_FLOOR_LOCKED_MIN, 1800, 0},
    {"TU104 follow opt-in", &tu104, -1, 3000, VGSP_CLK_FLOOR_LOCKED_MIN, VGSP_CLK_FLOOR_AUTO, 3000},
    {"GB202 explicit floor", &gb202, 2600, -1, VGSP_CLK_FLOOR_LOCKED_MIN, 2600, 0},
    {"GB10B follow opt-in", &gb10b, -1, 2000, VGSP_CLK_FLOOR_RANGE_LOCK, 2418, 2000},
    {"GB10B floor param ignored", &gb10b, 1000, -1, VGSP_CLK_FLOOR_RANGE_LOCK, 2418, 0},
    {"GB10B max below min", &gb10b_bad, -1, -1, VGSP_CLK_FLOOR_RANGE_LOCK, 0, 0},
    {"no-adapter boost follows opt-in", &none_board, -1, 3000, VGSP_CLK_FLOOR_NONE, 0, 3000},
    {"no-adapter floor param ignored", &none_board, 1800, -1, VGSP_CLK_FLOOR_NONE, 0, 0},
};

static void check_policy(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(policies); i++) {
        const struct policy_case *c = &policies[i];
        struct vgsp_clk_policy p = vgsp_clk_policy(c->board, c->floor_param, c->idle_param);

        snprintf(what, sizeof(what), "%s: adapter", c->name);
        expect_u64(what, p.kind, c->kind);
        snprintf(what, sizeof(what), "%s: floor", c->name);
        expect_u64(what, p.floor_mhz, c->floor_mhz);
        snprintf(what, sizeof(what), "%s: idle", c->name);
        expect_u64(what, p.idle_ms, c->idle_ms);
    }
}

// One worker run: the state before, what it sees, what the step returned and
// what is held afterwards; the step, the retry and the state after.
struct step_case {
    const char *name;
    bool up, settled, active, held_before;
    enum vgsp_clk_step step;
    int ret;
    bool held_after;
    bool retry, up_after, settled_after;
};

static const struct step_case steps[] = {
    {"work while held", true, true, true, true, VGSP_CLK_STEP_NONE, 0, true, false, true, true},
    {"idle: release", true, true, false, true, VGSP_CLK_STEP_RELEASE, 0, false, false, false, true},
    {"released and idle", false, true, false, false, VGSP_CLK_STEP_IDLE, 0, false, false, false,
     true},
    {"work after idle: hold", false, true, true, false, VGSP_CLK_STEP_HOLD, 0, true, false, true,
     true},
    // A set without a clean answer is sent again, also when recorded held.
    {"hold unclean", false, true, true, false, VGSP_CLK_STEP_HOLD, -5, true, true, true, false},
    {"hold not recorded", false, true, true, false, VGSP_CLK_STEP_HOLD, 0, false, true, true,
     false},
    {"unsettled, held: hold again", true, false, true, true, VGSP_CLK_STEP_HOLD, 0, true, false,
     true, true},
    // A clear without a clean answer stays up and is sent again.
    {"release unclean", true, true, false, true, VGSP_CLK_STEP_RELEASE, -5, true, true, true,
     false},
    {"release unclean, work comes", true, false, true, false, VGSP_CLK_STEP_HOLD, 0, true, false,
     true, true},
    {"release again", true, false, false, true, VGSP_CLK_STEP_RELEASE, 0, false, false, false,
     true},
};

static void check_steps(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(steps); i++) {
        const struct step_case *c = &steps[i];
        struct vgsp_clk_follow f = {.up = c->up, .settled = c->settled};
        enum vgsp_clk_step s = vgsp_clk_follow_step(&f, c->active, c->held_before);
        bool retry;

        snprintf(what, sizeof(what), "%s: step", c->name);
        expect_u64(what, s, c->step);
        retry = vgsp_clk_follow_done(&f, s, c->ret, c->held_after);
        snprintf(what, sizeof(what), "%s: retry", c->name);
        expect_u64(what, retry, c->retry);
        snprintf(what, sizeof(what), "%s: up", c->name);
        expect_u64(what, f.up, c->up_after);
        snprintf(what, sizeof(what), "%s: settled", c->name);
        expect_u64(what, f.settled, c->settled_after);
    }
}

// GSP-RM answers: the RM control call returns -EIO with the server status for
// a refusal; anything else that is not 0 is no answer.
static void check_answers(void) {
    expect_u64("answer: ok", vgsp_clk_answer(0, 0), VGSP_CLK_ANS_OK);
    expect_u64("answer: refused", vgsp_clk_answer(-EIO, 0x56), VGSP_CLK_ANS_REFUSED);
    expect_u64("answer: -EIO without status", vgsp_clk_answer(-EIO, 0), VGSP_CLK_ANS_NONE);
    expect_u64("answer: timeout", vgsp_clk_answer(-ETIMEDOUT, 0), VGSP_CLK_ANS_NONE);
    expect_u64("answer: no memory", vgsp_clk_answer(-ENOMEM, 0), VGSP_CLK_ANS_NONE);
}

// The boost APIs that may be held through a set and clear sequence.
static void check_boost_mask(void) {
    u32 m = 0, sure = 0, refusals = 0;

    // 2X INF without an answer, 2X 3600 refused, 3X set: both may be held,
    // only 3X is confirmed.
    m = vgsp_clk_boost_set_mask(m, 2, VGSP_CLK_ANS_NONE);
    m = vgsp_clk_boost_set_mask(m, 2, VGSP_CLK_ANS_REFUSED);
    m = vgsp_clk_boost_set_mask(m, 3, VGSP_CLK_ANS_OK);
    sure = 1u << 3;
    expect_u64("boost: unanswered 2X and set 3X", m, (1u << 2) | (1u << 3));
    // A refused set alone records nothing.
    expect_u64("boost: refused set", vgsp_clk_boost_set_mask(0, 3, VGSP_CLK_ANS_REFUSED), 0);
    // The 3X clear answers, the 2X clear does not: 2X stays.
    m = vgsp_clk_boost_clear_mask(m, sure, 3, VGSP_CLK_ANS_OK, &refusals);
    m = vgsp_clk_boost_clear_mask(m, sure, 2, VGSP_CLK_ANS_NONE, &refusals);
    expect_u64("boost: 2X clear unanswered", m, 1u << 2);
    // A refused clear ends a boost that was only maybe applied.
    m = vgsp_clk_boost_clear_mask(m, sure, 2, VGSP_CLK_ANS_REFUSED, &refusals);
    expect_u64("boost: unconfirmed 2X clear refused", m, 0);
    expect_u64("boost: no refusal counted", refusals, 0);
}

// A refused clear of a confirmed request is sent again, a bounded number of
// times.
static void check_clear_refusals(void) {
    u32 refusals = 0;
    unsigned int kept = 0;

    while (vgsp_clk_clear_keeps(VGSP_CLK_ANS_REFUSED, true, &refusals) && kept < 10)
        kept++;
    expect_u64("clear: confirmed, refused clears kept", kept, VGSP_CLK_CLEAR_REFUSALS_MAX - 1);
    expect_u64("clear: refusals counted", refusals, VGSP_CLK_CLEAR_REFUSALS_MAX);
    refusals = 0;
    expect_u64("clear: no answer keeps", vgsp_clk_clear_keeps(VGSP_CLK_ANS_NONE, true, &refusals),
               1);
    expect_u64("clear: answered ends", vgsp_clk_clear_keeps(VGSP_CLK_ANS_OK, true, &refusals), 0);
    expect_u64("clear: unconfirmed refused ends",
               vgsp_clk_clear_keeps(VGSP_CLK_ANS_REFUSED, false, &refusals), 0);
}

// Each component (floor, each boost API) counts its own refusals: two floor
// refusals do not use up the boost's retries.
static void check_interleaved_refusals(void) {
    u32 floor = 0, boost2 = 0;

    expect_u64("interleaved: floor 1 kept",
               vgsp_clk_clear_keeps(VGSP_CLK_ANS_REFUSED, true, &floor), 1);
    expect_u64("interleaved: floor 2 kept",
               vgsp_clk_clear_keeps(VGSP_CLK_ANS_REFUSED, true, &floor), 1);
    expect_u64("interleaved: boost 1 kept",
               vgsp_clk_clear_keeps(VGSP_CLK_ANS_REFUSED, true, &boost2), 1);
    expect_u64("interleaved: floor 3 given up",
               vgsp_clk_clear_keeps(VGSP_CLK_ANS_REFUSED, true, &floor), 0);
    expect_u64("interleaved: boost 2 kept",
               vgsp_clk_clear_keeps(VGSP_CLK_ANS_REFUSED, true, &boost2), 1);
}

// A request of several steps (the GB10B clear) answers with its worst step.
static void check_answer_worse(void) {
    expect_u64("worse: ok ok", vgsp_clk_answer_worse(VGSP_CLK_ANS_OK, VGSP_CLK_ANS_OK),
               VGSP_CLK_ANS_OK);
    expect_u64("worse: ok refused", vgsp_clk_answer_worse(VGSP_CLK_ANS_OK, VGSP_CLK_ANS_REFUSED),
               VGSP_CLK_ANS_REFUSED);
    expect_u64("worse: none refused",
               vgsp_clk_answer_worse(VGSP_CLK_ANS_NONE, VGSP_CLK_ANS_REFUSED), VGSP_CLK_ANS_NONE);
    expect_u64("worse: ok none", vgsp_clk_answer_worse(VGSP_CLK_ANS_OK, VGSP_CLK_ANS_NONE),
               VGSP_CLK_ANS_NONE);
}

// Public GRAPHICS clock scaling between 1x (GPCCLK, adj=100) and 2x (GPC2CLK,
// adj=50) internal clock domains, with zero-safe fallback to 100.
static void check_domain_scaling(void) {
    expect_u64("scale: 1x 1920 MHz -> kHz", vgsp_clk_mhz_to_raw_khz(1920, 100), 1920000);
    expect_u64("scale: 2x 1920 MHz -> raw kHz", vgsp_clk_mhz_to_raw_khz(1920, 50), 3840000);
    expect_u64("scale: adj=0 falls back to 1x", vgsp_clk_mhz_to_raw_khz(1920, 0), 1920000);
    expect_u64("scale: 1x max 5000 MHz -> kHz",
               vgsp_clk_mhz_to_raw_khz(VGSP_CLK_FLOOR_MHZ_MAX, 100), 5000000);
    expect_u64("scale: 2x max 5000 MHz -> raw kHz",
               vgsp_clk_mhz_to_raw_khz(VGSP_CLK_FLOOR_MHZ_MAX, 50), 10000000);
    expect_u64("scale: 1x raw -> pub kHz", vgsp_clk_raw_khz_to_pub(2775000, 100), 2775000);
    expect_u64("scale: 2x raw -> pub kHz", vgsp_clk_raw_khz_to_pub(3840000, 50), 1920000);
    expect_u64("scale: pub adj=0 falls back to 1x", vgsp_clk_raw_khz_to_pub(1848000, 0), 1848000);
}

int main(void) {
    check_policy();
    check_domain_scaling();
    check_steps();
    check_answers();
    check_boost_mask();
    check_clear_refusals();
    check_interleaved_refusals();
    check_answer_worse();
    printf("clk_policy_test: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
