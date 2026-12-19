/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _NVIDIA_VGPU_VFIO_H_
#define _NVIDIA_VGPU_VFIO_H_

#include <linux/eventfd.h>
#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/list.h>
#include <linux/workqueue.h>
#include <linux/vfio.h>
#include <linux/mdev.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/atomic.h>

struct address_space;
struct mm_struct;
struct page;
struct vm_area_struct;

#define VGSP_VERSION "1.0.9"
#define VGSP_NAME "vgsp"

#define NVIDIA_VGPU_VFIO_VERSION VGSP_VERSION
#define NVIDIA_VGPU_VFIO_NAME VGSP_NAME

#define NVIDIA_VGPU_MAX_VF_COUNT 32
#define NVIDIA_VGPU_MAX_REGIONS 8
#define NVIDIA_VGPU_MAX_IRQS 32

#define NV_VGPU_MAX_REGIONS NVIDIA_VGPU_MAX_REGIONS
#define NV_VGPU_MAX_IRQS NVIDIA_VGPU_MAX_IRQS

#define NV_VGPU_BAR0_SIZE (16 * 1024 * 1024)
#define NV_VGPU_BAR0_SIZE_GB10B (64 * 1024 * 1024)
#define NV_VGPU_BAR0_SIZE_GB202 (64 * 1024 * 1024)

/*
 * Physical / virtual GPU silicon family supported by vgsp.ko.
 * Orthogonal axes:
 *   - is_blackwell (GB10B | GB202): 57-bit GMMU v3, 64 MiB BAR0, CA6F GPFIFO
 *   - is_0fb       (GB10B only):    unified LPDDR5X (no discrete GDDR BAR1)
 *   - has_fb       (TU104 | GA102 | AD102 | GB202): discrete GDDR6/6X/7 Host PMA
 */
enum vgsp_gpu_arch {
	VGSP_ARCH_TU104 = 0,	/* Turing TU104/TU102 (RTX 2080/S/Ti, 0x1ed3) */
	VGSP_ARCH_GA102 = 1,	/* Ampere GA102/GA104 (RTX 3090/3080/A4000) */
	VGSP_ARCH_GB10B = 2,	/* Blackwell SoC GB10/GB20B (DGX Spark, 0x2e12) */
	VGSP_ARCH_GB202 = 3,	/* Blackwell PCIe GB202 (RTX 5090, 0x2b85) */
	VGSP_ARCH_AD102 = 4,	/* Ada Lovelace AD10x (RTX 4090, 0x2684) */
};

/*
 * Ampere GA10x & Ada Lovelace AD10x variants.  Both families share the same
 * FWSEC V3 / BROM RSA3K / Booter / RISC-V / 49-bit GMMU v2 / 32-bit BAR0 /
 * AMPERE_CHANNEL_GPFIFO_A (0xc56f) / AMPERE_DMA_COPY_B (0xc7b5) low-level
 * hardware path; Ada adds arch_id=0x19, ADA_A (0xc997) / ADA_COMPUTE_A
 * (0xc9c0) / NVC9B0 / NVC9B7 classes, and ad102 booter/signature firmware.
 */
#define VGSP_PCI_DEVICE_GA102_RTX3090TI	0x2203u
#define VGSP_PCI_DEVICE_GA102_RTX3090	0x2204u
#define VGSP_PCI_DEVICE_GA102_RTX3080	0x2206u
#define VGSP_PCI_DEVICE_GA102_RTX3080TI	0x2208u
#define VGSP_PCI_DEVICE_GA102_RTX3080_12G 0x220au
#define VGSP_PCI_DEVICE_GA102_RTX3080_LHR 0x2216u
#define VGSP_PCI_DEVICE_GA102_RTXA6000	0x2230u
#define VGSP_PCI_DEVICE_GA102_RTXA5000	0x2231u
#define VGSP_PCI_DEVICE_GA104_RTX3070TI	0x2482u
#define VGSP_PCI_DEVICE_GA104_RTX3070	0x2484u
#define VGSP_PCI_DEVICE_GA104_RTX3070_LHR 0x2488u
#define VGSP_PCI_DEVICE_GA104_RTXA4000	0x24b0u
#define VGSP_PCI_DEVICE_AD102_RTX4090	0x2684u
#define VGSP_PCI_DEVICE_AD102_RTX4090D	0x2685u
#define VGSP_PCI_DEVICE_AD102_RTX6000ADA 0x26b1u
#define VGSP_PCI_DEVICE_AD102_L40	0x26b5u
#define VGSP_PCI_DEVICE_AD102_L40S	0x26b9u
#define VGSP_PCI_DEVICE_AD103_RTX4080S	0x2702u
#define VGSP_PCI_DEVICE_AD103_RTX4080	0x2704u
#define VGSP_PCI_DEVICE_AD104_RTX4070TI	0x2782u
#define VGSP_PCI_DEVICE_AD104_RTX4070	0x2786u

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
 * VGSP_CAP_PERF_DEFAULTS: the submit path defaults measured on this board
 *	with Linux guests (page table walk skip, no settle window after queries,
 *	async compute in the graphics TSG, GDDR6 from 2 MiB, BINAPI query 7
 *	reply, interrupt view). Each has a module parameter that overrides it.
 * VGSP_CAP_EMU_KICK: guest writes of NV_PGSP_QUEUE_HEAD(0), the TLB
 *	invalidate triggers and the L2/FB cache-op registers wake the emulation
 *	thread at once instead of at its next poll. Measured on the RTX A4000
 *	with Linux guests (an 8 MiB Vulkan host-visible allocation: 56 ms
 *	before). Please run the guest suites on a board before adding it there.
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
#define VGSP_CAP_PERF_DEFAULTS		BIT(10)
#define VGSP_CAP_EMU_KICK		BIT(11)

#define VGSP_GA10X_FULL_CAPS ( \
	VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_WINDOWS | \
	VGSP_CAP_HW_VIDEO | VGSP_CAP_RUNLIST_TOKEN | \
	VGSP_CAP_LANE_VA_EXT | VGSP_CAP_COHERENT_LADDER | \
	VGSP_CAP_SCRUB_EXEC | VGSP_CAP_DIE_GR | \
	VGSP_CAP_SHARED_NOTIF | VGSP_CAP_FB_ORIGIN_2M | \
	VGSP_CAP_PERF_DEFAULTS)

struct vgsp_ga10x_variant {
	u16 pci_device;
	u8 arch_id;		/* NV_PMC_BOOT_42[28:24]: 0x17=GA10x, 0x19=AD10x */
	u8 impl;		/* NV_PMC_BOOT_0[23:20]: 2=GA102/AD102, 3=AD103, 4=GA104/AD104 */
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
 * One entry per Ampere GA10x board (consumer GeForce and workstation share
 * full capability parity). The die check in gsp_phys_probe() compares .impl
 * with PMC_BOOT_0. An unknown ID falls back to the first entry's die data
 * without inheriting capabilities.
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
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3090TI, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3090 Ti",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080TI, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080 Ti",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080_12G, .impl = 0x2,
			.n_gpc = 6, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080 12GB",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080, .impl = 0x2,
			.n_gpc = 6, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 8192,		/* 10 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTX3080_LHR, .impl = 0x2,
			.n_gpc = 6, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 8192,		/* 10 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3080",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTXA6000, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA RTX A6000",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA102_RTXA5000, .impl = 0x2,
			.n_gpc = 7, .tpc_per_gpc = 5, .sm_per_tpc = 2,
			.vram_budget_mb = 21504,	/* 24 GiB GDDR6 */
			.name = "NVIDIA RTX A5000",
			.vbios_fw = "ga102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTX3070TI, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 3070 Ti",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTX3070, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 3070",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTX3070_LHR, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,
			.vram_budget_mb = 6144,		/* 8 GiB GDDR6 */
			.name = "NVIDIA GeForce RTX 3070",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_GA104_RTXA4000, .impl = 0x4,
			.n_gpc = 6, .tpc_per_gpc = 4, .sm_per_tpc = 2,	/* 48 SM */
			/* 16 GiB GDDR6, 15 GiB usable with ECC (default on) */
			.vram_budget_mb = 13312,
			.name = "NVIDIA RTX A4000",
			.vbios_fw = "ga104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS | VGSP_CAP_EMU_KICK,
			/* What the guest RM declares with 570.144 on GA104. */
			.ce_fault_buf_size = 0x5000,
		},
		/* Ada Lovelace AD10x family (arch_id = 0x19) */
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_RTX4090,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 11, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 128 SM */
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4090",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_RTX4090D,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 10, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 22528,	/* 24 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4090 D",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_RTX6000ADA,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 12, .tpc_per_gpc = 6, .sm_per_tpc = 2,	/* 142 SM */
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA RTX 6000 Ada Generation",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_L40,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 12, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA L40",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD102_L40S,
			.arch_id = 0x19, .impl = 0x2,
			.n_gpc = 12, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 45056,	/* 48 GiB GDDR6 */
			.name = "NVIDIA L40S",
			.vbios_fw = "ad102_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD103_RTX4080S,
			.arch_id = 0x19, .impl = 0x3,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 14336,	/* 16 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4080 SUPER",
			.vbios_fw = "ad103_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD103_RTX4080,
			.arch_id = 0x19, .impl = 0x3,
			.n_gpc = 7, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 14336,	/* 16 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4080",
			.vbios_fw = "ad103_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4070TI,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 5, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4070 Ti",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
		{
			.pci_device = VGSP_PCI_DEVICE_AD104_RTX4070,
			.arch_id = 0x19, .impl = 0x4,
			.n_gpc = 4, .tpc_per_gpc = 6, .sm_per_tpc = 2,
			.vram_budget_mb = 10240,	/* 12 GiB GDDR6X */
			.name = "NVIDIA GeForce RTX 4070",
			.vbios_fw = "ad104_vbios.bin",
			.caps = VGSP_GA10X_FULL_CAPS,
			.ce_fault_buf_size = 0x5000,
		},
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(variants); i++)
		if (variants[i].pci_device == dev_id)
			return &variants[i];
	return &variants[0];
}

static inline bool vgsp_is_ga10x_pci_dev(u16 dev_id)
{
	return vgsp_ga10x_variant(dev_id)->pci_device == dev_id;
}

/*
 * VGSP_CAP_* of a physical board: only an exact table entry has any. Video
 * lanes are scheduled through the runlist token, so HW_VIDEO needs it, and
 * exact channels need the extended lane slots.
 */
static inline u32 vgsp_ga10x_caps(u16 dev_id)
{
	const struct vgsp_ga10x_variant *v = vgsp_ga10x_variant(dev_id);
	u32 caps;

	if (v->pci_device != dev_id)
		return 0;
	caps = v->caps;
	if (!(caps & VGSP_CAP_RUNLIST_TOKEN))
		caps &= ~VGSP_CAP_HW_VIDEO;
	if (!(caps & VGSP_CAP_LANE_VA_EXT))
		caps &= ~VGSP_CAP_EXACT_CHANNELS;
	return caps;
}

static inline u32 vgsp_arch_caps(enum vgsp_gpu_arch arch, u16 dev_id)
{
	switch (arch) {
	case VGSP_ARCH_GA102:
	case VGSP_ARCH_AD102:
		return vgsp_ga10x_caps(dev_id);
	case VGSP_ARCH_TU104:
		return VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_LANE_VA_EXT |
		       VGSP_CAP_SCRUB_EXEC | VGSP_CAP_FB_ORIGIN_2M |
		       VGSP_CAP_PERF_DEFAULTS;
	case VGSP_ARCH_GB202:
		return VGSP_CAP_EXACT_CHANNELS | VGSP_CAP_RUNLIST_TOKEN |
		       VGSP_CAP_LANE_VA_EXT | VGSP_CAP_SCRUB_EXEC |
		       VGSP_CAP_FB_ORIGIN_2M | VGSP_CAP_PERF_DEFAULTS;
	case VGSP_ARCH_GB10B:
		return VGSP_CAP_PERF_DEFAULTS;
	default:
		return 0;
	}
}

/* NV_PMC_BOOT_0 / NV_PMC_BOOT_42 for revision A1 of a GA10x or AD10x die. */
static inline u32 vgsp_ga10x_boot0(const struct vgsp_ga10x_variant *v)
{
	u32 arch = v->arch_id ? (u32)v->arch_id : 0x17u;

	return 0xa00000a1u | (arch << 24) | ((u32)v->impl << 20);
}

static inline u32 vgsp_ga10x_boot42(const struct vgsp_ga10x_variant *v)
{
	u32 arch = v->arch_id ? (u32)v->arch_id : 0x17u;

	return (arch << 24) | ((u32)v->impl << 20) | 0x000a1000u;
}

static inline enum vgsp_gpu_arch vgsp_arch_from_pci_dev(u16 dev_id)
{
	switch (dev_id) {
	case VGSP_PCI_DEVICE_GA102_RTX3090TI:
	case VGSP_PCI_DEVICE_GA102_RTX3090:
	case VGSP_PCI_DEVICE_GA102_RTX3080:
	case VGSP_PCI_DEVICE_GA102_RTX3080TI:
	case VGSP_PCI_DEVICE_GA102_RTX3080_12G:
	case VGSP_PCI_DEVICE_GA102_RTX3080_LHR:
	case VGSP_PCI_DEVICE_GA102_RTXA6000:
	case VGSP_PCI_DEVICE_GA102_RTXA5000:
	case VGSP_PCI_DEVICE_GA104_RTX3070TI:
	case VGSP_PCI_DEVICE_GA104_RTX3070:
	case VGSP_PCI_DEVICE_GA104_RTX3070_LHR:
	case VGSP_PCI_DEVICE_GA104_RTXA4000:
		return VGSP_ARCH_GA102;
	case VGSP_PCI_DEVICE_AD102_RTX4090:
	case VGSP_PCI_DEVICE_AD102_RTX4090D:
	case VGSP_PCI_DEVICE_AD102_RTX6000ADA:
	case VGSP_PCI_DEVICE_AD102_L40:
	case VGSP_PCI_DEVICE_AD102_L40S:
	case VGSP_PCI_DEVICE_AD103_RTX4080S:
	case VGSP_PCI_DEVICE_AD103_RTX4080:
	case VGSP_PCI_DEVICE_AD104_RTX4070TI:
	case VGSP_PCI_DEVICE_AD104_RTX4070:
		return VGSP_ARCH_AD102;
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

static inline bool vgsp_arch_is_ad102(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_AD102;
}

static inline bool vgsp_arch_is_ga10x_or_ada(enum vgsp_gpu_arch a)
{
	return a == VGSP_ARCH_GA102 || a == VGSP_ARCH_AD102;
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

static inline const char *vgsp_arch_name(enum vgsp_gpu_arch a)
{
	switch (a) {
	case VGSP_ARCH_GA102: return "GA102";
	case VGSP_ARCH_AD102: return "AD102";
	case VGSP_ARCH_GB10B: return "GB10B";
	case VGSP_ARCH_GB202: return "GB202";
	default:              return "TU104";
	}
}
/*
 * BAR1 (VRAM aperture) and the emulated framebuffer size. These two move
 * together: the guest derives its BAR1 size from fbLength
 * (kbusInitBarsSize_VF: pciBarSizes[1] = pGpu->fbLength), and its vidmem
 * address space is [0, fbLength). The shadow backing bars[1].vaddr is
 * NV_VGPU_BAR1_SIZE, so any guest vidmem PA the emulation translates must
 * stay inside it. 512 MiB gives UVM enough headroom after its own
 * reservations to satisfy the acceptance program's 3x4 MiB vadd buffers
 * (at 256 MiB the guest reported only ~5 MiB free).
 */
#define NV_VGPU_BAR1_SIZE (512 * 1024 * 1024)
#define NV_VGPU_EMUL_FB_SIZE (512ULL * 1024 * 1024)
#define NV_VGPU_BAR2_SIZE (32 * 1024 * 1024)
#define NV_VGPU_BAR3_SIZE (32 * 1024 * 1024)

enum nv_vgpu_type {
	NV_VGPU_TYPE_UNKNOWN = 0,
	NV_VGPU_TYPE_AMPERE,
	NV_VGPU_TYPE_HOPPER,
	NV_VGPU_TYPE_TURING,
	NV_VGPU_TYPE_PASCAL,
	NV_VGPU_TYPE_MAXWELL,
	NV_VGPU_TYPE_KEPLER,
};

enum nv_vgpu_state {
	NV_VGPU_STATE_UNINITIALIZED = 0,
	NV_VGPU_STATE_INITIALIZING,
	NV_VGPU_STATE_READY,
	NV_VGPU_STATE_RUNNING,
	NV_VGPU_STATE_SUSPENDED,
	NV_VGPU_STATE_ERROR,
	NV_VGPU_STATE_MIGRATING,
};

struct nv_vgpu_bar {
	u64 gpa;
	u64 size;
	u64 iova;
	void *vaddr;
	bool mapped;
	bool trapped;
	/*
	 * True when vaddr is a host-RAM shadow (vzalloc) owned by this module
	 * instead of an ioremap'd physical BAR. Guest mappings must then remap
	 * the shadow's own pages; a real BAR must never be exposed to the
	 * guest outside the supervised physical claim.
	 */
	bool emulated;
	struct mutex lock;
};

struct nv_vgpu_irq {
	int virq;
	int type;
	bool masked;
	struct eventfd_ctx *trigger;
	struct irq_domain *domain;
};

struct nv_vgpu_region {
	u64 offset;
	u64 size;
	u64 iova;
	int fd;
	void *vaddr;
	bool readonly;
};

struct nv_vgpu_migration_ctx;

struct nv_vgpu_migration_state {
	u32 version;
	u32 flags;
	u64 timestamp;
	u8 *data;
	size_t data_size;
	struct completion done;
	int result;
	struct nv_vgpu_migration_ctx *ctx;
};

/* Per-VMA-domain mm tracker for mmap_write_lock-serialized PTE zapping */
#define NV_VGPU_MAX_ZAP_MMS 8

struct nv_vgpu_vma_mm_track {
	struct mm_struct *mms[NV_VGPU_MAX_ZAP_MMS];
	u32 refs[NV_VGPU_MAX_ZAP_MMS];
	bool overflow;
};

struct nv_vgpu_device {
	/* VFIO device for VFIO group - must be first for vfio_alloc_device */
	struct vfio_device vfio_dev;

	struct mdev_device *mdev;
	struct pci_dev *pdev;
	struct device dev;
	struct mutex lock;
	enum nv_vgpu_type type;
	enum nv_vgpu_state state;
	u32 vgpu_id;
	u32 gpu_instance_id;
	u32 compute_instance_id;

	struct nv_vgpu_bar bars[NV_VGPU_MAX_REGIONS];
	struct nv_vgpu_irq irqs[NV_VGPU_MAX_IRQS];
	spinlock_t trigger_lock;	/* irqs[].trigger: signal vs. replace */
	struct nv_vgpu_region regions[NV_VGPU_MAX_REGIONS];

	struct nv_vgpu_migration_state migration;

	struct work_struct init_work;
	struct work_struct cleanup_work;

	void *gsp_comm_ctx;
	void *bar_emul_ctx;
	void *mm_ctx;
	enum vgsp_gpu_arch arch;
	/* GA10x die details; NULL unless arch == VGSP_ARCH_GA102 */
	const struct vgsp_ga10x_variant *ga10x;
	bool is_gb10b;
	bool is_wddm_guest;
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
	bool is_host_client;
	void *host_priv;
#endif
	u32 stall_vec_gsp;
	u32 nonstall_vec_gr0;
	u32 nonstall_vec_ce[20];
	u32 nonstall_vec_nvenc0;
	u32 nonstall_vec_nvdec0;
	u32 nonstall_vec_ce_any;
	void *irq_ctx;

	u64 fb_base;
	u64 fb_size;
	/*
	 * Emulated framebuffer/vidmem size for this mdev, from its type's
	 * vram_mb (nv_vgpu_type_info); defaults to NV_VGPU_EMUL_FB_SIZE. All
	 * emulated-GSP consumers (GSCI fb_length/lb region/frtsOffset, WPR2,
	 * LOCAL_MEMORY_RANGE, vidmem allocator, BAR shadow) must agree.
	 */
	u64 fb_emul_size;
	u64 bar0_config_base;

	struct list_head list;

	bool dry_run;

	/* PCI Config Space for VFIO mdev */
	u8 pci_config[4096];
	bool config_space_dirty;

	/* VFIO device open/close tracking */
	atomic_t vfio_dev_open_count;
	atomic_t vfio_closing;
	wait_queue_head_t vfio_dev_close_wait;
	struct rw_semaphore vfio_io_rwsem;

	/* VFIO device registration state */
	bool vfio_dev_registered;

	/*
	 * True when this mdev holds a reference on the physical backend
	 * session (gsp_phys_backend_start() succeeded in init_work); the
	 * matching gsp_phys_backend_stop() runs in cleanup_work after the
	 * emulation thread is stopped.
	 */
	bool phys_backend_ref;

	/* Host-side BAR1 GMMU demand-paged translation */
	struct rw_semaphore bar1_mmu_sem;
	struct mutex bar1_mapping_lock;
	struct address_space *bar1_mapping;
	u32 bar1_vma_count;
	struct nv_vgpu_vma_mm_track bar1_mm_track;
	/* Demand-paged BAR0 PRAMIN ([0x700000..0x800000)) direct-coherent with VIDMEM */
	struct rw_semaphore pramin_sem;
	struct mutex pramin_mapping_lock;
	struct address_space *pramin_mapping;
	u32 pramin_vma_count;
	struct nv_vgpu_vma_mm_track pramin_mm_track;
	struct page *bar1_sparse_page;
	bool bar1_pd2_valid;
	u64 bar1_pd2_pa;
	u32 bar1_pd2_ap;
	/*
	 * GA10x guest BAR2 (PCI BAR3) root, installed by the guest's
	 * UPDATE_BAR_PDE RPC. While valid, BAR3 is trapped and every access
	 * is translated through the guest's BAR2 page tables (see
	 * nv_vgpu_bar2_rw()).
	 */
	bool bar2_root_valid;
	u64 bar2_pd2_pa;
	u32 bar2_pd2_ap;
	u64 bar1_pdb_bar3_off;
	u64 *bar1_snap;
	u32 bar1_snap_pages;
	struct mutex bar1_sys_pin_lock;
	struct page **bar1_sys_pins;
	u32 bar1_sys_pin_count;
	u32 bar1_sys_pin_cap;
	atomic64_t bar1_faults;
	atomic64_t bar1_invals;
	u32 bar1_log_count;

	/* Per-vGPU physical GDDR6 slice & coherence state (strict multi-tenant isolation) */
	u64 gddr6_slice_off;
	u64 gddr6_slice_bytes;
	bool gddr6_slice_valid;
	/* The GPU may still reach the slice: quarantine it on release. */
	bool gddr6_slice_unsafe;
	u8 *gddr6_blk;
	u64 *gddr6_bar1_epoch;
	u32 gddr6_blk_count;
	atomic_t gddr6_active_blks;
	atomic64_t gddr6_state_gen;

	/* Per-vGPU GB10B mid-batch non-stall IRQ rate limiter */
	u64 verbatim_last_mid_irq_ns;
	u64 verbatim_nonstall_gen;	/* last forwarded GR non-stall interrupt */
};

typedef struct nv_vgpu_device nv_vgpu_device;

struct nv_vgpu_driver_data {
	struct mutex lock;
	struct list_head devices;
	u32 device_count;
	struct class *class;
	struct bus_type *bus;
};

extern struct nv_vgpu_driver_data nv_vgpu_driver;

int nv_vgpu_device_create(struct mdev_device *mdev);
void nv_vgpu_device_destroy(struct mdev_device *mdev);
int nv_vgpu_device_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_device_cleanup(struct nv_vgpu_device *vgpu);

int nv_vgpu_bar_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_bar_trap(struct nv_vgpu_device *vgpu, int bar_idx);
void nv_vgpu_bar_untrap(struct nv_vgpu_device *vgpu, int bar_idx);

int nv_vgpu_irq_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_irq_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_irq_enable(struct nv_vgpu_device *vgpu, int irq_idx);
int nv_vgpu_irq_disable(struct nv_vgpu_device *vgpu, int irq_idx);

int nv_vgpu_memory_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_memory_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_memory_map(struct nv_vgpu_device *vgpu, u64 gpa, u64 size, u64 *iova);
int nv_vgpu_memory_unmap(struct nv_vgpu_device *vgpu, u64 iova, u64 size);

int nv_vgpu_gsp_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_gsp_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_gsp_send_rpc(struct nv_vgpu_device *vgpu, void *msg, size_t size);
int nv_vgpu_gsp_recv_rpc(struct nv_vgpu_device *vgpu, void *msg, size_t size, int timeout_ms);
int nv_vgpu_gsp_load_firmware(struct nv_vgpu_device *vgpu);
void nv_vgpu_gsp_release_firmware(struct nv_vgpu_device *vgpu);
int nv_vgpu_gsp_boot(struct nv_vgpu_device *vgpu);

/* mdev driver/parent registration (main.c) */
int nv_vgpu_create_mdev_types(void);
void nv_vgpu_free_type_info(void);
int nv_vgpu_mdev_driver_register(void);
void nv_vgpu_mdev_driver_unregister(void);
int nv_vgpu_mdev_register_parent(struct pci_dev *pdev);
void nv_vgpu_mdev_unregister_parent(struct pci_dev *pdev);

int nv_vgpu_migration_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_migration_cleanup(struct nv_vgpu_device *vgpu);
int nv_vgpu_migration_save_state(struct nv_vgpu_device *vgpu, u8 **data, size_t *size);
int nv_vgpu_migration_restore_state(struct nv_vgpu_device *vgpu, u8 *data, size_t size);
int nv_vgpu_migration_prepare(struct nv_vgpu_device *vgpu);
int nv_vgpu_migration_complete(struct nv_vgpu_device *vgpu);
int nv_vgpu_migration_cancel(struct nv_vgpu_device *vgpu);
u8 *nv_vgpu_migration_get_data(struct nv_vgpu_device *vgpu, size_t *size);

static inline struct nv_vgpu_device *mdev_to_vgpu(struct mdev_device *mdev)
{
	return dev_get_drvdata(&mdev->dev);
}

/* Per-mdev emulated framebuffer size in bytes (default 512 MiB). */
static inline u64 nv_vgpu_fb_emul_size(const struct nv_vgpu_device *vgpu)
{
	return (vgpu && vgpu->fb_emul_size) ? vgpu->fb_emul_size :
					      NV_VGPU_EMUL_FB_SIZE;
}

static inline u64 nv_vgpu_bar1_pde_base(const struct nv_vgpu_device *vgpu)
{
	u64 fb = nv_vgpu_fb_emul_size(vgpu);

	return (fb >= 0x400000ULL) ? (fb - 0x200000ULL) : 0;
}

static inline u64 nv_vgpu_bar2_pde_base(const struct nv_vgpu_device *vgpu)
{
	u64 fb = nv_vgpu_fb_emul_size(vgpu);

	return (fb >= 0x400000ULL) ? (fb - 0x1ff000ULL) : 0;
}

int nv_vgpu_bar1_mmu_init(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar1_mmu_cleanup(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar1_reset(struct nv_vgpu_device *vgpu);
void nv_vgpu_bar1_on_mmu_invalidate(struct nv_vgpu_device *vgpu, u64 pdb_gpa,
				    bool pdb_sys, bool all_pdb, u32 val);
void nv_vgpu_bar1_unpin_for_gddr6(struct nv_vgpu_device *vgpu);
bool nv_vgpu_bar1_mmu_active(const struct nv_vgpu_device *vgpu);
int nv_vgpu_bar1_mmap(struct nv_vgpu_device *vgpu, struct vm_area_struct *vma);
vm_fault_t nv_vgpu_fault_done(struct nv_vgpu_device *vgpu,
			      struct vm_fault *vmf, vm_fault_t ret);
void nv_vgpu_bar2_set_root(struct nv_vgpu_device *vgpu, u64 pd3_entry);
void nv_vgpu_bar2_rw(struct nv_vgpu_device *vgpu, u64 off, void *buf,
		     size_t len, bool write);

/*
 * GA10x/AD10x/GB202 discrete guest RM writes RM-internal vidmem (page tables,
 * instance blocks) through BAR2. Trap BAR3 there so those writes reach the
 * emulated FB; TU104 and 0FB GB10B keep their direct-mapped / absent BAR3.
 */
static inline bool nv_vgpu_bar2_trapped(const struct nv_vgpu_device *vgpu)
{
	return vgpu && (vgsp_arch_is_ga10x_or_ada(vgpu->arch) ||
			vgsp_arch_is_gb202(vgpu->arch));
}
int nv_vgpu_pramin_mmap(struct nv_vgpu_device *vgpu, struct vm_area_struct *vma);
void nv_vgpu_pramin_zap_vmas(struct nv_vgpu_device *vgpu);
void nv_vgpu_mm_track_add_locked(struct nv_vgpu_vma_mm_track *tr,
				 struct mm_struct *mm);
struct mm_struct *nv_vgpu_mm_track_del_locked(struct nv_vgpu_vma_mm_track *tr,
					      struct mm_struct *mm);
void nv_vgpu_mm_track_drain(struct nv_vgpu_vma_mm_track *tr,
			    struct mutex *lock);
void nv_vgpu_zap_vmas_locked_mm(struct nv_vgpu_device *vgpu,
				struct mutex *mapping_lock,
				struct nv_vgpu_vma_mm_track *tr,
				struct address_space **mapping_ptr,
				u32 *vma_count_ptr,
				const void *vm_ops,
				u64 file_off, u64 size);
int nv_vgpu_bar1_read(struct nv_vgpu_device *vgpu, u64 bar1_off,
		      void *dst, size_t count);
int nv_vgpu_bar1_write(struct nv_vgpu_device *vgpu, u64 bar1_off,
		       const void *src, size_t count);

/* vGPU type & mdev driver management (defined in main.c) */
struct nv_vgpu_type_info;
extern struct mdev_driver nv_vgpu_mdev_driver;
int nv_vgpu_register_type_info(struct nv_vgpu_type_info *info);
struct nv_vgpu_type_info *nv_vgpu_find_type_info(const char *name);
int nv_vgpu_create_mdev_types(void);
void nv_vgpu_free_type_info(void);

/* Signal vector @idx. Returns false if nothing is wired to it. */
static inline bool nv_vgpu_trigger_signal(struct nv_vgpu_device *vgpu, u32 idx)
{
	struct eventfd_ctx *trigger;
	unsigned long flags;

	spin_lock_irqsave(&vgpu->trigger_lock, flags);
	trigger = vgpu->irqs[idx].trigger;
	if (trigger)
		eventfd_signal(trigger);
	spin_unlock_irqrestore(&vgpu->trigger_lock, flags);
	return trigger;
}

/* Wire @trigger (NULL = nothing) to vector @idx and drop the old one. */
static inline void nv_vgpu_trigger_set(struct nv_vgpu_device *vgpu, u32 idx,
				       struct eventfd_ctx *trigger)
{
	unsigned long flags;

	spin_lock_irqsave(&vgpu->trigger_lock, flags);
	swap(vgpu->irqs[idx].trigger, trigger);
	spin_unlock_irqrestore(&vgpu->trigger_lock, flags);
	if (trigger)
		eventfd_ctx_put(trigger);
}

/* VGSP_CAP_* of the board under this vGPU across supported families. */
static inline bool vgsp_has_cap(const struct nv_vgpu_device *vgpu, u32 cap)
{
	u16 dev_id;

	if (!vgpu)
		return false;
	dev_id = vgpu->pdev ? vgpu->pdev->device : 0;
	return !!(vgsp_arch_caps(vgpu->arch, dev_id) & cap);
}

static inline bool vgsp_dev_is_host_client(const struct nv_vgpu_device *vgpu)
{
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
	return vgpu && vgpu->is_host_client;
#else
	return false;
#endif
}

/*
 * A Linux guest with exact channel state (VGSP_CAP_EXACT_CHANNELS). Before
 * its first RPC a Windows guest is not known as such yet, so boot code sees
 * it as Linux here. Host video clients stay on their dedicated host path.
 */
static inline bool vgsp_exact_channels(const struct nv_vgpu_device *vgpu)
{
	return vgsp_has_cap(vgpu, VGSP_CAP_EXACT_CHANNELS) &&
	       !vgpu->is_wddm_guest && !vgsp_dev_is_host_client(vgpu);
}

/* Guest RM CeUtils scrubber execution (never runs for host video clients). */
static inline bool vgsp_scrub_exec(const struct nv_vgpu_device *vgpu)
{
	return vgsp_has_cap(vgpu, VGSP_CAP_SCRUB_EXEC) &&
	       !vgsp_dev_is_host_client(vgpu);
}

/* A Windows guest whose kernel copy channels vgsp runs (VGSP_CAP_WINDOWS). */
static inline bool vgsp_wddm_ce(const struct nv_vgpu_device *vgpu)
{
	return vgsp_has_cap(vgpu, VGSP_CAP_WINDOWS) && vgpu->is_wddm_guest;
}

/* Either of the two above: the guest's channel state is exact. */
static inline bool vgsp_exact_guest(const struct nv_vgpu_device *vgpu)
{
	return vgsp_exact_channels(vgpu) || vgsp_wddm_ce(vgpu);
}

/* Linux guest on a board with submit-path performance defaults enabled. */
static inline bool vgsp_perf_defaults(const struct nv_vgpu_device *vgpu)
{
	return vgpu && !vgpu->is_wddm_guest &&
	       vgsp_has_cap(vgpu, VGSP_CAP_PERF_DEFAULTS);
}

/*
 * NULL-tolerant logging: emulation paths may run with a NULL vgpu
 * (e.g. unit tests, early init) - fall back to plain pr_*.
 */
#define nv_vgpu_dbg(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_dbg(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_debug("%s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#define nv_vgpu_info(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_info(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_info(KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#define nv_vgpu_warn(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_warn(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_warn(KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#define nv_vgpu_err(vgpu, fmt, ...) do { \
	if (vgpu) \
		dev_err(&(vgpu)->dev, KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
	else \
		pr_err(KBUILD_MODNAME ": %s: " fmt, __func__, ##__VA_ARGS__); \
} while (0)

#endif
