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

#include "vgsp_board.h"

struct address_space;
struct mm_struct;
struct page;
struct vm_area_struct;

#define VGSP_VERSION "1.0.14"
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

/* Compressible kind of each 4 KiB page of a vGPU's guest video memory. */
struct vgsp_gddr6_ck {
	u32 count;	/* pages */
	u8 kind[];
};

struct nv_vgpu_db_efd;
struct verbatim_fb_own;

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
	bool init_queued;	/* init_work was queued (under @lock) */
	struct work_struct cleanup_work;

	void *gsp_comm_ctx;
	void *bar_emul_ctx;
	void *mm_ctx;
	enum vgsp_gpu_arch arch;
	/* GA10x die details; NULL unless arch == VGSP_ARCH_GA102 */
	const struct vgsp_ga10x_variant *ga10x;
	bool is_gb10b;
	bool is_wddm_guest;
	/* Board flag poll_yield of the host board, fixed at creation. */
	bool poll_yield;
	/* Board flag ptimer_phys of the host board, fixed at creation. */
	bool ptimer_phys;
	/*
	 * The guest's BAR2 window (PCI BAR3) is mapped page by page instead
	 * of trapped (bar2_mmap and the board flag), fixed at creation.
	 */
	bool bar2_mmap;
	/* Board flag intr_view_resend_defer, fixed at creation. */
	bool intr_view_resend_defer;
	/* Board flag doorbell_eventfd, fixed at creation. */
	bool doorbell_eventfd;
	/* Board flag l2_skip_peermem, fixed at creation. */
	bool l2_skip_peermem;
	/* Board flag wddm_low_fb_gddr6, fixed at creation. */
	bool wddm_low_fb_gddr6;
	/* Board flag emu_wddm_poll, fixed at creation. */
	bool emu_wddm_poll;
	/* Board flag wddm_release_idle_skip, fixed at creation. */
	bool wddm_release_idle_skip;
	/* Board flag fb_own_array, fixed at creation. */
	bool fb_own_array;
	/* Board flag inval_idle_defer, fixed at creation. */
	bool inval_idle_defer;
	/* Board flag emu_reg_active, fixed at creation. */
	bool emu_reg_active;
	/* Board flag emu_fast_rpc_poll, fixed at creation. */
	bool emu_fast_rpc_poll;
	/* Board flag zbc_ref_latch, fixed at creation. */
	bool zbc_ref_latch;
	/*
	 * GSP-RM of backend generation zbc_ref_gen accepted a ZBC reference
	 * forwarded for this guest. The guest's releases are never
	 * forwarded, so that GSP-RM still holds it.
	 */
	bool zbc_ref_held;
	u32 zbc_ref_gen;
	/*
	 * A guest MMU invalidate that left a VA space to its next pre-submit
	 * walk (gsp_phys_verb_inval_idle_defer) bumps verb_skip_gen, under
	 * verbatim_lock; gsp_phys_verbatim_settle_skipped() raises
	 * verb_settled_gen to the generation it walked once none is left.
	 * While they differ, a page the guest mapped or unmapped since may
	 * still be counted wrong.
	 */
	atomic_t verb_skip_gen;
	atomic_t verb_settled_gen;
	/* ktime_get_ns() of the last such invalidate. */
	u64 verb_skip_ns;
	/* ktime_get_ns() of the last walk that left none of them. */
	u64 verb_settled_ns;
	/* A settle left a table unread: invalidates walk at once again. */
	bool verb_defer_off;
	/*
	 * The last guest MMU invalidate PDB (with its aperture bit) that
	 * matched no mirrored VAS, and verbatim_match_gen at that scan; only
	 * the emulation thread uses them.
	 */
	u64 verb_nomatch_key;
	u64 verb_nomatch_gen;
	/* The FB page-ownership array could not be allocated: use the hash. */
	bool fb_own_off;
	/* FB page-ownership counts (gsp_phys_verbatim.c), or NULL. */
	struct verbatim_fb_own __rcu *fb_own;
	/* Doorbell eventfds handled in the kernel (doorbell_eventfd.c) */
	struct mutex db_efd_lock;
	struct nv_vgpu_db_efd *db_efd;
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
	bool is_host_client;
	void *host_priv;
#endif
	u32 stall_vec_gsp;
	u32 nonstall_vec_gr0;
	u32 nonstall_vec_ce[20];
	u32 nonstall_vec_nvenc[3];
	u32 nonstall_vec_nvdec[3];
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
	/*
	 * Demand-paged BAR3 when bar2_mmap is set: the faults hold
	 * bar1_mmu_sem for reading and pin video memory at the BAR1 epoch,
	 * like BAR1; guest RAM pages they map are pinned in bar2_sys_pins.
	 * bar2_mapped notes a fault since the last zap.
	 */
	struct mutex bar2_mapping_lock;	/* bar2_mapping, _vma_count, _mm_track */
	struct address_space *bar2_mapping;
	u32 bar2_vma_count;
	struct nv_vgpu_vma_mm_track bar2_mm_track;
	struct mutex bar2_zap_lock;	/* one bar2_zap() at a time */
	struct mutex bar2_sys_pin_lock;	/* bar2_sys_pins and their count */
	struct page **bar2_sys_pins;
	u32 bar2_sys_pin_count;
	u32 bar2_sys_pin_cap;
	atomic_t bar2_mapped;
	/*
	 * BAR3 addresses mapped since the last zap, for a zap of that range
	 * only (bar2_zap_range): the faults note them under bar2_range_lock.
	 * A second mm, or a BAR3 VMA moved by mremap since the last zap
	 * (bar2_vma_moves against bar2_moves_seen), zaps everything.
	 */
	spinlock_t bar2_range_lock;
	struct mm_struct *bar2_range_mm;	/* compared, never dereferenced */
	unsigned long bar2_range_lo;
	unsigned long bar2_range_hi;		/* exclusive */
	bool bar2_range_all;
	atomic64_t bar2_vma_moves;		/* 64 bits: never wraps */
	u64 bar2_moves_seen;			/* under bar2_zap_lock */
	atomic64_t bar2_faults;
	atomic64_t bar2_zaps;
	u64 bar1_pdb_bar3_off;
	u64 *bar1_snap;
	u32 bar1_snap_pages;
	struct mutex bar1_sys_pin_lock;
	struct page **bar1_sys_pins;
	u32 bar1_sys_pin_count;
	u32 bar1_sys_pin_cap;
	atomic64_t bar1_faults;
	atomic64_t bar1_invals;
	/* gsp_phys_host_gddr6: blocks (+1) whose demotion failed; 0 = free */
	atomic_t host_retry_blk[32];
	u32 host_gen; /* host client instance, never 0 */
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
	/*
	 * A scan shortcut, conservative: set after a block enters
	 * GDDR6_BLK_BAR1_PIN; the unpin scan clears it first and sets it again
	 * if a block stays pinned, so it is briefly false while that scan runs,
	 * and pins may be taken meanwhile. Clear outside a scan: no block is
	 * in that state, so a guest MMU_INVALIDATE need not scan the table.
	 */
	bool gddr6_bar1_pin_hint;
	/*
	 * Per block: how many VAS mirrors read a page table in it, and
	 * VGSP_PT_REF_OTHER for a pin taken for another reason; then, from
	 * gddr6_pt_ref[gddr6_blk_count], how many live channels keep their
	 * USERD in it. A GDDR6_BLK_PT_PIN block that no mirror, no channel
	 * and nothing else needs goes back to GDDR6. Allocated on first use;
	 * gddr6_pt_ref_gen changes when it is freed, gddr6_pt_ref_off when it
	 * could not be allocated (then no block is lowered).
	 */
	u8 *gddr6_pt_ref;
	u32 gddr6_pt_ref_gen;
	bool gddr6_pt_ref_off;
	atomic_t gddr6_active_blks;
	atomic64_t gddr6_state_gen;
	/*
	 * Guest compression (gsp_rm_compr_guest_allowed()): the region the
	 * guest was told about is compression-capable, and its pages in GDDR6
	 * keep their compressible kinds. gddr6_ck holds, per 4 KiB page of
	 * guest video memory, the compressible kind the page last got on a
	 * host PTE (0: its compbits are clean); host copies of the page go
	 * through that kind. Allocated on first use, freed with gddr6_blk,
	 * which is also the only time an entry goes back to 0.
	 */
	bool guest_compr;
	struct vgsp_gddr6_ck *gddr6_ck;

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

/*
 * A translated BAR3 that QEMU maps: each page is translated on its first
 * touch and dropped at the next guest MMU invalidate (nv_vgpu_bar2_mmap()).
 */
static inline bool nv_vgpu_bar2_mappable(const struct nv_vgpu_device *vgpu)
{
	return nv_vgpu_bar2_trapped(vgpu) && vgpu->bar2_mmap;
}

bool nv_vgpu_bar2_mmap_choose(enum vgsp_gpu_arch arch, u16 host_dev);
int nv_vgpu_bar2_mmap(struct nv_vgpu_device *vgpu, struct vm_area_struct *vma);
void nv_vgpu_bar2_on_mmu_invalidate(struct nv_vgpu_device *vgpu);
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

/* The kind table of @vgpu's guest pages (see gddr6_ck), or NULL. */
static inline const struct vgsp_gddr6_ck *
vgsp_gddr6_ck(const struct nv_vgpu_device *vgpu)
{
	return READ_ONCE(vgpu->gddr6_ck);
}

/* VGSP_CAP_* of the board under this vGPU across supported families. */
static inline bool vgsp_has_cap(const struct nv_vgpu_device *vgpu, u32 cap)
{
	return vgpu && vgsp_guest_has_cap(vgpu->arch,
					  vgpu->pdev ? vgpu->pdev->device : 0,
					  cap);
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
