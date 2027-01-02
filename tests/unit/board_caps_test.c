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

// Every listed GA10x and AD10x board (consumer GeForce and workstation alike)
// shares full capability parity, except the A4000-only host video rule below.
#define FULL_CAPS                                                                                  \
    (VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS | VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN |     \
     VGSP_CAP_LANE_VA_EXT | VGSP_CAP_COHERENT_LADDER | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR |     \
     VGSP_CAP_SHARED_NOTIF | VGSP_CAP_FB_ORIGIN_2M | VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK |  \
     VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT | VGSP_CAP_COMPR_INFO | VGSP_CAP_ZBC_TABLE |   \
     VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN | VGSP_CAP_WDDM_SW_STRIP |                     \
     VGSP_CAP_GUEST_COMPR | VGSP_CAP_LOW_FB_GDDR6 | VGSP_CAP_QUICK_FREE_REPLY |                    \
     VGSP_CAP_WDDM_PAGING_CE)
// The RTX A4000 adds the host video client's memory rule (host nvidia 595)
// and hardware lanes for 8192-entry WDDM user copy queues.
#define A4000_ONLY (VGSP_CAP_HOST_FB_SYSMEM | VGSP_CAP_WDDM_USER_CE_8K)
#define A4000_CAPS (FULL_CAPS | A4000_ONLY)
// Boards outside the GA10x/AD10x table (vgsp_arch_caps()).
#define TU104_CAPS                                                                                 \
    (VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_LANE_VA_EXT | VGSP_CAP_SCRUB_EXEC |                        \
     VGSP_CAP_FB_ORIGIN_2M | VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | \
     VGSP_CAP_FROZEN_FAULT | VGSP_CAP_COMPR_INFO | VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH |   \
     VGSP_CAP_CHAN_CONTAIN | VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR |                       \
     VGSP_CAP_LOW_FB_GDDR6 | VGSP_CAP_QUICK_FREE_REPLY | VGSP_CAP_WDDM_PAGING_CE)
#define GB202_CAPS                                                                                 \
    (VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS | VGSP_CAP_RUNLIST_TOKEN | VGSP_CAP_LANE_VA_EXT |  \
     VGSP_CAP_SCRUB_EXEC | VGSP_CAP_FB_ORIGIN_2M | VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK |    \
     VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT | VGSP_CAP_ZBC_TABLE |                         \
     VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN | VGSP_CAP_WDDM_SW_STRIP |                     \
     VGSP_CAP_LOW_FB_GDDR6 | VGSP_CAP_QUICK_FREE_REPLY)
#define GB10B_CAPS (VGSP_CAP_PERF_DEFAULTS | VGSP_CAP_EMU_KICK | VGSP_CAP_QUICK_FREE_REPLY)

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
    {"RTX 4070 Ti SUPER (AD103)", 0x2705, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 14336},
    {"RTX 4070 Ti (AD104)", 0x2782, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 10240},
    {"RTX 4070 SUPER (AD104)", 0x2783, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 10240},
    {"RTX 4070 (AD104)", 0x2786, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 10240},
    {"RTX 4000 SFF Ada (AD104)", 0x27b0, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 18432},
    {"RTX 4500 Ada (AD104)", 0x27b1, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 22528},
    {"RTX 4000 Ada (AD104)", 0x27b2, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 18432},
    {"L4 (AD104)", 0x27b8, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 22528},
    {"RTX 4060 Ti 8GB (AD106)", 0x2803, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4060 Ti 16GB (AD106)", 0x2805, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 14336},
    {"RTX 4060 (AD106)", 0x2808, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4070 Laptop (AD106)", 0x2820, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 3000 Ada Laptop (AD106)", 0x2838, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4070 Laptop alt (AD106)", 0x2860, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4060 (AD107)", 0x2882, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4060 Laptop (AD107)", 0x28a0, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4050 Laptop (AD107)", 0x28a1, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 4096},
    {"RTX 2000 Ada (AD107)", 0x28b0, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 14336},
    {"RTX 4060 Laptop alt (AD107)", 0x28e0, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 6144},
    {"RTX 4050 Laptop alt (AD107)", 0x28e1, VGSP_ARCH_AD102, FULL_CAPS, FULL_CAPS, 4096},
    {"RTX 2080 class (TU104)", 0x1ed3, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"RTX 5090 (GB202)", 0x2b85, VGSP_ARCH_GB202, 0, GB202_CAPS, 30720},
    {"RTX 5090 D (GB202)", 0x2b87, VGSP_ARCH_GB202, 0, GB202_CAPS, 30720},
    {"RTX PRO 6000 W (GB202)", 0x2bb1, VGSP_ARCH_GB202, 0, GB202_CAPS, 94208},
    {"RTX PRO 6000 MQ (GB202)", 0x2bb3, VGSP_ARCH_GB202, 0, GB202_CAPS, 94208},
    {"RTX PRO 5000 (GB202)", 0x2bb4, VGSP_ARCH_GB202, 0, GB202_CAPS, 45056},
    {"RTX PRO 6000 S (GB202)", 0x2bb5, VGSP_ARCH_GB202, 0, GB202_CAPS, 94208},
    {"DGX Spark (GB10B)", 0x2e12, VGSP_ARCH_GB10B, 0, GB10B_CAPS, 114688},
    // Unlisted IDs take the Turing path and budget, never a table entry.
    {"RTX 3060 Ti (GA104, unlisted)", 0x2486, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
    {"RTX 3060 (GA106, unlisted)", 0x2503, VGSP_ARCH_TU104, 0, TU104_CAPS, 6144},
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

// Every supported architecture gets VGSP_CAP_EMU_KICK.
static void check_emu_kick(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool kick = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_EMU_KICK);

        snprintf(what, sizeof(what), "%s: emulation thread kicks", b->name);
        expect_true(what, kick);
    }
}

// Every discrete GPU (non-0FB) gets VGSP_CAP_L2_INVAL_FAST.
static void check_l2_inval_fast(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool fast = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_L2_INVAL_FAST);

        snprintf(what, sizeof(what), "%s: fast L2 invalidates", b->name);
        expect_true(what, fast == !vgsp_arch_is_0fb(arch));
    }
}

// Every exact-channel discrete GPU gets VGSP_CAP_FROZEN_FAULT.
static void check_frozen_fault(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool fault = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_FROZEN_FAULT);

        snprintf(what, sizeof(what), "%s: frozen VAS lanes fault", b->name);
        expect_true(what, fault == !vgsp_arch_is_0fb(arch));
    }
}

// Every discrete GPU (non-0FB) gets VGSP_CAP_RPC_SEQ_MATCH (self-probing).
static void check_rpc_seq_match(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool match = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_RPC_SEQ_MATCH);

        snprintf(what, sizeof(what), "%s: RM replies matched by sequence", b->name);
        expect_true(what, match == !vgsp_arch_is_0fb(arch));
    }
    expect_u64("sequence matching has a bit of its own",
               VGSP_CAP_RPC_SEQ_MATCH & (FULL_CAPS & ~VGSP_CAP_RPC_SEQ_MATCH), 0);
}

// Every discrete non-Blackwell (GMMU v2) GPU gets VGSP_CAP_COMPR_INFO.
static void check_compr_info(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool info = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_COMPR_INFO);

        snprintf(what, sizeof(what), "%s: compression setup logged", b->name);
        expect_true(what, info == !vgsp_arch_is_blackwell(arch));
    }
}

// Every discrete GPU (non-0FB) gets VGSP_CAP_ZBC_TABLE (opt-in via module param).
static void check_zbc_table(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool zbc = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_ZBC_TABLE);

        snprintf(what, sizeof(what), "%s: host ZBC tables may answer guests", b->name);
        expect_true(what, zbc == !vgsp_arch_is_0fb(arch));
    }
}

// Every discrete GPU (non-0FB) gets VGSP_CAP_CHAN_CONTAIN.
static void check_chan_contain(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool contain = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_CHAN_CONTAIN);

        snprintf(what, sizeof(what), "%s: channel errors contained", b->name);
        expect_true(what, contain == !vgsp_arch_is_0fb(arch));
    }
    expect_u64("channel containment has a bit of its own",
               VGSP_CAP_CHAN_CONTAIN & ((FULL_CAPS | BIT(14)) & ~VGSP_CAP_CHAN_CONTAIN), 0);
}

// Every discrete GPU (non-0FB) gets VGSP_CAP_WDDM_SW_STRIP.
static void check_wddm_sw_strip(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool strip = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_WDDM_SW_STRIP);

        snprintf(what, sizeof(what), "%s: every WDDM software method cut", b->name);
        expect_true(what, strip == !vgsp_arch_is_0fb(arch));
    }
    expect_u64("software-subchannel strip is bit 19", VGSP_CAP_WDDM_SW_STRIP, BIT(19));
    expect_u64("software-subchannel strip has a bit of its own",
               VGSP_CAP_WDDM_SW_STRIP & ((FULL_CAPS | BIT(14)) & ~VGSP_CAP_WDDM_SW_STRIP), 0);
}

// Pin distinct bit positions and verify consumer-vs-workstation parity.
static void check_a4000_cap_bits(void) {
    expect_u64("VGSP_CAP_COMPR_INFO is bit 15", VGSP_CAP_COMPR_INFO, (u64)1 << 15);
    expect_u64("VGSP_CAP_ZBC_TABLE is bit 16", VGSP_CAP_ZBC_TABLE, (u64)1 << 16);
    expect_u64("VGSP_CAP_RPC_SEQ_MATCH is bit 17", VGSP_CAP_RPC_SEQ_MATCH, (u64)1 << 17);
    expect_u64("VGSP_CAP_HOST_FB_SYSMEM is bit 24", VGSP_CAP_HOST_FB_SYSMEM, (u64)1 << 24);
    expect_u64("VGSP_CAP_WDDM_USER_CE_8K is bit 25", VGSP_CAP_WDDM_USER_CE_8K, (u64)1 << 25);
    expect_u64("consumer RTX 3090 == workstation RTX A4000 caps (but the A4000-only ones)",
               vgsp_ga10x_caps(0x2204), vgsp_ga10x_caps(0x24b0) & ~A4000_ONLY);
    expect_u64("consumer RTX 4090 == workstation RTX 6000 Ada caps", vgsp_ga10x_caps(0x2684),
               vgsp_ga10x_caps(0x26b1));
    expect_u64("consumer RTX 4060 Ti (AD106) == RTX A4000 caps (but the A4000-only ones)",
               vgsp_ga10x_caps(0x2803), vgsp_ga10x_caps(0x24b0) & ~A4000_ONLY);
    expect_u64("consumer RTX 4060 (AD107) == RTX A4000 caps (but the A4000-only ones)",
               vgsp_ga10x_caps(0x2882), vgsp_ga10x_caps(0x24b0) & ~A4000_ONLY);
}

// WDDM user copy queues: 8192 entries on Blackwell and on the RTX A4000.
static void check_wddm_user_ce_min_entries(void) {
    expect_u64("A4000 WDDM user CE threshold",
               vgsp_wddm_user_ce_min_entries(VGSP_ARCH_GA102, 0x24b0), 8192);
    expect_u64("RTX 3090 WDDM user CE threshold",
               vgsp_wddm_user_ce_min_entries(VGSP_ARCH_GA102, 0x2204), 16384);
    expect_u64("TU104 WDDM user CE threshold", vgsp_wddm_user_ce_min_entries(VGSP_ARCH_TU104, 0),
               16384);
    expect_u64("GB202 WDDM user CE threshold", vgsp_wddm_user_ce_min_entries(VGSP_ARCH_GB202, 0),
               8192);
}

// Every discrete non-Blackwell (GMMU v2) GPU gets runtime-checked guest
// compression, and every discrete GPU gets low-FB GDDR6 promotion.
static void check_guest_compr(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool compr = vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_GUEST_COMPR);

        snprintf(what, sizeof(what), "%s: guest compression enabled", b->name);
        expect_true(what, compr == !vgsp_arch_is_blackwell(arch));
    }
    expect_u64("guest compression is bit 20", VGSP_CAP_GUEST_COMPR, BIT(20));
    expect_u64("low video memory in GDDR6 is bit 21", VGSP_CAP_LOW_FB_GDDR6, BIT(21));
    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: low video memory in GDDR6", b->name);
        expect_true(what, vgsp_guest_has_cap(arch, b->dev, VGSP_CAP_LOW_FB_GDDR6) ==
                              !vgsp_arch_is_0fb(arch));
    }
    expect_u64("guest compression has a bit of its own",
               VGSP_CAP_GUEST_COMPR & ((FULL_CAPS | BIT(14)) & ~VGSP_CAP_GUEST_COMPR), 0);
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
    {0x2803, 0xb96000a1u, 0x196a1000u, 36},  // RTX 4060 Ti: AD106, 3 x 6 x 2
    {0x2820, 0xb96000a1u, 0x196a1000u, 36},  // RTX 4070 Laptop: AD106, 3 x 6 x 2
    {0x2882, 0xb97000a1u, 0x197a1000u, 24},  // RTX 4060: AD107, 2 x 6 x 2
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
    {"4060 Ti host, default identity", 0x2803, 0x2803, FULL_CAPS},
    {"4060 host, default identity", 0x2882, 0x2882, FULL_CAPS},
    {"TU104 host, A4000 override", 0x1ed3, 0x24b0, 0},
    {"unlisted host, A4000 override", 0x2486, 0x24b0, 0},
    {"no host board, A4000 identity", 0x0000, 0x24b0, 0},
    {"no host board, TU104 identity", 0x0000, 0x1ed3, TU104_CAPS},
};

static void check_guests(void) {
    static const u32 bits[] = {
        VGSP_CAP_EXACT_CHANNELS,   VGSP_CAP_WINDOWS,        VGSP_CAP_HW_VIDEO,
        VGSP_CAP_RUNLIST_TOKEN,    VGSP_CAP_LANE_VA_EXT,    VGSP_CAP_COHERENT_LADDER,
        VGSP_CAP_SCRUB_EXEC,       VGSP_CAP_DIE_GR,         VGSP_CAP_SHARED_NOTIF,
        VGSP_CAP_FB_ORIGIN_2M,     VGSP_CAP_PERF_DEFAULTS,  VGSP_CAP_EMU_KICK,
        VGSP_CAP_L2_INVAL_FAST,    VGSP_CAP_FROZEN_FAULT,   VGSP_CAP_COMPR_INFO,
        VGSP_CAP_ZBC_TABLE,        VGSP_CAP_RPC_SEQ_MATCH,  VGSP_CAP_CHAN_CONTAIN,
        VGSP_CAP_WDDM_SW_STRIP,    VGSP_CAP_GUEST_COMPR,    VGSP_CAP_LOW_FB_GDDR6,
        VGSP_CAP_QUICK_FREE_REPLY, VGSP_CAP_WDDM_PAGING_CE, VGSP_CAP_HOST_FB_SYSMEM,
        VGSP_CAP_WDDM_USER_CE_8K,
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

// Every supported board replies to Linux-guest FREE and DUP_OBJECT without
// the legacy 2 ms delay (VGSP_CAP_QUICK_FREE_REPLY).
static void check_quick_free_reply(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: quick FREE reply", b->name);
        expect_true(what, vgsp_quick_free_reply(arch, b->dev));
    }
    expect_u64("quick FREE reply is bit 22", VGSP_CAP_QUICK_FREE_REPLY, BIT(22));
    expect_u64("quick FREE reply has a bit of its own",
               VGSP_CAP_QUICK_FREE_REPLY & ((FULL_CAPS | BIT(14)) & ~VGSP_CAP_QUICK_FREE_REPLY), 0);
    expect_true("A4000 host, 3090 identity: quick FREE reply",
                vgsp_quick_free_reply(VGSP_ARCH_GA102, 0x24b0));
    expect_true("3090 host, 3090 identity: quick FREE reply",
                vgsp_quick_free_reply(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090 host, 4090 identity: quick FREE reply",
                vgsp_quick_free_reply(VGSP_ARCH_AD102, 0x2684));
    expect_true("4060 host, 4060 identity: quick FREE reply",
                vgsp_quick_free_reply(VGSP_ARCH_AD102, 0x2882));
    expect_true("TU104 host, TU104 identity: quick FREE reply",
                vgsp_quick_free_reply(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host, GB202 identity: quick FREE reply",
                vgsp_quick_free_reply(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host, GB10B identity: quick FREE reply",
                vgsp_quick_free_reply(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102 identity): no quick FREE reply",
                !vgsp_quick_free_reply(VGSP_ARCH_GA102, 0));
}

// Every non-Blackwell discrete GPU (TU104, GA10x, AD10x) keeps hardware CE and
// video lanes for WDDM paging-marked VASes (VGSP_CAP_WDDM_PAGING_CE);
// Blackwell (GB202, GB10B) keeps the 1.0.10 exclusion.
static void check_wddm_paging_ce_lanes(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: WDDM paging CE lanes", b->name);
        expect_true(what, vgsp_wddm_paging_ce_lanes(arch, b->dev) == !vgsp_arch_is_blackwell(arch));
    }
    expect_u64("WDDM paging CE is bit 23", VGSP_CAP_WDDM_PAGING_CE, BIT(23));
    expect_u64("WDDM paging CE has a bit of its own",
               VGSP_CAP_WDDM_PAGING_CE & ((FULL_CAPS | BIT(14)) & ~VGSP_CAP_WDDM_PAGING_CE), 0);
    expect_true("A4000 host, 3090 identity: WDDM paging CE lanes",
                vgsp_wddm_paging_ce_lanes(VGSP_ARCH_GA102, 0x24b0));
    expect_true("3090 host, 3090 identity: WDDM paging CE lanes",
                vgsp_wddm_paging_ce_lanes(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090 host, 4090 identity: WDDM paging CE lanes",
                vgsp_wddm_paging_ce_lanes(VGSP_ARCH_AD102, 0x2684));
    expect_true("4060 host, 4060 identity: WDDM paging CE lanes",
                vgsp_wddm_paging_ce_lanes(VGSP_ARCH_AD102, 0x2882));
    expect_true("TU104 host, TU104 identity: WDDM paging CE lanes",
                vgsp_wddm_paging_ce_lanes(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host, GB202 identity: no WDDM paging CE lanes",
                !vgsp_wddm_paging_ce_lanes(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host, GB10B identity: no WDDM paging CE lanes",
                !vgsp_wddm_paging_ce_lanes(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102 identity): no WDDM paging CE lanes",
                !vgsp_wddm_paging_ce_lanes(VGSP_ARCH_GA102, 0));
}

// Every supported board yields on a lazy preemption request.
static void check_poll_yield(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: polling threads yield", b->name);
        expect_true(what, vgsp_poll_yield(arch, b->dev));
    }
    expect_true("A4000 host, 3090 identity: polling threads yield",
                vgsp_poll_yield(VGSP_ARCH_GA102, 0x24b0));
    expect_true("3090 host, 3090 identity: polling threads yield",
                vgsp_poll_yield(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090 host, 4090 identity: polling threads yield",
                vgsp_poll_yield(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host, TU104 identity: polling threads yield",
                vgsp_poll_yield(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host, GB202 identity: polling threads yield",
                vgsp_poll_yield(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host, GB10B identity: polling threads yield",
                vgsp_poll_yield(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102 identity): no yield", !vgsp_poll_yield(VGSP_ARCH_GA102, 0));
}

// Every non-Blackwell discrete GPU (TU104, GA10x, AD10x) tracks physical PTIMER;
// Blackwell (GB202, GB10B) answers trapped PTIMER reads in bar_emulation.c.
static void check_ptimer_phys(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: guest timer follows the physical one", b->name);
        expect_true(what, vgsp_ptimer_phys(arch, b->dev) == !vgsp_arch_is_blackwell(arch));
    }
    expect_true("3090 host, 3090 identity: physical timer",
                vgsp_ptimer_phys(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090 host, AD102 identity: physical timer",
                vgsp_ptimer_phys(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host, TU104 identity: physical timer",
                vgsp_ptimer_phys(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host, GB202 identity: trapped PTIMER path",
                !vgsp_ptimer_phys(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host, GB10B identity: trapped PTIMER path",
                !vgsp_ptimer_phys(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102 identity): shadow timer",
                !vgsp_ptimer_phys(VGSP_ARCH_GA102, 0));
}

// Every BAR2-trapped discrete GPU (GA10x, AD10x, GB202) demand-pages BAR3;
// TU104 and 0FB GB10B do not trap BAR3.
static void check_bar2_mmap(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);
        bool want = vgsp_arch_is_ga10x_or_ada(arch) || vgsp_arch_is_gb202(arch);

        snprintf(what, sizeof(what), "%s: BAR2 mapped page by page", b->name);
        expect_true(what, vgsp_bar2_mmap(arch, b->dev) == want);
    }
    expect_true("3090 host, 3090 identity: BAR2 mapped", vgsp_bar2_mmap(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090 host, AD102 identity: BAR2 mapped", vgsp_bar2_mmap(VGSP_ARCH_AD102, 0x2684));
    expect_true("5090 host, GB202 identity: BAR2 mapped", vgsp_bar2_mmap(VGSP_ARCH_GB202, 0x2b85));
    expect_true("TU104 host, TU104 identity: BAR2 not trapped",
                !vgsp_bar2_mmap(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB10B host, GB10B identity: BAR2 absent",
                !vgsp_bar2_mmap(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102 identity): BAR2 not mapped",
                !vgsp_bar2_mmap(VGSP_ARCH_GA102, 0));
}

// Every non-Blackwell discrete GPU (TU104, GA10x, AD10x) uses direct VF
// MMU_INVALIDATE (0xb830b0); Blackwell keeps its own direct path.
static void check_tlb_inval_direct(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: direct TLB invalidates", b->name);
        expect_true(what, vgsp_tlb_inval_direct(arch, b->dev) == !vgsp_arch_is_blackwell(arch));
    }
    expect_true("3090, GA102 arch: direct TLB invalidates",
                vgsp_tlb_inval_direct(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090, AD102 arch: direct TLB invalidates",
                vgsp_tlb_inval_direct(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104, TU104 arch: direct TLB invalidates",
                vgsp_tlb_inval_direct(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 arch: Blackwell has its own direct path",
                !vgsp_tlb_inval_direct(VGSP_ARCH_GB202, 0x2b85));
    expect_true("no host board (GA102 arch): TLB invalidates through GSP-RM",
                !vgsp_tlb_inval_direct(VGSP_ARCH_GA102, 0));
}

// Every non-Blackwell discrete GPU (TU104, GA10x, AD10x) writes GMMU v2 host
// page directories; Blackwell already uses its own GMMU v3 host page directory.
static void check_host_page_dir(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: host-written page directory", b->name);
        expect_true(what, vgsp_host_page_dir(arch, b->dev) == !vgsp_arch_is_blackwell(arch));
    }
    expect_true("3090, GA102 arch: host-written page directory",
                vgsp_host_page_dir(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090, AD102 arch: host-written page directory",
                vgsp_host_page_dir(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104, TU104 arch: host-written page directory",
                vgsp_host_page_dir(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 arch: Blackwell has its own GMMU v3 path",
                !vgsp_host_page_dir(VGSP_ARCH_GB202, 0x2b85));
    expect_true("no host board (GA102 arch): GSP-RM installs page tables",
                !vgsp_host_page_dir(VGSP_ARCH_GA102, 0));
}

// Every discrete GPU defers the interrupt view's second signal by 200 us.
static void check_intr_view_resend_defer(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: delayed second interrupt signal", b->name);
        expect_true(what, vgsp_intr_view_resend_defer(arch, b->dev) == !vgsp_arch_is_0fb(arch));
    }
    expect_true("3090 host: delayed second signal",
                vgsp_intr_view_resend_defer(VGSP_ARCH_GA102, 0x2204));
    expect_true("TU104 host: delayed second signal",
                vgsp_intr_view_resend_defer(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB10B host: no intr_view defer",
                !vgsp_intr_view_resend_defer(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): second signal at once",
                !vgsp_intr_view_resend_defer(VGSP_ARCH_GA102, 0));
}

// Every supported board handles QEMU doorbell ioeventfds in the kernel.
static void check_doorbell_eventfd(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: doorbell eventfd in the kernel", b->name);
        expect_true(what, vgsp_doorbell_eventfd(arch, b->dev));
    }
    expect_true("3090 host: doorbell eventfd in the kernel",
                vgsp_doorbell_eventfd(VGSP_ARCH_GA102, 0x2204));
    expect_true("TU104 host: doorbell eventfd in the kernel",
                vgsp_doorbell_eventfd(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("no host board (GA102): doorbell eventfd in QEMU",
                !vgsp_doorbell_eventfd(VGSP_ARCH_GA102, 0));
}

// Every discrete GPU skips the redundant peermem L2 invalidate by default.
static void check_l2_skip_peermem(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: peermem L2 invalidate skipped", b->name);
        expect_true(what, vgsp_l2_skip_peermem(arch, b->dev) == !vgsp_arch_is_0fb(arch));
    }
    expect_true("3090 host: peermem L2 invalidate skipped",
                vgsp_l2_skip_peermem(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090 host: peermem L2 invalidate skipped",
                vgsp_l2_skip_peermem(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: peermem L2 invalidate skipped",
                vgsp_l2_skip_peermem(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB10B host: no peermem skip (0FB)",
                !vgsp_l2_skip_peermem(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): both L2 invalidates",
                !vgsp_l2_skip_peermem(VGSP_ARCH_GA102, 0));
}

// Every discrete GPU promotes Windows guest low FB (from 64 KiB) into GDDR6.
static void check_wddm_low_fb_gddr6(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: Windows GDDR6 from 64 KiB", b->name);
        expect_true(what, vgsp_wddm_low_fb_gddr6(arch, b->dev) == !vgsp_arch_is_0fb(arch));
    }
    expect_true("3090 host: Windows GDDR6 from 64 KiB",
                vgsp_wddm_low_fb_gddr6(VGSP_ARCH_GA102, 0x2204));
    expect_true("4090 host: Windows GDDR6 from 64 KiB",
                vgsp_wddm_low_fb_gddr6(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: Windows GDDR6 from 64 KiB",
                vgsp_wddm_low_fb_gddr6(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: Windows GDDR6 from 64 KiB",
                vgsp_wddm_low_fb_gddr6(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: no Windows GDDR6 (0FB)",
                !vgsp_wddm_low_fb_gddr6(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no Windows GDDR6",
                !vgsp_wddm_low_fb_gddr6(VGSP_ARCH_GA102, 0));
}

static void check_emu_wddm_poll(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: fast Windows poll flag", b->name);
        expect_true(what, vgsp_emu_wddm_poll(arch, b->dev) == !vgsp_arch_is_0fb(arch));
    }
    expect_true("4090 host: fast Windows poll flag", vgsp_emu_wddm_poll(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: fast Windows poll flag", vgsp_emu_wddm_poll(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: fast Windows poll flag", vgsp_emu_wddm_poll(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: no Windows poll flag", !vgsp_emu_wddm_poll(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no fast Windows poll flag",
                !vgsp_emu_wddm_poll(VGSP_ARCH_GA102, 0));
}

static void check_wddm_release_idle_skip(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: Windows release idle-VAS skip flag", b->name);
        expect_true(what, vgsp_wddm_release_idle_skip(arch, b->dev) == !vgsp_arch_is_0fb(arch));
    }
    expect_true("4090 host: Windows release idle-VAS skip flag",
                vgsp_wddm_release_idle_skip(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: Windows release idle-VAS skip flag",
                vgsp_wddm_release_idle_skip(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: Windows release idle-VAS skip flag",
                vgsp_wddm_release_idle_skip(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: no Windows release idle-VAS skip flag",
                !vgsp_wddm_release_idle_skip(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no Windows release idle-VAS skip flag",
                !vgsp_wddm_release_idle_skip(VGSP_ARCH_GA102, 0));
}

static void check_fb_own_array(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: FB page-ownership array flag", b->name);
        expect_true(what, vgsp_fb_own_array(arch, b->dev) == !vgsp_arch_is_0fb(arch));
    }
    expect_true("4090 host: FB page-ownership array flag",
                vgsp_fb_own_array(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: FB page-ownership array flag",
                vgsp_fb_own_array(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: FB page-ownership array flag",
                vgsp_fb_own_array(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: never FB array (0FB unified)",
                !vgsp_fb_own_array(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no FB page-ownership array flag",
                !vgsp_fb_own_array(VGSP_ARCH_GA102, 0));
}

static void check_inval_idle_defer(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: idle-VAS invalidate defer flag", b->name);
        expect_true(what, vgsp_inval_idle_defer(arch, b->dev) == !vgsp_arch_is_0fb(arch));
    }
    expect_true("4090 host: idle-VAS invalidate defer flag",
                vgsp_inval_idle_defer(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: idle-VAS invalidate defer flag",
                vgsp_inval_idle_defer(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: idle-VAS invalidate defer flag",
                vgsp_inval_idle_defer(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: never idle-VAS invalidate defer (0FB)",
                !vgsp_inval_idle_defer(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no idle-VAS invalidate defer flag",
                !vgsp_inval_idle_defer(VGSP_ARCH_GA102, 0));
}

static void check_emu_reg_active(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: emulation register-activity flag", b->name);
        expect_true(what, vgsp_emu_reg_active(arch, b->dev));
    }
    expect_true("4090 host: emulation register-activity flag",
                vgsp_emu_reg_active(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: emulation register-activity flag",
                vgsp_emu_reg_active(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: emulation register-activity flag",
                vgsp_emu_reg_active(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: emulation register-activity flag",
                vgsp_emu_reg_active(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no emulation register-activity flag",
                !vgsp_emu_reg_active(VGSP_ARCH_GA102, 0));
}

static void check_emu_fast_rpc_poll(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: emulation fast RPC poll flag", b->name);
        expect_true(what, vgsp_emu_fast_rpc_poll(arch, b->dev));
    }
    expect_true("4090 host: emulation fast RPC poll flag",
                vgsp_emu_fast_rpc_poll(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: emulation fast RPC poll flag",
                vgsp_emu_fast_rpc_poll(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: emulation fast RPC poll flag",
                vgsp_emu_fast_rpc_poll(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: emulation fast RPC poll flag",
                vgsp_emu_fast_rpc_poll(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no emulation fast RPC poll flag",
                !vgsp_emu_fast_rpc_poll(VGSP_ARCH_GA102, 0));
}

static void check_zbc_ref_latch(void) {
    char what[128];

    for (unsigned int i = 0; i < ARRAY_SIZE(boards); i++) {
        const struct board_case *b = &boards[i];
        enum vgsp_gpu_arch arch = vgsp_arch_from_pci_dev(b->dev);

        snprintf(what, sizeof(what), "%s: ZBC reference latch flag", b->name);
        expect_true(what, vgsp_zbc_ref_latch(arch, b->dev));
    }
    expect_true("4090 host: ZBC reference latch flag",
                vgsp_zbc_ref_latch(VGSP_ARCH_AD102, 0x2684));
    expect_true("TU104 host: ZBC reference latch flag",
                vgsp_zbc_ref_latch(VGSP_ARCH_TU104, 0x1ed3));
    expect_true("GB202 host: ZBC reference latch flag",
                vgsp_zbc_ref_latch(VGSP_ARCH_GB202, 0x2b85));
    expect_true("GB10B host: ZBC reference latch flag",
                vgsp_zbc_ref_latch(VGSP_ARCH_GB10B, 0x2e12));
    expect_true("no host board (GA102): no ZBC reference latch flag",
                !vgsp_zbc_ref_latch(VGSP_ARCH_GA102, 0));
}

// The lowest guest video memory offset that may move into GDDR6.
static void check_gddr6_min_off(void) {
    const u64 k64 = 0x10000, m2 = 0x200000, m32 = 0x2000000;
    struct vgsp_gddr6_floor_in in;
    struct vgsp_gddr6_floor_in a4000 = {
        .perf_cap = true, .low_cap = true, .wddm_low_board = true, .wddm_low_mode = -1};

    in = a4000;
    in.exact_channels = true;
    expect_u64("Linux exact, LOW_FB_GDDR6: 64 KiB", vgsp_gddr6_min_off_pick(&in), k64);
    in.low_cap = false;
    expect_u64("Linux exact, no LOW_FB_GDDR6: 2 MiB", vgsp_gddr6_min_off_pick(&in), m2);
    in.perf_cap = false;
    expect_u64("Linux exact, no PERF_DEFAULTS: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);
    in = a4000;
    expect_u64("Linux, no exact channels: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);
    in.host_client = true;
    expect_u64("host client: 2 MiB", vgsp_gddr6_min_off_pick(&in), m2);
    in.host_sysmem = true;
    expect_u64("host client, HOST_FB_SYSMEM: nothing eligible", vgsp_gddr6_min_off_pick(&in),
               ~0xffffULL);
    in.param = k64;
    expect_u64("host client, HOST_FB_SYSMEM, set 64 KiB: nothing eligible",
               vgsp_gddr6_min_off_pick(&in), ~0xffffULL);

    in = a4000;
    in.wddm = true;
    expect_u64("Windows, auto, board flag: 64 KiB", vgsp_gddr6_min_off_pick(&in), k64);
    in.wddm_low_board = false;
    expect_u64("Windows, auto, no board flag: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);
    in.wddm_low_mode = 1;
    expect_u64("Windows, 1, no board flag: 64 KiB", vgsp_gddr6_min_off_pick(&in), k64);
    in.low_cap = false;
    expect_u64("Windows, 1, no LOW_FB_GDDR6: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);
    in = a4000;
    in.wddm = true;
    in.perf_cap = false;
    expect_u64("Windows, auto, no PERF_DEFAULTS: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);
    in = a4000;
    in.wddm = true;
    in.wddm_low_mode = 0;
    expect_u64("Windows, 0, board flag: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);
    in.wddm_low_mode = 7;
    expect_u64("Windows, other value: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);
    in.wddm_low_mode = -1;
    in.host_client = true;
    expect_u64("Windows host client: 32 MiB", vgsp_gddr6_min_off_pick(&in), m32);

    in = a4000;
    in.wddm = true;
    in.param = 0x123456;
    expect_u64("set offset: block aligned", vgsp_gddr6_min_off_pick(&in), 0x130000);
    in.param = 0x1000;
    expect_u64("set offset below 64 KiB: 64 KiB", vgsp_gddr6_min_off_pick(&in), k64);
    in.wddm_low_mode = 0;
    expect_u64("set offset below 2 MiB without 64 KiB: 2 MiB", vgsp_gddr6_min_off_pick(&in), m2);
    in.param = ~0ULL;
    expect_u64("largest set offset: no wrap", vgsp_gddr6_min_off_pick(&in), ~0xffffULL);
    in.param = ~0xffffULL + 1;
    expect_u64("set offset past the last block: no wrap", vgsp_gddr6_min_off_pick(&in), ~0xffffULL);
    in.param = ~0xffffULL;
    expect_u64("last block boundary kept", vgsp_gddr6_min_off_pick(&in), ~0xffffULL);
    in.param = ~0xffffULL - 1;
    expect_u64("just below the last block", vgsp_gddr6_min_off_pick(&in), ~0xffffULL);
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
    {"full set without lane slots and token",
     FULL_CAPS & ~(VGSP_CAP_LANE_VA_EXT | VGSP_CAP_RUNLIST_TOKEN),
     FULL_CAPS & ~(VGSP_CAP_LANE_VA_EXT | VGSP_CAP_RUNLIST_TOKEN | VGSP_CAP_HW_VIDEO |
                   VGSP_CAP_EXACT_CHANNELS)},
    {"independent capabilities kept",
     VGSP_CAP_WINDOWS | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR | VGSP_CAP_PERF_DEFAULTS |
         VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT | VGSP_CAP_COMPR_INFO |
         VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN |
         VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR | VGSP_CAP_QUICK_FREE_REPLY |
         VGSP_CAP_WDDM_PAGING_CE | VGSP_CAP_HOST_FB_SYSMEM,
     VGSP_CAP_WINDOWS | VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR | VGSP_CAP_PERF_DEFAULTS |
         VGSP_CAP_EMU_KICK | VGSP_CAP_L2_INVAL_FAST | VGSP_CAP_FROZEN_FAULT | VGSP_CAP_COMPR_INFO |
         VGSP_CAP_ZBC_TABLE | VGSP_CAP_RPC_SEQ_MATCH | VGSP_CAP_CHAN_CONTAIN |
         VGSP_CAP_WDDM_SW_STRIP | VGSP_CAP_GUEST_COMPR | VGSP_CAP_QUICK_FREE_REPLY |
         VGSP_CAP_WDDM_PAGING_CE | VGSP_CAP_HOST_FB_SYSMEM},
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
    check_wddm_user_ce_min_entries();
    check_guest_compr();
    check_identity();
    check_guests();
    check_quick_free_reply();
    check_wddm_paging_ce_lanes();
    check_poll_yield();
    check_ptimer_phys();
    check_bar2_mmap();
    check_tlb_inval_direct();
    check_host_page_dir();
    check_intr_view_resend_defer();
    check_doorbell_eventfd();
    check_l2_skip_peermem();
    check_wddm_low_fb_gddr6();
    check_emu_wddm_poll();
    check_wddm_release_idle_skip();
    check_fb_own_array();
    check_inval_idle_defer();
    check_emu_reg_active();
    check_emu_fast_rpc_poll();
    check_zbc_ref_latch();
    check_gddr6_min_off();
    check_complete();
    check_va_slots();
    check_bounds();
    printf("%d of %d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
