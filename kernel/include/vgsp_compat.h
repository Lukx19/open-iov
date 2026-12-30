/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VGSP_COMPAT_H_
#define _VGSP_COMPAT_H_

#include <linux/fs.h>
#include <linux/vfio.h>
#include <linux/version.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 12, 0)
#include <linux/unaligned.h>
#include <linux/hex.h>
#ifndef no_llseek
#define no_llseek NULL
#endif
#else
#include <asm/unaligned.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 15, 0)
#ifndef timer_delete_sync
#define timer_delete_sync(t) del_timer_sync(t)
#endif
#endif

/* kzalloc_obj() arrived in 7.0; vgsp always passes the GFP flags. */
#include <linux/slab.h>
#ifndef kzalloc_obj
#define kzalloc_obj(P, gfp) kzalloc(sizeof(P), (gfp))
#endif

/* hrtimer_setup() arrived in 6.13 and is backported to EL10 6.12 kernels. */
#include <linux/hrtimer.h>
#ifndef VGSP_HAVE_HRTIMER_SETUP
static inline void hrtimer_setup(struct hrtimer *timer,
				 enum hrtimer_restart (*function)(struct hrtimer *),
				 clockid_t clock_id, enum hrtimer_mode mode)
{
	hrtimer_init(timer, clock_id, mode);
	timer->function = function;
}
#endif

/* KVM write tracking of guest pages: x86 with external users, 6.6+. */
#if defined(CONFIG_X86) && defined(CONFIG_KVM_EXTERNAL_WRITE_TRACKING) && \
	LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
#define VGSP_HAVE_KVM_WRITE_TRACK 1
#endif

#ifdef VGSP_HAVE_ZAP_SPECIAL_VMA_RANGE
#define vgsp_zap_vma_ptes(vma, addr, size) \
	zap_special_vma_range((vma), (addr), (size))
#else
#define vgsp_zap_vma_ptes(vma, addr, size) zap_vma_ptes((vma), (addr), (size))
#endif

struct kvm;

static inline struct kvm *vgsp_vfio_dev_kvm(const struct vfio_device *vdev)
{
#ifdef VGSP_HAVE_VFIO_KVM_FILE
	return vdev->kvm ? (struct kvm *)vdev->kvm->private_data : NULL;
#else
	return vdev->kvm;
#endif
}

#endif /* _VGSP_COMPAT_H_ */
