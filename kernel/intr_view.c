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
 * write is signalled once more: at once, or, where verified
 * (gsp_intr_view_resend_us), only if it is still pending a little later. A
 * guest handler that did see the interrupt clears it in that time;
 * signalling it at once made a Windows guest run its handler twice for every
 * completion.
 *
 * Without KVM write tracking the page stays trapped.
 */

#include <linux/hrtimer.h>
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

static int intr_view_resend_us = -1;
module_param_named(gsp_intr_view_resend_us, intr_view_resend_us, int, 0644);
MODULE_PARM_DESC(gsp_intr_view_resend_us,
		 "An interrupt still pending after a guest write to the interrupt view is signalled again after this many us if still pending then (-1 = auto: 200 on boards where this was verified, the RTX A4000, else 0; 0 = at once)");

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
	/* Under ctx->shadow_lock: bits whose second signal is delayed. */
	u32 deferred[INTR_LEAVES];
	u64 defer_ns[INTR_LEAVES];	/* when each leaf's deferral began */
	u64 armed_ns;			/* resend_timer deadline, 0 = none */
	struct hrtimer resend_timer;	/* delayed signal, see the top */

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

/* Delay of the second signal in ns, 0 = at once. */
static u64 intr_view_resend_delay_ns(const struct nv_vgpu_device *vgpu)
{
	int us = READ_ONCE(intr_view_resend_us);

	if (us < 0)
		us = vgpu->intr_view_resend_defer ? 200 : 0;
	return (u64)min(us, 100000) * NSEC_PER_USEC;
}

/*
 * True if an enabled interrupt is pending that was not signalled again yet;
 * marks it. With @defer the marked bits are also deferred: they are
 * signalled by the timer once their deadline (first deferral + the delay)
 * has passed, if still pending then. A cleared bit ends its deferral, so a
 * new interrupt of the same bit starts a new one.
 */
static bool intr_view_resend_locked(struct nv_vgpu_intr_view *v, const u8 *regs,
				    bool defer, u64 now)
{
	u32 top_en = *(const u32 *)(regs + INTR_TOP_EN);
	bool resend = false;
	u32 i;

	for (i = 0; i < INTR_LEAVES; i++) {
		u32 leaf = *(const u32 *)(regs + INTR_LEAF(i));
		u32 pend = leaf & *(const u32 *)(regs + INTR_LEAF_EN(i));
		u32 fresh;

		v->resent[i] &= leaf;
		v->deferred[i] &= leaf;
		if (!(top_en & BIT(i / 2u)))
			continue;
		fresh = pend & ~v->resent[i];
		if (!fresh)
			continue;
		resend = true;
		v->resent[i] |= fresh;
		if (defer) {
			if (!v->deferred[i])
				v->defer_ns[i] = now;
			v->deferred[i] |= fresh;
		}
	}
	return resend;
}

/*
 * The guest cleared @bits of LEAF(@idx), under ctx->shadow_lock in the same
 * section: a new interrupt of those bits must not inherit their marks.
 * Only where the second signal is delayed; elsewhere the next write prunes
 * the marks as before.
 */
void nv_vgpu_intr_view_leaf_cleared_locked(struct nv_vgpu_bar_emul_ctx *ctx,
					   u32 idx, u32 bits)
{
	struct nv_vgpu_intr_view *v = ctx ? READ_ONCE(ctx->intr_view) : NULL;

	if (!v || idx >= INTR_LEAVES ||
	    (!v->deferred[idx] && !intr_view_resend_delay_ns(v->vgpu)))
		return;
	v->resent[idx] &= ~bits;
	v->deferred[idx] &= ~bits;
}

/*
 * Deferred bits at @now: true if one is still pending and enabled past its
 * deadline (those are then no longer deferred). A deferred bit that is
 * masked now is unmarked, so that the write which enables it again signals
 * it. *@next: the earliest deadline still to come, 0 for none.
 */
static bool intr_view_due_locked(struct nv_vgpu_intr_view *v, const u8 *regs,
				 u64 now, u64 delay, u64 *next)
{
	u32 top_en = *(const u32 *)(regs + INTR_TOP_EN);
	bool resend = false;
	u32 i;

	*next = 0;
	for (i = 0; i < INTR_LEAVES; i++) {
		u32 leaf = *(const u32 *)(regs + INTR_LEAF(i));
		u32 en = (top_en & BIT(i / 2u)) ?
			 *(const u32 *)(regs + INTR_LEAF_EN(i)) : 0;
		u32 masked;

		v->resent[i] &= leaf;
		v->deferred[i] &= leaf;
		masked = v->deferred[i] & ~en;
		v->resent[i] &= ~masked;
		v->deferred[i] &= ~masked;
		if (!v->deferred[i])
			continue;
		if (now - v->defer_ns[i] >= delay) {
			resend = true;
			v->deferred[i] = 0;
		} else if (!*next || v->defer_ns[i] + delay < *next) {
			*next = v->defer_ns[i] + delay;
		}
	}
	return resend;
}

static enum hrtimer_restart intr_view_resend_fn(struct hrtimer *t)
{
	struct nv_vgpu_intr_view *v =
		container_of(t, struct nv_vgpu_intr_view, resend_timer);
	struct nv_vgpu_device *vgpu = v->vgpu;
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	unsigned long flags;
	bool resend;
	u64 next;

	/*
	 * v->armed_ns stays set until here, so a write meanwhile does not
	 * start the timer again unless its deadline is earlier; the next
	 * deadline is armed explicitly.
	 */
	spin_lock_irqsave(&ctx->shadow_lock, flags);
	resend = intr_view_due_locked(v, intr_view_shadow(ctx), ktime_get_ns(),
				      intr_view_resend_delay_ns(vgpu), &next);
	v->armed_ns = next;
	if (next)
		hrtimer_start(t, ns_to_ktime(next), HRTIMER_MODE_ABS_SOFT);
	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	if (resend && vgpu->gsp_comm_ctx)
		gsp_emu_inject_completion_interrupt(vgpu->gsp_comm_ctx, 0);
	return HRTIMER_NORESTART;
}

static void nv_vgpu_intr_view_write(gpa_t gpa, const u8 *data, int bytes,
				    struct kvm_page_track_notifier_node *node)
{
	struct nv_vgpu_intr_view *v =
		container_of(node, struct nv_vgpu_intr_view, node);
	struct nv_vgpu_device *vgpu = v->vgpu;
	struct nv_vgpu_bar_emul_ctx *ctx = vgpu->bar_emul_ctx;
	u64 off = NV_VGPU_INTR_VIEW_OFFSET + offset_in_page(gpa);
	u64 delay = intr_view_resend_delay_ns(vgpu);
	unsigned long flags;
	bool resend;
	u64 val = 0, now;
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
	now = ktime_get_ns();
	resend = intr_view_resend_locked(v, intr_view_shadow(ctx), delay != 0,
					 now);
	/*
	 * An armed timer arms itself again for later deadlines; move it
	 * earlier if this one comes first (the delay can change at run time).
	 */
	if (resend && delay && (!v->armed_ns || now + delay < v->armed_ns)) {
		v->armed_ns = now + delay;
		hrtimer_start(&v->resend_timer, ns_to_ktime(v->armed_ns),
			      HRTIMER_MODE_ABS_SOFT);
	}
	spin_unlock_irqrestore(&ctx->shadow_lock, flags);
	if (resend && !delay && vgpu->gsp_comm_ctx)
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
	hrtimer_setup(&v->resend_timer, intr_view_resend_fn, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_SOFT);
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
	/* No write can arm it any more. */
	hrtimer_cancel(&v->resend_timer);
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
void nv_vgpu_intr_view_leaf_cleared_locked(struct nv_vgpu_bar_emul_ctx *ctx,
					   u32 idx, u32 bits)
{
}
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
