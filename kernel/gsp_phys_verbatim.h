/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GSP_PHYS_VERBATIM_H_
#define _GSP_PHYS_VERBATIM_H_

#include <linux/time64.h>
#include <linux/types.h>

struct nv_vgpu_device;
struct sema_channel_desc;

/*
 * M0.1 Verbatim-Replay Engine: runs qualifying guest GR0 channels verbatim on
 * dedicated USER-privilege host GR0 lanes backed by a 128 TiB mirrored VAS.
 * All behavior is gated behind gsp_phys_verbatim_gl (default 0 = OFF).
 */
extern uint gsp_phys_verbatim_gl;
extern uint gsp_phys_verbatim_ce;
extern uint gsp_phys_verbatim_cuda;
extern bool gsp_sema_verbatim_fast_poll;

/* Fast lockless/leaf-locked queries (safe from any context). */
bool gsp_phys_verbatim_active(void);
bool gsp_phys_verbatim_thread_running(void);
bool gsp_phys_verbatim_has_inflight(struct nv_vgpu_device *vgpu);
bool gsp_phys_poll_yield_wanted(const struct nv_vgpu_device *vgpu);
void gsp_phys_poll_resched(bool wanted);
bool gsp_phys_verbatim_busy_ms(struct nv_vgpu_device *vgpu, u32 window_ms);
bool gsp_phys_verbatim_busy(struct nv_vgpu_device *vgpu);
int gsp_phys_verbatim_read_chan_va(struct nv_vgpu_device *vgpu, u32 h_channel,
				   u64 va, void *buf, u32 len);
/*
 * Return the BAR1 USERD block a verbatim lane latched for a guest channel
 * (lockless: lane fields are published under verbatim_lock and read with
 * READ_ONCE + a read barrier; a lane being torn down returns false). Safe
 * from the service thread while svc.chan_lock is held.
 */
bool gsp_phys_verbatim_userd_lookup(struct nv_vgpu_device *vgpu,
				    u32 h_channel, u64 *pa, u32 *as);
bool gsp_phys_verbatim_fb_userd_owned(struct nv_vgpu_device *vgpu,
				      u32 h_client, u32 h_channel, u64 fb_off);
/*
 * Translate a channel's declared FBMEM USERD page through a promoted lane's
 * learned BAR1 window when no lane is latched for the channel itself.  The
 * guest RM maps one USERD page into BAR1 for a whole channel family (the
 * direct-GL GR owner plus its CE siblings share the declared 4K page), and
 * the client writes GP_GET/GP_PUT through that alias rather than the wire
 * page.  The lane supplies the page translation; the requesting channel's
 * own 512-byte alloc slot is preserved.  Lockless like the lookup above.
 */
bool gsp_phys_verbatim_userd_alias_lookup(struct nv_vgpu_device *vgpu,
					  u32 h_client, u32 h_vaspace,
					  u32 h_channel, u64 wire_pa,
					  u64 *pa, u32 *as, u32 *owner);

bool gsp_phys_verbatim_chan_exempt(struct nv_vgpu_device *vgpu,
				   u32 h_client, u32 h_object);
bool gsp_phys_verbatim_gpa_owned(struct nv_vgpu_device *vgpu, u64 gpa);
bool gsp_phys_verbatim_page_owned(struct nv_vgpu_device *vgpu, u64 pa, u32 ap);

/* Guest RM lifecycle hooks (called on gsp_emu_%u thread, zero locks held). */
void gsp_phys_verbatim_vas_note(struct nv_vgpu_device *vgpu, u32 h_client,
				u32 h_vaspace, u64 pdb_pa, u32 num_entries,
				bool vidmem);
void gsp_phys_verbatim_vas_unset(struct nv_vgpu_device *vgpu, u32 h_client,
				 u32 h_vaspace);
void gsp_phys_verbatim_vas_alias(struct nv_vgpu_device *vgpu,
				 u32 h_dst_client, u32 h_dst_obj,
				 u32 h_src_client, u32 h_src_obj);
void gsp_phys_verbatim_vas_mark_wddm_paging(struct nv_vgpu_device *vgpu,
					    u32 h_client, u32 h_vaspace);
/* Returns true when the channel has a lane or is tracked as a candidate. */
bool gsp_phys_verbatim_on_chan_alloc(const struct sema_channel_desc *desc);
int gsp_phys_verbatim_pin_userd(struct nv_vgpu_device *vgpu, u64 userd_pa,
				u32 userd_as, u32 h_client, u32 h_object);
/* A software channel moved to this USERD: keep it out of GDDR6 for good. */
int gsp_phys_verbatim_pin_moved_userd(struct nv_vgpu_device *vgpu,
				      u64 userd_pa, u32 userd_as);
bool gsp_phys_verbatim_on_child_alloc(struct nv_vgpu_device *vgpu,
				      u32 h_client, u32 h_parent,
				      u32 h_object, u32 class_id,
				      const void *params, u32 params_size);
void gsp_phys_verbatim_on_free(struct nv_vgpu_device *vgpu, u32 h_root,
			       u32 h_obj_old);
/* A deferred NV2080_CTRL_CMD_FIFO_UPDATE_CHANNEL_INFO (REMOVE_API drops it). */
int gsp_phys_verbatim_note_chan_move(struct nv_vgpu_device *vgpu,
				     u32 h_api_client, u32 h_api,
				     u32 h_client, u32 h_channel,
				     u64 gpfifo_va, u32 gpfifo_entries,
				     u64 userd_pa, u32 userd_as);
void gsp_phys_verbatim_drop_chan_move(struct nv_vgpu_device *vgpu,
				      u32 h_api_client, u32 h_api);

/* Synchronous guest MMU_INVALIDATE hook (called before clearing TRIGGER). */
void gsp_phys_verbatim_on_mmu_invalidate(struct nv_vgpu_device *vgpu,
					 u64 pdb_gpa, bool pdb_sys,
					 bool all_pdb);
/* Mark guest page tables potentially modified (UFLUSH / UVM CE vidmem write). */
void gsp_phys_verbatim_note_pte_dirty(void);
/* All earlier guest page table writes are complete; none follow this event. */
void gsp_phys_verbatim_note_pte_flushed(void);
/*
 * Sync all active host VASes for @vgpu if guest page tables changed (WDDM
 * paging fence). -EAGAIN when a guest page table could not be read: the
 * mapping may be stale, so the fence must not be released yet.
 */
int gsp_phys_verbatim_sync_all_vas(struct nv_vgpu_device *vgpu);
/*
 * Walk the VA spaces a Linux guest MMU invalidate left to their next
 * submission, so page ownership matches the guest's tables again; with
 * @quiet_us only once none was left for that long or the last settle is
 * GSP_VERB_SETTLE_MAX_NS old; otherwise retried for GSP_VERB_SETTLE_WAIT_US.
 * True when none is left. Not with verbatim_lock or a mirror_lock held.
 */
#define GSP_VERB_SETTLE_MAX_NS (100ULL * NSEC_PER_MSEC)
#define GSP_VERB_SETTLE_WAIT_US 20000u
/*
 * A VA space that submitted within this long is streaming: its next
 * pre-submit walk is due soon anyway, so a guest invalidate walks it at once
 * rather than leave the semaphore service a walk on its completion path.
 */
#define GSP_VERB_DEFER_QUIET_NS (50ULL * NSEC_PER_MSEC)
bool gsp_phys_verbatim_settle_skipped(struct nv_vgpu_device *vgpu,
				      u32 quiet_us);
/* A Linux guest MMU invalidate left a VA space to its next walk. */
bool gsp_phys_verbatim_skip_pending(struct nv_vgpu_device *vgpu);
bool gsp_phys_verbatim_pte_skip_on(const struct nv_vgpu_device *vgpu);

/* Pump tick (called on gsp-sema-svc thread) & optional doorbell counter. */
bool gsp_phys_verbatim_tick(struct nv_vgpu_device *vgpu, u32 h_client,
			    u32 h_channel);
bool gsp_phys_verbatim_tick_all(struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_doorbell_note(struct nv_vgpu_device *vgpu, u32 token);
/* Retry failed promotions and report faulted lanes (RTX A4000). */
void gsp_phys_verbatim_service_pending(void);

/* Module load and unload: the page-ownership table. */
int gsp_phys_verbatim_mod_init(void);
void gsp_phys_verbatim_mod_exit(void);

/* Teardown hooks (mdev close/remove before BAR cleanup, and physical release). */
void gsp_phys_verbatim_dma_unmap(struct nv_vgpu_device *vgpu, u64 iova,
				 u64 length);
void gsp_phys_verbatim_vgpu_stop(struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_vgpu_cleanup(struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_quiesce_all(void);
void gsp_phys_verbatim_wake_nonstall(void);

/*
 * Physical host GDDR6 VRAM coherence hooks (for gsp_phys_gddr6_vram=1):
 * - fb_needs_sysmem*: fast lockless check if any 64 KiB block in [fb_off, +len)
 *   is currently resident in GDDR6 (or needs a BAR1 pin / epoch refresh).
 * - fb_require_sysmem*: quiesce GPU, demote GDDR6 blocks back to bars[1].vaddr,
 *   flip host VAS PTEs to SYSMEM, and optionally pin against re-promotion.
 *   Returns an error when a block stays in GDDR6 (its copy back failed).
 * - fb_access / fb_fill: read, write or fill guest vidmem through the shadow
 *   while promotion of the range is held off; 0 only if every byte was done.
 *   A copy back under a running batch could lose its writes, so while a
 *   batch may still use the range fb_access reads or writes each block where
 *   it lives (GDDR6 through the migration copy engine) and fb_fill returns
 *   -EBUSY.
 * - fb_zero_if_gddr6: fast CE fill=0 directly in GDDR6 without demoting.
 * - fb_unpin_bar1_before: clear BAR1 pins stamped before @epoch after bar1_mmu
 *   zaps all BAR1 VMAs (MMU_INVALIDATE).
 */
bool gsp_phys_verbatim_fb_needs_sysmem(struct nv_vgpu_device *vgpu, u64 fb_off,
				       size_t len, bool pin_bar1);
bool gsp_phys_verbatim_fb_all_gddr6(struct nv_vgpu_device *vgpu, u64 fb_off,
				    size_t len);
bool gsp_phys_verbatim_fb_needs_sysmem_epoch(struct nv_vgpu_device *vgpu,
					     u64 fb_off, size_t len,
					     bool pin_bar1, u64 bar1_epoch);
int gsp_phys_verbatim_fb_require_sysmem(struct nv_vgpu_device *vgpu,
					u64 fb_off, size_t len, bool pin_bar1);
int gsp_phys_verbatim_fb_require_sysmem_epoch(struct nv_vgpu_device *vgpu,
					      u64 fb_off, size_t len,
					      bool pin_bar1, u64 bar1_epoch);
int gsp_phys_verbatim_fb_access(struct nv_vgpu_device *vgpu, u64 fb_off,
				void *buf, size_t len, bool write);
int gsp_phys_verbatim_fb_access_now(struct nv_vgpu_device *vgpu, u64 fb_off,
				    void *buf, size_t len, bool write);
int gsp_phys_verbatim_fb_read_live(struct nv_vgpu_device *vgpu, u64 fb_off,
				   void *buf, size_t len);
int gsp_phys_verbatim_fb_read_shadow(struct nv_vgpu_device *vgpu, u64 fb_off,
				     void *buf, size_t len);
int gsp_phys_verbatim_fb_fill(struct nv_vgpu_device *vgpu, u64 fb_off,
			      size_t len, const u8 *pat, size_t pat_len);
int gsp_phys_verbatim_fb_hold_shadow(struct nv_vgpu_device *vgpu, u64 fb_off,
				     size_t len);
int gsp_phys_verbatim_fb_fill_in_place(struct nv_vgpu_device *vgpu,
				       u64 fb_off, size_t len, const u8 *pat,
				       size_t pat_len);
void gsp_phys_verbatim_fb_release_shadow(void);
bool gsp_phys_verbatim_fb_sysmem_pinned(struct nv_vgpu_device *vgpu,
					u64 fb_off, size_t len);
int gsp_phys_verbatim_fb_pin_sysmem(struct nv_vgpu_device *vgpu, u64 fb_off,
				    size_t len);
bool gsp_phys_verbatim_fb_zero_if_gddr6(struct nv_vgpu_device *vgpu,
					u64 fb_off, size_t len, bool *shadow);
bool gsp_phys_verbatim_fb_has_bar1_pins(const struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_fb_unpin_bar1_before(struct nv_vgpu_device *vgpu,
					    u64 epoch);
#ifdef CONFIG_VFIO_VGSP_EXP_HOST_VIDEO
void gsp_phys_verbatim_fb_ensure_state(struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_fb_pin_bar1_atomic(struct nv_vgpu_device *vgpu,
					  u64 fb_off, size_t len);
void gsp_phys_verbatim_host_retry(struct nv_vgpu_device *vgpu);
void gsp_phys_verbatim_host_retry_blk(struct nv_vgpu_device *vgpu, u64 fb_off);
void gsp_phys_verbatim_fb_pin_bar1_atomic_nq(struct nv_vgpu_device *vgpu,
					     u64 fb_off, size_t len);
bool gsp_phys_verbatim_fb_any_gddr6(struct nv_vgpu_device *vgpu, u64 fb_off,
				    size_t len);
#else
static inline void gsp_phys_verbatim_host_retry(struct nv_vgpu_device *vgpu)
{
}

static inline void gsp_phys_verbatim_host_retry_blk(struct nv_vgpu_device *vgpu,
						    u64 fb_off)
{
}
#endif

#endif /* _GSP_PHYS_VERBATIM_H_ */
