# Upstream Linux Kernel Submission Readiness (`vgsp`)

> **Living readiness ledger** tracking Open-IOV `vgsp.ko` upstream Linux kernel
> engagement with `kvm@vger.kernel.org`, `nova-gpu@lists.linux.dev`,
> `dri-devel@lists.freedesktop.org`, `nouveau@lists.freedesktop.org`,
> `linux-pci@vger.kernel.org`, and `linux-kernel@vger.kernel.org`.
>
> **Updated:** 2026-12-23 (`v1.0.9` baseline on `master`: Turing `TU104`,
> Ampere `GA104`/`GA102`, Ada `AD102`, Blackwell `GB202`/`GB10` re-validated;
> `nova-core` ABI v2 auxiliary-bus prototype and opt-in `#![no_std]` Rust
> isolation core merged; Dec 19-23 LKML `[RFC]` feedback and `guidelines.rst`
> alignment audit recorded below).

---

## 1. LKML `[RFC]` Feedback and Architectural Convergence (2026-12-19 to 2026-12-23)

Thread archive:
`https://lore.kernel.org/all/ej_U2pF-aqS60dreyWnTAn4m_wJ8RtfHCNK1UkBJ3cdllQDH-qVlbT3psKJkHQ7aGzKEJsbo8W536CjEHUqqwb4H8WzhDsHDjen2NYAwcj8=@vgpu.io/T/`

Key inputs received on LKML:

1. **Danilo Krummrich (`dakr@kernel.org`, 2026-12-19):**
   Reiterated that **Nova (`drivers/gpu/nova-core/`)** is the designated
   upstream solution for GSP-capable NVIDIA GPUs and the Linux kernel does not
   accept duplicate driver efforts upstream.
2. **Upstream `vfio/nova-vgpu` v6 (`2026-12-18`, Simon Song / Zhi Wang /
   Danilo Krummrich):**
   `drivers/vfio/pci/nova-vgpu/main.rs` on `drm-rust-next` explicitly requires
   SR-IOV PFs booted with `VgpuMode::Enabled` and refuses to enable VFs
   otherwise. Non-SR-IOV consumer and workstation GPUs (GeForce / non-vGPU-mode
   parts) remain outside the scope of `vfio/nova-vgpu`.
3. **Silas Mueller (`silasmue/Caraxes`, 2026-12-23):**
   Agreed that emulating GSP for unmodified stock guest drivers is the right
   direction for consumer GPUs, while arguing against placing full guest
   PCI/GSP-RM protocol emulation in kernel space. From his Rust `vfio-user`
   prototype (`Caraxes`), he proposed a **minimal kernel interface** exposing
   only what userspace cannot safely or efficiently enforce:
   - Fixed VRAM partitions and scheduling time-slices per VM/process.
   - Kernel-validated GPU page-table (GMMU) updates (not safe in userspace
     holding `CAP_SYS_ADMIN`).
   - Per-channel GPU page fault delivery to the owning domain (enabling real
     UVM inside VMs).
   - Direct GPU interrupt delivery to the VM.

### Strategic Takeaway: Converged Upstream Direction

Two independent implementations (`vgsp` in kernel VFIO/mdev and `Caraxes` in
userspace `vfio-user`) converged on the same minimal kernel trust boundary, and
aligning that boundary on top of **`nova-core`** satisfies Danilo's
no-duplication rule while dramatically reducing upstream kernel maintenance
risk:

| Layer | Where It Lives Upstream | Responsibility |
|---|---|---|
| **1st-level PCI / GSP owner** | Upstream `drivers/gpu/nova-core/` | Single PCI owner, VBIOS/FWSEC/Falcon/FSP/GSP boot, firmware version isolation, `GpuMm`, `GIN` interrupts |
| **Minimal mediation boundary (proposed upstream target)** | Small interface on `nova-core` (for 2nd-level kernel or `vfio-user` consumers) | Disjoint VRAM slices + mandatory CE teardown zero-scrub + comptag/kind containment; kernel-validated VER2/VER3 GMMU updates; isolated runlist/TSG channels + per-channel fault routing; direct non-stall IRQ (`irqfd`/`eventfd`) & doorbell fast path |
| **Guest PCI / GSP-RM protocol emulation** | Out-of-tree `vgsp.ko` (today, kernels 6.6-7.4+ with stock QEMU) or userspace `vfio-user` device (upstream path) | Driver-version-specific guest GSP-RM RPC mediation (R570-R620, Linux/Windows WDDM) without forcing 100k+ LOC of protocol emulation into `linux-next` |

---

## 2. Architecture Tracks in This Repository (`v1.0.8` on `master`)

Both tracks previously prototyped in PR #12 (`feat/nova-core-adoption`) and
PR #13 (`feat/rust-isolation-components`) are now **merged into `master`** as
of `v1.0.8`:

| Track | Status in `master` (`v1.0.8`) | 1st-Level GPU/GSP Owner | Language Boundary | Best Fit |
|---|---|---|---|---|
| **Track C (Converged Upstream Proposal): Minimal `nova-core` Mediation Interface** | Proposed follow-up to LKML thread (2026-12-23) | Upstream `drivers/gpu/nova-core/` (`drm-rust-next`) | Minimal kernel trust boundary (Rust in `nova-core` + typed interface) backing either `vfio-user` or a thin VFIO consumer | Upstream Linux inclusion without duplicating `nova-core` or carrying guest GSP-RM RPC emulation in-tree |
| **Track B (Merged): `nova-core` 2nd-Level Auxiliary-Bus Client + Opt-In Rust Isolation Core** | Merged on `master` (`VGSP_NOVA_CORE=1`, `VGSP_RUST=1`, `patches/nova-core/0001-*.patch`) | Upstream `drivers/gpu/nova-core/` via `auxiliary_bus` (`nova-core.vgsp`), ABI v2 (`vgsp_nova_core_abi.h`), with automatic fallback | C VFIO/mdev shell + firmware-independent C ABI + optional `#![no_std]` Rust validator (`rpc.rs`, `gmmu.rs`, `vram.rs`, `nova_abi.rs`) | Concrete working reference of a non-fork 2nd-level `nova-core` consumer on Linux `7.4+` |
| **Track A (Shipping Out-of-Tree Baseline): Standalone Pure-C VFIO Driver** | Merged & shipping on `master` (`v1.0.8`, `.deb` / EL10 `.rpm` DKMS) | Self-contained `vgsp.ko` (`request_firmware()` only, zero embedded firmware) | 100% C (Linux `6.6` to `7.4+`, `x86_64` and `aarch64`) | Production out-of-tree users on LTS kernels (`6.6`-`7.3`), stock QEMU/KVM, and `GB10` SoCs today |

---

## 3. Hard Upstream Acceptance Gates (Current Assessment, `v1.0.8`)

| # | Upstream Kernel Gate | Current State (`2026-12-23`, `v1.0.8`) | Status | Remaining Pre-Upstream-Patch Action |
|---|---|---|---|---|
| 1 | `W=1` compiler warnings (`DEBUG={0,1}`) | **0 warnings, 0 errors** across default, `VGSP_HOST_VIDEO=0`, `VGSP_NOVA_CORE=0`, and `VGSP_RUST=1` on `x86_64` and `aarch64` | **READY** | None |
| 2 | `scripts/checkpatch.pl --strict` | **0 errors, 0 warnings** on all new/modified kernel code; **0 errors** across `kernel/` | **READY** | Keep clean on any new upstream patch series |
| 3 | `SPDX-License-Identifier: GPL-2.0` & `MODULE_*` metadata | 100% compliant (`//` in `.c`, `/* */` in `.h`), deduplicated `MODULE_*` | **READY** | None |
| 4 | Release attack surface (`VGSP_DEBUG=0` & `elf-audit`) | **`ELF AUDIT PASS`**: `0` forbidden debug/fault hooks; `00-static.sh` `46/46` PASS | **READY** | Prune remaining out-of-tree bring-up module params for any in-tree series |
| 5 | `EXPORT_SYMBOL` hygiene | `12` `EXPORT_SYMBOL_GPL` (down from `206`) | **READY** | Remove out-of-tree test exports in upstream patches |
| 6 | Firmware loading (`request_firmware()` only) | **100% `request_firmware()`** with `MODULE_FIRMWARE()` declarations; zero embedded firmware or registry hex arrays in `kernel/` | **READY** | None |
| 7 | Upstream `nova-core` tree alignment | `patches/nova-core/0001-*.patch` (+1,383/-34) applies cleanly to `torvalds/linux v7.4` (`nova-core`), but exposes raw `Cmdq` RPC pass-through which violates `Documentation/gpu/nova/core/guidelines.rst` (no firmware-version leakage across the 2nd-level driver API) | **OUT-OF-TREE PROTOTYPE ONLY** | Replace raw RPC pass-through with typed, firmware-version-independent primitives (`VramSlice`, `GmmuSpace`, `HwChannel`, `FaultEventFd`, `NonstallIrqFd`) aligned with `drm-rust-next` (`vgpu/vgpu_api.rs` and `vfio/nova-vgpu` v6) once maintainers confirm direction |
| 8 | Out-of-tree `LINUX_VERSION_CODE` `#ifdef`s | Isolated in `include/vgsp_compat.h` & `mdev_compat.c` | **OUT-OF-TREE ONLY** | Strip completely when formatting patches against `drm-rust-next` / `linux-next` |
| 9 | Monolith decomposition & scope | `kernel/` is ~210.8k LOC (`gsp_sema_service.c` 76.9k, `gsp_phys_booter.c` 71.1k) | **SCOPED DOWN BY TRACK C** | Moving guest GSP-RM emulation to userspace (`vfio-user`) avoids upstreaming large monoliths; any in-tree kernel interface stays small and bisectable (`<2,500` LOC per patch) |
| 10 | `sparse` (`C=1`) endianness / `__iomem` / `__user` audit | `sparse` not yet installed/run in CI | **PENDING** | Run `C=1` on any C patches proposed upstream |
| 11 | Multi-generation live silicon verification | **5 GPU generations PASS (`faults: seen=0`)**: Turing `TU104` (3h 3-OS soak, Win10 WHQL + Linux), Ampere `GA104` (`RTX A4000`) & `GA102` (`RTX 3090`, 99.9% BM, 1/2/4-VM, VK/GL, Host+Guest), Ada `AD102` (`RTX 4090`, 99.9% BM, 1/2/4-VM, VK/GL, Host+Guest), Blackwell `GB202` (`RTX 5090`, 100.3% BM `87,015.9 GFLOP/s`, 2/4-VM Jain `0.9998`, `47.24 GB` CE zero-scrub `leaked_words=0`, VK 7/7, GL 2/2, FLR reload), Blackwell `GB10` (`DGX Spark`, `aarch64` Linux `7.0` Secure Boot, 2-VM `49,848.8 GFLOP/s`, `leaked_words=0`, `TP=2` RoCE) | **VERIFIED** | Re-verify after any interface refactoring; live-retest GB202 `vgsp_host_video=1` on next RTX 5090 run |

---

## 4. Honest Readiness Verdict (`2026-12-23`)

* **Should we push the full standalone 210k-LOC `vgsp.ko` directly to `linux-next`?**
  **No.** Danilo Krummrich confirmed upstream will not accept a duplicate PCI/GSP
  driver alongside `nova-core`, and Silas Mueller's `Caraxes` feedback reinforces
  that full guest GSP-RM protocol emulation does not need to live in kernel space
  if the kernel exposes the right isolation primitives.
* **What IS ready right now?**
  1. **LKML follow-up reply (Dec 23):** Engage constructively with Silas and
     Danilo / VFIO / DRM maintainers to ask whether `nova-core` will accept a
     minimal, firmware-version-independent mediation interface for non-SR-IOV
     GPUs (VRAM slices + CE zero-scrub + comptag isolation, kernel-validated
     VER2/VER3 GMMU updates, isolated channels + per-channel fault routing,
     direct non-stall IRQ/doorbell eventfd path).
  2. **Out-of-tree DKMS `v1.0.8`:** Ships today for Linux `6.6`-`7.4+` with
     stock QEMU/KVM and bare-metal multi-tenant performance across 5 NVIDIA
     generations while upstream `nova-core` APIs mature.

---

## 5. Target Upstream Maintainers & Lists (Verified Against `torvalds/linux v7.4-rc7` `MAINTAINERS` and `lore.kernel.org`)

| Subsystem | Maintainers / Lists |
|---|---|
| **VFIO / mdev** | Alex Williamson `<alex@shazbot.org>`, Jason Gunthorpe `<jgg@nvidia.com>`, Kevin Tian `<kevin.tian@intel.com>`, Kirti Wankhede `<kwankhede@nvidia.com>`, `kvm@vger.kernel.org` |
| **DRM / `nova-core` / Rust** | Danilo Krummrich `<dakr@kernel.org>`, Alexandre Courbot `<acourbot@nvidia.com>`, Alice Ryhl `<aliceryhl@google.com>`, Dave Airlie `<airlied@redhat.com>`, Simona Vetter `<simona.vetter@ffwll.ch>`, Lyude Paul `<lyude.paul@maintainer.cc>`, `nova-gpu@lists.linux.dev`, `dri-devel@lists.freedesktop.org`, `nouveau@lists.freedesktop.org` |
| **PCI / LKML** | Bjorn Helgaas `<bhelgaas@google.com>`, `linux-pci@vger.kernel.org`, `linux-kernel@vger.kernel.org` |
| **Community (`Caraxes` / `vfio-user` thread participant)** | Silas Mueller `<github@silasmueller.de>` |

See also:
* [Nova-Core Adoption Debate](https://open-iov.org/index.php/Nova-Core_Adoption_Debate)
* [Nova-Core Integration](https://open-iov.org/index.php/Nova-Core_Integration)
* [Rust Isolation Components](https://open-iov.org/index.php/Rust_Isolation_Components)
* [Upstream Readiness](https://open-iov.org/index.php/Upstream_Readiness)
