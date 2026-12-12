/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VGSP_DEBUG_H
#define VGSP_DEBUG_H

/*
 * Production hardening build switch (Issue #6):
 *   VGSP_DEBUG=0 (default): release build — compiles out arbitrary guest
 *                           memory read/write/scan hooks, fault injection,
 *                           diagnostic debugfs entries, and dev-only params.
 *   VGSP_DEBUG=1:           full developer/bring-up diagnostic surface.
 */
#ifndef VGSP_DEBUG
#define VGSP_DEBUG 0
#endif

#if VGSP_DEBUG
#define vgsp_dbg_param_named(name, var, type, perm) \
	module_param_named(name, var, type, perm)
#define vgsp_dbg_param_desc(name, desc) \
	MODULE_PARM_DESC(name, desc)
#else
#define vgsp_dbg_param_named(name, var, type, perm)
#define vgsp_dbg_param_desc(name, desc)
#endif

#endif /* VGSP_DEBUG_H */
