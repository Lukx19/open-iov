# GPU Deployment Models

Choose the lifetime of the **client** first. A virtual GPU is attached to
a machine, so a desktop can keep its device for hours while a short-lived
compute worker releases its device after one job. The physical GPU can stay
under one owner, `vgsp.ko`, across those lifetimes.

## What gets its own device?

| Use case | Boundary | Provisioning decision |
| --- | --- | --- |
| Desktop or server VM | One mdev per VM | Pick a memory profile. A desktop also needs a presentation path; a headless job does not. |
| Per-application microVM | One small guest per application or job | Give the guest a stock driver and only the inputs and interfaces it needs. Size for driver overhead as well as the application's working set. |
| Distributed work | A guest on each participating host | Choose GPU, networking and storage independently. A GPU mdev does not attach a NIC or a disk. |
| Linux host client | A virtual PCIe function on the host | [Experimental](Host-Video-Output.md). The host's NVIDIA driver binds to this function, with no QEMU in its path. |
| Hybrid workstation | The host function plus guest mdevs | [Experimental](Host-Video-Output.md). Guest frame transport and host scanout are distinct operations. |

## A microVM for a renderer

Here **microVM** means a small, single-purpose KVM guest. It is a deployment
pattern, not a new GPU driver or a claim that every minimal virtual machine
monitor supports VFIO. Use a machine with a PCIe root port and `mdev`
attachment, for example QEMU Q35 on x86-64. A PCI-free machine model cannot
use this attachment unchanged.

1. Prepare a minimal, reproducible guest image with its own kernel, stock GPU driver and renderer. A headless batch renderer can return files over a virtual disk or network instead of exporting a desktop.
2. Choose an available profile, create an mdev and record its UUID alongside the job. Attach it to that guest only. Register any file-backed guest RAM with the same owner. See [the libvirt walkthrough](Install-and-First-Run.md).
3. Start the job. Check the selected adapter and compare a rendered frame with a known reference. Time guest boot, context initialization, rendering and shutdown separately. A small image may still have a significant driver startup cost.
4. Collect the output and shut down the guest. After the VFIO file descriptor closes, remove the device and check the memory budget and fault counters. Reuse capacity only after retirement. Leave the physical GPU up if other clients are active.

For a long-lived application, amortize initialization with a persistent VM.
For short jobs, compare the full job time with a warm worker. A faster
kernel does not necessarily make a one-shot microVM faster.

## What is actually separate?

KVM manages guest CPU and RAM state. The mdev identifies a virtual GPU and
its driver-visible state. Inside that device there can be many GPU channels
and address spaces. The host resolves each mapping against the owning
device's backing. The hardware GMMU translates addresses for the active
context. A process name, API request or CUDA stream does not create a new
VM boundary. The physical engines and bandwidth remain shared.

See [memory ownership and reuse](GMMU-Multi-Tenant-Protection.md),
[Looking Glass](Looking-Glass-KVMFR.md), [RoCE](P2PDMA-and-RoCE-RDMA.md)
and [virtual storage](Vhost-Blk-Uring-Storage.md).
