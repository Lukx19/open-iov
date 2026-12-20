/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Method header decoding for the pushbuffers of the guest's scrub copy
 * channels (host class C46F and later). It uses no kernel interface, so
 * tests/unit/scrub_push_test.c builds it in userspace.
 */
#ifndef GSP_SCRUB_PUSH_H
#define GSP_SCRUB_PUSH_H

/* A userspace includer provides u32 and bool first. */
#ifdef __KERNEL__
#include <linux/types.h>
#endif

/* Canonical END_PB_SEGMENT, and the reserved bit 12 of a method header. */
#define SVC_SCRUB_END_PB_SEGMENT	0xe0000000u
#define SVC_SCRUB_HDR_RSVD		0x1000u

enum svc_scrub_hdr_kind {
	SVC_SCRUB_HDR_METHODS,	/* INC, NON_INC, ONE_INC or IMMD */
	SVC_SCRUB_HDR_PAD,	/* a zero word */
	SVC_SCRUB_HDR_END,	/* the canonical END_PB_SEGMENT */
	SVC_SCRUB_HDR_BAD,	/* not emulated: tertiary ops, other ends */
	SVC_SCRUB_HDR_TRUNC,	/* its data runs past the push */
};

struct svc_scrub_hdr {
	u32 op;		/* SEC_OP, bits 31:29 */
	u32 cnt;	/* data words; 1 for IMMD */
	u32 mthd;	/* byte offset of the first method */
	u32 immd;	/* IMMD: the value; else 0 */
	bool is_immd;
};

/*
 * Decode @hdr with @words_left data words after it in the push. Only the
 * INC (1), NON_INC (3), IMMD (4) and ONE_INC (5) methods carry data; the
 * method address is bits 11:0 and bit 12 is reserved in every host class
 * from 906F on, so a header that sets it is not emulated.
 */
static inline enum svc_scrub_hdr_kind
svc_scrub_hdr_decode(u32 hdr, u32 words_left, struct svc_scrub_hdr *h)
{
	h->op = hdr >> 29;
	h->cnt = (hdr >> 16) & 0x1fffu;
	h->mthd = (hdr & 0xfffu) << 2;
	h->immd = 0;
	h->is_immd = h->op == 4;
	if (!hdr)
		return SVC_SCRUB_HDR_PAD;
	if (hdr == SVC_SCRUB_END_PB_SEGMENT)
		return SVC_SCRUB_HDR_END;
	if (hdr & SVC_SCRUB_HDR_RSVD)
		return SVC_SCRUB_HDR_BAD;
	if (h->is_immd) {
		h->immd = h->cnt;
		h->cnt = 1;
		return SVC_SCRUB_HDR_METHODS;
	}
	if (h->op != 1 && h->op != 3 && h->op != 5)
		return SVC_SCRUB_HDR_BAD;
	if (h->cnt > words_left)
		return SVC_SCRUB_HDR_TRUNC;
	return SVC_SCRUB_HDR_METHODS;
}

#endif /* GSP_SCRUB_PUSH_H */
