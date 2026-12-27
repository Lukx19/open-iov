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

// Every listed GA10x and AD10x board: all eleven capabilities of 1.0.8.
#define FULL_CAPS                                                                                  \
    (VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS | VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN |     \
     VGSP_CAP_LANE_VA_EXT | VGSP_CAP_COHERENT_LADDER | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR |     \
     VGSP_CAP_SHARED_NOTIF | VGSP_CAP_FB_ORIGIN_2M | VGSP_CAP_PERF_DEFAULTS)
// The RTX A4000 also wakes the emulation thread on guest register kicks, may
// do the L2 invalidates of a dropped MEM_OP_D entry the faster way, faults
// the lanes of a frozen VA space mirror, logs the physical compression setup,
// may answer guest ZBC table queries from the physical ZBC tables, matches RM
// replies to their request once the firmware is seen to echo rpc.sequence,
// contains a host lane that GSP-RM reports a channel error on, cuts every
// WDDM software method on subchannels 5 and 6, has guest compression
// verified and moves Linux guests' low video memory into GDDR6 from 64 KiB.
#define A4000_CAPS                                                                                 \
    (FULL_CAPS | VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT |              \
     VGSP_CAP_COMPR_INFO | VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN |   \
     VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR | VGSP_CAP_LOW_FB_GDDR6)
// Boards outside the GA10x table (vgsp_arch_caps()).
#define TU104_CAPS                                                                                 \
    (VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_LANE_VA_EXT | VGSP_CAP_SCRUB_EXEC |                        \
     VGSP_CAP_FB_ORIGIN_2M | VGSP_CAP_PERF_DEFAULTS)
#define GB202_CAPS (TU104_CAPS | VGSP_CAP_RUNLIST_TOKEN)
#define GB10B_CAPS VGSP_CAP_PERF_DEFAULTS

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

// What each physical board gets: architecture, table capabilities
// (vgsp_ga10x_caps(), 0 off the table), capabilities of the vGPU
// (vgsp_arch_caps()) and the VRAM budget all guests of the board share.
struct board_case {
    const char *name;
    u16 dev;
    enum vgsp_gpu_arch arch;
    u32 table_caps;
    u32 caps;
    u64 budget_mb;
};

static const struct board_case boards[] = {
    {"RTX A4000 (GA104)", 0x24b0, VGSP_ARCH_GA102, A4000_CAPS, A4000_CAPS, 13312},
    {"RTX 3090 (GA102)", 0x2204, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 22528},
    {"RTX 3090 Ti (GA102)", 0x2203, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 22528},
    {"RTX 3080 Ti (GA102)", 0x2208, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 10240},
    {"RTX 3080 12GB (GA102)", 0x220a, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 10240},
    {"RTX 3080 (GA102)", 0x2206, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 8192},
    {"RTX 3080 LHR (GA102)", 0x2216, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 8192},
    {"RTX A6000 (GA102)", 0x2230, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 45056},
    {"RTX A5000 (GA102)", 0x2231, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 21504},
    {"RTX 3070 Ti (GA104)", 0x2482, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 3070 (GA104)", 0x2484, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 3070 LHR (GA104)", 0x2488, VGSP_ARCH_GA102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4090 (AD102)", 0x2684, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 22528},
    {"RTX 4090 D (AD102)", 0x2685, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 22528},
    {"RTX 6000 Ada (AD102)", 0x26b1, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 45056},
    {"L40 (AD102)", 0x26b5, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 45056},
    {"L40S (AD102)", 0x26b9, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 45056},
    {"RTX 4080 SUPER (AD103)", 0x2702, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 14336},
    {"RTX 4080 (AD103)", 0x2704, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 14336},
    {"RTX 4070 Ti (AD104)", 0x2782, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 10240},
    {"RTX 4070 (AD104)", 0x2786, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 10240},
    {"RTX 2080 class (TU104)", 0x1ed3, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"RTX 5090 (GB202)", 0x2b85, VGSP_ARCH_GB202, 0, GB202_CAPS, 30720},
    {"DGX Spark (GB10B)", 0x2e12, VGSP_ARCH_GB10B, 0, GB10B_CAPS, 114688},
    // Unlisted IDs take the Turing path and budget, never a table entry.
    {"RTX 3060 Ti (GA104, unlisted)", 0x2486, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"RTX 3060 (GA106, unlisted)", 0x2503, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"RTX 4060 (AD107, unlisted)", 0x2882, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"A4000 neighbour ID 0x24b1", 0x24b1, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"no board (ID 0)", 0x0000, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"invalid ID 0xffff", 0xffff, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
};

static void check_boards(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: architecture", b->name);
        expect_u64(what, arch, b->arch);
        snprintf(what, sizeof(what), "%s: table entry", b->name);
        expect_true(what, vgsp_is_ga10x_pci_dev(b->dev) == (b->table_caps != 0));
        snprintf(what, sizeof(what), "%s: table capabilities", b->name);
        expect_u64(what, vgsp_ga10x_caps(b->dev), b->table_caps);
        snprintf(what, sizeof(what), "%s: vGPU capabilities", b->name);
        expect_u64(what, vgsp_arch_caps(arch, b->dev), b->caps);
        snprintf(what, sizeof(what), "%s: VRAM budget (MiB)", b->name);
        expect_u64(what, vgsp_board_vram_budget_mb(b->dev), b->budget_mb);
    }
}

// VGSP_CAP_EMU_KICK was measured on the RTX A4000 only.
static void check_emu_kick(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool kick = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_EMU_KICK);

        snprintf(what, sizeof(what), "%s: emulation thread kicks", b->name);
        expect_true(what, kick == (b->dev == 0x24b0));
    }
}

// VGSP_CAP_L2_INVAL_FAST was written for the RTX A4000 only.
static void check_l2_inval_fast(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool fast = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_L2_INVAL_FAST);

        snprintf(what, sizeof(what), "%s: fast L2 invalidates", b->name);
        expect_true(what, fast == (b->dev == 0x24b0));
    }
}

// VGSP_CAP_FROZEN_FAULT was written for the RTX A4000 only.
static void check_frozen_fault(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool fault = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_FROZEN_FAULT);

        snprintf(what, sizeof(what), "%s: frozen VAS lanes fault", b->name);
        expect_true(what, fault == (b->dev == 0x24b0));
    }
}

// VGSP_CAP_RPC_SEQ_MATCH was written for the RTX A4000 only; every other
// board, GB10B included, keeps its own rpc.sequence handling.
static void check_rpc_seq_match(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool match = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_RPC_SEQ_MATCH);

        snprintf(what, sizeof(what), "%s: RM replies matched by sequence", b->name);
        expect_true(what, match == (b->dev == 0x24b0));
    }
    // A new bit: no other capability shares it.
    expect_u64("sequence matching has a bit of its own",
               VGSP_CAP_RPC_SEQ_MATCH &
                   (FULL_CAPS | VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT |
                    VGSP_CAP_COMPR_INFO | VGSP_CAP_ZBC_TABLE),
               0);
}

// VGSP_CAP_COMPR_INFO was written for the RTX A4000 only.
static void check_compr_info(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool info = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_COMPR_INFO);

        snprintf(what, sizeof(what), "%s: compression setup logged", b->name);
        expect_true(what, info == (b->dev == 0x24b0));
    }
}

// VGSP_CAP_ZBC_TABLE was written for the RTX A4000 only.
static void check_zbc_table(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool zbc = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_ZBC_TABLE);

        snprintf(what, sizeof(what), "%s: host ZBC tables may answer guests", b->name);
        expect_true(what, zbc == (b->dev == 0x24b0));
    }
}

// VGSP_CAP_CHAN_CONTAIN was written for the RTX A4000 only; on every other
// board a GSP-RM channel error is only logged, as before.
static void check_chan_contain(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool contain = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_CHAN_CONTAIN);

        snprintf(what, sizeof(what), "%s: channel errors contained", b->name);
        expect_true(what, contain == (b->dev == 0x24b0));
    }
    // A new bit: no other capability shares it, and it is none of the bits
    // that other branches use (14 for 64 KiB host PTEs, 15 and 16).
    expect_u64("channel containment has a bit of its own",
               VGSP_CAP_CHAN_CONTAIN &
                   (FULL_CAPS | VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT |
                    VGSP_CAP_RPC_SEQ_MATCH | BIT(14) | BIT(15) | BIT(16)),
               0);
}

// VGSP_CAP_WDDM_SW_STRIP was written for the RTX A4000 only; on every other
// board the WDDM strip keeps its old scope.
static void check_wddm_sw_strip(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool strip = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_WDDM_SW_STRIP);

        snprintf(what, sizeof(what), "%s: every WDDM software method cut", b->name);
        expect_true(what, strip == (b->dev == 0x24b0));
    }
    expect_u64("software-subchannel strip is bit 19", VGSP_CAP_WDDM_SW_STRIP, BIT(19));
    expect_u64("software-subchannel strip has a bit of its own",
               VGSP_CAP_WDDM_SW_STRIP &
                   (FULL_CAPS | VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT |
                    VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN | BIT(14) | BIT(15) | BIT(16)),
               0);
}

// COMPR_INFO, ZBC_TABLE and RPC_SEQ_MATCH are set for the same board, so the board checks
// above cannot see two of them share a bit: pin each one.
static void check_a4000_cap_bits(void) {
    expect_u64("VGSP_CAP_COMPR_INFO is bit 15", VGSP_CAP_COMPR_INFO, (u64)1 << 15);
    expect_u64("VGSP_CAP_ZBC_TABLE is bit 16", VGSP_CAP_ZBC_TABLE, (u64)1 << 16);
    expect_u64("VGSP_CAP_RPC_SEQ_MATCH is bit 17", VGSP_CAP_RPC_SEQ_MATCH, (u64)1 << 17);
}

// Guest compression is verified on the RTX A4000 only: every other board keeps
// its guests uncompressed unless gsp_phys_compr_guest=2 asks for it.
static void check_guest_compr(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool compr = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_GUEST_COMPR);

        snprintf(what, sizeof(what), "%s: guest compression verified", b->name);
        expect_true(what, compr == (b->dev == 0x24b0));
    }
    expect_u64("guest compression is bit 20", VGSP_CAP_GUEST_COMPR, BIT(20));
    expect_u64("low video memory in GDDR6 is bit 21", VGSP_CAP_LOW_FB_GDDR6, BIT(21));
    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: low video memory in GDDR6", b->name);
        expect_true(what,
                    vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_LOW_FB_GDDR6) == (b->dev == 0x24b0));
    }
    expect_u64("guest compression has a bit of its own",
               VGSP_CAP_GUEST_COMPR &
                   (FULL_CAPS | VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT |
                    VGSP_CAP_COMPR_INFO | VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH |
                    VGSP_CAP_CHAN_CONTAIN | VGSP_CAP_WDDM_SW_STRIP | BIT(14)),
               0);
}

// The GA10x and AD10x table: identity registers and topology.
struct identity_case {
    u16 dev;
    u32 boot0;
    u32 boot42;
    u32 sms;
};

static const struct identity_case identities[] = {
    {0x24b0, 0xb74000a1u, 0x174a1000u, 48},  // RTX A4000: GA104, 6 x 4 x 2
    {0x2204, 0xb72000a1u, 0x172a1000u, 84},  // RTX 3090: GA102, 7 x 6 x 2
    {0x2684, 0xb92000a1u, 0x192a1000u, 132}, // RTX 4090: AD102, 11 x 6 x 2
};

static void check_identity(void) {
    char what[96];

    for (unsigned int i = 0; i < ARRAY_SIZE(identities); i++) {
        const struct identity_case *c = &identities[i];
        const struct vgsp_ga10x_variant *v = vgsp_ga10x_variant(c->dev);

        snprintf(what, sizeof(what), "0x%04x: entry matches its ID", c->dev);
        expect_u64(what, v->pci_device, c->dev);
        snprintf(what, sizeof(what), "0x%04x: BOOT0", c->dev);
        expect_u64(what, vgsp_ga10x_boot0(v), c->boot0);
        snprintf(what, sizeof(what), "0x%04x: BOOT42", c->dev);
        expect_u64(what, vgsp_ga10x_boot42(v), c->boot42);
        snprintf(what, sizeof(what), "0x%04x: SMs", c->dev);
        expect_u64(what, (u64)v->n_gpc * v->tpc_per_gpc * v->sm_per_tpc, c->sms);
        // Only the RTX A4000 has a measured GPC clock floor.
        snprintf(what, sizeof(what), "0x%04x: GPC floor", c->dev);
        expect_u64(what, v->gpc_min_mhz, c->dev == 0x24b0 ? 1920 : 0);
    }
    // An unlisted ID gets the first entry's die data and no capabilities.
    expect_u64("unlisted ID falls back to the RTX 3090 die", vgsp_ga10x_variant(0x24b1)->pci_device,
               0x2204);
    expect_u64("A4000 copy engine fault buffer", vgsp_ga10x_variant(0x24b0)->ce_fault_buf_size,
               0x5000);
}

// A vGPU has the capabilities of its guest identity's architecture on its
// physical board (vgsp_has_cap()): a vdisp_pci_dev override changes the
// architecture, the board stays the host's.
struct guest_case {
    const char *name;
    u16 host_dev;
    u16 guest_dev;
    u32 caps;
};

static const struct guest_case guests[] = {
    {"A4000 host, default identity", 0x24b0, 0x24b0, A4000_CAPS},
    {"A4000 host, 3090 override", 0x24b0, 0x2204, A4000_CAPS},
    {"A4000 host, TU104 override", 0x24b0, 0x1ed3, TU104_CAPS},
    {"A4000 host, GB202 override", 0x24b0, 0x2b85, GB202_CAPS},
    {"3090 host, A4000 override", 0x2204, 0x24b0, FULL_CAPS},
    {"TU104 host, A4000 override", 0x1ed3, 0x24b0, 0},
    {"unlisted host, A4000 override", 0x2486, 0x24b0, 0},
    {"no host board, A4000 identity", 0x0000, 0x24b0, 0},
    {"no host board, TU104 identity", 0x0000, 0x1ed3, TU104_CAPS},
};

static void check_guests(void) {
    static const u32 bits[] = {
        VGSP_CAP_EXACT_CHANNELS, VGSP_CAP_WINDOWS,       VGSP_CAP_HW_VIDEO,
        VGSP_CAP_RUNLIST_TOKEN,  VGSP_CAP_LANE_VA_EXT,   VGSP_CAP_COHERENT_LADDER,
        VGSP_CAP_SCRUB_EXEC,     VGSP_CAP_DIE_GR,        VGSP_CAP_SHARED_NOTIF,
        VGSP_CAP_FB_ORIGIN_2M,   VGSP_CAP_PERF_DEFAULTS, VGSP_CAP_EMU_KICK,
        VGSP_CAP_L2_INVAL_FAST,  VGSP_CAP_FROZEN_FAULT,  VGSP_CAP_COMPR_INFO,
        VGSP_CAP_ZBC_TABLE,      VGSP_CAP_RPC_SEQ_MATCH, VGSP_CAP_CHAN_CONTAIN,
        VGSP_CAP_WDDM_SW_STRIP,  VGSP_CAP_GUEST_COMPR,   VGSP_CAP_LOW_FB_GDDR6,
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
    {"independent capabilities kept",
     VGSP_CAP_WINDOWS | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR | VGSP_CAP_PERF_DEFAULTS |
         VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT | VGSP_CAP_COMPR_INFO |
         VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN |
         VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR,
     VGSP_CAP_WINDOWS | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR | VGSP_CAP_PERF_DEFAULTS |
         VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT | VGSP_CAP_COMPR_INFO |
         VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN |
         VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR},
    {"A4000 set", A4000_CAPS, A4000_CAPS},
    {"full set", FULL_CAPS, FULL_CAPS},
};

static void check_complete(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(completes); i++) {
        snprintf(what, sizeof(what), "complete: %s", completes[i].name);
        expect_u64(what, vgsp_caps_complete(completes[i].in), completes[i].out);
    }
}

// Copy lane slots of one address space and the end of the reserved VA;
// mirrors gsp_phys_hw_ce_va_slots() and gsp_phys_hw_va_ext_end(), where
// AD10x and GB202 use the wide GR slices (gsp_phys_hw_gr_wide_layout()).
struct va_case {
    u16 dev;
    u32 ce_slots;
    u64 ext_end;
};

static const struct va_case vas[] = {
    {0x24b0, 192, 0xfc78000000ull}, // RTX A4000
    {0x2204, 192, 0xfc78000000ull}, // RTX 3090
    {0x1ed3, 192, 0xfc78000000ull}, // TU104
    {0x2684, 192, 0xfdf8000000ull}, // RTX 4090, wide GR slices
    {0x2b85, 192, 0xfdf8000000ull}, // RTX 5090, wide GR slices
    {0x2e12, 32, 0xfc64000000ull},  // GB10B: no extended copy slots
};

static void check_va_slots(void) {
    char what[96];

    for (unsigned int i = 0; i < ARRAY_SIZE(vas); i++) {
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(vas[i].dev);
        bool ext = vgsp_arch_caps(arch, vas[i].dev) & VGSP_CAP_LANE_VA_EXT;
        bool wide = vgsp_arch_is_ad102(arch) || arch == VGSP_ARCH_GB202;
        u64 end;

        if (wide)
            end = ext ? GSP_PHYS_HW_VA_CE_EXT_END_AD102 : GSP_PHYS_HW_VA_GR_EXT_END_AD102;
        else
            end = ext ? GSP_PHYS_HW_VA_CE_EXT_END : GSP_PHYS_HW_VA_GR_EXT_END;
        snprintf(what, sizeof(what), "board 0x%04x: copy slots per VA space", vas[i].dev);
        expect_u64(what, ext ? GSP_PHYS_HW_CE_VA_SLOT_MAX : GSP_PHYS_HW_CE_VA_SLOT_LOW_MAX,
                   vas[i].ce_slots);
        snprintf(what, sizeof(what), "board 0x%04x: end of the reserved VA", vas[i].dev);
        expect_u64(what, end, vas[i].ext_end);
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

    // Low range at 4 GiB: 28 GR slices (7 wide ones), then 32 copy slices
    // up to 4.5 GiB.
    expect_u64("low GR slices end where copy slices start",
               GSP_PHYS_HW_VA_RESERVED_BASE +
                   (u64)GSP_PHYS_HW_GR_VA_SLOT_LOW_MAX * GSP_PHYS_HW_VA_SLOT_STRIDE,
               GSP_PHYS_HW_VA_CE_BASE);
    expect_u64("low wide GR slices end where copy slices start",
               GSP_PHYS_HW_VA_RESERVED_BASE +
                   (u64)GSP_PHYS_HW_GR_VA_SLOT_LOW_MAX_AD102 * GSP_PHYS_HW_VA_SLOT_STRIDE_AD102,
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
    expect_u64("high wide GR slices fill their range",
               GSP_PHYS_HW_VA_GR_EXT_BASE +
                   (u64)(GSP_PHYS_HW_GR_VA_SLOT_MAX - GSP_PHYS_HW_GR_VA_SLOT_LOW_MAX_AD102) *
                       GSP_PHYS_HW_VA_SLOT_STRIDE_AD102,
               GSP_PHYS_HW_VA_GR_EXT_END_AD102);
    expect_u64("extended copy slices start after the GR slices", GSP_PHYS_HW_VA_CE_EXT_BASE,
               GSP_PHYS_HW_VA_GR_EXT_END);
    expect_u64("extended copy slices fill their range",
               GSP_PHYS_HW_VA_CE_EXT_BASE +
                   (u64)(GSP_PHYS_HW_CE_VA_SLOT_MAX - GSP_PHYS_HW_CE_VA_SLOT_LOW_MAX) *
                       GSP_PHYS_HW_VA_CE_SLOT_STRIDE,
               GSP_PHYS_HW_VA_CE_EXT_END);
    expect_u64("wide extended copy slices fill their range",
               GSP_PHYS_HW_VA_GR_EXT_END_AD102 +
                   (u64)(GSP_PHYS_HW_CE_VA_SLOT_MAX - GSP_PHYS_HW_CE_VA_SLOT_LOW_MAX) *
                       GSP_PHYS_HW_VA_CE_SLOT_STRIDE,
               GSP_PHYS_HW_VA_CE_EXT_END_AD102);
}

int main(void) {
    check_boards();
    check_emu_kick();
    check_l2_inval_fast();
    check_frozen_fault();
    check_compr_info();
    check_zbc_table();
    check_rpc_seq_match();
    check_chan_contain();
    check_wddm_sw_strip();
    check_a4000_cap_bits();
    check_guest_compr();
    check_identity();
    check_guests();
    check_complete();
    check_va_slots();
    check_bounds();
    printf("%d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
