# Glossary

> **Scope.** Core terms used across Open-IOV documentation, architecture
> diagrams, and kernel telemetry. Canonical source:
> [`../docs/09-reference/glossary-and-faq.md`](../docs/09-reference/glossary-and-faq.md).
> For questions, see [`FAQ.md`](FAQ.md).

Reviewed for the **1.0.4** documentation on 16 December 2026.

---

## 1. Virtualization, PCIe & Host Interfaces

| Term | Meaning |
|---|---|
| **`vgsp.ko`** | Open-IOV's standalone Linux host kernel module implementing virtual GSP/GSP-RM mediation and verbatim hardware execution. |
| **VFIO / `mdev`** | Linux Virtual Function I/O and Mediated Device framework presenting software-composed virtual PCIe devices (`mdev`) to VMs. |
| **`mdev_compat.c`** | [Compatibility implementation](../kernel/mdev_compat.c) for configurations without native mdev support, including the tested DGX Spark Linux 7.0 kernel. |
| **MicroVM** | Here, a [single-purpose guest](GPU-Deployment-Models.md) with a PCIe and mediated-device attachment path. |
| **IOMMU / SMMUv3 / IOMMUFD** | Hardware for device DMA translation, an Arm implementation of it, and a Linux userspace interface for managing I/O address spaces, respectively. |
| **BAR0 / BAR1 / BAR3** | PCI base address registers for GPU control registers, a CPU-visible memory window and an instance-memory window. [Sizes and mappings](Host-Module.md) vary by device. |
| **SR-IOV / SIOV** | Hardware PCIe virtualization standards: Single Root I/O Virtualization (Physical/Virtual Functions) and Scalable I/O Virtualization (PASID-tagged workqueues). |
| **P2PDMA / `dma-buf`** | Linux PCIe Peer-to-Peer DMA (`CONFIG_PCI_P2PDMA`) and cross-device buffer sharing (`CONFIG_DMABUF_MOVE_NOTIFY`) for zero-copy NIC↔GPU transfers. |
| **`vhost-blk-uring`** | Open-IOV's zero-dependency, multi-queue Linux `io_uring` `vhost-user-blk` daemon (`tools/vhost-blk-uring/`) bypassing QEMU's coroutine block layer (up to 351k random 4 KiB IOPS). |
| **Looking Glass / KVMFR** | [Guest-to-host frame transport](Looking-Glass-KVMFR.md) using shared memory. KVMFR is one possible backing for the shared region. |
| **LIME** | *LIME Is Mediated Emulation*: ABI-isolation orchestration pattern combining GPU virtualization, VirtIO-FS, and KVMFR. |
| **High Assurance Platform + AI** | Compartmentalized platform model isolating untrusted AI agents from local inference VMs and desktop compartments across VM boundaries. |

---

## 2. GSP, Firmware & Resource Manager

| Term | Meaning |
|---|---|
| **GSP / GSP-RM** | GPU System Processor (embedded RV64IMAC RISC-V core) running NVIDIA's self-hosted Resource Manager firmware. |
| **FWSEC / Booter** | Turing/Ampere secure boot stages preparing WPR2 and starting the GSP RISC-V core. |
| **SEC2 EMEM COT v2** | Blackwell (`GB10`/`GB20B`) Chain-of-Trust v2 firmware boot handshake over SEC2 EMEM. |
| **WPR2** | Write-Protected Region 2: hardware-protected memory region holding active GSP firmware; must be cleanly torn down on module unload for host driver rebind. |
| **MSGQ (`cmdq` / `statq`)** | Shared-memory element rings carrying asynchronous GSP-RM RPC commands and replies between driver and firmware. |
| **`CONTINUATION_RECORD` (fn 71)** | Multi-segment GSP-RM RPC continuation frame carrying payloads larger than a single 4 KiB queue slot (essential for large static config / allocation replies). |
| **RMCore / `resserv`** | NVIDIA Resource Manager object tree (clients, devices, subdevices, channels, memory, controls). |
| **Tegra BPMP** | Board and Power Management Processor on Tegra/Blackwell SoCs (DGX Spark GB10), governing clock domains and ELPG power gating. |

---

## 3. Execution Plane, Engines & Memory

| Term | Meaning |
|---|---|
| **vEP (vGSP execution plane)** | [Host execution path](Execution-Plane.md) that mirrors guest addresses, submits GPU commands and tracks completion. A lane is host bookkeeping for a channel, not a dedicated execution engine. |
| **GMMU (VER2 / VER3)** | GPU memory management unit. The [worked page walks](GMMU-Page-Walks.md) use four directories for 49-bit TU104 addresses and five for 57-bit GB10 addresses. |
| **PDB / PDE / PTE** | Page-directory base (the root), page-directory entry and page table entry. A leaf supplies the mapping instead of a pointer to another table. |
| **Aperture / kind / PCF** | A target address space, a memory-layout classification and, in GMMUv3, page control flags. Decode them according to the entry type and generation. |
| **VA / GPA / IOVA** | Virtual address, guest physical address and I/O virtual address. A GPU VA is relative to a GPU address space. An IOVA is relative to a DMA mapping. |
| **TLB** | Translation lookaside buffer. A cache of address translations. A table update and invalidation of an old cached translation are distinct operations. |
| **Host PMA (GDDR6)** | Physical Memory Allocator backing Turing guest VRAM allocations directly in coherent physical GDDR6 (`300.6 GB/s`) rather than host DRAM shadow memory. |
| **`0FB` Unified Memory** | Zero-discrete-framebuffer coherent memory model used on NVIDIA DGX Spark GB10, where GPU, CPU, and VFIO ConnectX-7 NICs share LPDDR5X coherently. |
| **GR / CE / SEC2** | Hardware execution engines: Graphics/Compute (`GR0`), Copy Engine (`CE`), and Secure Engine (`SEC2`). |
| **GPFIFO / Pushbuffer / PBDMA** | Per-channel command ring (`GPFIFO`) pointing to method streams (`pushbuffers`) fetched by hardware `PBDMA`. |
| **USERD** | Per-channel control memory containing producer state. With the Blackwell `CA6F` path, vGSP tracks consumer progress using completion tails rather than assuming a readable `GP_GET`. |
| **QMD** | Queue Meta Data: compute launch descriptor read by `GR` to dispatch a CUDA grid. |
| **Runlist / TSG / ContextShare** | Hardware scheduler structures: eligible channel lists, Time-Slice Groups (`TSG`), and shared address-space contexts. |
| **UVM (`nvidia_uvm.ko`)** | NVIDIA Unified Virtual Memory guest kernel module managing VA spaces, page trees, tracking semaphores, and fault buffers. |
| **`NVA080` / `NVA083`** | vGPU virtual display surface (`0xA080`) and head-query (`0xA083`) RM classes used for zero-copy BAR1 frame capture. |
| **`risc-v-gsp-rm-debugger`** | In-tree host-side RISC-V firmware runtime debugger and standalone simulator (`debug/risc-v-gsp-rm-vm/`, dev-only). |

---

## 4. Related Pages

* [`FAQ.md`](FAQ.md) · [`System-Overview.md`](System-Overview.md) · [`Virtualization-Fundamentals.md`](Virtualization-Fundamentals.md) · [`Virtual-IO-Internals.md`](Virtual-IO-Internals.md)
