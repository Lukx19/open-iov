// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2026 Open-IOV contributors
//
// board_caps_test.c - table-driven check of the board table
// (kernel/include/vgsp_board.h) and of the lane and slot limits of the kernel
// sources. Runs in userspace; no GPU needed.
//
// Build (from the repository root):
//   tests/unit/lane-bounds.sh . > /tmp/lane_bounds.h
//   cc -std=gnu11 -Wall -Wextra -Werror -I kernel/include -I /tmp
//      -o board_caps_test tests/unit/board_caps_test.c
// Exit 0 when every case passes, 1 otherwise.

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n) (1u << (n))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

#include "lane_bounds.h"
#include "vgsp_board.h"

#define A4000_CAPS                                                                                 \
    (VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS | VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN |     \
     VGSP_CAP_LANE_VA_EXT | VGSP_CAP_COHERENT_LADDER | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR |     \
     VGSP_CAP_SHARED_NOTIF | VGSP_CAP_FB_ORIGIN_2M)

static int failures;
static int checks;

static void expect_u64(const char *what, u64 got, u64 want) {
    checks++;
    if (got == want)
        return;
    failures++;
    printf("FAIL %s: got 0x%llx want 0x%llx\n", what, (unsigned long long)got,
           (unsigned long long)want);
}

static void expect_true(const char *what, bool cond) {
    checks++;
    if (cond)
        return;
    failures++;
    printf("FAIL %s\n", what);
}

// What each physical board gets. The base (v1.0.5) gave every board zero
// capabilities and these budgets; only the A4000 entry differs.
struct board_case {
    const char *name;
    u16 dev;
    enum vgsp_gpu_arch arch;
    u32 caps;
    u64 budget_mb;
};

static const struct board_case boards[] = {
    {"RTX A4000 (GA104)", 0x24b0, VGSP_ARCH_GA102, A4000_CAPS, 13312},
    {"RTX 3090 (GA102)", 0x2204, VGSP_ARCH_GA102, 0, 22528},
    {"RTX 2080 class (TU104)", 0x1ed3, VGSP_ARCH_TU104, 0, 6144},
    {"RTX 5090 (GB202)", 0x2b85, VGSP_ARCH_GB202, 0, 30720},
    {"DGX Spark (GB10B)", 0x2e12, VGSP_ARCH_GB10B, 0, 114688},
    // Unlisted IDs fall back to the Turing path, never to a GA10x entry.
    {"RTX 3070 (GA104, unlisted)", 0x2484, VGSP_ARCH_TU104, 0, 6144},
    {"RTX 3070 Ti (GA104, unlisted)", 0x2482, VGSP_ARCH_TU104, 0, 6144},
    {"RTX 3080 (GA102, unlisted)", 0x2206, VGSP_ARCH_TU104, 0, 6144},
    {"A4000 neighbour ID 0x24b1", 0x24b1, VGSP_ARCH_TU104, 0, 6144},
    {"no board (ID 0)", 0x0000, VGSP_ARCH_TU104, 0, 6144},
    {"invalid ID 0xffff", 0xffff, VGSP_ARCH_TU104, 0, 6144},
};

static void check_boards(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];

        snprintf(what, sizeof(what), "%s: architecture", b->name);
        expect_u64(what, vgsp_arch_from_pci_dev(b->dev), b->arch);
        snprintf(what, sizeof(what), "%s: capabilities", b->name);
        expect_u64(what, vgsp_ga10x_caps(b->dev), b->caps);
        snprintf(what, sizeof(what), "%s: VRAM budget (MiB)", b->name);
        expect_u64(what, vgsp_board_vram_budget_mb(b->dev), b->budget_mb);
    }
}

// The GA10x table: identity registers and topology of the two listed dies.
static void check_ga10x_identity(void) {
    const struct vgsp_ga10x_variant *a4000 = vgsp_ga10x_variant(0x24b0);
    const struct vgsp_ga10x_variant *rtx3090 = vgsp_ga10x_variant(0x2204);

    expect_u64("A4000 entry matches its ID", a4000->pci_device, 0x24b0);
    expect_u64("A4000 BOOT0", vgsp_ga10x_boot0(a4000), 0xb74000a1u);
    expect_u64("A4000 BOOT42", vgsp_ga10x_boot42(a4000), 0x174a1000u);
    expect_u64("A4000 SMs", (u64)a4000->n_gpc * a4000->tpc_per_gpc * a4000->sm_per_tpc, 48);
    expect_u64("3090 entry matches its ID", rtx3090->pci_device, 0x2204);
    expect_u64("3090 BOOT0", vgsp_ga10x_boot0(rtx3090), 0xb72000a1u);
    expect_u64("3090 BOOT42", vgsp_ga10x_boot42(rtx3090), 0x172a1000u);
    expect_u64("3090 SMs", (u64)rtx3090->n_gpc * rtx3090->tpc_per_gpc * rtx3090->sm_per_tpc, 84);
}

// A guest sees the capabilities of the board under it only with a GA10x
// identity: a vdisp_pci_dev override to another family drops them all.
struct guest_case {
    const char *name;
    u16 host_dev;
    u16 guest_dev;
    u32 caps;
};

static const struct guest_case guests[] = {
    {"A4000 host, default identity", 0x24b0, 0x24b0, A4000_CAPS},
    {"A4000 host, TU104 override", 0x24b0, 0x1ed3, 0},
    {"A4000 host, GB202 override", 0x24b0, 0x2b85, 0},
    {"A4000 host, unlisted GA104 override", 0x24b0, 0x2484, 0},
    {"A4000 host, 3090 override", 0x24b0, 0x2204, A4000_CAPS},
    {"3090 host, default identity", 0x2204, 0x2204, 0},
    {"3090 host, A4000 override", 0x2204, 0x24b0, 0},
    {"TU104 host, A4000 override", 0x1ed3, 0x24b0, 0},
    {"unlisted host, A4000 override", 0x2484, 0x24b0, 0},
};

static void check_guests(void) {
    static const u32 bits[] = {
        VGSP_CAP_EXACT_CHANNELS, VGSP_CAP_WINDOWS,     VGSP_CAP_HW_VIDEO,
        VGSP_CAP_RUNLIST_TOKEN,  VGSP_CAP_LANE_VA_EXT, VGSP_CAP_COHERENT_LADDER,
        VGSP_CAP_SCRUB_EXEC,     VGSP_CAP_DIE_GR,      VGSP_CAP_SHARED_NOTIF,
        VGSP_CAP_FB_ORIGIN_2M,
    };
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(guests); i++) {
        const struct guest_case *g = &guests[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(g->guest_dev);

        for (unsigned int j = 0; j < ARRAY_SIZE(bits); j++) {
            snprintf(what, sizeof(what), "%s: capability 0x%x", g->name, bits[j]);
            expect_true(what,
                        vgsp_guest_has_cap(arch, g->host_dev, bits[j]) == !!(g->caps & bits[j]));
        }
    }
}

// A capability without its prerequisite is dropped.
struct complete_case {
    const char *name;
    u32 in;
    u32 out;
};

static const struct complete_case completes[] = {
    {"nothing", 0, 0},
    {"video without runlist token", VGSP_CAP_HW_VIDEO, 0},
    {"video with runlist token", VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN,
     VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN},
    {"exact channels without lane slots", VGSP_CAP_EXACT_CHANNELS, 0},
    {"exact channels with lane slots", VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_LANE_VA_EXT,
     VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_LANE_VA_EXT},
    {"A4000 set without lane slots and token",
     A4000_CAPS & ~(VGSP_CAP_LANE_VA_EXT | VGSP_CAP_RUNLIST_TOKEN),
     A4000_CAPS & ~(VGSP_CAP_LANE_VA_EXT | VGSP_CAP_RUNLIST_TOKEN | VGSP_CAP_HW_VIDEO |
                    VGSP_CAP_EXACT_CHANNELS)},
    {"independent capabilities kept", VGSP_CAP_WINDOWS | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR,
     VGSP_CAP_WINDOWS | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR},
    {"A4000 set", A4000_CAPS, A4000_CAPS},
};

static void check_complete(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(completes); i++) {
        snprintf(what, sizeof(what), "complete: %s", completes[i].name);
        expect_u64(what, vgsp_caps_complete(completes[i].in), completes[i].out);
    }
}

// Copy and video lane slots of one address space; mirrors
// gsp_phys_hw_ce_va_slots() and gsp_phys_hw_va_ext_end().
static void check_va_slots(void) {
    static const u16 devs[] = {0x24b0, 0x2204, 0x1ed3, 0x2b85, 0x2e12, 0x2484};
    char what[96];

    for (unsigned int i = 0; i < ARRAY_SIZE(devs); i++) {
        bool ext = vgsp_ga10x_caps(devs[i]) & VGSP_CAP_LANE_VA_EXT;

        snprintf(what, sizeof(what), "board 0x%04x: copy slots per VA space", devs[i]);
        expect_u64(what, ext ? GSP_PHYS_HW_CE_VA_SLOT_MAX : GSP_PHYS_HW_CE_VA_SLOT_LOW_MAX,
                   devs[i] == 0x24b0 ? 192 : 32);
        snprintf(what, sizeof(what), "board 0x%04x: end of the reserved VA", devs[i]);
        expect_u64(what, ext ? GSP_PHYS_HW_VA_CE_EXT_END : GSP_PHYS_HW_VA_GR_EXT_END,
                   devs[i] == 0x24b0 ? 0xfc78000000ull : 0xfc64000000ull);
    }
}

// The limits fit together: every lane has a registry entry and a slot, the
// VA slices of each kind fill their ranges exactly and do not overlap.
static void check_bounds(void) {
    expect_u64("logical lanes = GR + copy", GSP_VERBATIM_MAX_LANES,
               GSP_VERBATIM_MAX_GR_LANES + GSP_VERBATIM_MAX_CE_LANES);
    expect_true("fault registry holds every lane slot",
                GSP_PHYS_HW_LANE_REG_MAX >= GSP_PHYS_HW_LANE_SLOT_MAX + GSP_PHYS_HW_CE_SLOT_MAX);
    expect_true("fault registry holds every logical lane",
                GSP_PHYS_HW_LANE_REG_MAX >= GSP_VERBATIM_MAX_LANES);
    expect_true("GR lanes fit the GR slots",
                GSP_VERBATIM_MAX_GR_LANES <= GSP_PHYS_HW_LANE_SLOT_MAX);
    expect_true("copy lanes fit the copy slots",
                GSP_VERBATIM_MAX_CE_LANES <= GSP_PHYS_HW_CE_SLOT_MAX);
    expect_u64("GDDR6 migration lane is the last copy slot", GSP_PHYS_GDDR6_MIG_CE_SLOT,
               GSP_PHYS_HW_CE_SLOT_MAX - 1);
    expect_true("hardware copy lanes stop below the migration slot",
                GSP_VERBATIM_HW_CE_MAX <= GSP_PHYS_GDDR6_MIG_CE_SLOT);
    expect_u64("GR hardware slots", GSP_VERBATIM_HW_GR_MAX, GSP_PHYS_HW_LANE_SLOT_MAX);
    expect_u64("per-VAS GR slices", GSP_VERBATIM_GR_VA_SLOTS, GSP_PHYS_HW_GR_VA_SLOT_MAX);
    expect_u64("per-VAS copy slices", GSP_VERBATIM_CE_VA_SLOTS, GSP_PHYS_HW_CE_VA_SLOT_MAX);
    expect_true("service table keeps ranks below 0xff", SVC_MAX_CHANNELS < 255);
    expect_true("hardware-only channels fit the service table",
                SVC_MAX_HW_ONLY <= SVC_MAX_CHANNELS);

    // Low range at 4 GiB: 28 GR slices, then 32 copy slices up to 4.5 GiB.
    expect_u64("low GR slices end where copy slices start",
               GSP_PHYS_HW_VA_RESERVED_BASE +
                   (u64)GSP_PHYS_HW_GR_VA_SLOT_LOW_MAX * GSP_PHYS_HW_VA_SLOT_STRIDE,
               GSP_PHYS_HW_VA_CE_BASE);
    expect_u64("low copy slices end at the reserved end",
               GSP_PHYS_HW_VA_CE_BASE +
                   (u64)GSP_PHYS_HW_CE_VA_SLOT_LOW_MAX * GSP_PHYS_HW_VA_CE_SLOT_STRIDE,
               GSP_PHYS_HW_VA_RESERVED_END);
    // High range at 1008 GiB: the other GR slices, then the extended copy
    // slices of VGSP_CAP_LANE_VA_EXT.
    expect_u64("high GR slices fill their range",
               GSP_PHYS_HW_VA_GR_EXT_BASE +
                   (u64)(GSP_PHYS_HW_GR_VA_SLOT_MAX - GSP_PHYS_HW_GR_VA_SLOT_LOW_MAX) *
                       GSP_PHYS_HW_VA_SLOT_STRIDE,
               GSP_PHYS_HW_VA_GR_EXT_END);
    expect_u64("extended copy slices start after the GR slices", GSP_PHYS_HW_VA_CE_EXT_BASE,
               GSP_PHYS_HW_VA_GR_EXT_END);
    expect_u64("extended copy slices fill their range",
               GSP_PHYS_HW_VA_CE_EXT_BASE +
                   (u64)(GSP_PHYS_HW_CE_VA_SLOT_MAX - GSP_PHYS_HW_CE_VA_SLOT_LOW_MAX) *
                       GSP_PHYS_HW_VA_CE_SLOT_STRIDE,
               GSP_PHYS_HW_VA_CE_EXT_END);
}

int main(void) {
    check_boards();
    check_ga10x_identity();
    check_guests();
    check_complete();
    check_va_slots();
    check_bounds();
    printf("%d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
