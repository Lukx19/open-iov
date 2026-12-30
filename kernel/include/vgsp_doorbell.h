/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _VGSP_DOORBELL_H_
#define _VGSP_DOORBELL_H_

#include "nvidia-vgpu-vfio.h"

/* The PCI config mirror in BAR0 (NV_PCFG); its writes are doorbells. */
#define NV_VGPU_PCFG_OFFSET	0x88000ULL
#define NV_VGPU_PCFG_SIZE	0x1000ULL

void nv_vgpu_doorbell_kick(struct nv_vgpu_device *vgpu, u32 token);
long nv_vgpu_db_efd_ioctl(struct nv_vgpu_device *vgpu, unsigned long arg);
void nv_vgpu_db_efd_close(struct nv_vgpu_device *vgpu);

#endif /* _VGSP_DOORBELL_H_ */
