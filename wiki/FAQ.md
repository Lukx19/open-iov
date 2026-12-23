# FAQ

## What does the guest install?

Its normal NVIDIA driver and application stack. Open-IOV runs as `vgsp.ko`
on Linux. The guest sees a PCIe device and a virtual GPU System Processor
(GSP). The physical GPU executes supported compute, copy and graphics work.
Neither the guest nor QEMU needs an Open-IOV driver. See [System Overview](System-Overview.md).

## Is this PCI passthrough, SR-IOV or a replacement for KVM?

With whole-device passthrough one VM controls the card. Here the host owns
the card and exports mediated devices through VFIO. A mediated device has a
UUID, not a dedicated hardware virtual function. Type-1 describes who owns
the GPU. KVM still runs the guest CPU and manages second-stage translation.
See [Virtual I/O Internals](Virtual-IO-Internals.md).

## Can one application have its own GPU VM?

Yes, as a deployment pattern. Put the application in a small PCIe-capable
guest with one mdev. A headless compute job can run entirely over SSH.
Programs inside one VM still share that VM's device. See [deployment models](GPU-Deployment-Models.md).

## Which hardware and drivers work?

The [matrix](Hardware-Software-Matrix.md) separates reference TU104,
supported GB10 and experimental GA102 and GB202. [Windows 10 on TU104](DirectX.md)
has run Direct3D 11/12 and CUDA. Linux graphics and CUDA have run on TU104
and GB10. Use [tested driver pairs](Guest-Drivers-and-Operating-Systems.md)
rather than inferring compatibility from an architecture name.

## Will a future GSP firmware update just work?

The guest-facing server and physical client can use different protocol
layouts. A new physical firmware may still change boot, queues or resource
contracts. A new guest driver can change the messages it sends without any
change to the GPU. [Porting vGSP](Porting-vGSP.md) explains how to test
these independently.

## Can the host use the GPU while guests are running?

Yes. Host video output is built into `vgsp.ko` by default (`VGSP_HOST_VIDEO=1`,
including DKMS builds) and enabled at module load via `vgsp_host_video=1`
(legacy alias `vgsp_exp_host_video=1` preserved; disabled at runtime by default
so guest-only hosts can stay on a separate display adapter or headless). Enabling the
[host virtual device](Host-Video-Output.md) creates a software PCIe
function (`8000:00:00.0`) so the unmodified stock Linux `nvidia` +
`nvidia-modeset` + `nvidia-drm` stack binds above `vgsp.ko` — similar in spirit
to legacy VGX merged host/vGPU drivers without patching NVIDIA or Linux. On
TU104, this ran a 3-hour 297/297-cycle simultaneous Host GNOME Reverse PRIME +
Windows 10 + Linux soak with `0` GPU faults. On GB10, host mode is validated
for compute alongside KVM guests.

## Does Looking Glass render the guest's frames?

No. A guest application renders using its GPU. A capture application and a
shared-memory viewer transport the finished frame. Headless CUDA needs
neither. See [Virtual Display](Virtual-Display.md) and [Looking Glass](Looking-Glass-KVMFR.md).

## Why can two guests use the same GPU pointer?

The address is relative to an active page-table root. Different roots can
map the same number to different pages. [Follow a byte](Introduction-to-GMMU.md)
or [decode the entries](GMMU-Page-Walks.md) for both GPU generations.

## Does a 2 GiB profile buy a fraction of the GPU's execution time?

No. Capacity admission, address translation and scheduling are separate.
The memory profile determines how much capacity the VM is assigned. Execution
time also depends on the competing jobs. [Performance](Performance.md)
reports measurements for specific configurations.

## Are the isolation checks sufficient for mutually hostile tenants?

No. Budget, reuse and concurrent workload tests cover particular cases.
They do not establish complete fault containment, timing isolation or
confidentiality between application requests sharing a GPU address space.
Read [the isolation model](GMMU-Multi-Tenant-Protection.md) and the
[security policy](../SECURITY.md).

## How do I distinguish a successful probe from successful execution?

`nvidia-smi` checks enumeration and management. Run a checked CUDA operation
or render with the NVIDIA adapter, synchronize, check the result, then inspect
faults through device removal. [Install and First Run](Install-and-First-Run.md)
has a worked check. For a comparison across hosts, see [networking](P2PDMA-and-RoCE-RDMA.md)
and [storage](Vhost-Blk-Uring-Storage.md).

## How is Open-IOV licensed?

The project uses BSD-3-Clause for userspace and tools and GPL-2.0 for kernel
modules. The wiki is CC BY 4.0. NVIDIA drivers and firmware have separate
terms. See [licensing](../LICENSE), [contributing](Developer-Onboarding.md)
and [the project repository](https://github.com/arthurrasmusson/open-iov).
