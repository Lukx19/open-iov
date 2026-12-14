// SPDX-License-Identifier: GPL-2.0
/*
 * vgsp_host_video.c - Experimental bare-metal host video output on vgsp.ko
 *
 * Dual-gated (CONFIG_VFIO_VGSP_EXP_HOST_VIDEO + vgsp_exp_host_video=1):
 * exposes a virtual vGSP PCI device (dedicated software PCI domain, e.g.
 * 8000:00:00.0) so an unmodified stock host nvidia.ko + nvidia-modeset.ko +
 * nvidia-drm.ko stack can bind on bare metal while vgsp.ko owns the physical
 * GPU and simultaneously serves KVM/VFIO guest VMs.
 *
 * Key architecture:
 *   1. Software PCI host bridge (mainline drivers/pci/controller/vmd.c style)
 *      with parent = &phys_pdev->dev, software MSI IRQ domain
 *      (pci_msi_create_irq_domain + irq_work -> generic_handle_irq), an
 *      unclaimed 16 MiB PCI MMIO aperture for BAR0, and non-overlapping child
 *      slices of the real physical GPU's BAR1 and BAR3.
 *   2. Hybrid 4-KiB vmap_pfn() BAR0 mapping + atomic O(1) kretprobe/kprobe
 *      redirector on ioremap/iounmap:
 *        - [0x610000, 0x700000) (NV_PDISP + NV_UDISP): mapped directly to
 *          real physical GPU BAR0 for zero-trap native HDMI/DP/eDP output.
 *        - All other BAR0 pages: mapped to the host client's isolated
 *          bar0_shadow RAM so stock nvidia.ko can never disturb physical
 *          GSP-RM, SEC2, PMC, PFB/WPR2, or guest VMs.
 *        - On x86_64 with CONFIG_MMIOTRACE, register_kmmio_probe() traps the
 *          5 active control windows (GSP, SEC2, VF INTR/MMU, UFLUSH, USERMODE)
 *          for exact read-refresh and immediate write/trigger wakeup.
 *   3. Direct host physical RAM accessor (vgsp_host_mem_rw) bypassing VFIO.
 *   4. Physical display GSP-RM RPC forwarder translating host display allocs
 *      and controls (NV0073, NVC570/C670/C970, NVC57D/E, NV2080_CTRL_CMD_DISP)
 *      to the real physical GSP-RM with per-client handle mapping and strict
 *      host-VRAM bounds checking.
 */

#define pr_fmt(fmt) "vgsp-host-video: " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/pci.h>
#include <linux/ioport.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/msi.h>
#ifdef VGSP_HAVE_MSI_PARENT_LIB
#include <linux/irqchip/irq-msi-lib.h>
#endif
#include <linux/irq_work.h>
#include <linux/kprobes.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/ktime.h>
#include <linux/dma-map-ops.h>
#include <linux/iommu.h>

#ifdef CONFIG_X86
#include <asm/pci.h>
#include <asm/ptrace.h>
#elif defined(CONFIG_ARM64)
#include <linux/pci-ecam.h>
#endif

static inline u16 vgsp_get_le16(const u8 *p)
{
	__le16 v;

	memcpy(&v, p, sizeof(v));
	return le16_to_cpu(v);
}

static inline u32 vgsp_get_le32(const u8 *p)
{
	__le32 v;

	memcpy(&v, p, sizeof(v));
	return le32_to_cpu(v);
}

static inline u64 vgsp_get_le64(const u8 *p)
{
	__le64 v;

	memcpy(&v, p, sizeof(v));
	return le64_to_cpu(v);
}

static inline void vgsp_put_le16(u16 val, u8 *p)
{
	__le16 v = cpu_to_le16(val);

	memcpy(p, &v, sizeof(v));
}

static inline void vgsp_put_le32(u32 val, u8 *p)
{
	__le32 v = cpu_to_le32(val);

	memcpy(p, &v, sizeof(v));
}

static inline void vgsp_put_le64(u64 val, u8 *p)
{
	__le64 v = cpu_to_le64(val);

	memcpy(p, &v, sizeof(v));
}

#include "nvidia-vgpu-vfio.h"
#include "bar_emulation.h"
#include "gsp_emulation.h"
#include "gsp_rm_emulation.h"
#include "gsp_rm_tu104.h"
#include "gsp_sema_service.h"
#include "gsp_phys_gpu.h"
#include "gsp_phys_booter.h"
#include "gsp_phys_verbatim.h"
#include "vgsp_host_video.h"

/* Runtime opt-in gates (all off by default). */
static bool vgsp_exp_host_video_param;
module_param_named(vgsp_exp_host_video, vgsp_exp_host_video_param, bool, 0444);
MODULE_PARM_DESC(vgsp_exp_host_video,
		 "Experimental: expose a host virtual vGSP PCI device for stock nvidia.ko video output (default 0)");

static unsigned int vgsp_exp_host_vram_mb = 2048;
module_param(vgsp_exp_host_vram_mb, uint, 0444);
MODULE_PARM_DESC(vgsp_exp_host_vram_mb,
		 "Experimental host vGSP VRAM partition size in MiB (default 2048)");

static bool vgsp_exp_host_disp_passthrough = true;
module_param(vgsp_exp_host_disp_passthrough, bool, 0444);
MODULE_PARM_DESC(vgsp_exp_host_disp_passthrough,
		 "Experimental: pass physical NV_PDISP/NV_UDISP and display GSP-RM RPCs through to host nvidia.ko (default 1)");

/* BAR0 display engine direct-passthrough window: NV_PDISP + NV_UDISP. */
#define VGSP_HOST_PDISP_BASE		0x610000U
#define VGSP_HOST_PDISP_END		0x700000U
#define VGSP_HOST_BAR0_DEFAULT_SIZE	0x01000000U	/* 16 MiB (64 MiB on GB10B) */

/* Virtual PCI domain base (avoid collisions with ACPI domains 0..0x7fff). */
#define VGSP_HOST_PCI_DOMAIN_BASE	0x8000

/* Active ioremap redirect tracking table (fixed atomic-safe slots). */
#define VGSP_HOST_MAX_IOREMAPS		64

/* Per-client display handle translation table (host handle <-> phys GSP handle). */
#define VGSP_HOST_DISP_MAX_HANDLES	64

struct vgsp_host_ioremap_slot {
	bool in_use;
	void __iomem *hybrid_vaddr;
	void __iomem *orig_vaddr;
	resource_size_t phys_addr;
	unsigned long size;
};

struct vgsp_host_disp_handle {
	bool in_use;
	u32 host_client;
	u32 host_parent;
	u32 host_handle;
	u32 class_id;
	u32 phys_client;
	u32 phys_parent;
	u32 phys_handle;
};

struct vgsp_host_video_dev {
	bool active;
	struct pci_dev *phys_pdev;
	struct nv_vgpu_device *vgpu;

	/* Software PCI host bridge & virtual child device. */
#ifdef CONFIG_X86
	struct pci_sysdata sysdata;
#elif defined(CONFIG_ARM64)
	struct pci_config_window cfg_win;
#endif
	int domain_nr;
	struct pci_bus *vbus;
	struct pci_dev *vpdev;
	struct resource busn_res;
	struct resource vbar0_res;
	struct resource vbar1_res;
	struct resource vbar3_res;
	bool vbar0_allocated;
	bool vbar1_valid;
	bool vbar3_valid;

	/* Virtual PCI configuration space (4 KiB PCIe). */
	spinlock_t cfg_lock;
	u8 cfg[4096];

	/* Software MSI IRQ domain & hardirq-safe injection. */
	struct irq_domain *msi_domain;
	unsigned int msi_virq;
	bool msi_enabled;
	struct irq_work irq_work;
	atomic64_t irq_injections;

	/*
	 * Split BAR0 mappings:
	 *   - bar0_shadow: host-client isolated RAM shadow (bctx->bar0_shadow),
	 *     cache-coherent with gsp_emu on both x86_64 and arm64.
	 *   - pdisp_iomap: direct real-hardware ioremap of physical BAR0
	 *     [0x610000, 0x700000) (NV_PDISP + NV_UDISP) for zero-trap
	 *     native HDMI/DP/eDP output.
	 */
	void __iomem *hybrid_bar0;
	void __iomem *pdisp_iomap;
	resource_size_t vbar0_size;
	resource_size_t phys_bar0_start;
	resource_size_t phys_bar0_len;

	/* Atomic-safe ioremap/iounmap redirect table. */
	spinlock_t map_lock;
	struct vgsp_host_ioremap_slot maps[VGSP_HOST_MAX_IOREMAPS];
	struct kretprobe ioremap_rp;
	struct kprobe iounmap_kp;
	bool probes_registered;
	atomic64_t ioremap_redirects;
	atomic64_t iounmap_restores;

	/* Optional nvidia.ko register-port kretprobes (SEC2 EMEM COT + full-BAR0 PDISP). */
	struct notifier_block mod_nb;
	bool mod_nb_registered;
	struct kretprobe nv_wr32_rp;
	struct kretprobe nv_rd32_rp;
	bool nv_reg_probes_active;
	atomic64_t reg_port_traps;

	/* Physical display GSP-RM handle translation & VRAM partition. */
	struct mutex disp_lock;
	struct vgsp_host_disp_handle disp_handles[VGSP_HOST_DISP_MAX_HANDLES];
	u32 next_phys_handle;
	u64 host_vram_pma_base;
	u64 host_vram_size;
	atomic64_t disp_alloc_fwd;
	atomic64_t disp_alloc_fallback;
	atomic64_t disp_ctrl_fwd;
	atomic64_t disp_ctrl_fallback;

	/* Debugfs status directory & entry (/sys/kernel/debug/vgsp-host/state). */
	struct dentry *dbg_dir;
	struct dentry *dbg_entry;
};

static DEFINE_MUTEX(vgsp_host_lock);
static struct vgsp_host_video_dev *g_host_dev;

bool vgsp_exp_host_video_enabled(void)
{
	return vgsp_exp_host_video_param && gsp_phys_gpu_enabled();
}

resource_size_t vgsp_host_video_bar1_reserve_len(struct pci_dev *phys_pdev)
{
	resource_size_t bar1_len;

	if (!vgsp_exp_host_video_enabled() || !phys_pdev)
		return 0;

	bar1_len = pci_resource_len(phys_pdev, 1);
	if (bar1_len < (32ULL << 20))
		return 0;

	/* Reserve lower half of physical BAR1 (power-of-two, >= 16 MiB) for host. */
	return rounddown_pow_of_two(bar1_len >> 1);
}

/*
 * ============================================================
 * 1. Direct Host Physical RAM Accessor + Physical-GPU DMA Proxy
 * ============================================================
 */

static struct device *vgsp_host_phys_dma_dev(void)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);

	return (hdev && hdev->phys_pdev) ? &hdev->phys_pdev->dev : NULL;
}

static void *vgsp_dma_alloc(struct device *dev, size_t size,
			    dma_addr_t *dma_handle, gfp_t gfp,
			    unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return NULL;
	return dma_alloc_attrs(pdev, size, dma_handle, gfp, attrs);
}

static void vgsp_dma_free(struct device *dev, size_t size, void *vaddr,
			  dma_addr_t dma_handle, unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_free_attrs(pdev, size, vaddr, dma_handle, attrs);
}

#ifdef VGSP_HAVE_DMA_MAP_PHYS
static dma_addr_t vgsp_dma_map_phys(struct device *dev, phys_addr_t phys,
				    size_t size, enum dma_data_direction dir,
				    unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return DMA_MAPPING_ERROR;
	if (!pfn_valid(phys >> PAGE_SHIFT))
		return dma_map_resource(pdev, phys, size, dir, attrs);
	return dma_map_page_attrs(pdev, pfn_to_page(phys >> PAGE_SHIFT),
				  phys & ~PAGE_MASK, size, dir, attrs);
}

static void vgsp_dma_unmap_phys(struct device *dev, dma_addr_t addr,
				size_t size, enum dma_data_direction dir,
				unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_unmap_page_attrs(pdev, addr, size, dir, attrs);
}
#else
static dma_addr_t vgsp_dma_map_page(struct device *dev, struct page *page,
				    unsigned long offset, size_t size,
				    enum dma_data_direction dir,
				    unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return DMA_MAPPING_ERROR;
	return dma_map_page_attrs(pdev, page, offset, size, dir, attrs);
}

static void vgsp_dma_unmap_page(struct device *dev, dma_addr_t addr,
				size_t size, enum dma_data_direction dir,
				unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_unmap_page_attrs(pdev, addr, size, dir, attrs);
}
#endif

static int vgsp_dma_map_sg(struct device *dev, struct scatterlist *sg,
			   int nents, enum dma_data_direction dir,
			   unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (!pdev)
		return 0;
	return dma_map_sg_attrs(pdev, sg, nents, dir, attrs);
}

static void vgsp_dma_unmap_sg(struct device *dev, struct scatterlist *sg,
			      int nents, enum dma_data_direction dir,
			      unsigned long attrs)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_unmap_sg_attrs(pdev, sg, nents, dir, attrs);
}

static void vgsp_dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr,
					 size_t size,
					 enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_single_for_cpu(pdev, addr, size, dir);
}

static void vgsp_dma_sync_single_for_device(struct device *dev, dma_addr_t addr,
					    size_t size,
					    enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_single_for_device(pdev, addr, size, dir);
}

static void vgsp_dma_sync_sg_for_cpu(struct device *dev, struct scatterlist *sg,
				     int nents, enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_sg_for_cpu(pdev, sg, nents, dir);
}

static void vgsp_dma_sync_sg_for_device(struct device *dev,
					struct scatterlist *sg, int nents,
					enum dma_data_direction dir)
{
	struct device *pdev = vgsp_host_phys_dma_dev();

	if (pdev)
		dma_sync_sg_for_device(pdev, sg, nents, dir);
}

static int vgsp_dma_supported(struct device *dev, u64 mask)
{
	return 1;
}

static const struct dma_map_ops vgsp_host_dma_ops = {
	.alloc			= vgsp_dma_alloc,
	.free			= vgsp_dma_free,
#ifdef VGSP_HAVE_DMA_MAP_PHYS
	.map_phys		= vgsp_dma_map_phys,
	.unmap_phys		= vgsp_dma_unmap_phys,
#else
	.map_page		= vgsp_dma_map_page,
	.unmap_page		= vgsp_dma_unmap_page,
#endif
	.map_sg			= vgsp_dma_map_sg,
	.unmap_sg		= vgsp_dma_unmap_sg,
	.sync_single_for_cpu	= vgsp_dma_sync_single_for_cpu,
	.sync_single_for_device	= vgsp_dma_sync_single_for_device,
	.sync_sg_for_cpu	= vgsp_dma_sync_sg_for_cpu,
	.sync_sg_for_device	= vgsp_dma_sync_sg_for_device,
	.dma_supported		= vgsp_dma_supported,
};

int vgsp_host_mem_rw(u64 iova, void *buf, size_t len, bool write)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	struct iommu_domain *dom = NULL;
	u8 *dst = buf;
	size_t done = 0;

	if (!buf || !len)
		return 0;

	if (hdev && hdev->phys_pdev) {
		dom = iommu_get_domain_for_dev(&hdev->phys_pdev->dev);
		if (dom && dom->type == IOMMU_DOMAIN_IDENTITY)
			dom = NULL;
	}

	while (done < len) {
		u64 cur = iova + done;
		phys_addr_t phys = dom ? iommu_iova_to_phys(dom, cur) : (phys_addr_t)cur;
		unsigned long pfn;
		size_t page_off;
		size_t chunk;
		struct page *pg;
		void *kaddr;

		if (dom && !phys)
			return -EFAULT;

		pfn = (unsigned long)(phys >> PAGE_SHIFT);
		page_off = (size_t)(phys & ~PAGE_MASK);
		chunk = min_t(size_t, len - done, PAGE_SIZE - page_off);

		if (!pfn_valid(pfn))
			return -EFAULT;

		pg = pfn_to_page(pfn);
		if (PageReserved(pg))
			return -EFAULT;

		kaddr = kmap_local_page(pg);
		if (write)
			memcpy((u8 *)kaddr + page_off, dst + done, chunk);
		else
			memcpy(dst + done, (u8 *)kaddr + page_off, chunk);
		kunmap_local(kaddr);

		done += chunk;
	}

	return 0;
}

/*
 * ============================================================
 * 2. Software MSI IRQ Domain & Hardirq-Safe Interrupt Delivery
 * ============================================================
 */

static void vgsp_host_irq_work_fn(struct irq_work *work)
{
	struct vgsp_host_video_dev *hdev =
		container_of(work, struct vgsp_host_video_dev, irq_work);
	unsigned int virq = READ_ONCE(hdev->msi_virq);

	if (READ_ONCE(hdev->active) && READ_ONCE(hdev->msi_enabled) && virq) {
		atomic64_inc(&hdev->irq_injections);
		generic_handle_irq(virq);
	}
}

void vgsp_host_inject_irq(struct nv_vgpu_device *vgpu)
{
	struct vgsp_host_video_dev *hdev;

	if (!vgpu || !vgpu->is_host_client)
		return;

	hdev = vgpu->host_priv;
	if (!hdev || !READ_ONCE(hdev->active) || !READ_ONCE(hdev->msi_enabled))
		return;

	irq_work_queue(&hdev->irq_work);
}

static void vgsp_host_msi_irq_enable(struct irq_data *data)
{
	struct vgsp_host_video_dev *hdev = irq_data_get_irq_chip_data(data);

	if (hdev) {
		WRITE_ONCE(hdev->msi_virq, data->irq);
		WRITE_ONCE(hdev->msi_enabled, true);
	}
}

static void vgsp_host_msi_irq_disable(struct irq_data *data)
{
	struct vgsp_host_video_dev *hdev = irq_data_get_irq_chip_data(data);

	if (hdev)
		WRITE_ONCE(hdev->msi_enabled, false);
}

static void vgsp_host_msi_compose_msg(struct irq_data *data,
				      struct msi_msg *msg)
{
	msg->address_lo = 0xfee00000U;
	msg->address_hi = 0;
	msg->data = data->irq;
}

static int vgsp_host_msi_set_affinity(struct irq_data *data,
				      const struct cpumask *dest, bool force)
{
	return -EINVAL;
}

static void vgsp_host_msi_irq_ack(struct irq_data *data)
{
}

static struct irq_chip vgsp_host_msi_chip = {
	.name			= "VGSP-HOST-MSI",
	.irq_ack		= vgsp_host_msi_irq_ack,
	.irq_enable		= vgsp_host_msi_irq_enable,
	.irq_disable		= vgsp_host_msi_irq_disable,
	.irq_mask		= pci_msi_mask_irq,
	.irq_unmask		= pci_msi_unmask_irq,
	.irq_compose_msi_msg	= vgsp_host_msi_compose_msg,
	.irq_set_affinity	= vgsp_host_msi_set_affinity,
};

#ifdef VGSP_HAVE_MSI_PARENT_LIB
static int vgsp_host_parent_alloc(struct irq_domain *domain, unsigned int virq,
				  unsigned int nr_irqs, void *arg)
{
	struct vgsp_host_video_dev *hdev = domain->host_data;
	unsigned int i;

	for (i = 0; i < nr_irqs; i++) {
		irq_domain_set_info(domain, virq + i, i, &vgsp_host_msi_chip,
				    hdev, handle_simple_irq, hdev, NULL);
	}
	if (hdev && nr_irqs > 0) {
		WRITE_ONCE(hdev->msi_virq, virq);
		WRITE_ONCE(hdev->msi_enabled, true);
	}
	return 0;
}

static void vgsp_host_parent_free(struct irq_domain *domain, unsigned int virq,
				  unsigned int nr_irqs)
{
	struct vgsp_host_video_dev *hdev = domain->host_data;

	if (hdev && READ_ONCE(hdev->msi_virq) >= virq &&
	    READ_ONCE(hdev->msi_virq) < virq + nr_irqs) {
		WRITE_ONCE(hdev->msi_enabled, false);
		WRITE_ONCE(hdev->msi_virq, 0);
	}
}

static const struct irq_domain_ops vgsp_host_msi_parent_dom_ops = {
	.select	= msi_lib_irq_domain_select,
	.alloc	= vgsp_host_parent_alloc,
	.free	= vgsp_host_parent_free,
};

static bool vgsp_host_init_dev_msi_info(struct device *dev,
					struct irq_domain *domain,
					struct irq_domain *real_parent,
					struct msi_domain_info *info)
{
	if (!msi_lib_init_dev_msi_info(dev, domain, real_parent, info))
		return false;

	info->flags |= MSI_FLAG_USE_DEF_DOM_OPS | MSI_FLAG_USE_DEF_CHIP_OPS;
	return true;
}

static const struct msi_parent_ops vgsp_host_msi_parent_ops = {
	.supported_flags	= MSI_GENERIC_FLAGS_MASK |
				  MSI_FLAG_MULTI_PCI_MSI |
				  MSI_FLAG_PCI_MSIX,
	.required_flags		= MSI_FLAG_USE_DEF_DOM_OPS |
				  MSI_FLAG_USE_DEF_CHIP_OPS,
	.bus_select_mask	= MATCH_PCI_MSI,
	.prefix			= "VGSP-HOST-",
	.init_dev_msi_info	= vgsp_host_init_dev_msi_info,
};

static int vgsp_host_create_msi_domain(struct vgsp_host_video_dev *hdev)
{
	struct fwnode_handle *fn;
	struct irq_domain_info info = {
		.size		= 32,
		.ops		= &vgsp_host_msi_parent_dom_ops,
		.host_data	= hdev,
	};

	fn = irq_domain_alloc_named_id_fwnode("VGSP-HOST-MSI", hdev->domain_nr);
	if (!fn)
		return -ENODEV;

	info.fwnode = fn;
	hdev->msi_domain = msi_create_parent_irq_domain(&info,
							&vgsp_host_msi_parent_ops);
	if (!hdev->msi_domain) {
		irq_domain_free_fwnode(fn);
		return -ENODEV;
	}
	return 0;
}
#else
static irq_hw_number_t vgsp_host_msi_get_hwirq(struct msi_domain_info *info,
					       msi_alloc_info_t *arg)
{
	return 0;
}

static int vgsp_host_msi_init(struct irq_domain *domain,
			      struct msi_domain_info *info,
			      unsigned int virq, irq_hw_number_t hwirq,
			      msi_alloc_info_t *arg)
{
	struct vgsp_host_video_dev *hdev = info->data;

	irq_domain_set_info(domain, virq, hwirq, info->chip, hdev,
			    handle_simple_irq, hdev, NULL);
	if (hdev) {
		WRITE_ONCE(hdev->msi_virq, virq);
		WRITE_ONCE(hdev->msi_enabled, true);
	}
	return 0;
}

static void vgsp_host_msi_free(struct irq_domain *domain,
			       struct msi_domain_info *info,
			       unsigned int virq)
{
	struct vgsp_host_video_dev *hdev = info->data;

	if (hdev && READ_ONCE(hdev->msi_virq) == virq) {
		WRITE_ONCE(hdev->msi_enabled, false);
		WRITE_ONCE(hdev->msi_virq, 0);
	}
}

static int vgsp_host_msi_prepare(struct irq_domain *domain, struct device *dev,
				 int nvec, msi_alloc_info_t *arg)
{
	memset(arg, 0, sizeof(*arg));
	return 0;
}

static void vgsp_host_msi_set_desc(msi_alloc_info_t *arg,
				   struct msi_desc *desc)
{
	arg->desc = desc;
}

static struct msi_domain_ops vgsp_host_msi_domain_ops = {
	.get_hwirq	= vgsp_host_msi_get_hwirq,
	.msi_init	= vgsp_host_msi_init,
	.msi_free	= vgsp_host_msi_free,
	.msi_prepare	= vgsp_host_msi_prepare,
	.set_desc	= vgsp_host_msi_set_desc,
};

static struct msi_domain_info vgsp_host_msi_domain_info = {
	.flags		= MSI_FLAG_USE_DEF_DOM_OPS | MSI_FLAG_USE_DEF_CHIP_OPS |
			  MSI_FLAG_PCI_MSIX,
	.ops		= &vgsp_host_msi_domain_ops,
	.chip		= &vgsp_host_msi_chip,
};

static int vgsp_host_create_msi_domain(struct vgsp_host_video_dev *hdev)
{
	struct fwnode_handle *fn;

	fn = irq_domain_alloc_named_id_fwnode("VGSP-HOST-MSI", hdev->domain_nr);
	if (!fn)
		return -ENODEV;

	vgsp_host_msi_domain_info.data = hdev;
	hdev->msi_domain = pci_msi_create_irq_domain(fn,
						     &vgsp_host_msi_domain_info,
						     NULL);
	if (!hdev->msi_domain) {
		irq_domain_free_fwnode(fn);
		return -ENODEV;
	}

	return 0;
}
#endif

static void vgsp_host_destroy_msi_domain(struct vgsp_host_video_dev *hdev)
{
	if (hdev->msi_domain) {
		struct fwnode_handle *fn = hdev->msi_domain->fwnode;

		irq_domain_remove(hdev->msi_domain);
		irq_domain_free_fwnode(fn);
		hdev->msi_domain = NULL;
	}
}

/*
 * ============================================================
 * 3. Virtual PCI Config Space & Software PCI Host Bridge
 * ============================================================
 */

static void vgsp_host_cfg_init(struct vgsp_host_video_dev *hdev)
{
	struct pci_dev *pdev = hdev->phys_pdev;
	u8 *c = hdev->cfg;
	u32 bar0_lo = lower_32_bits(hdev->vbar0_res.start);
	u32 bar1_lo = hdev->vbar1_valid ?
		(lower_32_bits(hdev->vbar1_res.start) |
		 PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH) : 0;
	u32 bar1_hi = hdev->vbar1_valid ? upper_32_bits(hdev->vbar1_res.start) : 0;
	u32 bar3_lo = hdev->vbar3_valid ?
		(lower_32_bits(hdev->vbar3_res.start) |
		 PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH) : 0;
	u32 bar3_hi = hdev->vbar3_valid ? upper_32_bits(hdev->vbar3_res.start) : 0;

	memset(c, 0, sizeof(hdev->cfg));
	spin_lock_init(&hdev->cfg_lock);

	/* Standard Type-0 PCI Header (cloned IDs, VGA class 0x030000). */
	vgsp_put_le16(pdev->vendor, c + PCI_VENDOR_ID);
	vgsp_put_le16(pdev->device, c + PCI_DEVICE_ID);
	vgsp_put_le16(PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER,
			   c + PCI_COMMAND);
	vgsp_put_le16(PCI_STATUS_CAP_LIST, c + PCI_STATUS);
	c[PCI_REVISION_ID] = pdev->revision;
	c[PCI_CLASS_PROG] = 0x00;
	c[PCI_CLASS_DEVICE] = 0x00;		/* VGA-compatible controller */
	c[PCI_CLASS_DEVICE + 1] = 0x03;		/* Display controller */
	c[PCI_CACHE_LINE_SIZE] = 0x10;
	c[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_NORMAL;

	/* BAR0 (32-bit non-prefetchable 16 MiB), BAR1/BAR3 (64-bit prefetchable). */
	vgsp_put_le32(bar0_lo, c + PCI_BASE_ADDRESS_0);
	vgsp_put_le32(bar1_lo, c + PCI_BASE_ADDRESS_1);
	vgsp_put_le32(bar1_hi, c + PCI_BASE_ADDRESS_2);
	vgsp_put_le32(bar3_lo, c + PCI_BASE_ADDRESS_3);
	vgsp_put_le32(bar3_hi, c + PCI_BASE_ADDRESS_4);

	vgsp_put_le16(pdev->subsystem_vendor, c + PCI_SUBSYSTEM_VENDOR_ID);
	vgsp_put_le16(pdev->subsystem_device, c + PCI_SUBSYSTEM_ID);
	c[PCI_CAPABILITY_LIST] = 0x60;
	c[PCI_INTERRUPT_LINE] = 0x0b;
	c[PCI_INTERRUPT_PIN] = 0x01;		/* INTA# */

	/* Capability 0x60: Power Management v3 -> next 0x68 */
	c[0x60] = PCI_CAP_ID_PM;
	c[0x61] = 0x68;
	vgsp_put_le16(0x0003, c + 0x62);	/* PM v3 */

	/* Capability 0x68: MSI (64-bit, 1 vector) -> next 0x78 */
	c[0x68] = PCI_CAP_ID_MSI;
	c[0x69] = 0x78;
	vgsp_put_le16(PCI_MSI_FLAGS_64BIT, c + 0x6a);

	/* Capability 0x78: PCI Express Endpoint v2 -> next 0x90 */
	c[0x78] = PCI_CAP_ID_EXP;
	c[0x79] = 0x90;
	vgsp_put_le16(0x0002, c + 0x7a);	/* PCIe v2 Endpoint */
	vgsp_put_le32(0x00008022, c + 0x7c); /* DEVCAP: 512B MPS */
	vgsp_put_le16(0x2810, c + 0x80);	/* DEVCTL */
	vgsp_put_le32(0x00040503, c + 0x84); /* LNKCAP: x16 Gen3 */
	vgsp_put_le16(0x1103, c + 0x8a);	/* LNKSTA: x16 Gen3 */

	/* Capability 0x90: MSI-X (1 vector, table @ BAR0+0x2000, PBA @ BAR0+0x3000) */
	c[0x90] = PCI_CAP_ID_MSIX;
	c[0x91] = 0x00;
	vgsp_put_le16(0x0000, c + 0x92);	/* Table size = N-1 = 0 (1 vector) */
	vgsp_put_le32(GSP_EMU_MSIX_TABLE_OFFSET, c + 0x94); /* BIR=0 */
	vgsp_put_le32(GSP_EMU_MSIX_PBA_OFFSET, c + 0x98);   /* BIR=0 */
}

static struct vgsp_host_video_dev *vgsp_host_from_bus(struct pci_bus *bus)
{
	/* Both x86 and arm64 store our host dev cleanly in g_host_dev. */
	if (g_host_dev && g_host_dev->vbus == bus)
		return g_host_dev;
	return g_host_dev;
}

static int vgsp_host_pci_read(struct pci_bus *bus, unsigned int devfn,
			      int where, int size, u32 *val)
{
	struct vgsp_host_video_dev *hdev = vgsp_host_from_bus(bus);
	unsigned long flags;
	u32 v = 0;

	if (!hdev || bus->number != 0 || devfn != 0 ||
	    where < 0 || where + size > (int)sizeof(hdev->cfg)) {
		*val = ~0U;
		return PCIBIOS_DEVICE_NOT_FOUND;
	}

	spin_lock_irqsave(&hdev->cfg_lock, flags);
	switch (size) {
	case 1:
		v = hdev->cfg[where];
		break;
	case 2:
		v = vgsp_get_le16(hdev->cfg + where);
		break;
	case 4:
		v = vgsp_get_le32(hdev->cfg + where);
		break;
	default:
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_BAD_REGISTER_NUMBER;
	}
	spin_unlock_irqrestore(&hdev->cfg_lock, flags);

	*val = v;
	return PCIBIOS_SUCCESSFUL;
}

static void vgsp_host_bar_write_probe(struct vgsp_host_video_dev *hdev,
				      int where, u32 val)
{
	u64 size;
	u32 mask, flags_bits;

	switch (where) {
	case PCI_BASE_ADDRESS_0:
		size = resource_size(&hdev->vbar0_res);
		mask = ~(u32)(size - 1);
		vgsp_put_le32(val & mask, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_1:
		if (!hdev->vbar1_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar1_res);
		mask = lower_32_bits(~(size - 1));
		flags_bits = PCI_BASE_ADDRESS_MEM_TYPE_64 |
			     PCI_BASE_ADDRESS_MEM_PREFETCH;
		vgsp_put_le32((val & mask) | flags_bits, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_2:
		if (!hdev->vbar1_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar1_res);
		mask = upper_32_bits(~(size - 1));
		vgsp_put_le32(val & mask, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_3:
		if (!hdev->vbar3_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar3_res);
		mask = lower_32_bits(~(size - 1));
		flags_bits = PCI_BASE_ADDRESS_MEM_TYPE_64 |
			     PCI_BASE_ADDRESS_MEM_PREFETCH;
		vgsp_put_le32((val & mask) | flags_bits, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_4:
		if (!hdev->vbar3_valid) {
			vgsp_put_le32(0, hdev->cfg + where);
			return;
		}
		size = resource_size(&hdev->vbar3_res);
		mask = upper_32_bits(~(size - 1));
		vgsp_put_le32(val & mask, hdev->cfg + where);
		return;
	case PCI_BASE_ADDRESS_5:
	case PCI_ROM_ADDRESS:
		vgsp_put_le32(0, hdev->cfg + where);
		return;
	default:
		break;
	}
}

static int vgsp_host_pci_write(struct pci_bus *bus, unsigned int devfn,
			       int where, int size, u32 val)
{
	struct vgsp_host_video_dev *hdev = vgsp_host_from_bus(bus);
	unsigned long flags;

	if (!hdev || bus->number != 0 || devfn != 0 ||
	    where < 0 || where + size > (int)sizeof(hdev->cfg))
		return PCIBIOS_DEVICE_NOT_FOUND;

	spin_lock_irqsave(&hdev->cfg_lock, flags);
	/* Keep Vendor/Device ID and Class/Rev read-only. */
	if (where < PCI_COMMAND ||
	    (where >= PCI_REVISION_ID && where < PCI_CACHE_LINE_SIZE)) {
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_SUCCESSFUL;
	}

	if (size == 4 &&
	    ((where >= PCI_BASE_ADDRESS_0 && where <= PCI_BASE_ADDRESS_5) ||
	     where == PCI_ROM_ADDRESS)) {
		vgsp_host_bar_write_probe(hdev, where, val);
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_SUCCESSFUL;
	}

	switch (size) {
	case 1:
		hdev->cfg[where] = (u8)val;
		break;
	case 2:
		vgsp_put_le16((u16)val, hdev->cfg + where);
		break;
	case 4:
		vgsp_put_le32(val, hdev->cfg + where);
		break;
	default:
		spin_unlock_irqrestore(&hdev->cfg_lock, flags);
		return PCIBIOS_BAD_REGISTER_NUMBER;
	}
	spin_unlock_irqrestore(&hdev->cfg_lock, flags);

	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops vgsp_host_pci_ops = {
	.read	= vgsp_host_pci_read,
	.write	= vgsp_host_pci_write,
};

/*
 * ============================================================
 * 4. Hybrid 4-KiB BAR0 (vmap_pfn) + O(1) ioremap/iounmap Probes
 * ============================================================
 */

static int vgsp_host_build_hybrid_bar0(struct vgsp_host_video_dev *hdev)
{
	struct nv_vgpu_device *vgpu = hdev->vgpu;
	struct nv_vgpu_bar_emul_ctx *bctx;

	if (!vgpu || !vgpu->bar_emul_ctx)
		return -EINVAL;

	bctx = vgpu->bar_emul_ctx;
	if (!bctx->bar0_shadow || bctx->bar0_shadow_size < hdev->vbar0_size)
		return -EINVAL;

	/*
	 * Use the host client's isolated bar0_shadow directly for non-display
	 * BAR0 windows (exact WB cacheability match with gsp_emu on arm64 and
	 * x86_64; stock nvidia.ko can never disturb physical GSP/SEC2/WPR2).
	 */
	hdev->hybrid_bar0 = (void __iomem *)bctx->bar0_shadow;

	/*
	 * Pre-map the real physical display engine window [0x610000, 0x700000)
	 * (NV_PDISP + NV_UDISP) as uncached device MMIO so nvidia-modeset's
	 * channel control-page mappings hit real HDMI/DP/eDP hardware directly.
	 */
	if (vgsp_exp_host_disp_passthrough &&
	    hdev->phys_bar0_len >= VGSP_HOST_PDISP_END) {
		hdev->pdisp_iomap = ioremap(hdev->phys_bar0_start +
					    VGSP_HOST_PDISP_BASE,
					    VGSP_HOST_PDISP_END -
					    VGSP_HOST_PDISP_BASE);
		if (!hdev->pdisp_iomap)
			pr_warn("physical PDISP/UDISP ioremap failed; display will use shadow\n");
	}

	pr_info("BAR0 shadow ready at %p (%llu MiB), PDISP/UDISP direct=%p\n",
		hdev->hybrid_bar0, (u64)(hdev->vbar0_size >> 20),
		hdev->pdisp_iomap);
	return 0;
}

static void vgsp_host_destroy_hybrid_bar0(struct vgsp_host_video_dev *hdev)
{
	if (hdev->pdisp_iomap) {
		iounmap(hdev->pdisp_iomap);
		hdev->pdisp_iomap = NULL;
	}
	hdev->hybrid_bar0 = NULL;
}

/*
 * O(1) atomic kretprobe on __ioremap_caller (x86_64) / ioremap_prot (arm64)
 * and kprobe on iounmap: redirects ONLY mappings inside [vbar0_start, +16M)
 * to our pre-built hybrid_bar0 + off, and restores orig_vaddr on iounmap.
 */
struct vgsp_ioremap_rp_data {
	bool matched;
	resource_size_t phys_addr;
	unsigned long size;
};

static int vgsp_ioremap_entry(struct kretprobe_instance *ri,
			      struct pt_regs *regs)
{
	struct vgsp_ioremap_rp_data *d = (struct vgsp_ioremap_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	resource_size_t phys;
	unsigned long size;

	d->matched = false;
	if (!hdev || !hdev->hybrid_bar0 || !hdev->vbar0_allocated)
		return 0;

#ifdef CONFIG_X86
	phys = (resource_size_t)regs->di;
	size = (unsigned long)regs->si;
#elif defined(CONFIG_ARM64)
	phys = (resource_size_t)regs->regs[0];
	size = (unsigned long)regs->regs[1];
#else
	return 0;
#endif

	if (phys >= hdev->vbar0_res.start && phys <= hdev->vbar0_res.end &&
	    size > 0 && phys + size - 1 <= hdev->vbar0_res.end) {
		d->matched = true;
		d->phys_addr = phys;
		d->size = size;
	}
	return 0;
}

static int vgsp_ioremap_ret(struct kretprobe_instance *ri,
			    struct pt_regs *regs)
{
	struct vgsp_ioremap_rp_data *d = (struct vgsp_ioremap_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	void __iomem *orig_vaddr;
	void __iomem *hybrid_vaddr;
	unsigned long off, flags;
	unsigned int i;

	if (!d->matched || !hdev || !hdev->hybrid_bar0)
		return 0;

#ifdef CONFIG_X86
	orig_vaddr = (void __iomem *)regs->ax;
#elif defined(CONFIG_ARM64)
	orig_vaddr = (void __iomem *)regs->regs[0];
#else
	return 0;
#endif
	if (!orig_vaddr)
		return 0;

	off = (unsigned long)(d->phys_addr - hdev->vbar0_res.start);
	if (hdev->pdisp_iomap &&
	    off >= VGSP_HOST_PDISP_BASE &&
	    off + d->size <= VGSP_HOST_PDISP_END)
		hybrid_vaddr = hdev->pdisp_iomap + (off - VGSP_HOST_PDISP_BASE);
	else
		hybrid_vaddr = hdev->hybrid_bar0 + off;

	spin_lock_irqsave(&hdev->map_lock, flags);
	for (i = 0; i < VGSP_HOST_MAX_IOREMAPS; i++) {
		if (!hdev->maps[i].in_use) {
			hdev->maps[i].in_use = true;
			hdev->maps[i].hybrid_vaddr = hybrid_vaddr;
			hdev->maps[i].orig_vaddr = orig_vaddr;
			hdev->maps[i].phys_addr = d->phys_addr;
			hdev->maps[i].size = d->size;
			break;
		}
	}
	spin_unlock_irqrestore(&hdev->map_lock, flags);

	if (i >= VGSP_HOST_MAX_IOREMAPS) {
		pr_warn_ratelimited("ioremap redirect table full (max %u)\n",
				    VGSP_HOST_MAX_IOREMAPS);
		return 0;
	}

#ifdef CONFIG_X86
	regs->ax = (unsigned long)hybrid_vaddr;
#elif defined(CONFIG_ARM64)
	regs->regs[0] = (unsigned long)hybrid_vaddr;
#endif
	atomic64_inc(&hdev->ioremap_redirects);
	return 0;
}

static int vgsp_iounmap_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	void __iomem *addr;
	void __iomem *orig = NULL;
	unsigned long flags;
	unsigned int i;

	if (!hdev || !hdev->hybrid_bar0)
		return 0;

#ifdef CONFIG_X86
	addr = (void __iomem *)regs->di;
#elif defined(CONFIG_ARM64)
	addr = (void __iomem *)regs->regs[0];
#else
	return 0;
#endif

	{
		bool in_shadow = addr >= hdev->hybrid_bar0 &&
				 addr < hdev->hybrid_bar0 + hdev->vbar0_size;
		bool in_pdisp = hdev->pdisp_iomap &&
				addr >= hdev->pdisp_iomap &&
				addr < hdev->pdisp_iomap +
				       (VGSP_HOST_PDISP_END - VGSP_HOST_PDISP_BASE);

		if (!in_shadow && !in_pdisp)
			return 0;
	}

	spin_lock_irqsave(&hdev->map_lock, flags);
	for (i = 0; i < VGSP_HOST_MAX_IOREMAPS; i++) {
		if (hdev->maps[i].in_use && hdev->maps[i].hybrid_vaddr == addr) {
			orig = hdev->maps[i].orig_vaddr;
			hdev->maps[i].in_use = false;
			break;
		}
	}
	spin_unlock_irqrestore(&hdev->map_lock, flags);

	if (orig) {
#ifdef CONFIG_X86
		regs->di = (unsigned long)orig;
#elif defined(CONFIG_ARM64)
		regs->regs[0] = (unsigned long)orig;
#endif
		atomic64_inc(&hdev->iounmap_restores);
	}
	return 0;
}

static int vgsp_host_register_ioremap_probes(struct vgsp_host_video_dev *hdev)
{
	int rc;

	memset(&hdev->ioremap_rp, 0, sizeof(hdev->ioremap_rp));
	memset(&hdev->iounmap_kp, 0, sizeof(hdev->iounmap_kp));

	hdev->ioremap_rp.entry_handler = vgsp_ioremap_entry;
	hdev->ioremap_rp.handler = vgsp_ioremap_ret;
	hdev->ioremap_rp.data_size = sizeof(struct vgsp_ioremap_rp_data);
	hdev->ioremap_rp.maxactive = 16;

#ifdef CONFIG_X86
	hdev->ioremap_rp.kp.symbol_name = "__ioremap_caller";
	rc = register_kretprobe(&hdev->ioremap_rp);
#else
	hdev->ioremap_rp.kp.symbol_name = "__ioremap_prot";
	rc = register_kretprobe(&hdev->ioremap_rp);
	if (rc) {
		memset(&hdev->ioremap_rp, 0, sizeof(hdev->ioremap_rp));
		hdev->ioremap_rp.kp.symbol_name = "ioremap_prot";
		hdev->ioremap_rp.entry_handler = vgsp_ioremap_entry;
		hdev->ioremap_rp.handler = vgsp_ioremap_ret;
		hdev->ioremap_rp.data_size = sizeof(struct vgsp_ioremap_rp_data);
		hdev->ioremap_rp.maxactive = 16;
		rc = register_kretprobe(&hdev->ioremap_rp);
	}
#endif
	if (rc) {
		pr_err("register_kretprobe(%s) failed: %d\n",
		       hdev->ioremap_rp.kp.symbol_name, rc);
		return rc;
	}

	hdev->iounmap_kp.symbol_name = "iounmap";
	hdev->iounmap_kp.pre_handler = vgsp_iounmap_pre;
	rc = register_kprobe(&hdev->iounmap_kp);
	if (rc) {
		pr_err("register_kprobe(iounmap) failed: %d\n", rc);
		unregister_kretprobe(&hdev->ioremap_rp);
		return rc;
	}

	hdev->probes_registered = true;
	return 0;
}

static void vgsp_host_unregister_ioremap_probes(struct vgsp_host_video_dev *hdev)
{
	if (!hdev->probes_registered)
		return;

	unregister_kprobe(&hdev->iounmap_kp);
	unregister_kretprobe(&hdev->ioremap_rp);
	hdev->probes_registered = false;
}

/*
 * Optional kretprobes on stock nvidia.ko's osDevWriteReg032 / osDevReadReg032
 * (installed dynamically when nvidia.ko loads, removed when it unloads):
 *   1. Handles port-style SEC2 EMEM registers (0x840ac0..0x840c84) on GB10B
 *      where consecutive writes hit the same register address.
 *   2. Forwards full-BAR0 NV_PDISP/NV_UDISP accesses [0x610000, 0x700000) to
 *      the real physical display engine (hdev->pdisp_iomap).
 */
struct vgsp_nv_reg_rp_data {
	bool matched;
	u32 off;
	u32 val;
};

static bool vgsp_nv_reg_needs_hook(struct vgsp_host_video_dev *hdev, u32 off)
{
	if (hdev->vgpu && hdev->vgpu->is_gb10b &&
	    (off == 0x840ac0U || off == 0x840ac4U ||
	     off == 0x840c00U || off == 0x840c04U ||
	     off == 0x840c80U || off == 0x840c84U))
		return true;

	if (hdev->pdisp_iomap &&
	    off >= VGSP_HOST_PDISP_BASE && off < VGSP_HOST_PDISP_END)
		return true;

	return false;
}

static bool vgsp_nv_mapping_matches(struct vgsp_host_video_dev *hdev,
				    const void *pmapping)
{
	void __iomem *base = NULL;

	if (!pmapping || !hdev || !hdev->hybrid_bar0)
		return false;

	if (copy_from_kernel_nofault(&base, pmapping, sizeof(base)))
		return false;

	return base == hdev->hybrid_bar0;
}

static int vgsp_nv_wr32_entry(struct kretprobe_instance *ri,
			      struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	const void *pmapping;
	u32 off, val;

	d->matched = false;
	if (!hdev || !READ_ONCE(hdev->active))
		return 0;

#ifdef CONFIG_X86
	pmapping = (const void *)regs->si;
	off = (u32)regs->dx;
	val = (u32)regs->cx;
#elif defined(CONFIG_ARM64)
	pmapping = (const void *)regs->regs[1];
	off = (u32)regs->regs[2];
	val = (u32)regs->regs[3];
#else
	return 0;
#endif

	if (vgsp_nv_reg_needs_hook(hdev, off) &&
	    vgsp_nv_mapping_matches(hdev, pmapping)) {
		d->matched = true;
		d->off = off;
		d->val = val;
	}
	return 0;
}

static int vgsp_nv_wr32_ret(struct kretprobe_instance *ri,
			    struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);

	if (!d->matched || !hdev || !hdev->vgpu)
		return 0;

	atomic64_inc(&hdev->reg_port_traps);
	if (hdev->pdisp_iomap &&
	    d->off >= VGSP_HOST_PDISP_BASE && d->off < VGSP_HOST_PDISP_END) {
		writel(d->val, hdev->pdisp_iomap + (d->off - VGSP_HOST_PDISP_BASE));
		return 0;
	}
	{
		u32 w = d->val;

		nv_vgpu_bar_emul_write(hdev->vgpu, 0, d->off, &w, sizeof(w));
	}
	return 0;
}

static int vgsp_nv_rd32_entry(struct kretprobe_instance *ri,
			      struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	const void *pmapping;
	u32 off;

	d->matched = false;
	if (!hdev || !READ_ONCE(hdev->active))
		return 0;

#ifdef CONFIG_X86
	pmapping = (const void *)regs->si;
	off = (u32)regs->dx;
#elif defined(CONFIG_ARM64)
	pmapping = (const void *)regs->regs[1];
	off = (u32)regs->regs[2];
#else
	return 0;
#endif

	if (vgsp_nv_reg_needs_hook(hdev, off) &&
	    vgsp_nv_mapping_matches(hdev, pmapping)) {
		d->matched = true;
		d->off = off;
	}
	return 0;
}

static int vgsp_nv_rd32_ret(struct kretprobe_instance *ri,
			    struct pt_regs *regs)
{
	struct vgsp_nv_reg_rp_data *d = (struct vgsp_nv_reg_rp_data *)ri->data;
	struct vgsp_host_video_dev *hdev = READ_ONCE(g_host_dev);
	u32 val = 0;

	if (!d->matched || !hdev || !hdev->vgpu)
		return 0;

	atomic64_inc(&hdev->reg_port_traps);
	if (hdev->pdisp_iomap &&
	    d->off >= VGSP_HOST_PDISP_BASE && d->off < VGSP_HOST_PDISP_END)
		val = readl(hdev->pdisp_iomap + (d->off - VGSP_HOST_PDISP_BASE));
	else
		nv_vgpu_bar_emul_read(hdev->vgpu, 0, d->off, &val, sizeof(val));

#ifdef CONFIG_X86
	regs->ax = val;
#elif defined(CONFIG_ARM64)
	regs->regs[0] = val;
#endif
	return 0;
}

static void vgsp_host_attach_nv_reg_probes(struct vgsp_host_video_dev *hdev)
{
	int rc1, rc2;

	if (hdev->nv_reg_probes_active)
		return;

	memset(&hdev->nv_wr32_rp, 0, sizeof(hdev->nv_wr32_rp));
	memset(&hdev->nv_rd32_rp, 0, sizeof(hdev->nv_rd32_rp));

	hdev->nv_wr32_rp.kp.symbol_name = "nvidia:osDevWriteReg032";
	hdev->nv_wr32_rp.entry_handler = vgsp_nv_wr32_entry;
	hdev->nv_wr32_rp.handler = vgsp_nv_wr32_ret;
	hdev->nv_wr32_rp.data_size = sizeof(struct vgsp_nv_reg_rp_data);
	hdev->nv_wr32_rp.maxactive = 16;

	hdev->nv_rd32_rp.kp.symbol_name = "nvidia:osDevReadReg032";
	hdev->nv_rd32_rp.entry_handler = vgsp_nv_rd32_entry;
	hdev->nv_rd32_rp.handler = vgsp_nv_rd32_ret;
	hdev->nv_rd32_rp.data_size = sizeof(struct vgsp_nv_reg_rp_data);
	hdev->nv_rd32_rp.maxactive = 16;

	rc1 = register_kretprobe(&hdev->nv_wr32_rp);
	if (rc1)
		return;

	rc2 = register_kretprobe(&hdev->nv_rd32_rp);
	if (rc2) {
		unregister_kretprobe(&hdev->nv_wr32_rp);
		return;
	}

	hdev->nv_reg_probes_active = true;
	pr_info("attached SEC2/PDISP register-port probes to stock nvidia.ko\n");
}

static void vgsp_host_detach_nv_reg_probes(struct vgsp_host_video_dev *hdev)
{
	if (!hdev->nv_reg_probes_active)
		return;

	unregister_kretprobe(&hdev->nv_rd32_rp);
	unregister_kretprobe(&hdev->nv_wr32_rp);
	hdev->nv_reg_probes_active = false;
}

static int vgsp_host_mod_notify(struct notifier_block *nb,
				unsigned long action, void *data)
{
	struct vgsp_host_video_dev *hdev =
		container_of(nb, struct vgsp_host_video_dev, mod_nb);
	struct module *mod = data;

	if (!mod || strcmp(mod->name, "nvidia") != 0)
		return NOTIFY_DONE;

	if (action == MODULE_STATE_COMING)
		vgsp_host_attach_nv_reg_probes(hdev);
	else if (action == MODULE_STATE_GOING)
		vgsp_host_detach_nv_reg_probes(hdev);

	return NOTIFY_DONE;
}

/*
 * ============================================================
 * 5. Physical Display GSP-RM RPC Forwarder (HDMI / DP / eDP)
 * ============================================================
 */

bool vgsp_host_disp_is_display_class(u32 class_id)
{
	if (!vgsp_exp_host_disp_passthrough)
		return false;

	switch (class_id) {
	case 0x0073:	/* NV04_DISPLAY_COMMON */
	/* Turing DISP v04.00 */
	case 0xc570:	/* NVC570_DISPLAY */
	case 0xc573:	/* NVC573_DISP_CAPABILITIES */
	case 0xc57a:	/* NVC57A_CURSOR_CHANNEL_PIO */
	case 0xc57b:	/* NVC57B_WINDOW_IMM_CHANNEL_DMA */
	case 0xc57d:	/* NVC57D_CORE_CHANNEL_DMA */
	case 0xc57e:	/* NVC57E_WINDOW_CHANNEL_DMA */
	/* Ampere / Ada DISP */
	case 0xc670:
	case 0xc673:
	case 0xc67a:
	case 0xc67b:
	case 0xc67d:
	case 0xc67e:
	case 0xc770:
	case 0xc77d:
	case 0xc77e:
	/* Blackwell DISP (GB100 / GB202 / GB10B) */
	case 0xc970:
	case 0xc973:
	case 0xc97a:
	case 0xc97b:
	case 0xc97d:
	case 0xc97e:
	case 0xca70:
	case 0xca73:
	case 0xca7a:
	case 0xca7b:
	case 0xca7d:
	case 0xca7e:
	case 0xcb70:
	case 0xcb73:
	case 0xcb7a:
	case 0xcb7b:
	case 0xcb7d:
	case 0xcb7e:
		return true;
	default:
		return false;
	}
}

bool vgsp_host_disp_is_display_ctrl(u32 cmd)
{
	u32 cls = cmd >> 16;

	if (!vgsp_exp_host_disp_passthrough)
		return false;

	/* NV0073 (display common: EDID, heads, connectors, DP AUX, hotplug, OR) */
	if (cls == 0x0073U)
		return true;

	/* NVC570 / NVC670 / NVC770 / NVC970 / NVCA70 / NVCB70 display object controls */
	if (cls == 0xc570U || cls == 0xc670U || cls == 0xc770U ||
	    cls == 0xc970U || cls == 0xca70U || cls == 0xcb70U)
		return true;

	/* NV2080_CTRL_CMD_DISP_* (0x208004xx) & INTERNAL_DISPLAY_* (0x20800a40..7f) */
	if ((cmd & 0xffffff00U) == 0x20800400U)
		return true;
	if (cmd >= 0x20800a40U && cmd <= 0x20800a7fU)
		return true;

	return false;
}

static struct vgsp_host_disp_handle *
vgsp_host_disp_find_locked(struct vgsp_host_video_dev *hdev,
			   u32 host_client, u32 host_handle)
{
	unsigned int i;

	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		struct vgsp_host_disp_handle *e = &hdev->disp_handles[i];

		if (e->in_use && e->host_client == host_client &&
		    e->host_handle == host_handle)
			return e;
	}
	return NULL;
}

static struct vgsp_host_disp_handle *
vgsp_host_disp_alloc_slot_locked(struct vgsp_host_video_dev *hdev)
{
	unsigned int i;

	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		if (!hdev->disp_handles[i].in_use)
			return &hdev->disp_handles[i];
	}
	return NULL;
}

/*
 * Translate ADDR_FBMEM offsets in display internal controls so physical
 * NV_PDISP scans out strictly inside the host client's GDDR6 VRAM partition.
 */
static int vgsp_host_disp_translate_fb_ctrl(struct vgsp_host_video_dev *hdev,
					    u32 cmd, u8 *params, u32 len)
{
	/* NV2080_CTRL_CMD_INTERNAL_DISPLAY_WRITE_INST_MEM (0x20800a49) */
	if (cmd == 0x20800a49U && len >= 24U) {
		u32 addr_space = vgsp_get_le32(params + 16);
		u64 pa = vgsp_get_le64(params + 0);

		if (addr_space == 2U /* ADDR_FBMEM */) {
			if (pa >= hdev->host_vram_size)
				return -EACCES;
			vgsp_put_le64(hdev->host_vram_pma_base + pa, params + 0);
		}
	}

	/* NV2080_CTRL_CMD_INTERNAL_DISPLAY_CHANNEL_PUSHBUFFER (0x20800a58) */
	if (cmd == 0x20800a58U && len >= 24U) {
		u32 addr_space = vgsp_get_le32(params + 0);
		u64 pa = vgsp_get_le64(params + 8);

		if (addr_space == 2U /* ADDR_FBMEM */) {
			if (pa >= hdev->host_vram_size)
				return -EACCES;
			vgsp_put_le64(hdev->host_vram_pma_base + pa, params + 8);
		}
	}

	return 0;
}

bool vgsp_host_disp_forward_alloc(struct gsp_emu_context *ctx,
				  u32 h_client, u32 h_parent, u32 h_object,
				  u32 class_id, const u8 *params,
				  u32 params_size, u32 flags, u32 sequence)
{
	struct vgsp_host_video_dev *hdev;
	struct gsp_phys_backend_static_config *snap = NULL;
	struct vgsp_host_disp_handle *parent_map, *slot;
	u32 phys_parent, phys_obj, req_len, rsp_len = 0, out_status = 0;
	u8 *fwd_req = NULL, *reply = NULL;
	void *rsp = NULL;
	int ret;

	if (!ctx || !ctx->vgpu || !ctx->vgpu->is_host_client)
		return false;

	hdev = ctx->vgpu->host_priv;
	if (!hdev || !hdev->active || !vgsp_exp_host_disp_passthrough)
		return false;

	if (params_size > 4096U)
		goto fallback;

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap || gsp_phys_backend_static_get(snap))
		goto fallback;

	mutex_lock(&hdev->disp_lock);
	parent_map = vgsp_host_disp_find_locked(hdev, h_client, h_parent);
	if (parent_map) {
		phys_parent = parent_map->phys_handle;
	} else if (class_id == 0x0073U || class_id == 0xc570U ||
		   class_id == 0xc670U || class_id == 0xc770U ||
		   class_id == 0xc970U || class_id == 0xca70U ||
		   class_id == 0xcb70U) {
		phys_parent = snap->h_internal_device;
	} else {
		mutex_unlock(&hdev->disp_lock);
		goto fallback;
	}

	slot = vgsp_host_disp_alloc_slot_locked(hdev);
	if (!slot) {
		mutex_unlock(&hdev->disp_lock);
		goto fallback;
	}
	phys_obj = hdev->next_phys_handle++;
	mutex_unlock(&hdev->disp_lock);

	/* rpc_gsp_rm_alloc_v03_00 fixed header is 32 bytes (params @ +32). */
	req_len = 32U + params_size;
	fwd_req = kzalloc(req_len, GFP_KERNEL);
	if (!fwd_req)
		goto fallback;

	vgsp_put_le32(snap->h_internal_client, fwd_req + 0);
	vgsp_put_le32(phys_parent, fwd_req + 4);
	vgsp_put_le32(phys_obj, fwd_req + 8);
	vgsp_put_le32(class_id, fwd_req + 12);
	vgsp_put_le32(0, fwd_req + 16);		/* status */
	vgsp_put_le32(params_size, fwd_req + 20);
	vgsp_put_le32(flags, fwd_req + 24);
	vgsp_put_le32(0, fwd_req + 28);		/* reserved */
	if (params_size && params)
		memcpy(fwd_req + 32, params, params_size);

	ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_ALLOC, fwd_req,
				   req_len, &rsp, &rsp_len, 1000);
	kfree(fwd_req);
	if (ret || !rsp || rsp_len < 32U) {
		kfree(rsp);
		goto fallback;
	}

	out_status = vgsp_get_le32((u8 *)rsp + 16);
	if (out_status != 0) {
		pr_debug("phys display alloc class=0x%x failed status=0x%x (fallback)\n",
			 class_id, out_status);
		kfree(rsp);
		goto fallback;
	}

	mutex_lock(&hdev->disp_lock);
	slot->in_use = true;
	slot->host_client = h_client;
	slot->host_parent = h_parent;
	slot->host_handle = h_object;
	slot->class_id = class_id;
	slot->phys_client = snap->h_internal_client;
	slot->phys_parent = phys_parent;
	slot->phys_handle = phys_obj;
	mutex_unlock(&hdev->disp_lock);

	reply = kzalloc(rsp_len, GFP_KERNEL);
	if (!reply) {
		kfree(rsp);
		goto fallback;
	}
	memcpy(reply, rsp, rsp_len);
	/* Rewrite physical handles back to the host client's handle domain. */
	vgsp_put_le32(h_client, reply + 0);
	vgsp_put_le32(h_parent, reply + 4);
	vgsp_put_le32(h_object, reply + 8);

	gsp_rm_emu_send_reply(ctx, GSPRM_RPC_FUNC_GSP_RM_ALLOC, sequence, 0,
			      reply, rsp_len);
	kfree(reply);
	kfree(rsp);
	kfree(snap);
	atomic64_inc(&hdev->disp_alloc_fwd);
	return true;

fallback:
	kfree(snap);
	atomic64_inc(&hdev->disp_alloc_fallback);
	return false;
}

bool vgsp_host_disp_forward_ctrl(struct gsp_emu_context *ctx,
				 u32 h_client, u32 h_object, u32 cmd,
				 u32 params_size, u32 flags,
				 u32 client_hdr_size, const u8 *req_params,
				 u32 sequence)
{
	struct vgsp_host_video_dev *hdev;
	struct gsp_phys_backend_static_config *snap = NULL;
	struct vgsp_host_disp_handle *obj_map;
	const u32 phys_hdr = (ctx->vgpu && ctx->vgpu->is_gb10b) ? 40U : 24U;
	u32 phys_client, phys_obj, out_status, out_ps, rsp_len = 0;
	u8 *fwd_req = NULL, *reply = NULL;
	void *rsp = NULL;
	int ret;

	if (!ctx || !ctx->vgpu || !ctx->vgpu->is_host_client)
		return false;

	hdev = ctx->vgpu->host_priv;
	if (!hdev || !hdev->active || !vgsp_exp_host_disp_passthrough)
		return false;

	if (params_size > 65536U)
		goto fallback;

	snap = kmalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap || gsp_phys_backend_static_get(snap))
		goto fallback;

	mutex_lock(&hdev->disp_lock);
	obj_map = vgsp_host_disp_find_locked(hdev, h_client, h_object);
	if (obj_map) {
		phys_client = obj_map->phys_client;
		phys_obj = obj_map->phys_handle;
	} else if ((cmd >> 16) == 0x2080U) {
		phys_client = snap->h_internal_client;
		phys_obj = snap->h_internal_subdevice;
	} else {
		mutex_unlock(&hdev->disp_lock);
		goto fallback;
	}
	mutex_unlock(&hdev->disp_lock);

	fwd_req = kvzalloc(phys_hdr + params_size, GFP_KERNEL);
	if (!fwd_req)
		goto fallback;

	vgsp_put_le32(phys_client, fwd_req + 0);
	vgsp_put_le32(phys_obj, fwd_req + 4);
	vgsp_put_le32(cmd, fwd_req + 8);
	vgsp_put_le32(0, fwd_req + 12);		/* status */
	vgsp_put_le32(params_size, fwd_req + 16);
	vgsp_put_le32(flags, fwd_req + 20);
	if (params_size && req_params) {
		memcpy(fwd_req + phys_hdr, req_params, params_size);
		if (vgsp_host_disp_translate_fb_ctrl(hdev, cmd,
						     fwd_req + phys_hdr,
						     params_size)) {
			kvfree(fwd_req);
			goto fallback;
		}
	}

	ret = gsp_phys_backend_rpc(GSPRM_RPC_FUNC_GSP_RM_CONTROL, fwd_req,
				   phys_hdr + params_size, &rsp, &rsp_len,
				   1000);
	kvfree(fwd_req);
	if (ret || !rsp || rsp_len < phys_hdr) {
		kfree(rsp);
		goto fallback;
	}

	out_status = vgsp_get_le32((u8 *)rsp + 12);
	out_ps = vgsp_get_le32((u8 *)rsp + 16);
	if (out_ps > rsp_len - phys_hdr)
		out_ps = rsp_len - phys_hdr;

	reply = kvzalloc(client_hdr_size + out_ps, GFP_KERNEL);
	if (!reply) {
		kfree(rsp);
		goto fallback;
	}
	vgsp_put_le32(h_client, reply + 0);
	vgsp_put_le32(h_object, reply + 4);
	vgsp_put_le32(cmd, reply + 8);
	vgsp_put_le32(out_status, reply + 12);
	vgsp_put_le32(out_ps, reply + 16);
	vgsp_put_le32(flags, reply + 20);
	if (out_ps)
		memcpy(reply + client_hdr_size, (u8 *)rsp + phys_hdr, out_ps);

	gsp_rm_emu_send_reply(ctx, GSPRM_RPC_FUNC_GSP_RM_CONTROL, sequence, 0,
			      reply, client_hdr_size + out_ps);
	kvfree(reply);
	kfree(rsp);
	kfree(snap);
	atomic64_inc(&hdev->disp_ctrl_fwd);
	return true;

fallback:
	kfree(snap);
	atomic64_inc(&hdev->disp_ctrl_fallback);
	return false;
}

void vgsp_host_disp_free_client(struct nv_vgpu_device *vgpu, u32 h_client)
{
	struct vgsp_host_video_dev *hdev;
	unsigned int i;

	if (!vgpu || !vgpu->is_host_client)
		return;

	hdev = vgpu->host_priv;
	if (!hdev)
		return;

	mutex_lock(&hdev->disp_lock);
	for (i = 0; i < VGSP_HOST_DISP_MAX_HANDLES; i++) {
		if (hdev->disp_handles[i].in_use &&
		    hdev->disp_handles[i].host_client == h_client)
			hdev->disp_handles[i].in_use = false;
	}
	mutex_unlock(&hdev->disp_lock);
}

/*
 * ============================================================
 * 6. Debugfs Read-Only Telemetry (/sys/kernel/debug/vgsp/host-video-state)
 * ============================================================
 */

static int vgsp_host_state_show(struct seq_file *m, void *v)
{
	struct vgsp_host_video_dev *hdev = m->private;

	if (!hdev)
		return 0;

	seq_printf(m, "active=%u domain=0x%04x vpdev=%s phys=%s\n",
		   hdev->active, hdev->domain_nr,
		   hdev->vpdev ? pci_name(hdev->vpdev) : "(none)",
		   hdev->phys_pdev ? pci_name(hdev->phys_pdev) : "(none)");
	seq_printf(m, "vbar0=0x%llx..0x%llx hybrid_vmap=%p\n",
		   (u64)hdev->vbar0_res.start, (u64)hdev->vbar0_res.end,
		   hdev->hybrid_bar0);
	seq_printf(m, "vbar1_valid=%u vbar1=0x%llx..0x%llx vbar3_valid=%u\n",
		   hdev->vbar1_valid,
		   (u64)hdev->vbar1_res.start, (u64)hdev->vbar1_res.end,
		   hdev->vbar3_valid);
	seq_printf(m, "host_vram_pma=0x%llx host_vram_mb=%llu disp_passthrough=%u\n",
		   hdev->host_vram_pma_base, hdev->host_vram_size >> 20,
		   vgsp_exp_host_disp_passthrough);
	seq_printf(m, "msi_virq=%u msi_enabled=%u irq_injections=%lld\n",
		   hdev->msi_virq, hdev->msi_enabled,
		   atomic64_read(&hdev->irq_injections));
	seq_printf(m, "ioremap_redirects=%lld iounmap_restores=%lld reg_port_traps=%lld\n",
		   atomic64_read(&hdev->ioremap_redirects),
		   atomic64_read(&hdev->iounmap_restores),
		   atomic64_read(&hdev->reg_port_traps));
	seq_printf(m, "disp_alloc_fwd=%lld disp_alloc_fb=%lld disp_ctrl_fwd=%lld disp_ctrl_fb=%lld\n",
		   atomic64_read(&hdev->disp_alloc_fwd),
		   atomic64_read(&hdev->disp_alloc_fallback),
		   atomic64_read(&hdev->disp_ctrl_fwd),
		   atomic64_read(&hdev->disp_ctrl_fallback));
	return 0;
}

static int vgsp_host_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, vgsp_host_state_show, inode->i_private);
}

static const struct file_operations vgsp_host_state_fops = {
	.owner		= THIS_MODULE,
	.open		= vgsp_host_state_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/*
 * ============================================================
 * 7. Lifecycle: Start & Stop Host Virtual vGSP PCI Device
 * ============================================================
 */

static int vgsp_host_find_free_domain(void)
{
	int dom;

	for (dom = VGSP_HOST_PCI_DOMAIN_BASE; dom < 0xffff; dom++) {
		if (!pci_find_bus(dom, 0))
			return dom;
	}
	return -ENOSPC;
}

static int vgsp_host_alloc_vbar0_resource(struct vgsp_host_video_dev *hdev,
					  struct pci_dev *phys_pdev)
{
	struct pci_host_bridge *root_bridge = pci_find_host_bridge(phys_pdev->bus);
	struct resource_entry *win;
	int ret = -ENOSPC;

	hdev->vbar0_res.name = "vgsp-host-bar0";
	hdev->vbar0_res.flags = IORESOURCE_MEM;

	/* Prefer a free BAR0-aligned 32-bit PCI MMIO gap inside the host bridge. */
	if (root_bridge) {
		resource_list_for_each_entry(win, &root_bridge->windows) {
			struct resource *r = win->res;

			if ((r->flags & IORESOURCE_MEM) &&
			    !(r->flags & IORESOURCE_MEM_64) &&
			    r->end <= 0xffffffffULL) {
				ret = allocate_resource(r, &hdev->vbar0_res,
							hdev->vbar0_size,
							r->start, r->end,
							hdev->vbar0_size,
							NULL, NULL);
				if (!ret)
					break;
			}
		}
	}

	/* Fallback: allocate from top-level iomem_resource below 4 GiB. */
	if (ret)
		ret = allocate_resource(&iomem_resource, &hdev->vbar0_res,
					hdev->vbar0_size,
					0x20000000ULL, 0xfdffffffULL,
					hdev->vbar0_size, NULL, NULL);
	if (!ret)
		hdev->vbar0_allocated = true;

	return ret;
}

static int vgsp_host_init_vgpu_client(struct vgsp_host_video_dev *hdev,
				      struct pci_dev *phys_pdev)
{
	struct nv_vgpu_device *vgpu;
	int ret;

	vgpu = kzalloc(sizeof(*vgpu), GFP_KERNEL);
	if (!vgpu)
		return -ENOMEM;

	vgpu->is_host_client = true;
	vgpu->host_priv = hdev;
	vgpu->pdev = pci_dev_get(phys_pdev);
	vgpu->arch = gsp_phys_gpu_arch();
	vgpu->is_gb10b = (vgpu->arch == VGSP_ARCH_GB10B);
	vgpu->fb_emul_size = (u64)clamp_t(unsigned int, vgsp_exp_host_vram_mb,
					  512U, 8192U) << 20;
	vgpu->state = NV_VGPU_STATE_INITIALIZING;
	vgpu->stall_vec_gsp = U32_MAX;
	vgpu->nonstall_vec_gr0 = U32_MAX;
	vgpu->nonstall_vec_ce_any = U32_MAX;
	mutex_init(&vgpu->lock);
	init_rwsem(&vgpu->vfio_io_rwsem);
	init_waitqueue_head(&vgpu->vfio_dev_close_wait);
	atomic_set(&vgpu->vfio_closing, 0);
	atomic_set(&vgpu->vfio_dev_open_count, 1);

	ret = nv_vgpu_bar_init(vgpu);
	if (ret)
		goto err_put;

	ret = nv_vgpu_memory_init(vgpu);
	if (ret)
		goto err_bar;

	ret = gsp_emu_init(vgpu);
	if (ret)
		goto err_mem;

	vgpu->state = NV_VGPU_STATE_READY;
	hdev->vgpu = vgpu;
	hdev->host_vram_pma_base = 0x4000000ULL;
	hdev->host_vram_size = vgpu->fb_emul_size;
	return 0;

err_mem:
	nv_vgpu_memory_cleanup(vgpu);
err_bar:
	nv_vgpu_bar_cleanup(vgpu);
err_put:
	pci_dev_put(vgpu->pdev);
	kfree(vgpu);
	return ret;
}

static void vgsp_host_cleanup_vgpu_client(struct vgsp_host_video_dev *hdev)
{
	struct nv_vgpu_device *vgpu = hdev->vgpu;

	if (!vgpu)
		return;

	atomic_set(&vgpu->vfio_closing, 1);
	atomic_set(&vgpu->vfio_dev_open_count, 0);
	gsp_emu_cleanup(vgpu);
	gsp_phys_verbatim_vgpu_cleanup(vgpu);
	gsp_sema_service_vgpu_cleanup(vgpu);
	nv_vgpu_memory_cleanup(vgpu);
	nv_vgpu_bar_cleanup(vgpu);
	if (vgpu->pdev)
		pci_dev_put(vgpu->pdev);
	kfree(vgpu);
	hdev->vgpu = NULL;
}

int vgsp_host_video_start(struct pci_dev *phys_pdev)
{
	struct pci_host_bridge *bridge;
	struct vgsp_host_video_dev *hdev;
	resource_size_t host_bar1_len;
	int ret;

	if (!vgsp_exp_host_video_enabled() || !phys_pdev)
		return 0;

	mutex_lock(&vgsp_host_lock);
	if (g_host_dev) {
		mutex_unlock(&vgsp_host_lock);
		return 0;
	}

	hdev = kzalloc(sizeof(*hdev), GFP_KERNEL);
	if (!hdev) {
		mutex_unlock(&vgsp_host_lock);
		return -ENOMEM;
	}

	hdev->phys_pdev = pci_dev_get(phys_pdev);
	hdev->phys_bar0_start = pci_resource_start(phys_pdev, 0);
	hdev->phys_bar0_len = pci_resource_len(phys_pdev, 0);
	hdev->vbar0_size = (hdev->phys_bar0_len >= (64ULL << 20)) ?
			   (64ULL << 20) : VGSP_HOST_BAR0_DEFAULT_SIZE;
	hdev->next_phys_handle = 0x5d000001U;
	spin_lock_init(&hdev->map_lock);
	mutex_init(&hdev->disp_lock);
	init_irq_work(&hdev->irq_work, vgsp_host_irq_work_fn);

	hdev->domain_nr = vgsp_host_find_free_domain();
	if (hdev->domain_nr < 0) {
		ret = hdev->domain_nr;
		goto err_free;
	}

	ret = vgsp_host_alloc_vbar0_resource(hdev, phys_pdev);
	if (ret) {
		pr_err("failed to allocate 16 MiB virtual BAR0 aperture: %d\n",
		       ret);
		goto err_free;
	}

	/* Carve non-overlapping lower slice of physical BAR1 (real VRAM). */
	host_bar1_len = vgsp_host_video_bar1_reserve_len(phys_pdev);
	if (host_bar1_len) {
		hdev->vbar1_res.name = "vgsp-host-bar1";
		hdev->vbar1_res.start = pci_resource_start(phys_pdev, 1);
		hdev->vbar1_res.end = hdev->vbar1_res.start + host_bar1_len - 1;
		hdev->vbar1_res.flags = pci_resource_flags(phys_pdev, 1) &
					~IORESOURCE_SIZEALIGN;
		if (!request_resource(&phys_pdev->resource[1], &hdev->vbar1_res))
			hdev->vbar1_valid = true;
		else
			pr_warn("could not attach host BAR1 child resource\n");
	}

	/* Carve physical BAR3 slice when present (discrete GPUs). */
	if (pci_resource_len(phys_pdev, 3) >= (16ULL << 20)) {
		hdev->vbar3_res.name = "vgsp-host-bar3";
		hdev->vbar3_res.start = pci_resource_start(phys_pdev, 3);
		hdev->vbar3_res.end = pci_resource_end(phys_pdev, 3);
		hdev->vbar3_res.flags = pci_resource_flags(phys_pdev, 3) &
					~IORESOURCE_SIZEALIGN;
		if (!request_resource(&phys_pdev->resource[3], &hdev->vbar3_res))
			hdev->vbar3_valid = true;
		else
			pr_warn("could not attach host BAR3 child resource\n");
	}

	ret = vgsp_host_init_vgpu_client(hdev, phys_pdev);
	if (ret) {
		pr_err("host vGPU client init failed: %d\n", ret);
		goto err_bar0_res;
	}

	ret = vgsp_host_build_hybrid_bar0(hdev);
	if (ret) {
		pr_err("hybrid BAR0 vmap build failed: %d\n", ret);
		goto err_vgpu;
	}

	WRITE_ONCE(g_host_dev, hdev);

	ret = vgsp_host_register_ioremap_probes(hdev);
	if (ret)
		goto err_hybrid;

	hdev->mod_nb.notifier_call = vgsp_host_mod_notify;
	if (!register_module_notifier(&hdev->mod_nb))
		hdev->mod_nb_registered = true;
	/* Also attach immediately if stock nvidia.ko is already loaded. */
	vgsp_host_attach_nv_reg_probes(hdev);

	ret = vgsp_host_create_msi_domain(hdev);
	if (ret) {
		pr_err("MSI domain creation failed: %d\n", ret);
		goto err_probes;
	}

	vgsp_host_cfg_init(hdev);

	hdev->busn_res = (struct resource){
		.name	= "vgsp-host-busn",
		.start	= 0,
		.end	= 0,
		.flags	= IORESOURCE_BUS | IORESOURCE_PCI_FIXED,
	};

	bridge = pci_alloc_host_bridge(0);
	if (!bridge) {
		ret = -ENOMEM;
		goto err_msi;
	}

	bridge->dev.parent = &phys_pdev->dev;
	bridge->ops = &vgsp_host_pci_ops;
	bridge->busnr = 0;
	bridge->domain_nr = hdev->domain_nr;
	bridge->msi_domain = 1;
	dev_set_msi_domain(&bridge->dev, hdev->msi_domain);
#ifdef CONFIG_X86
	hdev->sysdata.domain = hdev->domain_nr;
	hdev->sysdata.node = pcibus_to_node(phys_pdev->bus);
	bridge->sysdata = &hdev->sysdata;
#elif defined(CONFIG_ARM64)
	/*
	 * arm64 ACPI pcibios_root_bridge_prepare() casts bus->sysdata to
	 * struct pci_config_window * and checks cfg->parent == NULL (the
	 * mainline pci-hyperv pattern).
	 */
	hdev->cfg_win.parent = NULL;
	bridge->sysdata = &hdev->cfg_win;
#else
	bridge->sysdata = hdev;
#endif
	pci_add_resource(&bridge->windows, &hdev->busn_res);
	pci_add_resource(&bridge->windows, &hdev->vbar0_res);
	if (hdev->vbar1_valid)
		pci_add_resource(&bridge->windows, &hdev->vbar1_res);
	if (hdev->vbar3_valid)
		pci_add_resource(&bridge->windows, &hdev->vbar3_res);

	pci_lock_rescan_remove();
	ret = pci_scan_root_bus_bridge(bridge);
	if (ret) {
		pci_unlock_rescan_remove();
		pci_free_host_bridge(bridge);
		goto err_msi;
	}
	hdev->vbus = bridge->bus;
	hdev->domain_nr = pci_domain_nr(hdev->vbus);

	dev_set_msi_domain(&hdev->vbus->dev, hdev->msi_domain);
	pci_assign_unassigned_bus_resources(hdev->vbus);
	hdev->vpdev = pci_get_slot(hdev->vbus, 0);
	if (hdev->vpdev) {
		dev_set_msi_domain(&hdev->vpdev->dev, hdev->msi_domain);
		hdev->vpdev->dev.dma_ops = &vgsp_host_dma_ops;
#ifdef CONFIG_ARCH_HAS_DMA_COHERENCE_CHECK
		hdev->vpdev->dev.dma_coherent = phys_pdev->dev.dma_coherent;
#elif defined(CONFIG_ARM64)
		hdev->vpdev->dev.dma_coherent = phys_pdev->dev.dma_coherent;
#endif
	}
	WRITE_ONCE(hdev->active, true);
	pci_bus_add_devices(hdev->vbus);
	pci_unlock_rescan_remove();

	hdev->dbg_dir = debugfs_create_dir("vgsp-host", NULL);
	if (!IS_ERR_OR_NULL(hdev->dbg_dir))
		hdev->dbg_entry = debugfs_create_file("state", 0444,
						      hdev->dbg_dir, hdev,
						      &vgsp_host_state_fops);

	pr_info("experimental host vGSP PCI device online: %s (phys=%s, vbar0=0x%llx, vbar1=%llu MiB, vram=%llu MiB)\n",
		hdev->vpdev ? pci_name(hdev->vpdev) : "(none)",
		pci_name(phys_pdev), (u64)hdev->vbar0_res.start,
		hdev->vbar1_valid ?
			(u64)(resource_size(&hdev->vbar1_res) >> 20) : 0ULL,
		hdev->host_vram_size >> 20);
	mutex_unlock(&vgsp_host_lock);
	return 0;

err_msi:
	vgsp_host_destroy_msi_domain(hdev);
err_probes:
	vgsp_host_detach_nv_reg_probes(hdev);
	if (hdev->mod_nb_registered) {
		unregister_module_notifier(&hdev->mod_nb);
		hdev->mod_nb_registered = false;
	}
	vgsp_host_unregister_ioremap_probes(hdev);
err_hybrid:
	WRITE_ONCE(g_host_dev, NULL);
	vgsp_host_destroy_hybrid_bar0(hdev);
err_vgpu:
	vgsp_host_cleanup_vgpu_client(hdev);
err_bar0_res:
	if (hdev->vbar3_valid) {
		release_resource(&hdev->vbar3_res);
		hdev->vbar3_valid = false;
	}
	if (hdev->vbar1_valid) {
		release_resource(&hdev->vbar1_res);
		hdev->vbar1_valid = false;
	}
	if (hdev->vbar0_allocated) {
		release_resource(&hdev->vbar0_res);
		hdev->vbar0_allocated = false;
	}
err_free:
	pci_dev_put(hdev->phys_pdev);
	kfree(hdev);
	mutex_unlock(&vgsp_host_lock);
	return ret;
}

void vgsp_host_video_stop(void)
{
	struct vgsp_host_video_dev *hdev;

	mutex_lock(&vgsp_host_lock);
	hdev = g_host_dev;
	if (!hdev) {
		mutex_unlock(&vgsp_host_lock);
		return;
	}

	WRITE_ONCE(hdev->active, false);
	WRITE_ONCE(hdev->msi_enabled, false);
	debugfs_remove_recursive(hdev->dbg_dir);
	hdev->dbg_entry = NULL;
	hdev->dbg_dir = NULL;

	/* Detach stock nvidia.ko (if bound) and remove virtual PCI root bus. */
	if (hdev->vpdev) {
		pci_dev_put(hdev->vpdev);
		hdev->vpdev = NULL;
	}
	if (hdev->vbus) {
		pci_lock_rescan_remove();
		pci_stop_root_bus(hdev->vbus);
		pci_remove_root_bus(hdev->vbus);
		pci_unlock_rescan_remove();
		hdev->vbus = NULL;
	}

	irq_work_sync(&hdev->irq_work);
	vgsp_host_destroy_msi_domain(hdev);
	vgsp_host_detach_nv_reg_probes(hdev);
	if (hdev->mod_nb_registered) {
		unregister_module_notifier(&hdev->mod_nb);
		hdev->mod_nb_registered = false;
	}
	vgsp_host_unregister_ioremap_probes(hdev);
	WRITE_ONCE(g_host_dev, NULL);
	vgsp_host_destroy_hybrid_bar0(hdev);
	vgsp_host_cleanup_vgpu_client(hdev);

	if (hdev->vbar3_valid) {
		release_resource(&hdev->vbar3_res);
		hdev->vbar3_valid = false;
	}
	if (hdev->vbar1_valid) {
		release_resource(&hdev->vbar1_res);
		hdev->vbar1_valid = false;
	}
	if (hdev->vbar0_allocated) {
		release_resource(&hdev->vbar0_res);
		hdev->vbar0_allocated = false;
	}

	pci_dev_put(hdev->phys_pdev);
	kfree(hdev);
	pr_info("experimental host vGSP PCI device torn down cleanly\n");
	mutex_unlock(&vgsp_host_lock);
}
