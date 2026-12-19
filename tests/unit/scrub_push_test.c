// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Open-IOV contributors
//
// scrub_push_test.c - table-driven check of svc_scrub_hdr_decode()
// (kernel/gsp_scrub_push.h), the method header decoder of the guest scrub
// channels. Runs in userspace; no GPU needed.
//
// Build (from the repository root):
//   cc -std=gnu11 -Wall -Wextra -Werror -I kernel -o scrub_push_test tests/unit/scrub_push_test.c
// Exit 0 when every case passes, 1 otherwise.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;

#include "gsp_scrub_push.h"

struct hdr_case {
    const char *name;
    u32 hdr;
    u32 words_left;
    enum svc_scrub_hdr_kind kind;
    u32 cnt;  // checked for METHODS only
    u32 mthd; // checked for METHODS only
    u32 immd; // checked for METHODS only
};

// LAUNCH_DMA (0x300) as the copy channel writes it: INC, subchannel 4,
// one word of data.
static const struct hdr_case cases[] = {
    {"INC launch", 0x200180c0u, 1, SVC_SCRUB_HDR_METHODS, 1, 0x300, 0},
    {"INC two words", 0x20028100u, 2, SVC_SCRUB_HDR_METHODS, 2, 0x400, 0},
    {"NON_INC", 0x60080002u, 8, SVC_SCRUB_HDR_METHODS, 8, 0x8, 0},
    {"ONE_INC", 0xa0038100u, 3, SVC_SCRUB_HDR_METHODS, 3, 0x400, 0},
    {"IMMD value in header", 0x800580c0u, 0, SVC_SCRUB_HDR_METHODS, 1, 0x300, 5},
    {"IMMD largest value", 0x9fff80c0u, 0, SVC_SCRUB_HDR_METHODS, 1, 0x300, 0x1fff},
    {"padding after a launch", 0x00000000u, 0, SVC_SCRUB_HDR_PAD, 0, 0, 0},
    {"canonical END", 0xe0000000u, 0, SVC_SCRUB_HDR_END, 0, 0, 0},
    {"END with count", 0xe0010000u, 4, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"END with method bits", 0xe0000004u, 4, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"SASS-like op 7 word", 0xff030000u, 4, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"method ID with bit 12 (INC)", 0x200190c0u, 1, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"method ID with bit 12 (IMMD)", 0x800590c0u, 0, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"tertiary op 0", 0x0001fff0u, 4, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"op 2", 0x40010000u, 4, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"op 6", 0xc0010000u, 4, SVC_SCRUB_HDR_BAD, 0, 0, 0},
    {"truncated INC", 0x200380c0u, 2, SVC_SCRUB_HDR_TRUNC, 0, 0, 0},
    {"truncated NON_INC at push end", 0x60010002u, 0, SVC_SCRUB_HDR_TRUNC, 0, 0, 0},
    {"INC count 0", 0x200080c0u, 0, SVC_SCRUB_HDR_METHODS, 0, 0x300, 0},
    {"largest method address", 0x20010fffu, 1, SVC_SCRUB_HDR_METHODS, 1, 0x3ffc, 0},
};

static bool check_case(const struct hdr_case *c) {
    struct svc_scrub_hdr h;
    enum svc_scrub_hdr_kind kind = svc_scrub_hdr_decode(c->hdr, c->words_left, &h);

    if (kind != c->kind) {
        printf("FAIL %s: hdr=0x%08x kind=%d want %d\n", c->name, c->hdr, kind, c->kind);
        return false;
    }
    if (kind != SVC_SCRUB_HDR_METHODS) {
        return true;
    }
    if (h.cnt != c->cnt || h.mthd != c->mthd || h.immd != c->immd) {
        printf("FAIL %s: hdr=0x%08x cnt=%u mthd=0x%x immd=0x%x want %u 0x%x 0x%x\n", c->name,
               c->hdr, h.cnt, h.mthd, h.immd, c->cnt, c->mthd, c->immd);
        return false;
    }
    return true;
}

int main(void) {
    unsigned int failed = 0;
    unsigned int n = sizeof(cases) / sizeof(cases[0]);

    for (unsigned int i = 0; i < n; i++) {
        if (!check_case(&cases[i])) {
            failed++;
        }
    }
    printf("scrub_push_test: %u cases, %u failed\n", n, failed);
    return failed ? 1 : 0;
}
