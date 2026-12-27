// SPDX-License-Identifier: GPL-2.0
/*
 * Direct guest reads of the CPU interrupt registers.
 *
 * The guest interrupt handler reads the page at BAR0 + 0xb81000 about 16
 * times per interrupt and writes it once. A trapped access goes through the
 * VMM and takes 3 to 7 us. Writes need emulation (write 1 to clear, write 1
 * to set), reads are plain memory.
 *
 * So the guest gets a copy of the page, the view, mapped without a trap for
 * reads. KVM write tracking reports each write. KVM first stores the value in
 * the view, then calls nv_vgpu_intr_view_write(), which runs the normal
 * register emulation on the BAR0 shadow and copies the result to the view.
 *
 * Between these two steps another vCPU can read the raw value and miss a
 * pending interrupt. For that case an interrupt that is still pending after a
 * write is signalled once more.
 *
 * Without KVM write tracking the page stays trapped.
 */

#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/vfio.h>
#include <linux/vfio_pci_core.h>
#include <linux/version.h>
#include "vgsp_compat.h"
#include "nvidia-vgpu-vfio.h"
#include "bar_emulation.h"
#include "gsp_emulation.h"

#if defined(CONFIG_VFIO_VGSP_KVM_INTR_VIEW) && defined(VGSP_HAVE_KVM_WRITE_TRACK)

#include <linux/kvm_host.h>
#include <asm/kvm_page_track.h>

#define INTR_LEAF(i)		(0x000u + (i) * 4u)
#define INTR_LEAF_EN(i)		(0x200u + (i) * 4u)
#define INTR_TOP_EN		0x608u
#define INTR_LEAVES		16u

static int intr_view_param = -1;
module_param_named(gsp_intr_view, intr_view_param, int, 0444);
MODULE_PARM_DESC(gsp_intr_view,
		 "Let the guest read the CPU interrupt registers without a trap (-1 = auto: on for Linux guests on boards with VGSP_CAP_PERF_DEFAULTS, 0 = off, 1 = on)");

struct nv_vgpu_intr_view {
	struct kvm_page_track_notifier_node node;
	struct nv_vgpu_device *vgpu;
	struct kvm *kvm;
#ifdef VGSP_HAVE_KVM_PAGE_TRACK_FILE
	struct file *kvm_file;
#endif
	void *page;			/* what the guest reads */
	struct mutex lock;		/* gfn, tracked, mapping */
	struct address_space *mapping;
	gfn_t gfn;
	bool tracked;
	u32 resent[INTR_LEAVES];	/* pending bits signalled once more */

	typeof(kvm_page_track_register_notifier) *reg;
	typeof(kvm_page_track_unregister_notifier) *unreg;
	typeof(kvm_write_track_add_gfn) *add;
	typeof(kvm_write_track_remove_gfn) *remove;
};

#ifdef VGSP_HAVE_KVM_PAGE_TRACK_FILE
#define intr_view_track_ctx(v) ((v)->kvm_file)
#else
#define intr_view_track_ctx(v) ((v)->kvm)
#endif

static u64 intr_view_file_off(void)
{
	return VFIO_PCI_INDEX_TO_OFFSET(VFIO_PCI_BAR0_REGION_INDEX) +
	       NV_VGPU_INTR_VIEW_OFFSET;
}

static void *intr_view_shadow(const struct nv_vgpu_bar_emul_ctx *ctx)
{
	return (u8 *)ctx->bar0_shadow + NV_VGPU_INTR_VIEW_OFFSET;
}

/* Copy the registers to the guest's page. Caller holds ctx->shadow_lock. */
void nv_vgpu_intr_view_sync_locked(struct nv_vgpu_bar_emul_ctx *ctx)
{
	struct nv_vgpu_intr_view *v = ctx ? READ_ONCE(ctx->intr_view) : NULL;
	const u32 *src;
	u32 *dst, i;

	if (!v)
		return;
	src = intr_view_shadow(ctx);
	dst = v->page;
	/* LEAF, LEAF_EN_SET, LEAF_EN_CLEAR, then TOP, TOP_EN, LEAF_TRIGGER */
	for (i = 0; i < INTR_LEAVES; i++) {
		WRITE_ONCE(dst[i], READ_ONCE(src[i]));
		WRITE_ONCE(dst[0x80 + i], READ_ONCE(src[0x80 + i]));
		WRITE_ONCE(dst[0x100 + i], READ_ONCE(src[0x100 + i]));
	}
	/* The guest must not see a TOP bit before its LEAF bit. */
	smp_wmb();
	for (i = 0x180; i < 0x192; i++)
		WRITE_ONCE(dst[i], READ_ONCE(src[i]));
}

/* True if an enabled interrupt is pending that was not signalled again yet. */
static bool intr_view_resend_locked(struct nv_vgpu_intr_view *v, const u8 *regs)
{
	bool resend = false;
	u32 i;

	for (i = 0; i < INTR_LEAVES; i++) {
		u32 leaf = *(const u32 *)(regs + INTR_LEAF(i));
		u32 top_en = *(const u32 *)(regs + INTR_TOP_EN);
		u32 pend = leaf & *(const u32 *)(regs + INTR_LEAF_EN(i));

		v->resent[i] &= leaf;
		if (!(top_en & BIT(i / 2u)))
			continue;
		if (pend & ~v->resent[i])
			resend = true;
		v->resent[i] |= pend;
	}
	return resend;
}

static void nv_vgpu_intr_view_write(gpa_t gpa, const u8 *data, int bytes,
				    struct kvm_page_track_notifier_node *node)
{
	struct nv_vgpu_intr_view *v =
		container_of(node, struct nv_vgpu_intr_view, node);
	struct nv_vgpu_device *vgpu = v->vgpu;
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	u64 off = NV_VGPU_INTR_VIEW_OFFSET + offset_in_page(gpa);
	unsigned long flags;
	bool resend;
	u64 val = 0;
	int n;

	if (!READ_ONCE(v->tracked) || gpa_to_gfn(gpa) != READ_ONCE(v->gfn) ||
	    offset_in_page(gpa) + bytes > PAGE_SIZE)
		return;

	/* The registers have 32 bits: split a wider write. */
	for (; bytes > 0; bytes -= n, data += n, off += n) {
		n = min(bytes, 4);
		memcpy(&val, data, n);
		nv_vgpu_bar_emul_write(vgpu, 0, off, &val, n);
	}

	spin_lock_irqsave(&ctx->shadow_lock, flags);
	nv_vgpu_intr_view_sync_locked(ctx);
	resend = intr_view_resend_locked(v, intr_view_shadow(ctx));
	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	if (resend && vgpu->gsp_comm_ctx)
		gsp_emu_inject_completion_interrupt(vgpu->gsp_comm_ctx, 0);
}

/*
 * The guest moved or disabled BAR0 and KVM drops the tracking with the old
 * memory slot. Unmap the page, so that the next access finds its new address.
 */
static void nv_vgpu_intr_view_remove(gfn_t gfn, unsigned long nr_pages,
				     struct kvm_page_track_notifier_node *node)
{
	struct nv_vgpu_intr_view *v =
		container_of(node, struct nv_vgpu_intr_view, node);
	struct address_space *mapping = NULL;

	mutex_lock(&v->lock);
	if (v->tracked && v->gfn >= gfn && v->gfn - gfn < nr_pages) {
		WRITE_ONCE(v->tracked, false);
		mapping = v->mapping;
	}
	mutex_unlock(&v->lock);
	if (mapping)
		unmap_mapping_range(mapping, intr_view_file_off(), PAGE_SIZE, 1);
}

/*
 * Find the guest page of the VMM address @hva. Only one guest page may map
 * it: writes through a second one would not be tracked.
 */
static bool intr_view_find_gfn(struct kvm *kvm, unsigned long hva, gfn_t *gfn)
{
	struct kvm_memory_slot *slot;
	int bkt, idx, found = 0;

	idx = srcu_read_lock(&kvm->srcu);
	kvm_for_each_memslot(slot, bkt, kvm_memslots(kvm)) {
		if ((slot->flags & KVM_MEMSLOT_INVALID) ||
		    hva < slot->userspace_addr ||
		    hva - slot->userspace_addr >= slot->npages << PAGE_SHIFT)
			continue;
		*gfn = slot->base_gfn +
		       ((hva - slot->userspace_addr) >> PAGE_SHIFT);
		found++;
	}
	srcu_read_unlock(&kvm->srcu, idx);
	return found == 1;
}

static vm_fault_t nv_vgpu_intr_view_fault(struct vm_fault *vmf)
{
	struct nv_vgpu_device *vgpu = vmf->vma->vm_private_data;
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	struct nv_vgpu_intr_view *v = ctx ? READ_ONCE(ctx->intr_view) : NULL;
	unsigned long flags;
	vm_fault_t ret;
	gfn_t gfn;

	if (!v)
		return VM_FAULT_SIGBUS;

	mutex_lock(&v->lock);
	/* Never map the page where its writes would go unnoticed. */
	if (!intr_view_find_gfn(v->kvm, vmf->address, &gfn) ||
	    (v->tracked && gfn != v->gfn)) {
		mutex_unlock(&v->lock);
		nv_vgpu_err(vgpu, "intr-view: the interrupt page is not at its tracked guest page\n");
		return VM_FAULT_SIGBUS;
	}
	if (!v->tracked) {
		if (v->add(intr_view_track_ctx(v), gfn)) {
			mutex_unlock(&v->lock);
			nv_vgpu_err(vgpu, "intr-view: cannot track the interrupt page\n");
			return VM_FAULT_SIGBUS;
		}
		WRITE_ONCE(v->gfn, gfn);
		WRITE_ONCE(v->tracked, true);
		nv_vgpu_info(vgpu, "intr-view: guest page 0x%llx reads without a trap\n",
			     (u64)gfn);
	}
	spin_lock_irqsave(&ctx->shadow_lock, flags);
	nv_vgpu_intr_view_sync_locked(ctx);
	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	ret = vmf_insert_pfn(vmf->vma, vmf->address,
			     page_to_pfn(virt_to_page(v->page)));
	mutex_unlock(&v->lock);
	return nv_vgpu_fault_done(vgpu, vmf, ret);
}

static const struct vm_operations_struct nv_vgpu_intr_view_vm_ops = {
	.fault = nv_vgpu_intr_view_fault,
};

int nv_vgpu_intr_view_mmap(struct nv_vgpu_device *vgpu,
			   struct vm_area_struct *vma)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	struct nv_vgpu_intr_view *v = ctx ? READ_ONCE(ctx->intr_view) : NULL;

	if (!v || !vma->vm_file)
		return -ENODEV;
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;
	vm_flags_set(vma, VM_IO | VM_PFNMAP | VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_private_data = vgpu;
	vma->vm_ops = &nv_vgpu_intr_view_vm_ops;
	mutex_lock(&v->lock);
	v->mapping = vma->vm_file->f_mapping;
	mutex_unlock(&v->lock);
	return 0;
}

bool nv_vgpu_intr_view_active(const struct nv_vgpu_device *vgpu)
{
	const struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;

	return ctx && READ_ONCE(ctx->intr_view);
}

static void intr_view_put_symbols(struct nv_vgpu_intr_view *v)
{
	if (v->reg)
		symbol_put(kvm_page_track_register_notifier);
	if (v->unreg)
		symbol_put(kvm_page_track_unregister_notifier);
	if (v->add)
		symbol_put(kvm_write_track_add_gfn);
	if (v->remove)
		symbol_put(kvm_write_track_remove_gfn);
}

/* Device open: @vdev->kvm is valid until the device is closed. */
void nv_vgpu_intr_view_open(struct nv_vgpu_device *vgpu,
			    struct vfio_device *vdev)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	struct kvm *kvm = vdev ? vgsp_vfio_dev_kvm(vdev) : NULL;
	struct nv_vgpu_intr_view *v;

	if (!intr_view_param || !kvm || !ctx || !ctx->bar0_shadow ||
	    ctx->intr_view || vgsp_arch_is_blackwell(vgpu->arch) ||
	    (intr_view_param < 0 && !vgsp_perf_defaults(vgpu)))
		return;

	v = kzalloc(sizeof(*v), GFP_KERNEL);
	if (!v)
		return;
	v->page = (void *)get_zeroed_page(GFP_KERNEL);
	v->reg = symbol_get(kvm_page_track_register_notifier);
	v->unreg = symbol_get(kvm_page_track_unregister_notifier);
	v->add = symbol_get(kvm_write_track_add_gfn);
	v->remove = symbol_get(kvm_write_track_remove_gfn);
	if (!v->page || !v->reg || !v->unreg || !v->add || !v->remove)
		goto err;

	v->vgpu = vgpu;
	v->kvm = kvm;
#ifdef VGSP_HAVE_KVM_PAGE_TRACK_FILE
	v->kvm_file = vdev->kvm;
#endif
	mutex_init(&v->lock);
	v->node.track_write = nv_vgpu_intr_view_write;
	v->node.track_remove_region = nv_vgpu_intr_view_remove;
	if (v->reg(intr_view_track_ctx(v), &v->node))
		goto err;
	WRITE_ONCE(ctx->intr_view, v);
	return;
err:
	intr_view_put_symbols(v);
	free_page((unsigned long)v->page);
	kfree(v);
	nv_vgpu_info(vgpu, "intr-view: not available, interrupt registers stay trapped\n");
}

/* Device close: no mapping of the page is left. */
void nv_vgpu_intr_view_close(struct nv_vgpu_device *vgpu)
{
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	struct nv_vgpu_intr_view *v = ctx ? ctx->intr_view : NULL;
	unsigned long flags;

	if (!v)
		return;
	v->unreg(intr_view_track_ctx(v), &v->node);
	if (v->tracked)
		v->remove(intr_view_track_ctx(v), v->gfn);
	/* The emulation threads use the view under shadow_lock. */
	spin_lock_irqsave(&ctx->shadow_lock, flags);
	WRITE_ONCE(ctx->intr_view, NULL);
	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	intr_view_put_symbols(v);
	free_page((unsigned long)v->page);
	kfree(v);
}

#else

void nv_vgpu_intr_view_sync_locked(struct nv_vgpu_bar_emul_ctx *ctx) { }
void nv_vgpu_intr_view_open(struct nv_vgpu_device *vgpu,
			    struct vfio_device *vdev)
{
}
void nv_vgpu_intr_view_close(struct nv_vgpu_device *vgpu) { }

bool nv_vgpu_intr_view_active(const struct nv_vgpu_device *vgpu)
{
	return false;
}

int nv_vgpu_intr_view_mmap(struct nv_vgpu_device *vgpu,
			   struct vm_area_struct *vma)
{
	return -ENODEV;
}

#endif
