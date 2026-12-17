# Interfaces and Stability

> **Scope.** The exact distinction between **standardized / vendor-documented
> stable interfaces** (carrying compatibility guarantees), **Open-IOV's own
> public contracts**, **observed-but-not-guaranteed vendor-internal behaviors**
> (dated to specific GPU/driver builds), and **unstable internal/debug
> surfaces**.
> Canonical sources: [`../docs/eng-ops.md`](../docs/eng-ops.md) and
> [`../docs/06-portability/hardware-software-matrix.md`](../docs/06-portability/hardware-software-matrix.md).

Reviewed against **1.0.4**, 16 December 2026. For a worked example, see
[Porting vGSP](Porting-vGSP.md).

---

## 1. The Four Interface Classes

Every boundary Open-IOV touches belongs to exactly one of four stability
classes. We state this distinction explicitly so engineers, integrators, and
security reviewers never confuse a standardized kernel API with an observed
firmware heuristic:

| Class | Compatibility Guarantee | Examples in Open-IOV |
|---|---|---|
| **1. Documented interfaces** | Consult the relevant standard or upstream API. Linux userspace ABI stability does not extend to all internal kernel callbacks. | Linux VFIO and KVM ioctls, PCIe configuration, MSI-X, QEMU `vhost-user`, CUDA, OpenGL and Vulkan application interfaces. |
| **2. Open-IOV interfaces** | Check the release and available device types on the running system. | mdev profiles, the userspace library and the `vhost-blk-uring` command line. The sample YAML files do not select live GPU behavior. |
| **3. Observed Vendor-Internal Behaviors** | **Observed on dated builds: NOT vendor-guaranteed across future drivers or silicon** | GSP-RM RPC numbers, `CONTINUATION_RECORD` (fn 71), `NV0080`/`NV2080`/`NVA080` control layouts, FWSEC/Booter & SEC2 EMEM COT v2 boot handshakes, Turing VER2 & Blackwell VER3 GMMU PTE encodings (`PD0.big`, `PCF`), class IDs (`0xc46f`/`0xc597` vs. `0xca6f`/`0xce97`), `NV902D` `0x02b8` behavior |
| **4. Internal & Bring-Up Debug Surfaces** | **No stability promise: may change between commits** | `/sys/module/vgsp/parameters/*`, `/sys/kernel/debug/vgsp/gsp-phys-*`, internal `vgsp.ko` structs/functions, `tools/guest-diag/`, `risc-v-gsp-rm-debugger` CLI/plugins |

---

## 2. Standardized Upstream Interfaces Consumed by Open-IOV

Open-IOV deliberately anchors its host, hypervisor, networking, and storage
architecture on stable upstream interfaces:

| Interface | Reference | Role in Open-IOV |
|---|---|---|
| **Linux VFIO & Mediated Devices (`mdev`)** | [VFIO docs](https://docs.kernel.org/driver-api/vfio.html) · [`mdev` docs](https://docs.kernel.org/driver-api/vfio-mediated-device.html) | Exposes virtual PCIe GPUs to QEMU/libvirt (native `mdev.ko` on Linux `6.8`, ABI-compatible `kernel/mdev_compat.c` on Linux `7.0`) |
| **Linux IOMMUFD** | [IOMMUFD UAPI](https://docs.kernel.org/userspace-api/iommufd.html) | Next-generation IOMMU/PASID/SIOV address-space management |
| **Linux PCI P2PDMA & DMA-BUF** | [PCI P2PDMA](https://docs.kernel.org/driver-api/pci/p2pdma.html) · [DMA-BUF](https://docs.kernel.org/driver-api/dma-buf.html) | Host kernel foundation for discrete-VRAM GPUDirect RDMA roadmap |
| **Linux `io_uring` & Transparent Huge Pages** | [`io_uring`](https://docs.kernel.org/userspace-api/io_uring.html) · [THP](https://docs.kernel.org/admin-guide/mm/transhuge.html) | Powers `tools/vhost-blk-uring` (`IORING_SETUP_SINGLE_ISSUER`) and 2 MiB contiguous guest RAM shared across GMMU, SMMUv3, RoCE, and NVMe |
| **QEMU `vhost-user` & IVSHMEM** | [`vhost-user` spec](https://www.qemu.org/docs/master/interop/vhost-user.html) · [IVSHMEM](https://www.qemu.org/docs/master/system/devices/ivshmem.html) | Zero-copy block I/O (`vhost-blk-uring`) and display relay (Looking Glass KVMFR) |
| **Linux Module Signing** | [Module Signing](https://docs.kernel.org/admin-guide/module-signing.html) | Secure Boot MOK signing for `vgsp.ko` on Linux `7.0` |
| **Xen Grant Tables & Event Channels** | [Grant Table](https://wiki.xenproject.org/wiki/Grant_Table) · [Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals) | Target transport interfaces for Xen / Qubes Air / OpenXT |

---

## 3. How We Handle Observed Vendor-Internal Drift

Because vendor-internal GSP-RM wire formats, control layouts, and GPU class
encodings are **not** guaranteed stable across NVIDIA driver branches or GPU
generations, Open-IOV isolates them rather than hard-coding assumptions across
the whole driver:

1. **No patches anywhere:** We never patch guest or host drivers to "freeze" an
   internal ABI; instead, we adapt on the host side via per-generation and
   per-driver profiles ([`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md)).
2. **Dated provenance:** Every observed register, RPC ID, control layout, and
   engine quirk carries its exact tested driver/silicon anchor: currently
   **Turing `TU104` / `570.144`** and **Blackwell `GB10` / `580.178.04` &
   `580.196.07`**.
3. **Offline triage before live cycles:** New firmware/driver versions are
   triaged offline with [`Riscv-GSP-RM-Debugger.md`](Riscv-GSP-RM-Debugger.md)
   (`triage` + `version_diff`) and host A/B oracle captures before modifying
   `vgsp.ko`.

---

## 4. Open stability work

* **Freeze `libiov` API & formal YAML profile schemas** once Ampere/Ada/Hopper
  runtime profile loading lands.
* **Graduate stable execution parameters** (pinned hot paths, BAR1 GMMU,
  64-deep GB10B pipelining) from debug module parameters into clean device
  profile configuration.
* **Complete adversarial security hardening** across every untrusted guest
  boundary (RPC parser, pushbuffer validator, GMMU walker).

---

## 5. Related Pages

* [`Host-Module.md`](Host-Module.md) · [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md) · [`Virtual-IO-Internals.md`](Virtual-IO-Internals.md) · [`Project-Goals.md`](Project-Goals.md)
