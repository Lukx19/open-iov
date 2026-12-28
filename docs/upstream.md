# Upstream Linux Kernel Submission Readiness (`vgsp`)

> **Living readiness ledger** tracking Open-IOV `vgsp.ko` upstream Linux kernel
> engagement with `kvm@vger.kernel.org`, `nova-gpu@lists.linux.dev`,
> `dri-devel@lists.freedesktop.org`, `nouveau@lists.freedesktop.org`,
> `linux-pci@vger.kernel.org`, and `linux-kernel@vger.kernel.org`.
>
> **Updated:** 2026-12-27 (`v1.0.12` baseline on `master`: merged and generalized
> PR #20 across all consumer and workstation GPUs - lifetime safety, reconcile
> TLB batching, 64 GiB GDDR6 promotion, raw-mode guest compression, strict RM
> reply sequence matching, single-lane containment, WDDM SW strip, AD103/AD104/
> AD106/AD107 + GB202 PRO board support, Blackwell R580 CE fast-scrub, multi-
> instance NVENC0..2/NVDEC0..2, and dynamic multi-VRAM scaling - on top of
> `v1.0.11` host-video `vgsp-disp`/async-lanes and `v1.0.10` unmodified Linux
> `7.5` + Linux `6.8` + 6-GPU live silicon verification across `TU104`, `GA104`,
> `GA102`, `AD106`, `AD102`, `GB202`, and `GB10`; `nova-core` ABI v2 auxiliary-bus
> prototype and opt-in `#![no_std]` Rust isolation core merged; Dec 19-23 LKML
> `[RFC]` thread and our Dec 23 follow-up on keeping mediated vGPU in-kernel
> under GPLv2 on `nova-core` recorded below).

---

## 1. LKML `[RFC]` Feedback and Architectural Direction (2026-12-19 to 2026-12-23)

Thread archive:
`https://lore.kernel.org/all/ej_U2pF-aqS60dreyWnTAn4m_wJ8RtfHCNK1UkBJ3cdllQDH-qVlbT3psKJkHQ7aGzKEJsbo8W536CjEHUqqwb4H8WzhDsHDjen2NYAwcj8=@vgpu.io/T/`

Our Dec 23 follow-up permalink:
`https://lore.kernel.org/all/dJvMI4I5o5J2-6pnZQMOriQjOIDf7YnXqItGHJVC9rqrQ4UFUq6xu58W_-fWZItSWdRtI3R0F3ajAFnrXJOMM1Fj6iIanCX0ktjK7xIGpfM=@vgpu.io/`

Key messages on the thread:

1. **Danilo Krummrich (`dakr@kernel.org`, 2026-12-19):**
   Reiterated that **Nova (`drivers/gpu/nova-core/`)** is the designated
   upstream solution for GSP-capable NVIDIA GPUs and the Linux kernel does not
   accept duplicate driver efforts upstream (`3.Early-stage.html`).
2. **Upstream `vfio/nova-vgpu` v6 (`2026-12-18`, Simon Song / Zhi Wang /
   Danilo Krummrich):**
   `drivers/vfio/pci/nova-vgpu/main.rs` on `drm-rust-next` explicitly requires
   SR-IOV PFs booted with `VgpuMode::Enabled` and refuses to enable VFs
   otherwise. Non-SR-IOV GeForce, workstation, and embedded GPUs remain outside
   the scope of `vfio/nova-vgpu`.
3. **Silas Mueller (`silasmue/Caraxes`, 2026-12-23):**
   Agreed that emulating GSP for unmodified stock guest drivers is the right
   direction for consumer GPUs, while questioning whether GSP-RM mediation
   should live in kernel space versus a userspace `vfio-user` VMM backed by
   kernel VRAM/pagetable/fault/interrupt primitives.
4. **Arthur Rasmusson (`arthur@vgpu.io`, 2026-12-23, `List-ID: <nova-gpu.lists.linux.dev>`):**
   - Accepted `nova-core` as the single upstream PCI and GSP owner (no
     duplicate PCI/GSP boot code, no dumping our out-of-tree C driver into
     `linux-next`).
   - Explicitly retracted raw GSP command-queue RPC pass-through from our
     earlier auxbus prototype (`PR #12`) in compliance with
     `Documentation/gpu/nova/core/guidelines.rst`.
   - Committed to building an upstream 2nd-level `vgsp` auxiliary driver
     incrementally in Rust per `Documentation/gpu/nova/guidelines.rst` (using
     the planned `nova-core C API` only where VFIO/mdev glue needs C) as the
     primitives in `Documentation/gpu/nova/core/todo.rst` mature.
   - Anchored our preference for keeping mediated vGPU **in-kernel under GPLv2
     on `nova-core`** (exposing standard VFIO/mdev rather than splitting
     GSP-RM mediation into a userspace daemon) to five criteria and our
     published project goals (`https://open-iov.org/index.php/Project_Goals`):
     1. Security and isolation boundary (VRAM slices, CE teardown zero-scrub,
        PTE kind/comptag sanitization, VER2/VER3 GMMU validation, BAR1
        translation, per-channel fault containment).
     2. Avoiding a permanent custom uAPI burden (exposing only standard
        VFIO/mdev to QEMU while keeping GPU primitives kernel-internal and
        freely refactorable alongside `nova-drm`).
     3. Shared `nova-core` `todo.rst` infrastructure (`drm_buddy` VRAM
        allocator, BAR2/instmem, MMU/PT, FIFO/GR/CE, VFN IRQ, `vGPU manager
        API`) and bounded guest churn (a single `570.144` physical GSP release
        already mediates R570 through R621 Linux, Windows WHQL, and
        `nvdriver-windows` across Turing, Ampere, Ada, and Blackwell).
     4. Hot-path performance (native channels, USERD/doorbells, `eventfd`/`irqfd`
        non-stall IRQs without userspace round-trips).
     5. Durable GPLv2 user freedom (avoiding the VGX/GRID userspace split that
        enabled license servers, SKU allowlists, and lock-out of GeForce and
        embedded GPUs; userspace owns KVM/QEMU hypervisor policy, orchestration,
        mdev sizing, and display frontends).
   - Offered immediate near-term value to `nova-core`: review, live 5-GPU
     hardware testing (`TU104`, `GA102`, `AD102`, `GB202`, `GB10`), and
     multi-VM VFIO test coverage aligned with `todo.rst`'s `CI pipeline`.

### Target Upstream Architecture

| Layer | Where It Lives Upstream | Responsibility |
|---|---|---|
| **1st-level PCI / GSP owner** | Upstream `drivers/gpu/nova-core/` | Single PCI owner, VBIOS/FWSEC/Falcon/FSP/GSP boot, firmware-version-independent traits, `drm_buddy` VRAM, BAR2/instmem, MMU/PT, FIFO/GR/CE, VFN IRQ, `vGPU manager API` |
| **2nd-level in-kernel mediated vGPU driver** | Upstream Rust 2nd-level `nova-core` auxiliary driver exposing VFIO `mdev` (alongside SR-IOV `vfio/nova-vgpu`) | Disjoint VRAM slice enforcement + mandatory CE teardown zero-scrub + PTE kind/comptag sanitization, VER2/VER3 GMMU mirroring, direct hardware channel/TSG/doorbell execution, non-stall IRQ delivery, per-channel fault containment, and versioned guest GSP-RM mediation |
| **Userspace hypervisor / policy** | Stock QEMU/VFIO, libvirt, Looking Glass / SPICE | VM lifecycle, PCI topology, sysfs mdev profile selection and sizing, display frontends (zero proprietary daemon or custom GPU-isolation uAPI) |

---

## 2. Architecture Tracks in This Repository (`v1.0.12` on `master`)

Both tracks previously prototyped in PR #12 (`feat/nova-core-adoption`) and
PR #13 (`feat/rust-isolation-components`) are merged into `master`:

| Track | Status in `master` (`v1.0.12`) | 1st-Level GPU/GSP Owner | Language Boundary | Best Fit |
|---|---|---|---|---|
| **Track C (Target Upstream Design): In-Kernel Rust 2nd-Level `nova-core` VFIO/mdev Driver** | Proposed in Dec 23 LKML follow-up; aligned with `Documentation/gpu/nova/core/todo.rst` | Upstream `drivers/gpu/nova-core/` (`drm-rust-next`) | Incremental Rust 2nd-level auxiliary driver behind typed, firmware-independent `nova-core` traits (standard VFIO/mdev only) | Long-term upstream Linux inclusion covering non-SR-IOV GeForce, workstation, embedded, and datacenter GPUs under GPLv2 |
| **Track B (Out-of-Tree Prototype): `nova-core` Auxiliary-Bus Client + Opt-In Rust Isolation Core** | Merged on `master` (`VGSP_NOVA_CORE=1`, `VGSP_RUST=1`, `patches/nova-core/0001-*.patch`) | Local patched `nova-core` via `auxiliary_bus` (`nova-core.vgsp`), ABI v2 (`vgsp_nova_core_abi.h`), automatic fallback | C VFIO/mdev shell + optional `#![no_std]` Rust validator (`rpc.rs`, `gmmu.rs`, `vram.rs`, `nova_abi.rs`) | Out-of-tree integration prototype only (raw `Cmdq` RPC pass-through must be replaced with typed traits before any upstream submission) |
| **Track A (Shipping Out-of-Tree Baseline): Standalone Pure-C VFIO Driver** | Shipping on `master` (`v1.0.12`, `.deb` / EL10 `.rpm` DKMS) | Self-contained `vgsp.ko` (`request_firmware()` only, zero embedded firmware) | 100% C (Linux `6.6` to unmodified `7.5`, `x86_64` and `aarch64`) | Production out-of-tree users on LTS and latest kernels (`6.6`-`7.5`), stock QEMU/KVM, and `GB10` SoCs today |

---

## 3. Hard Upstream Acceptance Gates (Current Assessment, `v1.0.12`)

| # | Upstream Kernel Gate | Current State (`2026-12-27`, `v1.0.12`) | Status | Remaining Pre-Upstream-Patch Action |
|---|---|---|---|---|
| 1 | `W=1` compiler warnings (`DEBUG={0,1}`) | **0 warnings, 0 errors** across default, `VGSP_HOST_VIDEO=0`, `VGSP_NOVA_CORE=0`, `VGSP_RUST=1`, and `VGSP_DEBUG=0` on Linux `6.8` and unmodified Linux `7.5` (`x86_64` and `aarch64`) | **READY** | None |
| 2 | `scripts/checkpatch.pl --strict` | **0 errors, 0 warnings, 0 checks** on all new/modified kernel code; **0 errors** across `kernel/` | **READY** | Keep clean on any new upstream patch series |
| 3 | `SPDX-License-Identifier: GPL-2.0` & `MODULE_*` metadata | 100% compliant (`//` in `.c`, `/* */` in `.h`), deduplicated `MODULE_*` | **READY** | None |
| 4 | Release attack surface (`VGSP_DEBUG=0` & `elf-audit`) | **`ELF AUDIT PASS`**: `0` forbidden debug/fault hooks (`.BTF` stripped); `00-static.sh` `52/52` PASS; `make test-fast` `82/82` PASS | **READY** | Prune out-of-tree bring-up module params in any in-tree series |
| 5 | `EXPORT_SYMBOL` hygiene | `12` `EXPORT_SYMBOL_GPL` (down from `206`) | **READY** | Remove out-of-tree test exports in upstream patches |
| 6 | Firmware loading (`request_firmware()` only) | **100% `request_firmware()`** with `MODULE_FIRMWARE()` declarations; zero embedded firmware or registry hex arrays in `kernel/` | **READY** | None |
| 7 | Upstream `nova-core` tree alignment | `patches/nova-core/0001-*.patch` applies cleanly to `torvalds/linux v7.4` (`nova-core`), but exposes raw `Cmdq` RPC pass-through which violates `Documentation/gpu/nova/core/guidelines.rst` | **OUT-OF-TREE PROTOTYPE ONLY** | Contribute to and adopt typed, firmware-independent `nova-core` base API and `vGPU manager API` traits from `todo.rst` (shared with `nova-drm` and `vfio/nova-vgpu`) |
| 8 | Out-of-tree `LINUX_VERSION_CODE` `#ifdef`s | Isolated in `include/vgsp_compat.h`, `mdev_compat.c`, and compile-time header probes (`VGSP_HAVE_DRIVER_SUPPORT_OVERRIDE`, `VGSP_HAVE_KVM_PAGE_TRACK_FILE`) | **OUT-OF-TREE ONLY** | Strip completely when formatting patches against `drm-rust-next` / `linux-next` |
| 9 | Incremental Rust decomposition | Shipping out-of-tree `kernel/` is ~212k LOC C (serving 6.6-7.5 standalone) | **INCREMENTAL TRACK C** | Never dump out-of-tree C monolith into `linux-next`; build cleanly in Rust on `nova-core` auxiliary bus in small bisectable series as `todo.rst` primitives land |
| 10 | `sparse` (`C=1`) endianness / `__iomem` / `__user` audit | `sparse` not yet installed/run in CI | **PENDING** | Run `C=1` on any C glue patches proposed upstream |
| 11 | Multi-generation live silicon verification | **5 GPU generations / 6 discrete+SoC boards PASS (`faults: seen=0`)** across Linux `6.8` & unmodified Linux `7.5` (`v1.0.12`): Turing `TU104` (Linux 7.5 + Linux 6.8 PASS, `DMAR_FAULTS=0`, zero `TAINT_DRIVER_OVERRIDE`, `rpc_corr: strict`, KVM `intr-view` 5/5, Host Video steady 60 Hz `0.282 ms` + Linux + Win10 5-API), Ampere `GA104` (`RTX A4000`, 2-VM `31.0 TFLOP/s`, `run.sh 14/14`, `vk_compr`/`vk_raster`/`vk_game`) & `GA102` (`RTX 3090`, 2-VM `49.2 TFLOP/s`, `run.sh 14/14`, `vk_compr`/`vk_raster`/`vk_game`, Host+Guest CUDA), Ada `AD106` (`RTX 4060 Ti 16GB`, 2-VM `37.9 TFLOP/s`, `run.sh 14/14`, `vk_compr`/`vk_raster`/`vk_game`, Host Video) & `AD102` (`RTX 4090 48GB`, dynamic `22x2G` `44 GiB`, 2-VM `146.8 TFLOP/s`, `run.sh 14/14` incl. floor-swept `NVENC1/NVENC2`, `vk_compr`/`vk_raster`/`vk_game`), Blackwell `GB202` (`RTX 5090`, 2-VM `168.8 TFLOP/s` / `2,849 GB/s`, `run.sh 13/13` with CE fast-scrub, `vk_raster`/`vk_game`, Host+Guest CUDA, Windows 11 25H2 `572.83` + `621.47` full 5-API PASS with 0 TDRs), Blackwell `GB10` (`DGX Spark`, `aarch64` Linux `7.0` Secure Boot, 2-VM `50.0 TFLOP/s`, Jain `1.000`, `leaked_words=0`) | **VERIFIED** | Offer this multi-GPU live rig for `nova-core` `Tested-by:` and multi-VM VFIO CI coverage |

---

## 4. Target Upstream Maintainers & Lists (Verified Against `torvalds/linux v7.4` `MAINTAINERS` and `lore.kernel.org`)

| Subsystem | Maintainers / Lists |
|---|---|
| **VFIO / mdev** | Alex Williamson `<alex@shazbot.org>`, Jason Gunthorpe `<jgg@nvidia.com>`, Kevin Tian `<kevin.tian@intel.com>`, Kirti Wankhede `<kwankhede@nvidia.com>`, Zhi Wang `<zhiw@nvidia.com>`, `kvm@vger.kernel.org` |
| **DRM / `nova-core` / Rust** | Danilo Krummrich `<dakr@kernel.org>`, Alexandre Courbot `<acourbot@nvidia.com>`, Alice Ryhl `<aliceryhl@google.com>`, Dave Airlie `<airlied@redhat.com>`, Simona Vetter `<simona.vetter@ffwll.ch>`, Lyude Paul `<lyude.paul@maintainer.cc>`, `nova-gpu@lists.linux.dev`, `dri-devel@lists.freedesktop.org`, `nouveau@lists.freedesktop.org` |
| **PCI / LKML** | Bjorn Helgaas `<bhelgaas@google.com>`, `linux-pci@vger.kernel.org`, `linux-kernel@vger.kernel.org` |
| **Thread participant (`Caraxes`)** | Silas Mueller `<github@silasmueller.de>` |

See also:
* [Project Goals](https://open-iov.org/index.php/Project_Goals)
* [System Overview](https://open-iov.org/index.php/System_Overview)
* [Nova-Core Adoption Debate](https://open-iov.org/index.php/Nova-Core_Adoption_Debate)
* [Nova-Core Integration](https://open-iov.org/index.php/Nova-Core_Integration)
* [Rust Isolation Components](https://open-iov.org/index.php/Rust_Isolation_Components)
* [Upstream Readiness](https://open-iov.org/index.php/Upstream_Readiness)
