// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Open-IOV contributors
//
// pte_smart_test.c - table-driven check of the gsp_phys_verb_pte_smart
// decisions (kernel/gsp_pte_smart.h): mode of the parameter value, GB10B
// settled walks and PD0 snapshot reuse, walk/skip/audit on other chips, and
// the audit outcome. Runs in userspace; no GPU needed.
//
// Build (from the repository root):
//   cc -std=gnu11 -Wall -Wextra -Werror -I kernel -o pte_smart_test tests/unit/pte_smart_test.c
// Exit 0 when every case passes, 1 otherwise.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64;

#include "gsp_pte_smart.h"

#define MS 1000000ULL
#define SETTLE (100 * MS)
#define DIRTY (5000 * MS)
#define PD0 0x1000ULL

#define START (10000 * MS)

// Input with synced_gen 7 and the settle time SETTLE.
#define IN(synced_, inval_, gen_, since_, start_, dirty_)                                          \
    {                                                                                              \
        .synced = (synced_), .inval = (inval_), .synced_gen = 7, .gen = (gen_),                    \
        .since_sync_ns = (since_), .last_sync_start_ns = (start_), .dirty_ns = (dirty_),           \
        .settle_ns = SETTLE                                                                        \
    }

// A walk started 10 s ago and ended 1 ms ago, the last change 5 s ago.
#define QUIET IN(true, false, 7, MS, START, DIRTY)
#define NO_WALK IN(false, false, 7, MS, START, DIRTY)
#define NEW_GEN IN(true, false, 8, MS, START, DIRTY)
#define INVAL IN(true, true, 7, MS, START, DIRTY)
#define AGE(ns) IN(true, false, 7, (ns), START, DIRTY)
#define STARTED(ns) IN(true, false, 7, MS, (ns), DIRTY)
#define NO_CHANGE IN(true, false, 7, MS, START, 0)

struct mode_case {
    int param;
    bool tuned;
    int mode;
};

static const struct mode_case mode_cases[] = {
    // RTX A4000 (VGSP_CAP_PERF_DEFAULTS): 1 and 2, anything else is 0.
    {0, true, VERBATIM_PTE_SMART_OFF},
    {1, true, VERBATIM_PTE_SMART_SKIP},
    {2, true, VERBATIM_PTE_SMART_AUDIT},
    {3, true, VERBATIM_PTE_SMART_OFF},
    {-1, true, VERBATIM_PTE_SMART_OFF},
    // Other boards, GB10B included: any positive value is 1, as before mode 2.
    {0, false, VERBATIM_PTE_SMART_OFF},
    {1, false, VERBATIM_PTE_SMART_SKIP},
    {2, false, VERBATIM_PTE_SMART_SKIP},
    {3, false, VERBATIM_PTE_SMART_SKIP},
    {-1, false, VERBATIM_PTE_SMART_OFF},
};

struct gb10b_case {
    const char *name;
    int param;
    struct verbatim_pte_smart_in in; // .mode comes from param
    bool valid;
    bool all_huge;
    u64 snap_pa;
    bool settled;
    bool usable;
};

static const struct gb10b_case gb10b_cases[] = {
    {"mode 0 all-huge", 0, QUIET, true, true, PD0, false, true},
    {"mode 1 all-huge", 1, QUIET, true, true, PD0, true, true},
    {"mode 2 all-huge", 2, QUIET, true, true, PD0, true, true},
    {"mode 0 mixed", 0, QUIET, true, false, PD0, false, false},
    {"mode 1 mixed settled", 1, QUIET, true, false, PD0, true, true},
    {"mode 2 mixed settled", 2, QUIET, true, false, PD0, true, true},
    {"mode 1 mixed, no walk before", 1, NO_WALK, true, false, PD0, false, false},
    {"mode 2 mixed, no walk before", 2, NO_WALK, true, false, PD0, false, false},
    {"mode 1 mixed, changed generation", 1, NEW_GEN, true, false, PD0, false, false},
    {"mode 2 mixed, changed generation", 2, NEW_GEN, true, false, PD0, false, false},
    {"mode 1 mixed, forced invalidate", 1, INVAL, true, false, PD0, false, false},
    {"mode 1 all-huge, forced invalidate", 1, INVAL, true, true, PD0, false, true},
    {"mode 2 mixed, change inside settle", 2, STARTED(DIRTY + SETTLE - 1), true, false, PD0, false,
     false},
    {"mode 2 mixed, settle boundary", 2, STARTED(DIRTY + SETTLE), true, false, PD0, true, true},
    {"mode 1 mixed, no change announced", 1, NO_CHANGE, true, false, PD0, true, true},
    {"mode 1 all-huge, moved PD0", 1, QUIET, true, true, PD0 + 0x1000, true, false},
    {"mode 1 mixed, moved PD0", 1, QUIET, true, false, PD0 + 0x1000, true, false},
    {"mode 1 invalid snapshot", 1, QUIET, false, true, PD0, true, false},
};

struct walk_case {
    const char *name;
    int param;
    bool tuned;
    struct verbatim_pte_smart_in in; // .mode comes from param and tuned
    enum verbatim_pte_walk walk;
};

static const struct walk_case walk_cases[] = {
    // RTX A4000.
    {"A4000 mode 0", 0, true, QUIET, VERBATIM_PTE_WALK},
    {"A4000 mode 1", 1, true, QUIET, VERBATIM_PTE_WALK_SKIP},
    {"A4000 mode 2", 2, true, QUIET, VERBATIM_PTE_WALK_AUDIT},
    {"A4000 mode 3", 3, true, QUIET, VERBATIM_PTE_WALK},
    {"A4000 mode -1", -1, true, QUIET, VERBATIM_PTE_WALK},
    {"A4000 mode 1, no walk before", 1, true, NO_WALK, VERBATIM_PTE_WALK},
    {"A4000 mode 2, no walk before", 2, true, NO_WALK, VERBATIM_PTE_WALK},
    {"A4000 mode 1, changed generation", 1, true, NEW_GEN, VERBATIM_PTE_WALK},
    {"A4000 mode 2, changed generation", 2, true, NEW_GEN, VERBATIM_PTE_WALK},
    {"A4000 mode 1, invalidate pending", 1, true, INVAL, VERBATIM_PTE_WALK},
    {"A4000 mode 2, invalidate pending", 2, true, INVAL, VERBATIM_PTE_WALK},
    {"A4000 mode 1, walk 100 ms - 1 ns ago", 1, true, AGE(100 * MS - 1), VERBATIM_PTE_WALK_SKIP},
    {"A4000 mode 1, walk 100 ms ago", 1, true, AGE(100 * MS), VERBATIM_PTE_WALK},
    {"A4000 mode 2, walk 100 ms ago", 2, true, AGE(100 * MS), VERBATIM_PTE_WALK},
    {"A4000 mode 1, change inside settle", 1, true, STARTED(DIRTY + SETTLE - 1), VERBATIM_PTE_WALK},
    {"A4000 mode 1, settle boundary", 1, true, STARTED(DIRTY + SETTLE), VERBATIM_PTE_WALK_SKIP},
    {"A4000 mode 2, no change announced", 2, true, NO_CHANGE, VERBATIM_PTE_WALK_AUDIT},
    // Other boards: mode 2 skips like 1, as before mode 2 existed.
    {"other mode 0", 0, false, QUIET, VERBATIM_PTE_WALK},
    {"other mode 1", 1, false, QUIET, VERBATIM_PTE_WALK_SKIP},
    {"other mode 2", 2, false, QUIET, VERBATIM_PTE_WALK_SKIP},
    {"other mode 2, changed generation", 2, false, NEW_GEN, VERBATIM_PTE_WALK},
    {"other mode 2, walk 100 ms ago", 2, false, AGE(100 * MS), VERBATIM_PTE_WALK},
};

struct audit_case {
    int ret;
    u32 changed;
    enum verbatim_pte_audit audit;
};

static const struct audit_case audit_cases[] = {
    {0, 0, VERBATIM_PTE_AUDIT_HIT},
    {0, 3, VERBATIM_PTE_AUDIT_MISS},
    {-5, 0, VERBATIM_PTE_AUDIT_NONE},
    {-5, 3, VERBATIM_PTE_AUDIT_NONE},
};

#define N(a) (sizeof(a) / sizeof((a)[0]))

static unsigned int check_modes(void) {
    unsigned int failed = 0;

    for (unsigned int i = 0; i < N(mode_cases); i++) {
        const struct mode_case *c = &mode_cases[i];
        int mode = verbatim_pte_smart_mode(c->param, c->tuned);

        if (mode != c->mode) {
            printf("FAIL mode: param=%d tuned=%d mode=%d want %d\n", c->param, c->tuned, mode,
                   c->mode);
            failed++;
        }
    }
    return failed;
}

static unsigned int check_gb10b(void) {
    unsigned int failed = 0;

    for (unsigned int i = 0; i < N(gb10b_cases); i++) {
        const struct gb10b_case *c = &gb10b_cases[i];
        struct verbatim_pte_smart_in in = c->in;
        bool settled, usable;

        in.mode = verbatim_pte_smart_mode(c->param, false);
        settled = verbatim_pte_settled(&in);
        usable = verbatim_snap_fits(c->valid, c->all_huge, settled, c->snap_pa, PD0);
        if (settled != c->settled || usable != c->usable) {
            printf("FAIL GB10B %s: settled=%d usable=%d want %d %d\n", c->name, settled, usable,
                   c->settled, c->usable);
            failed++;
        }
    }
    return failed;
}

static unsigned int check_walks(void) {
    unsigned int failed = 0;

    for (unsigned int i = 0; i < N(walk_cases); i++) {
        const struct walk_case *c = &walk_cases[i];
        struct verbatim_pte_smart_in in = c->in;
        enum verbatim_pte_walk walk;

        in.mode = verbatim_pte_smart_mode(c->param, c->tuned);
        walk = verbatim_pte_walk_decide(&in);
        if (walk != c->walk) {
            printf("FAIL %s: walk=%d want %d\n", c->name, walk, c->walk);
            failed++;
        }
    }
    return failed;
}

static unsigned int check_audits(void) {
    unsigned int failed = 0;

    for (unsigned int i = 0; i < N(audit_cases); i++) {
        const struct audit_case *c = &audit_cases[i];
        enum verbatim_pte_audit audit = verbatim_pte_audit(c->ret, c->changed);

        if (audit != c->audit) {
            printf("FAIL audit: ret=%d changed=%u audit=%d want %d\n", c->ret, c->changed, audit,
                   c->audit);
            failed++;
        }
    }
    return failed;
}

int main(void) {
    unsigned int n = N(mode_cases) + N(gb10b_cases) + N(walk_cases) + N(audit_cases);
    unsigned int failed = check_modes() + check_gb10b() + check_walks() + check_audits();

    printf("pte_smart_test: %u cases, %u failed\n", n, failed);
    return failed ? 1 : 0;
}
