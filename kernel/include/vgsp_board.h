/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The boards vgsp.ko knows: architecture, GA10x variant table and chip
 * capabilities. It uses no kernel interface, so tests/unit/board_caps_test.c
 * builds it in userspace.
 */
#ifndef VGSP_BOARD_H
#define VGSP_BOARD_H

/*
 * A userspace includer provides u8, u16, u32, u64, bool, BIT() and
 * ARRAY_SIZE().
 */
#ifdef __KERNEL__
#include <linux/bits.h>
#include <linux/kernel.h>
#include <linux/types.h>
#endif

/*
 * Physical / virtual GPU silicon family supported by vgsp.ko.
 * Orthogonal axes:
 *   - is_blackwell (GB10B | GB202): 57-bit GMMU v3, 64 MiB BAR0, CA6F GPFIFO
 *   - is_0fb       (GB10B only):    unified LPDDR5X (no discrete GDDR BAR1)
 *   - has_fb       (TU104 | GA102 | GB202): discrete GDDR6/6X/7 Host PMA
 */
enum vgsp_gpu_arch {
	VGSP_ARCH_TU104 = 0,	/* Turing TU104/TU102 (RTX 2080/S/Ti, 0x1ed3) */
	VGSP_ARCH_GA102 = 1,	/* Ampere GA102 (RTX 3090, 0x2204) */
	VGSP_ARCH_GB10B = 2,	/* Blackwell SoC GB10/GB20B (DGX Spark, 0x2e12) */
	VGSP_ARCH_GB202 = 3,	/* Blackwell PCIe GB202 (RTX 5090, 0x2b85) */
};

/*
 * Ampere GA10x variants.  VGSP_ARCH_GA102 is the GA10x *family* path: the
 * FWSEC V3 / BROM RSA3K / Booter / RISC-V register interfaces it drives are
 * common to GA102..GA107 (nouveau ga102_* HALs and open-gpu-kernel-modules
 * *_GA102 HALs cover the whole family, and all of them load the same
 * gsp_ga10x / ga102 booter images).  What differs per die is exposed to the
 * guest: PMC_BOOT_0/BOOT_42 implementation, GPC/TPC topology, marketing name
 * and the VRAM budget, so those come from this table.
 */
#define VGSP_PCI_DEVICE_GA102_RTX3090	0x2204u
#define VGSP_PCI_DEVICE_GA104_RTXA4000	0x24b0u

/*
 * Chip capabilities. Each one names what a code path relies on, so a path is
 * enabled by a chip's entry in vgsp_ga10x_variant() and never by a PCI ID.
 * Enabling a path on another GA10x board is one table change; please run the
 * guest suites on that board when doing it.
 *
 * VGSP_CAP_EXACT_CHANNELS: Linux guests. The RM emulation registers every VA
 *	space and USERD that the guest declares (also UVM's internal channel VA
 *	space), and the semaphore service and the hardware lanes resolve each
 *	channel in its own VA space. Nothing is guessed from memory contents,
 *	fanned out to other VA spaces or taken from another client.
 * VGSP_CAP_WINDOWS: Windows (WDDM) guests. Boot registers that the Windows
 *	driver reads, the WDDM kernel copy channels run by the CeUtils service
 *	(semaphores, releases, interrupts) and video memory reads for them.
 * VGSP_CAP_HW_VIDEO: NVENC and NVDEC channels on hardware lanes. Needs the
 *	NVENC0 and NVDEC0 lane engines (GSP_PHYS_VIDEO_ENGINES) and
 *	VGSP_CAP_RUNLIST_TOKEN.
 * VGSP_CAP_RUNLIST_TOKEN: work submit tokens of hardware lanes come from the
 *	physical FIFO table (runlist in bits 22:16), never from a failed
 *	GET_WORK_SUBMIT_TOKEN that echoed a value.
 * VGSP_CAP_LANE_VA_EXT: 192 copy and video lane slots per VA space instead
 *	of 32 (reserved guest VA up to 0xfc78000000). VGSP_CAP_EXACT_CHANNELS
 *	needs it: an exact channel is serviced on a lane only, so with 32 slots
 *	the 33rd copy channel of a VA space would never run.
 * VGSP_CAP_COHERENT_LADDER: the host lanes' system memory (page directory,
 *	probe pushbuffer, polled semaphore) is mapped coherent (SYS_COH, VOL).
 * VGSP_CAP_SCRUB_EXEC: the semaphore service runs the copies and fills that
 *	the guest RM's CeUtils channel pushes (the scrub of freed video memory)
 *	before it reports their completion, with one record per CeUtils channel.
 *	Without it, completion is reported as on TU104 and nothing is executed.
 * VGSP_CAP_DIE_GR: the GR setup takes the GPC count and the TPC count of
 *	SET_SHADER_LOCAL_MEMORY_NON_THROTTLED from this table instead of the
 *	TU104 values (6 GPCs, 24 TPCs).
 * VGSP_CAP_SHARED_NOTIF: 16 hardware lanes share one video memory block for
 *	their error notifiers instead of one 64 KiB block each.
 * VGSP_CAP_FB_ORIGIN_2M: Linux guests are told that an FB region starting at
 *	address 0 starts at 2 MiB, so address 0 stays free for "not known".
 */
#define VGSP_CAP_EXACT_CHANNELS		BIT(0)
#define VGSP_CAP_WINDOWS		BIT(1)
#define VGSP_CAP_HW_VIDEO		BIT(2)
#define VGSP_CAP_RUNLIST_TOKEN		BIT(3)
#define VGSP_CAP_LANE_VA_EXT		BIT(4)
#define VGSP_CAP_COHERENT_LADDER	BIT(5)
#define VGSP_CAP_SCRUB_EXEC		BIT(6)
#define VGSP_CAP_DIE_GR			BIT(7)
#define VGSP_CAP_SHARED_NOTIF		BIT(8)
#define VGSP_CAP_FB_ORIGIN_2M		BIT(9)

struct vgsp_ga10x_variant {
	u16 pci_device;
	u8 impl;		/* NV_PMC_BOOT_0[23:20]: 2=GA102, 4=GA104 */
	u8 n_gpc;
	u8 tpc_per_gpc;
	u8 sm_per_tpc;
	u32 vram_budget_mb;	/* guest-allocatable VRAM after GSP/WPR2 */
	const char *name;	/* NV2080_CTRL_CMD_GPU_GET_NAME_STRING */
	const char *vbios_fw;	/* optional /lib/firmware override */
	u32 caps;		/* VGSP_CAP_* */
	u32 ce_fault_buf_size;	/* copy engine fault/method buffer, 0 = default */
};

/*
 * One entry per board. The die check in gsp_phys_probe() compares .impl with
 * PMC_BOOT_0, so a consumer GA104 board (RTX 3070 / 3070 Ti, impl 4) only
 * needs its own entry with its PCI ID, topology, VRAM budget and caps, plus
 * the ID in the PCI tables. An unknown ID gets the first entry.
 */
static inline const struct vgsp_ga10x_variant *vgsp_ga10x_variant(u16 dev_id)
{
	static const struct vgsp_ga10x_variant variants[] = {
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3090, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3090",
			.vbios_fw = "ga102_vbios.bin",
			/*
			 * No capability: every A4000 path depends on lane
			 * execution, buffer sizes or memory timing that have
			 * not been measured on a GA102 board.
			 */
			.caps = 0,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTXA4000, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,	/* 48 SM */
			/* 16 GiB GDDR6, 15 GiB usable with ECC (default on) */
			.vram_budget_mb = 13312,
			.name = "NVIDIA RTX A4000",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS |
				VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN |
				VGSP_CAP_LANE_VA_EXT | VGSP_CAP_COHERENT_LADDER |
				VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR |
				VGSP_CAP_SHARED_NOTIF | VGSP_CAP_FB_ORIGIN_2M,
			/* What the guest RM declares with 570.144 on GA104. */
			.ce_fault_buf_size = 0x5000,
		},
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(variants); i++)
		if (variants[i].pci_device == dev_id)
			return &variants[i];
	return &variants[0];
}

/*
 * Drop a capability whose prerequisite is missing. Video lanes are scheduled
 * through the runlist token, so HW_VIDEO needs it, and exact channels need
 * the extended lane slots.
 */
static inline u32 vgsp_caps_complete(u32 caps)
{
	if (!(caps & VGSP_CAP_RUNLIST_TOKEN))
		caps &= ~VGSP_CAP_HW_VIDEO;
	if (!(caps & VGSP_CAP_LANE_VA_EXT))
		caps &= ~VGSP_CAP_EXACT_CHANNELS;
	return caps;
}

/* VGSP_CAP_* of a physical board: only an exact table entry has any. */
static inline u32 vgsp_ga10x_caps(u16 dev_id)
{
	const struct vgsp_ga10x_variant *v = vgsp_ga10x_variant(dev_id);

	if (v->pci_device != dev_id)
		return 0;
	return vgsp_caps_complete(v->caps);
}

/*
 * A capability of the board @host_dev as seen by a guest of architecture
 * @guest_arch: only a GA10x guest identity gets any, so a vdisp_pci_dev
 * override to another family drops them all.
 */
static inline bool vgsp_guest_has_cap(enum vgsp_gpu_arch guest_arch,
				      u16 host_dev, u32 cap)
{
	return guest_arch == VGSP_ARCH_GA102 &&
	       (vgsp_ga10x_caps(host_dev) & cap);
}

/* NV_PMC_BOOT_0 / NV_PMC_BOOT_42 for revision A1 of a GA10x die. */
static inline u32 vgsp_ga10x_boot0(const struct vgsp_ga10x_variant *v)
{
	return 0xb70000a1u | ((u32)v->impl << 20);
}

static inline u32 vgsp_ga10x_boot42(const struct vgsp_ga10x_variant *v)
{
	return 0x170a1000u | ((u32)v->impl << 20);
}

static inline enum vgsp_gpu_arch vgsp_arch_from_pci_dev(u16 dev_id)
{
	switch (dev_id) {
	case VGSP_PCI_DEVICE_GA102_RTX3090:
	case VGSP_PCI_DEVICE_GA104_RTXA4000:
		return VGSP_ARCH_GA102;
	case 0x2e12u:
		return VGSP_ARCH_GB10B;
	case 0x2b85u:
		return VGSP_ARCH_GB202;
	default:
		return VGSP_ARCH_TU104;
	}
}

static inline bool vgsp_arch_is_ga102(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GA102;
}

static inline bool vgsp_arch_is_gb10b(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB10B;
}

static inline bool vgsp_arch_is_gb202(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB202;
}

static inline bool vgsp_arch_is_blackwell(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB10B || a == VGSP_ARCH_GB202;
}

static inline bool vgsp_arch_is_0fb(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GB10B;
}

/*
 * Physical VRAM or unified memory budget (MiB) that all guest mdevs on the
 * board @dev_id share. An unlisted ID, or 0 for no board, gets the Turing
 * value.
 */
static inline u64 vgsp_board_vram_budget_mb(u16 dev_id)
{
	switch (dev_id) {
	case 0x2e12:
		return 114688ULL;	/* GB10 121 GiB unified LPDDR5X */
	case VGSP_PCI_DEVICE_GA102_RTX3090:
	case VGSP_PCI_DEVICE_GA104_RTXA4000:
		return vgsp_ga10x_variant(dev_id)->vram_budget_mb;
	case 0x2b85:
		return 30720ULL;	/* GB202 RTX 5090 32 GiB GDDR7 (~2 GiB GSP/WPR2) */
	default:
		return 6144ULL;		/* 8 GiB Turing discrete GDDR6 (~2 GiB GSP/WPR2) */
	}
}

static inline const char *vgsp_arch_name(enum vgsp_gpu_arch a)
{
	switch (a) {
	case VGSP_ARCH_GA102: return "GA102";
	case VGSP_ARCH_GB10B: return "GB10B";
	case VGSP_ARCH_GB202: return "GB202";
	default:              return "TU104";
	}
}

#endif
