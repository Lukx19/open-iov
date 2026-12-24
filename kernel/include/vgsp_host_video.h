/* SPDX-License-Identifier: GPL-2.0 */
/*
 * vgsp_host_video.h - Host video output & bare-metal nvidia.ko support on a
 *                     virtual vGSP PCI device.
 *
 * Built in by default (CONFIG_VFIO_VGSP_HOST_VIDEO=y, Makefile:
 * VGSP_HOST_VIDEO=1); runtime opt-in via module param vgsp_host_video=1
 * (legacy alias vgsp_exp_host_video=1 preserved for compatibility).
 *
 * When compiled out (VGSP_HOST_VIDEO=0), every entry point below compiles to
 * a trivial constant/no-op inline.
 */

#ifndef _VGSP_HOST_VIDEO_H_
#define _VGSP_HOST_VIDEO_H_

#include <linux/types.h>
#include <linux/pci.h>
#include "nvidia-vgpu-vfio.h"

struct gsp_emu_context;
struct page;

#if defined(CONFIG_VFIO_VGSP_HOST_VIDEO) || defined(CONFIG_VFIO_VGSP_EXP_HOST_VIDEO)

bool vgsp_host_video_enabled(void);
static inline bool vgsp_exp_host_video_enabled(void)
{
	return vgsp_host_video_enabled();
}
bool vgsp_host_disp_passthrough_enabled(void);

static inline bool vgsp_is_host_client(const struct nv_vgpu_device *vgpu)
{
	return vgpu && vgpu->is_host_client;
}

/* Direct host physical RAM accessor (replaces vfio_dma_rw for host client). */
int vgsp_host_mem_rw(u64 pa, void *buf, size_t len, bool write);
int vgsp_host_iova_to_hpa(u64 iova, u64 *hpa_out, struct page **page_out);

/* Borrow/release the active host vGPU client for gsp-sema-svc polling. */
struct nv_vgpu_device *vgsp_host_vgpu_try_get(void);
void vgsp_host_vgpu_put(struct nv_vgpu_device *vgpu);

/* Sync virtual BAR2 (PCI BAR3) mapped VIDMEM pages into bars[1].vaddr. */
void vgsp_host_sync_bar2_to_fb(struct nv_vgpu_device *vgpu);
/* Same, callable while verbatim_lock is already held (atomic pin, no demote). */
void vgsp_host_sync_bar2_to_fb_nolock(struct nv_vgpu_device *vgpu);
/* Rate-limited background BAR2 sync for tight polling loops (e.g. gsp-sema-svc). */
void vgsp_host_sync_bar2_to_fb_periodic(struct nv_vgpu_device *vgpu);

/* Mirror host NV_PDISP instance memory (with FB ctxdma translation) to GDDR6. */
void vgsp_host_sync_disp_inst_mem(struct nv_vgpu_device *vgpu);
/* Rate-limited non-blocking inst_mem sync for tight polling loops. */
void vgsp_host_sync_disp_inst_mem_periodic(struct nv_vgpu_device *vgpu);

/* Poll physical NV_PDISP channel GET/notifiers and post WRITE_AWAKEN events. */
void vgsp_host_poll_disp_events(struct nv_vgpu_device *vgpu);

/* Poll physical NV_PDISP RM VBlank/AWAKEN status and raise MC_ENGINE_IDX_DISP. */
void vgsp_host_poll_vblank(struct nv_vgpu_device *vgpu);

/* True while the dedicated host-display polling kthread is active. */
bool vgsp_host_disp_thread_running(void);

/* True when h_object is a host-client physical display channel handle. */
bool vgsp_host_disp_owns_object(struct nv_vgpu_device *vgpu, u32 h_object);

/* Atomic-safe BAR1->VIDMEM contiguous resolver for host BAR1 ioremap redirect. */
bool nv_vgpu_bar1_resolve_vidmem_atomic(struct nv_vgpu_device *vgpu,
					u64 bar1_off, u64 size,
					u64 *fb_pa_out);

/* Atomic-safe single-page BAR1 resolver (VIDMEM or host SYSMEM) for mmap. */
bool nv_vgpu_bar1_resolve_page_atomic(struct nv_vgpu_device *vgpu,
				      u64 bar1_off, unsigned long *pfn_out);

/* Inject virtual PCI MSI into stock host nvidia.ko (irq_work hardirq-safe). */
void vgsp_host_inject_irq(struct nv_vgpu_device *vgpu);

/* Lifecycle: called from gsp_phys_gpu_claim() after READY, and before release. */
int vgsp_host_video_start(struct pci_dev *phys_pdev);
void vgsp_host_video_stop(void);

/* Host BAR1/BAR3 slice sizing helper for gsp_phys_probe() resource split. */
resource_size_t vgsp_host_video_bar1_reserve_len(struct pci_dev *phys_pdev);

/*
 * Physical display GSP-RM forwarding for host client:
 *   - Returns true when handled (reply already sent on host client status queue).
 *   - Returns false to fall back to the standard emulated path (fail-open).
 */
bool vgsp_host_disp_is_display_class(u32 class_id);
bool vgsp_host_disp_is_display_ctrl(u32 cmd);

bool vgsp_host_disp_forward_alloc(struct gsp_emu_context *ctx,
				  u32 h_client, u32 h_parent, u32 h_object,
				  u32 class_id, const u8 *params,
				  u32 params_size, u32 flags, u32 sequence);

bool vgsp_host_disp_forward_ctrl(struct gsp_emu_context *ctx,
				 u32 h_client, u32 h_object, u32 cmd,
				 u32 params_size, u32 flags,
				 u32 client_hdr_size, const u8 *req_params,
				 u32 sequence);

void vgsp_host_disp_free_client(struct nv_vgpu_device *vgpu, u32 h_client);
void vgsp_host_disp_free_object(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_object);
void vgsp_host_on_reset(struct nv_vgpu_device *vgpu);

#else /* !CONFIG_VFIO_VGSP_HOST_VIDEO */

static inline bool vgsp_host_video_enabled(void)
{
	return false;
}

static inline bool vgsp_exp_host_video_enabled(void)
{
	return false;
}

static inline bool vgsp_host_disp_passthrough_enabled(void)
{
	return false;
}

static inline bool vgsp_is_host_client(const struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
	return false;
}

static inline int vgsp_host_mem_rw(u64 pa, void *buf, size_t len, bool write)
{
	(void)pa;
	(void)buf;
	(void)len;
	(void)write;
	return -EOPNOTSUPP;
}

static inline int vgsp_host_iova_to_hpa(u64 iova, u64 *hpa_out,
					struct page **page_out)
{
	(void)iova;
	(void)hpa_out;
	(void)page_out;
	return -EOPNOTSUPP;
}

static inline struct nv_vgpu_device *vgsp_host_vgpu_try_get(void)
{
	return NULL;
}

static inline void vgsp_host_vgpu_put(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline void vgsp_host_sync_bar2_to_fb(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline void vgsp_host_sync_bar2_to_fb_nolock(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline void vgsp_host_sync_bar2_to_fb_periodic(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline void vgsp_host_sync_disp_inst_mem(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline void vgsp_host_sync_disp_inst_mem_periodic(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline void vgsp_host_poll_disp_events(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline void vgsp_host_poll_vblank(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline bool vgsp_host_disp_thread_running(void)
{
	return false;
}

static inline bool vgsp_host_disp_owns_object(struct nv_vgpu_device *vgpu,
					      u32 h_object)
{
	(void)vgpu;
	(void)h_object;
	return false;
}

static inline void vgsp_host_inject_irq(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

static inline int vgsp_host_video_start(struct pci_dev *phys_pdev)
{
	(void)phys_pdev;
	return 0;
}

static inline void vgsp_host_video_stop(void)
{
}

static inline resource_size_t
vgsp_host_video_bar1_reserve_len(struct pci_dev *phys_pdev)
{
	(void)phys_pdev;
	return 0;
}

static inline bool vgsp_host_disp_is_display_class(u32 class_id)
{
	(void)class_id;
	return false;
}

static inline bool vgsp_host_disp_is_display_ctrl(u32 cmd)
{
	(void)cmd;
	return false;
}

static inline bool vgsp_host_disp_forward_alloc(struct gsp_emu_context *ctx,
						u32 h_client, u32 h_parent,
						u32 h_object, u32 class_id,
						const u8 *params,
						u32 params_size, u32 flags,
						u32 sequence)
{
	(void)ctx;
	(void)h_client;
	(void)h_parent;
	(void)h_object;
	(void)class_id;
	(void)params;
	(void)params_size;
	(void)flags;
	(void)sequence;
	return false;
}

static inline bool vgsp_host_disp_forward_ctrl(struct gsp_emu_context *ctx,
					       u32 h_client, u32 h_object,
					       u32 cmd, u32 params_size,
					       u32 flags, u32 client_hdr_size,
					       const u8 *req_params,
					       u32 sequence)
{
	(void)ctx;
	(void)h_client;
	(void)h_object;
	(void)cmd;
	(void)params_size;
	(void)flags;
	(void)client_hdr_size;
	(void)req_params;
	(void)sequence;
	return false;
}

static inline void vgsp_host_disp_free_client(struct nv_vgpu_device *vgpu,
					      u32 h_client)
{
	(void)vgpu;
	(void)h_client;
}

static inline void vgsp_host_disp_free_object(struct nv_vgpu_device *vgpu,
					      u32 h_client, u32 h_object)
{
	(void)vgpu;
	(void)h_client;
	(void)h_object;
}

static inline void vgsp_host_on_reset(struct nv_vgpu_device *vgpu)
{
	(void)vgpu;
}

#endif /* CONFIG_VFIO_VGSP_EXP_HOST_VIDEO */

#endif /* _VGSP_HOST_VIDEO_H_ */
