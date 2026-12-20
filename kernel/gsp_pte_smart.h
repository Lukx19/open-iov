/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Decisions of gsp_phys_verb_pte_smart, the skip of the page table walk
 * before a submission (gsp_phys_verbatim.c). They use no kernel interface,
 * so tests/unit/pte_smart_test.c builds them in userspace.
 */
#ifndef GSP_PTE_SMART_H
#define GSP_PTE_SMART_H

/* A userspace includer provides u32, u64 and bool first. */
#ifdef __KERNEL__
#include <linux/types.h>
#endif

enum verbatim_pte_smart_mode {
	VERBATIM_PTE_SMART_OFF = 0,	/* always walk */
	VERBATIM_PTE_SMART_SKIP = 1,	/* skip a walk no event asked for */
	VERBATIM_PTE_SMART_AUDIT = 2,	/* walk, report what 1 would miss */
};

enum verbatim_pte_walk {
	VERBATIM_PTE_WALK,		/* walk the page tables */
	VERBATIM_PTE_WALK_SKIP,		/* the mirror is current */
	VERBATIM_PTE_WALK_AUDIT,	/* walk, then audit the skip */
};

enum verbatim_pte_audit {
	VERBATIM_PTE_AUDIT_NONE,	/* the walk failed: proves nothing */
	VERBATIM_PTE_AUDIT_HIT,		/* the skip would have been right */
	VERBATIM_PTE_AUDIT_MISS,	/* the skip would miss a change */
};

/* A skip needs a walk less than this long ago. */
#define VERBATIM_PTE_SMART_MAX_AGE_NS	100000000ULL

struct verbatim_pte_smart_in {
	int mode;		/* verbatim_pte_smart_mode() */
	bool synced;		/* a walk has run before */
	bool inval;		/* a TLB invalidate is forced or pending */
	u64 synced_gen;		/* change counter at the last walk */
	u64 gen;		/* change counter now */
	u64 since_sync_ns;	/* time since the last walk ended */
	u64 last_sync_start_ns;	/* start of the last walk */
	u64 dirty_ns;		/* last announced change, 0 = none */
	u64 settle_ns;		/* gsp_phys_verb_pte_settle_ms */
};

/*
 * Mode for the module parameter value @param. Boards with
 * VGSP_CAP_PERF_DEFAULTS (@tuned) know modes 1 and 2, any other value is 0.
 * Elsewhere every positive value is 1, as before mode 2 existed: there,
 * GB10B included, 2 still skips and settles.
 */
static inline int verbatim_pte_smart_mode(int param, bool tuned)
{
	if (tuned)
		return param == VERBATIM_PTE_SMART_SKIP ||
		       param == VERBATIM_PTE_SMART_AUDIT ?
		       param : VERBATIM_PTE_SMART_OFF;
	return param > 0 ? VERBATIM_PTE_SMART_SKIP : VERBATIM_PTE_SMART_OFF;
}

/*
 * No change announced since the last walk, and the last announced change
 * was at least the settle time before that walk started.
 */
static inline bool verbatim_pte_quiet(const struct verbatim_pte_smart_in *in)
{
	if (in->synced_gen != in->gen)
		return false;
	return !in->dirty_ns ||
	       in->last_sync_start_ns >= in->dirty_ns + in->settle_ns;
}

/* GB10B: the walk may reuse PD0 snapshots that are not all 2 MiB leaves. */
static inline bool verbatim_pte_settled(const struct verbatim_pte_smart_in *in)
{
	return in->mode != VERBATIM_PTE_SMART_OFF && !in->inval &&
	       in->synced && verbatim_pte_quiet(in);
}

/*
 * GB10B: the PD0 snapshot of @snap_pa may replace reading the PD0 at
 * @pd0_pa, if its bytes also still match. Snapshots of only 2 MiB leaves
 * do not need a settled walk.
 */
static inline bool verbatim_snap_fits(bool valid, bool all_huge_2m,
				      bool settled, u64 snap_pa, u64 pd0_pa)
{
	return valid && (all_huge_2m || settled) && snap_pa == pd0_pa;
}

/* Other chips: walk, skip or audit before a submission. */
static inline enum verbatim_pte_walk
verbatim_pte_walk_decide(const struct verbatim_pte_smart_in *in)
{
	if (in->mode == VERBATIM_PTE_SMART_OFF || in->inval || !in->synced ||
	    in->since_sync_ns >= VERBATIM_PTE_SMART_MAX_AGE_NS ||
	    !verbatim_pte_quiet(in))
		return VERBATIM_PTE_WALK;
	if (in->mode == VERBATIM_PTE_SMART_AUDIT)
		return VERBATIM_PTE_WALK_AUDIT;
	return VERBATIM_PTE_WALK_SKIP;
}

/*
 * Mode 2: the walk that mode 1 would have skipped returned @ret and added,
 * changed or removed @changed windows.
 */
static inline enum verbatim_pte_audit verbatim_pte_audit(int ret, u32 changed)
{
	if (ret)
		return VERBATIM_PTE_AUDIT_NONE;
	return changed ? VERBATIM_PTE_AUDIT_MISS : VERBATIM_PTE_AUDIT_HIT;
}

#endif /* GSP_PTE_SMART_H */
