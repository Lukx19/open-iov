// SPDX-License-Identifier: GPL-2.0
/*
 * Guest doorbells delivered by eventfd.
 *
 * For an NVIDIA device QEMU traps the page at BAR0 + 0x88000, the PCI
 * config mirror. Once the guest has written the same value to the same
 * register ten times in a row, QEMU registers a KVM ioeventfd for it (the
 * submission doorbell at 0x88704, data 0) and asks the VFIO driver to do
 * the write with VFIO_DEVICE_IOEVENTFD. A driver without that ioctl leaves
 * it to the QEMU main thread: it wakes on the eventfd and writes through
 * the device fd. On the RTX A4000 that took 8-16 us from the guest's write
 * to the doorbell note with a Windows guest, and 4-8 us with a Linux guest.
 *
 * With gsp_doorbell_eventfd the driver takes the eventfd itself, for 4-byte
 * writes in that page. The eventfd wake-up, in the vCPU thread that wrote
 * the doorbell, kicks the service threads and stores the value in the BAR0
 * shadow, as a write through the device fd does. A trapped register is
 * written from a work item instead.
 */

#include <linux/eventfd.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vfio.h>
#include <linux/vfio_pci_core.h>
#include "nvidia-vgpu-vfio.h"
#include "bar_emulation.h"
#include "gsp_phys_verbatim.h"
#include "gsp_sema_service.h"
#include "vgsp_doorbell.h"

/*
 * -1: auto (on for boards where it was verified, the board flag
 * doorbell_eventfd); 0: off; 1: on. Read when QEMU registers an eventfd.
 */
static int gsp_doorbell_eventfd = -1;
module_param(gsp_doorbell_eventfd, int, 0644);
MODULE_PARM_DESC(gsp_doorbell_eventfd,
		 "Handle guest doorbell eventfds in the kernel: -1 auto (all supported boards), 0 off, 1 on");

#define NV_VGPU_DB_EFD_MAX	16

struct nv_vgpu_db_efd {
	struct nv_vgpu_device *vgpu;
	struct virqfd *virqfd;
	u64 offset;		/* in BAR0 */
	u32 data;
	bool used;
};

void nv_vgpu_doorbell_kick(struct nv_vgpu_device *vgpu, u32 token)
{
	gsp_sema_service_doorbell(token);
	if (gsp_phys_verbatim_active())
		gsp_phys_verbatim_doorbell_note(vgpu, token);
}

#if IS_ENABLED(CONFIG_VFIO_VIRQFD)

static bool db_efd_wanted(const struct nv_vgpu_device *vgpu)
{
	int mode = READ_ONCE(gsp_doorbell_eventfd);

	if (mode >= 0)
		return mode != 0;
	return vgpu->doorbell_eventfd;
}

/* Eventfd wake-up: atomic context. Nonzero runs db_efd_thread(). */
static int db_efd_handler(void *opaque, void *unused)
{
	struct nv_vgpu_db_efd *e = opaque;

	nv_vgpu_doorbell_kick(e->vgpu, e->data);
	return nv_vgpu_bar_emul_pcfg_store(e->vgpu, e->offset, e->data) != 0;
}

static void db_efd_thread(void *opaque, void *unused)
{
	struct nv_vgpu_db_efd *e = opaque;
	/* The trap path reads 8 bytes; the low 4 are the write (LE). */
	u64 v = e->data;

	nv_vgpu_bar_emul_write(e->vgpu, 0, e->offset, &v, 4);
}

static struct nv_vgpu_db_efd *db_efd_find(struct nv_vgpu_device *vgpu,
					  u64 offset, u32 data)
{
	int i;

	for (i = 0; i < NV_VGPU_DB_EFD_MAX; i++) {
		struct nv_vgpu_db_efd *e = &vgpu->db_efd[i];

		if (e->used && e->offset == offset && e->data == data)
			return e;
	}
	return NULL;
}

static long db_efd_set(struct nv_vgpu_device *vgpu, u64 offset, u32 data,
		       int fd)
{
	struct nv_vgpu_db_efd *e;
	int i, ret;

	lockdep_assert_held(&vgpu->db_efd_lock);

	e = vgpu->db_efd ? db_efd_find(vgpu, offset, data) : NULL;
	if (fd < 0) {
		if (!e)
			return -ENODEV;
		vfio_virqfd_disable(&e->virqfd);
		e->used = false;
		return 0;
	}
	if (e)
		return -EEXIST;

	if (!vgpu->db_efd) {
		vgpu->db_efd = kcalloc(NV_VGPU_DB_EFD_MAX,
				       sizeof(*vgpu->db_efd), GFP_KERNEL);
		if (!vgpu->db_efd)
			return -ENOMEM;
	}
	for (i = 0; i < NV_VGPU_DB_EFD_MAX; i++)
		if (!vgpu->db_efd[i].used)
			break;
	if (i == NV_VGPU_DB_EFD_MAX)
		return -ENOSPC;

	e = &vgpu->db_efd[i];
	e->vgpu = vgpu;
	e->offset = offset;
	e->data = data;
	e->virqfd = NULL;
	ret = vfio_virqfd_enable(e, db_efd_handler, db_efd_thread, NULL,
				 &e->virqfd, fd);
	if (ret)
		return ret;
	e->used = true;
	return 0;
}

long nv_vgpu_db_efd_ioctl(struct nv_vgpu_device *vgpu, unsigned long arg)
{
	unsigned long minsz = offsetofend(struct vfio_device_ioeventfd, fd);
	u64 bar0 = VFIO_PCI_INDEX_TO_OFFSET(VFIO_PCI_BAR0_REGION_INDEX);
	struct vfio_device_ioeventfd req;
	u64 off;
	long ret;

	if (copy_from_user(&req, (void __user *)arg, minsz))
		return -EFAULT;
	if (req.argsz < minsz || req.fd < -1)
		return -EINVAL;

	/* Turning it off still lets QEMU remove what it registered. */
	if (req.fd >= 0 && !db_efd_wanted(vgpu))
		return -ENOTTY;

	/* Only 4-byte writes in the PCI config mirror; QEMU does the rest. */
	if (req.flags != VFIO_DEVICE_IOEVENTFD_32 || req.data > U32_MAX ||
	    req.offset < bar0)
		return -EINVAL;
	off = req.offset - bar0;
	if (off < NV_VGPU_PCFG_OFFSET ||
	    off > NV_VGPU_PCFG_OFFSET + NV_VGPU_PCFG_SIZE - 4 || (off & 3))
		return -EINVAL;

	mutex_lock(&vgpu->db_efd_lock);
	ret = db_efd_set(vgpu, off, (u32)req.data, req.fd);
	mutex_unlock(&vgpu->db_efd_lock);

	if (!ret)
		nv_vgpu_info(vgpu, "doorbell eventfd %s: BAR0 0x%llx data 0x%llx",
			     req.fd >= 0 ? "added" : "removed", off, req.data);
	return ret;
}

void nv_vgpu_db_efd_close(struct nv_vgpu_device *vgpu)
{
	int i;

	mutex_lock(&vgpu->db_efd_lock);
	if (vgpu->db_efd) {
		for (i = 0; i < NV_VGPU_DB_EFD_MAX; i++) {
			if (!vgpu->db_efd[i].used)
				continue;
			vfio_virqfd_disable(&vgpu->db_efd[i].virqfd);
			vgpu->db_efd[i].used = false;
		}
		kfree(vgpu->db_efd);
		vgpu->db_efd = NULL;
	}
	mutex_unlock(&vgpu->db_efd_lock);
}

#else /* !CONFIG_VFIO_VIRQFD */

long nv_vgpu_db_efd_ioctl(struct nv_vgpu_device *vgpu, unsigned long arg)
{
	return -ENOTTY;
}

void nv_vgpu_db_efd_close(struct nv_vgpu_device *vgpu)
{
}

#endif
