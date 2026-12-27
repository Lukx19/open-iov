/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Records of the kernel CeUtils VA spaces of a guest. Each guest RM client
 * names its kernel VAS 0xb (R620+) or 0xc (R570/R580); the sema service keys
 * it as client ^ handle. Those keys can collide across clients:
 * (h ^ 0xb) == (h' ^ 0xc) for h' = h ^ 7. A record ties a key to the client
 * that registered it, so a second client cannot take or reach it.
 *
 * It uses no kernel interface, so tests/unit/kern_vas_test.c builds it in
 * userspace.
 */
#ifndef GSP_RM_KERN_VAS_H
#define GSP_RM_KERN_VAS_H

/* A userspace includer provides u32 and bool first. */
#ifdef __KERNEL__
#include <linux/types.h>
#endif

#define GSP_RM_KERN_VAS_MAX	32u

struct gsp_rm_kern_vas {
	u32	h_client;
	u32	h_vas;
	u32	seq;		/* newest registration wins a lookup */
};

enum gsp_rm_kern_vas_rc {
	GSP_RM_KERN_VAS_OK,
	GSP_RM_KERN_VAS_COLLISION,	/* another client owns the key */
	GSP_RM_KERN_VAS_FULL,		/* no record left for the client */
};

/*
 * True if a client other than @h_client registered the VAS that has this
 * key.
 */
static inline bool gsp_rm_kern_vas_tab_foreign(const struct gsp_rm_kern_vas *t,
					       u32 n, u32 h_client, u32 key)
{
	u32 i;

	for (i = 0; i < n; i++)
		if (t[i].h_client && t[i].h_client != h_client &&
		    (t[i].h_client ^ t[i].h_vas) == key)
			return true;
	return false;
}

/*
 * Record that @h_client registered its kernel VAS @h_vas. A record is never
 * evicted or taken over: it protects a live client's key. The caller must
 * not register the directory unless this returns GSP_RM_KERN_VAS_OK; a key
 * that is not recorded could be bound by another client's channel.
 */
static inline enum gsp_rm_kern_vas_rc
gsp_rm_kern_vas_tab_note(struct gsp_rm_kern_vas *t, u32 n, u32 *seq,
			 u32 h_client, u32 h_vas)
{
	struct gsp_rm_kern_vas *e = NULL, *vacant = NULL;
	u32 i;

	if (gsp_rm_kern_vas_tab_foreign(t, n, h_client, h_client ^ h_vas))
		return GSP_RM_KERN_VAS_COLLISION;
	for (i = 0; i < n; i++) {
		if (t[i].h_client == h_client && t[i].h_vas == h_vas)
			e = &t[i];
		else if (!t[i].h_client && !vacant)
			vacant = &t[i];
	}
	if (!e)
		e = vacant;
	if (!e)
		return GSP_RM_KERN_VAS_FULL;
	e->h_client = h_client;
	e->h_vas = h_vas;
	e->seq = ++*seq;
	return GSP_RM_KERN_VAS_OK;
}

/* The handle @h_client registered last, 0 if none. */
static inline u32 gsp_rm_kern_vas_tab_lookup(const struct gsp_rm_kern_vas *t,
					     u32 n, u32 h_client)
{
	u32 i, h_vas = 0, seq = 0;

	for (i = 0; h_client && i < n; i++)
		if (t[i].h_client == h_client &&
		    (!h_vas || (int)(t[i].seq - seq) > 0)) {
			h_vas = t[i].h_vas;
			seq = t[i].seq;
		}
	return h_vas;
}

/* The client is gone: drop its records. */
static inline void gsp_rm_kern_vas_tab_retire(struct gsp_rm_kern_vas *t,
					      u32 n, u32 h_client)
{
	u32 i;

	for (i = 0; h_client && i < n; i++)
		if (t[i].h_client == h_client) {
			t[i].h_client = 0;
			t[i].h_vas = 0;
			t[i].seq = 0;
		}
}

#endif /* GSP_RM_KERN_VAS_H */
