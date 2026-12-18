# System Overview

**Open-IOV vGSP is a GMMU hypervisor for NVIDIA GPUs.** It preserves the
addresses used by GPU programs while the host controls the pages behind them.
KVM virtualizes the machine. QEMU presents devices. The Linux host module
`vgsp.ko` owns the physical GPU and presents a virtual GPU System Processor
(vGSP) to each driver. This ownership order is what **Type-1 GPU hypervisor**
means here.

The implementation links on this page refer to [release 1.0.4](Project-Status.md).
The [experimental host function](Host-Video-Output.md) is a separate way
to attach a client, not a dependency of the KVM design.

![One physical owner, separate virtual driver interfaces and native execution on the graphics and copy engines.](diagrams/rendered/Open-IOV-System-Architecture.png)

## Why mediate at this boundary?

Passing a PCI function through gives its driver control of the card.
Translating an application API instead would require a separate implementation
for CUDA, Direct3D, Vulkan and every other API. The resource manager offers
another boundary. A driver needs to discover a device, create resources and
establish GPU address spaces before it submits work. Open-IOV mediates those
operations while the hardware still executes the program.

That choice creates an obligation: **preserve the meaning of GPU pointers**.
A shader can calculate an address from data that the hypervisor never sees.
Finding and rewriting every pointer in every command would be insufficient.
Instead the host gives the physical channel a page table in which the guest's
GPU virtual addresses resolve to the right backing pages.

## Follow a buffer from creation to release

| Step | What the driver sees | What the host does |
| --- | --- | --- |
| 1. Attach | A PCIe device, BARs and interrupts | [Create the mediated device](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n715) against the memory budget. QEMU opens its VFIO descriptor. |
| 2. Initialize | A GSP that accepts commands and returns device information | [Link the command queue](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n1651) and [serve static information](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n2579) for this virtual device. |
| 3. Allocate | Resources identified by handles in the driver's client namespace | [Track the allocation](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n5705) and [record its page-directory association](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n10355). A handle is meaningful only with its owner. |
| 4. Submit | A command buffer containing GPU virtual addresses | [Synchronize the address-space mirror](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n3277), then [publish physical ring entries](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n67791). |
| 5. Complete | A synchronization word changes or an event wakes a waiter | Hardware performs the operation. The host tracks progress and can [post an event to the guest](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n1221). |
| 6. Retire | The guest frees an object or shuts down | [Retire the object](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n10203), [release device-owned state](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n10779) and, after all clients exit, [return physical ownership](Physical-GPU-Backend.md). |

## Three questions that explain most of the code

**Who is asking?** A PCI address identifies a function. An mdev UUID
identifies a virtual device. An RM client handle names a namespace within
that device. A channel describes a stream of work and its address space.
Two drivers can choose identical numbers for different objects. See
[GSP and GSP-RM](GSP-and-GSP-RM.md).

**Which bytes can the engine reach?** The channel selects a page-directory
base. A GPU memory management unit (GMMU) translates the pointer. On TU104
a texture can live in local GDDR6. On GB10 the corresponding memory can be
a DMA mapping of unified RAM. See [Introduction to GMMU](Introduction-to-GMMU.md)
and [the two page walks](GMMU-Page-Walks.md).

**When can the host reuse the backing?** A doorbell says work is available.
A queue cursor says how much work was consumed. Neither proves that an
engine finished its memory accesses. Completion, removal of stale mappings
and memory reuse have to be ordered. See [the execution plane](Execution-Plane.md)
and [the ownership timeline](GMMU-Multi-Tenant-Protection.md).

## What changes on a port?

Open-IOV is built as an **independent IP block**. The transport connects a
VM to a device; the GPU implementation provides the driver's view of that
device and the physical execution path.

The VM still needs a device, a driver-facing resource manager and hardware
execution. A port changes how the platform delivers interrupts and maps
memory, how the physical GSP boots, which requests the driver sends, or how
the GPU encodes tables and commands. The [porting guide](Porting-vGSP.md)
shows how to change one variable at a time.

For a first run see [deployment models](GPU-Deployment-Models.md) and
[installation](Install-and-First-Run.md). For implementation details see
[the host module](Host-Module.md), [the guest stack](Guest-Stack-and-CUDASW.md)
and [performance](Performance.md).
