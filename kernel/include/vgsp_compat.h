/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VGSP_COMPAT_H_
#define _VGSP_COMPAT_H_

#include <linux/version.h>
#include <linux/slab.h>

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

/* KVM write tracking of guest pages: x86 with external users, 6.6+. */
#if defined(CONFIG_X86) && defined(CONFIG_KVM_EXTERNAL_WRITE_TRACKING) && \
	LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
#define VGSP_HAVE_KVM_WRITE_TRACK 1
#endif

/* Older kernels have no kzalloc_obj(); this form needs the GFP flags. */
#ifndef kzalloc_obj
#define kzalloc_obj(P, GFP) kzalloc(sizeof(P), GFP)
#endif

#endif /* _VGSP_COMPAT_H_ */
