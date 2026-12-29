/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2026 Open-IOV contributors */
/*
 * GPU clock policy: one generic core and one floor adapter per platform.
 *
 * The core boosts the GPU after bring-up (PERF_BOOST, every board), may hold
 * a GPC clock floor through the board's adapter, and may let both follow
 * the guest load: release them after an idle time without guest
 * submissions and take them again at the next submission.
 *
 * Adapters:
 *   NONE        boost only (boards without a floor adapter).
 *   LOCKED_MIN  the locked-clocks minimum of PERF_LIMITS_SET_STATUS_V2, as
 *               `nvidia-smi -lgc` sends it (all discrete GPUs: TU104,
 *               GA10x, AD10x, GB202).
 *   RANGE_LOCK  the GB10B GPC clock lock (min and max).
 *
 * By default every discrete GPU holds a GPC clock floor with the boot boost:
 * either a board's explicit table value (1920 MHz on the RTX A4000) or
 * VGSP_CLK_FLOOR_AUTO (the physical card's own VBIOS P0 maximum VF frequency
 * via PERF_LIMIT_INPUT_PSTATE P0 POINT_MAX), while GSP-RM still enforces all
 * power and thermal caps. Following the load is opt-in (gsp_phys_clk_idle_ms)
 * on every board until it has passed the Windows qualification. Kept free of
 * kernel headers so tests/unit/clk_policy_test.c checks the same code.
 */
#ifndef VGSP_CLK_H
#define VGSP_CLK_H

#define VGSP_CLK_IDLE_MS_MAX 600000u
#define VGSP_CLK_FLOOR_MHZ_MAX 5000u
#define VGSP_CLK_FLOOR_AUTO 0xffffffffu

/*
 * Convert between public GRAPHICS clock (1x MHz/kHz) and internal clock domain
 * kHz using CLK_GET_PUBLIC_DOMAIN_INFO_V2 freqAdjPct (100 for 1x GPCCLK, 50
 * for 2x GPC2CLK). Falls back to 100 when @freq_adj_pct is 0.
 */
static inline u32 vgsp_clk_mhz_to_raw_khz(u32 mhz, u32 freq_adj_pct)
{
	u32 adj = freq_adj_pct ? freq_adj_pct : 100u;

#ifdef __KERNEL__
	return (u32)div_u64((u64)mhz * 100000ULL, adj);
#else
	return (u32)(((u64)mhz * 100000ULL) / adj);
#endif
}

static inline u32 vgsp_clk_raw_khz_to_pub(u32 raw_khz, u32 freq_adj_pct)
{
	u32 adj = freq_adj_pct ? freq_adj_pct : 100u;

#ifdef __KERNEL__
	return (u32)div_u64((u64)raw_khz * adj, 100u);
#else
	return (u32)(((u64)raw_khz * adj) / 100ULL);
#endif
}

enum vgsp_clk_floor_kind {
	VGSP_CLK_FLOOR_NONE = 0,
	VGSP_CLK_FLOOR_LOCKED_MIN,
	VGSP_CLK_FLOOR_RANGE_LOCK,
};

/* What the policy needs to know about the board. */
struct vgsp_clk_board {
	bool gb10b;
	bool locked_min_ok;	/* discrete GPU (non-GB10B) */
	u32 board_floor_mhz;	/* explicit board override MHz, 0 = auto P0 max */
	u32 range_min_mhz;	/* GB10B lock, 0 = none */
	u32 range_max_mhz;
};

struct vgsp_clk_policy {
	enum vgsp_clk_floor_kind kind;
	u32 floor_mhz;		/* 0 = none, VGSP_CLK_FLOOR_AUTO = P0 max */
	u32 idle_ms;		/* follow the load after this idle time, 0 = hold */
};

/*
 * @floor_param: gsp_phys_gpc_min_mhz (LOCKED_MIN boards; -1 = board value or
 * VGSP_CLK_FLOOR_AUTO; 0 = disabled; >0 = explicit MHz).
 * @idle_param: gsp_phys_clk_idle_ms (-1 = default: hold; 3000 is the measured
 * value to follow the load with on the RTX A4000).
 */
static inline struct vgsp_clk_policy
vgsp_clk_policy(const struct vgsp_clk_board *b, int floor_param,
		int idle_param)
{
	struct vgsp_clk_policy p = { VGSP_CLK_FLOOR_NONE, 0u, 0u };

	if (b->gb10b) {
		p.kind = VGSP_CLK_FLOOR_RANGE_LOCK;
		if (b->range_min_mhz && b->range_max_mhz >= b->range_min_mhz)
			p.floor_mhz = b->range_min_mhz;
	} else if (b->locked_min_ok) {
		p.kind = VGSP_CLK_FLOOR_LOCKED_MIN;
		if (floor_param < 0)
			p.floor_mhz = b->board_floor_mhz ?
				      b->board_floor_mhz : VGSP_CLK_FLOOR_AUTO;
		else if ((u32)floor_param > VGSP_CLK_FLOOR_MHZ_MAX)
			p.floor_mhz = VGSP_CLK_FLOOR_MHZ_MAX;
		else
			p.floor_mhz = (u32)floor_param;
	}
	if (idle_param >= 0)
		p.idle_ms = (u32)idle_param > VGSP_CLK_IDLE_MS_MAX ?
			    VGSP_CLK_IDLE_MS_MAX : (u32)idle_param;
	return p;
}

/*
 * How GSP-RM answered a clock request. The RM control call returns -EIO
 * with the server status for a refusal; any other error means no answer,
 * and the request may or may not have been applied.
 */
enum vgsp_clk_answer {
	VGSP_CLK_ANS_OK,
	VGSP_CLK_ANS_REFUSED,
	VGSP_CLK_ANS_NONE,
};

static inline enum vgsp_clk_answer vgsp_clk_answer(int ret, u32 status)
{
	if (!ret)
		return VGSP_CLK_ANS_OK;
	if (ret == -EIO && status)
		return VGSP_CLK_ANS_REFUSED;
	return VGSP_CLK_ANS_NONE;
}

/*
 * The boost APIs that may be held (bit @api: 2 = PERF_BOOST_SET_2X, 3 =
 * PERF_BOOST_SET_3X): after a set of @api answered @a, a boost set or
 * without an answer may be held; a refused one is not.
 */
static inline u32 vgsp_clk_boost_set_mask(u32 mask, u32 api,
					  enum vgsp_clk_answer a)
{
	return a == VGSP_CLK_ANS_REFUSED ? mask : mask | (1u << api);
}

/* The worse of two answers of the steps of one request: none, refused, ok. */
static inline enum vgsp_clk_answer vgsp_clk_answer_worse(enum vgsp_clk_answer a,
							 enum vgsp_clk_answer b)
{
	return a > b ? a : b;
}

#define VGSP_CLK_CLEAR_REFUSALS_MAX 3u

/*
 * Whether a record survives a clear answered @a. No answer keeps it. A
 * refusal ends a request that was only maybe applied, but does not show
 * that a confirmed one is inactive: that one is sent again, until
 * *@refusals counts VGSP_CLK_CLEAR_REFUSALS_MAX refusals, then given up.
 */
static inline bool vgsp_clk_clear_keeps(enum vgsp_clk_answer a,
					bool confirmed, u32 *refusals)
{
	if (a == VGSP_CLK_ANS_OK)
		return false;
	if (a == VGSP_CLK_ANS_NONE)
		return true;
	if (!confirmed)
		return false;
	return ++*refusals < VGSP_CLK_CLEAR_REFUSALS_MAX;
}

/* After a clear of @api answered @a; @sure: the APIs set with a clean answer. */
static inline u32 vgsp_clk_boost_clear_mask(u32 mask, u32 sure, u32 api,
					    enum vgsp_clk_answer a,
					    u32 *refusals)
{
	if (vgsp_clk_clear_keeps(a, sure & (1u << api), refusals))
		return mask;
	return mask & ~(1u << api);
}

/* State of the load following, kept by the core's worker. */
struct vgsp_clk_follow {
	bool up;	/* boost and floor are meant to be held */
	bool settled;	/* every set or clear since got a clean answer */
};

enum vgsp_clk_step {
	VGSP_CLK_STEP_NONE,	/* guest work, all held: nothing to send */
	VGSP_CLK_STEP_HOLD,	/* guest work: set boost and floor */
	VGSP_CLK_STEP_RELEASE,	/* idle: clear floor and boost */
	VGSP_CLK_STEP_IDLE,	/* idle and released: nothing to send */
};

/*
 * @active: guest work was submitted within the idle time. @held: boost and
 * floor (where the policy has one) are recorded as held.
 */
static inline enum vgsp_clk_step
vgsp_clk_follow_step(const struct vgsp_clk_follow *f, bool active, bool held)
{
	if (active)
		return !f->settled || !held ? VGSP_CLK_STEP_HOLD :
					      VGSP_CLK_STEP_NONE;
	return f->up ? VGSP_CLK_STEP_RELEASE : VGSP_CLK_STEP_IDLE;
}

/*
 * After @step ran: @ret is 0 when every set or clear got a clean answer,
 * @held as for vgsp_clk_follow_step(), now. An unclean answer may or may
 * not have been applied, so the step is sent again. Returns true when the
 * step is to be sent again in a second.
 */
static inline bool vgsp_clk_follow_done(struct vgsp_clk_follow *f,
					enum vgsp_clk_step step, int ret,
					bool held)
{
	switch (step) {
	case VGSP_CLK_STEP_HOLD:
		f->settled = !ret && held;
		f->up = true;
		return !f->settled;
	case VGSP_CLK_STEP_NONE:
		f->up = true;
		return false;
	case VGSP_CLK_STEP_RELEASE:
		f->settled = !ret;
		if (ret)
			return true;
		f->up = false;
		return false;
	default:
		return false;
	}
}

#endif /* VGSP_CLK_H */
