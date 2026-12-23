// SPDX-License-Identifier: GPL-2.0
/*
 * Test-only mock upstream nova-core auxiliary-bus provider (nova_core_mock.ko).
 *
 * Registers a real Linux auxiliary_device ("nova-core.vgsp.0") implementing
 * struct nova_core_vgpu_ops so vgsp.ko's 2nd-level auxiliary_driver
 * (kernel/vgsp_nova_core.c) can be live-tested on kernels without
 * CONFIG_NOVA_CORE without touching any physical GPU hardware.
 *
 * Built only via `make tests`; never shipped in vgsp.ko or DKMS packages.
 */

#define pr_fmt(fmt) "nova-core-mock: " fmt

#include <linux/auxiliary_bus.h>
#include <linux/debugfs.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include "vgsp_nova_core_abi.h"

struct mock_nova_state {
	struct nova_core_vgpu_auxdev aux;
	u64 vram_cursor;
	u64 vram_end;
	u32 bar0_regs[64];
	u64 rpc_count;
	spinlock_t cb_lock; /* protects event_cb and nonstall_cb slots */
	nova_core_vgpu_event_fn event_cb;
	void *event_priv;
	nova_core_vgpu_nonstall_fn nonstall_cb;
	void *nonstall_priv;
	u32 nonstall_mask;
	struct dentry *dbg_dir;
};

static struct platform_device *mock_parent;
static struct mock_nova_state *mock_state;

static int mock_get_spec(struct auxiliary_device *adev,
			 struct nova_core_vgpu_spec *out)
{
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	out->architecture = NOVA_VGPU_ARCH_TURING;
	out->chipid = NOVA_VGPU_CHIPID_TU104;
	out->rev_major = 0xa;
	out->rev_minor = 0x1;
	out->sriov_total_vfs = 0;
	out->vgpu_mode_enabled = 0;
	out->bar1_size = 256ULL << 20;
	return 0;
}

static int mock_get_static_info(struct auxiliary_device *adev,
				struct nova_core_vgpu_static_info *out)
{
	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));
	strscpy((char *)out->gpu_name, "NVIDIA GeForce RTX 2080 SUPER (mock)",
		sizeof(out->gpu_name));
	strscpy((char *)out->gpu_short_name, "TU104-mock",
		sizeof(out->gpu_short_name));
	out->gpu_gid[0] = 0xde;
	out->gpu_gid[1] = 0xad;
	out->gpu_gid[2] = 0xbe;
	out->gpu_gid[3] = 0xef;
	out->bar1_pde_base = 0x1ff000000ULL;
	out->total_fb_end = 0x200000000ULL;
	out->nr_fb_regions = 1;
	out->fb_regions[0].start = 0x04000000ULL;
	out->fb_regions[0].end = 0x1e3600000ULL;
	out->vram_size = out->fb_regions[0].end - out->fb_regions[0].start;
	out->gsp_fw_rsvd_start = 0x1e3600000ULL;
	out->bar0_size = 16ULL << 20;
	strscpy((char *)out->fw_version, "570.144", sizeof(out->fw_version));
	return 0;
}

static int mock_vram_alloc(struct auxiliary_device *adev,
			   __u64 size, __u64 align, __u64 *fb_off_out)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	u64 a = align ? align : 4096ULL;
	u64 off;

	if (!st || !size || !fb_off_out)
		return -EINVAL;
	off = ALIGN(st->vram_cursor, a);
	if (off + size > st->vram_end)
		return -ENOSPC;
	st->vram_cursor = off + size;
	*fb_off_out = off;
	return 0;
}

static void mock_vram_free(struct auxiliary_device *adev,
			   __u64 fb_off, __u64 size)
{
	(void)adev;
	(void)fb_off;
	(void)size;
}

static int mock_gsp_rpc(struct auxiliary_device *adev,
			__u32 function, const void *req, size_t req_len,
			void *rsp, size_t *rsp_len)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;

	if (!st)
		return -ENODEV;
	st->rpc_count++;
	if (rsp && rsp_len && *rsp_len >= sizeof(__u32)) {
		*(__u32 *)rsp = function;
		*rsp_len = sizeof(__u32);
	}
	(void)req;
	(void)req_len;
	return 0;
}

static int mock_bar0_read32(struct auxiliary_device *adev,
			    __u32 offset, __u32 *val_out)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	u32 idx = offset >> 2;

	if (!st || !val_out || idx >= ARRAY_SIZE(st->bar0_regs))
		return -EINVAL;
	*val_out = st->bar0_regs[idx];
	return 0;
}

static int mock_bar0_write32(struct auxiliary_device *adev,
			     __u32 offset, __u32 val)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	u32 idx = offset >> 2;

	if (!st || idx >= ARRAY_SIZE(st->bar0_regs))
		return -EINVAL;
	st->bar0_regs[idx] = val;
	return 0;
}

static int mock_gsp_rpc_raw(struct auxiliary_device *adev,
			    __u32 function, const void *req, size_t req_len,
			    void *rsp, size_t *rsp_len, __u32 *rpc_result_out)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;

	if (!st)
		return -ENODEV;
	st->rpc_count++;
	if (rpc_result_out)
		*rpc_result_out = 0;
	if (rsp && rsp_len) {
		size_t copy_n = min_t(size_t, req_len, *rsp_len);

		if (req && copy_n) {
			memcpy(rsp, req, copy_n);
		} else if (*rsp_len >= sizeof(__u32)) {
			*(__u32 *)rsp = function;
			copy_n = sizeof(__u32);
		}
		*rsp_len = copy_n;
	}
	return 0;
}

static int mock_get_bar0_iomem(struct auxiliary_device *adev,
			       void __iomem **iomem_out, __u64 *size_out)
{
	(void)adev;
	/* Mock device has no real MMIO BAR0; report size only. */
	if (iomem_out)
		*iomem_out = NULL;
	if (size_out)
		*size_out = 16ULL << 20;
	return 0;
}

static int mock_get_doorbell_iomem(struct auxiliary_device *adev,
				   __u64 *bar0_off_out,
				   void __iomem **iomem_out, __u64 *size_out)
{
	(void)adev;
	if (bar0_off_out)
		*bar0_off_out = 0x00810000ULL;
	if (iomem_out)
		*iomem_out = NULL;
	if (size_out)
		*size_out = 0x00010000ULL;
	return 0;
}

static int mock_get_runlist_iomem(struct auxiliary_device *adev,
				  __u64 *bar0_off_out,
				  void __iomem **iomem_out, __u64 *size_out)
{
	(void)adev;
	if (bar0_off_out)
		*bar0_off_out = 0x00002000ULL;
	if (iomem_out)
		*iomem_out = NULL;
	if (size_out)
		*size_out = 0x00004000ULL;
	return 0;
}

static int mock_register_event_cb(struct auxiliary_device *adev,
				  nova_core_vgpu_event_fn cb, void *priv)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	unsigned long flags;

	if (!st || !cb)
		return -EINVAL;
	spin_lock_irqsave(&st->cb_lock, flags);
	st->event_cb = cb;
	st->event_priv = priv;
	spin_unlock_irqrestore(&st->cb_lock, flags);
	return 0;
}

static void mock_unregister_event_cb(struct auxiliary_device *adev, void *priv)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	unsigned long flags;

	if (!st)
		return;
	spin_lock_irqsave(&st->cb_lock, flags);
	if (!priv || st->event_priv == priv) {
		st->event_cb = NULL;
		st->event_priv = NULL;
	}
	spin_unlock_irqrestore(&st->cb_lock, flags);
}

static int mock_register_nonstall_cb(struct auxiliary_device *adev,
				     __u32 leaf0_mask,
				     nova_core_vgpu_nonstall_fn cb, void *priv)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	unsigned long flags;

	if (!st || !cb)
		return -EINVAL;
	spin_lock_irqsave(&st->cb_lock, flags);
	st->nonstall_mask = leaf0_mask;
	st->nonstall_cb = cb;
	st->nonstall_priv = priv;
	spin_unlock_irqrestore(&st->cb_lock, flags);
	return 0;
}

static void mock_unregister_nonstall_cb(struct auxiliary_device *adev,
					void *priv)
{
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = nadev->nova_priv;
	unsigned long flags;

	if (!st)
		return;
	spin_lock_irqsave(&st->cb_lock, flags);
	if (!priv || st->nonstall_priv == priv) {
		st->nonstall_cb = NULL;
		st->nonstall_priv = NULL;
		st->nonstall_mask = 0;
	}
	spin_unlock_irqrestore(&st->cb_lock, flags);
}

static int mock_trigger_nonstall_set(void *data, u64 val)
{
	struct mock_nova_state *st = data;
	nova_core_vgpu_nonstall_fn cb;
	void *priv;
	unsigned long flags;
	u32 mask = (u32)(val ? val : 1u);

	spin_lock_irqsave(&st->cb_lock, flags);
	cb = st->nonstall_cb;
	priv = st->nonstall_priv;
	if (cb)
		cb(priv, mask & (st->nonstall_mask ? st->nonstall_mask : mask),
		   0);
	spin_unlock_irqrestore(&st->cb_lock, flags);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(mock_trigger_nonstall_fops, NULL,
			 mock_trigger_nonstall_set, "%llu\n");

static const struct nova_core_vgpu_ops mock_ops = {
	.abi_version = VGSP_NOVA_CORE_ABI_VERSION,
	.get_spec = mock_get_spec,
	.get_static_info = mock_get_static_info,
	.vram_alloc = mock_vram_alloc,
	.vram_free = mock_vram_free,
	.gsp_rpc = mock_gsp_rpc,
	.bar0_read32 = mock_bar0_read32,
	.bar0_write32 = mock_bar0_write32,
	.register_event_cb = mock_register_event_cb,
	.unregister_event_cb = mock_unregister_event_cb,
	.gsp_rpc_raw = mock_gsp_rpc_raw,
	.get_bar0_iomem = mock_get_bar0_iomem,
	.get_doorbell_iomem = mock_get_doorbell_iomem,
	.get_runlist_iomem = mock_get_runlist_iomem,
	.register_nonstall_cb = mock_register_nonstall_cb,
	.unregister_nonstall_cb = mock_unregister_nonstall_cb,
};

static void mock_aux_release(struct device *dev)
{
	struct auxiliary_device *adev = to_auxiliary_dev(dev);
	struct nova_core_vgpu_auxdev *nadev = to_nova_core_vgpu_auxdev(adev);
	struct mock_nova_state *st = container_of(nadev,
						  struct mock_nova_state, aux);

	kfree(st);
}

static int __init nova_core_mock_init(void)
{
	struct mock_nova_state *st;
	int ret;

	mock_parent = platform_device_register_simple("nova_core_mock_bus",
						      0, NULL, 0);
	if (IS_ERR(mock_parent)) {
		ret = PTR_ERR(mock_parent);
		mock_parent = NULL;
		return ret;
	}

	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st) {
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
		return -ENOMEM;
	}

	spin_lock_init(&st->cb_lock);
	st->vram_cursor = 0x04000000ULL;
	st->vram_end = 0x1e3600000ULL;
	st->aux.ops = &mock_ops;
	st->aux.nova_priv = st;
	st->aux.adev.name = VGSP_NOVA_CORE_AUX_NAME;
	st->aux.adev.id = 0;
	st->aux.adev.dev.parent = &mock_parent->dev;
	st->aux.adev.dev.release = mock_aux_release;

	ret = auxiliary_device_init(&st->aux.adev);
	if (ret) {
		kfree(st);
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
		return ret;
	}

	ret = __auxiliary_device_add(&st->aux.adev, VGSP_NOVA_CORE_MOD_NAME);
	if (ret) {
		auxiliary_device_uninit(&st->aux.adev);
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
		return ret;
	}

	st->dbg_dir = debugfs_create_dir("nova-core-mock", NULL);
	if (!IS_ERR_OR_NULL(st->dbg_dir))
		debugfs_create_file("trigger_nonstall", 0200, st->dbg_dir, st,
				    &mock_trigger_nonstall_fops);

	mock_state = st;
	pr_info("registered mock auxiliary device %s.%s.0 (ABI v%u)\n",
		VGSP_NOVA_CORE_MOD_NAME, VGSP_NOVA_CORE_AUX_NAME,
		VGSP_NOVA_CORE_ABI_VERSION);
	return 0;
}

static void __exit nova_core_mock_exit(void)
{
	if (mock_state) {
		debugfs_remove_recursive(mock_state->dbg_dir);
		auxiliary_device_delete(&mock_state->aux.adev);
		auxiliary_device_uninit(&mock_state->aux.adev);
		mock_state = NULL;
	}
	if (mock_parent) {
		platform_device_unregister(mock_parent);
		mock_parent = NULL;
	}
	pr_info("unregistered mock auxiliary device\n");
}

module_init(nova_core_mock_init);
module_exit(nova_core_mock_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Open-IOV Contributors");
MODULE_DESCRIPTION("Test-only mock nova-core auxiliary-bus provider for vgsp");
