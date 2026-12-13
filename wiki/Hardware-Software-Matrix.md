# Hardware and Software Matrix

> **What Open-IOV runs on today, what is in progress, and what adding a new
> hardware or software combination requires.** "Supported" here is literal:
> tested end to end on real silicon with published evidence, never "should
> probably work". Canonical sources:
> [`../docs/06-portability/hardware-software-matrix.md`](../docs/06-portability/hardware-software-matrix.md)
> and [`../docs/06-portability/03-device-validation-and-porting-sequence.md`](../docs/06-portability/03-device-validation-and-porting-sequence.md).

Status: **`v1.0.2` (2026-12-13)**. See also [Guest Drivers and Operating Systems](Guest-Drivers-and-Operating-Systems.md) for the full stock + open-source Rust guest driver matrix and A/B benchmarks.

---

## 1. Support Ladder

| Level | Meaning |
|---|---|
| **Reference** | Continuously tested; regressions block merges and releases |
| **Supported** | End-to-end validated on physical hardware with documented bring-up and regression checks |
| **Community Fork** | Active community implementation outside `master` (credited & linked) |
| **Experimental** | Partial bring-up or requires manual configuration |
| **Target** | Architecture designed for it; bring-up ahead |

---

## 2. Host Platforms

| Platform | Status | Verified Stack & Capabilities (`v1.0.2`, 2026-12-13) |
|---|---|---|
| **`x86_64` + NVIDIA Turing (`TU104`: RTX 2080 / 2080 SUPER / 2080 Ti)** | **Reference** | Linux `6.8` (native `mdev.ko`), stock Linux `570.144` & **`620.85.02`**, stock Windows 10 WHQL `572.83` & **`621.47`**, unmodified Rust **`nvdriver`**, Host PMA GDDR6 VRAM (`300.6–318.3 GB/s`), P0 boost, Direct3D 11/12, OpenGL 4.6, Vulkan 1.4, DXVK-Native, 15/15 CUDA, PyTorch, vLLM CUDA Graphs, Looking Glass & 1080p60 zero-copy BAR1 display, multi-tenant VRAM quotas + zero-scrub + 2-VM isolation, `229 ms` clean host rebind |
| **`aarch64` + NVIDIA Blackwell `GB10` (`GB20B` / DGX Spark, `10de:2e12`, SM `12.1`)** | **Supported** | Linux `7.0.0-1019-nvidia` (`kernel/mdev_compat.c`, MOK Secure Boot signed), SEC2 EMEM COT v2 + `580.178.04/gsp_ga10x.bin`, 0FB unified memory, 5-level 57-bit GMMU v3 + 2 MiB `PD0.big` + 512 MiB `PD0` snapshot cache + `SKED_REFLECTED` CUDA Graph work creation + ARM SMMUv3 up to 128 GiB, stock guest `580.196.07` (CUDA `13.0`) & **`620.85.02`** (CUDA `13.5`), OpenGL 4.6 + Vulkan 1.4 + PyTorch + 2× DGX Spark `DeepSeek-V4.1-Flash-1017` `TP=2` RoCE & `vhost-blk-uring` bare-metal parity, `11 ms` clean host rebind |
| **`x86_64` + NVIDIA RTX 3090 (Ampere `GA102`)** | **Community Fork** | Rust community fork by Luke Hubbard ([`luke/open-iov-rs`](https://github.com/luke/open-iov-rs)), see [`Projects.md`](Projects.md) |
| **`x86_64` + Ampere / Ada Lovelace consumer (in-tree `vgsp.ko`)** | **Target** | Profile + measured hardware bring-up; contributors welcome |
| **`x86_64` + Hopper / datacenter** | **Target** | Profile + MIG-aware multi-tenant scheduling policy |
| **`aarch64` + Grace-Hopper (`GH200`) / Grace-Blackwell (`GB200`/`GB300`)** | **Target** | Builds directly on verified GB10 `aarch64` / Linux 7.0 / 5-level GMMU v3 port |

---

## 3. Guest Operating Systems & Drivers

> Full driver-by-driver matrix (stock NVIDIA `570`–`621.47` + open-source Rust `nvdriver` / `nvdriver-windows`) and same-host A/B benchmarks: **[Guest Drivers and Operating Systems](Guest-Drivers-and-Operating-Systems.md)**.

| Guest OS | Status | Verified Capabilities (Pure `-vga none`, Zero Guest Patches) |
|---|---|---|
| **Linux `x86_64`** (Ubuntu 24.04, stock `570.144` & **`620.85.02`**, Rust **`nvdriver`**) | **Reference** | 15/15 CUDA `12.8`/`13.5`, PyTorch, vLLM CUDA Graphs, OpenGL 4.6 (`~244 FPS` DOOM), Vulkan 1.4 (`~89 FPS` DOOM), Half-Life 2 DXVK-Native (`93–114 FPS`), Rust `nvdriver` `296.45 GB/s` D2D / `8100.9 GFLOPS`, multi-tenant 2-VM concurrent isolation + zero-scrub (`leaked_words=0`), 0 faults |
| **Windows 10 `x86_64`** (stock WHQL `572.83` & **`621.47`**, Rust **`nvdriver-windows`**, Looking Glass KVMFR) | **Supported** | Direct3D 11 & 12, OpenGL 4.6, Vulkan 1.4, CUDA `12.8`/`13.5`; Unigine Heaven 4.0 D3D11 (`60–77 FPS`) & OpenGL (`38+ FPS`); Crysis Remastered (Medium, `1280×800`) full Mission 1 gameplay with `0` graphical glitches and `0` faults ([`DirectX.md`](DirectX.md)); Rust `nvdriver-windows` clean WDDM/DXGI/D3D11/`cuInit` bring-up (`4096 MiB`, `48` SMs) |
| **Linux `aarch64`** (Ubuntu 24.04, stock `580.196.07` & **`620.85.02`**, `virtio-iommu-pci`) | **Supported** | OpenGL 4.6 (`glmark2` 1,556 / 3,139 FPS peak), Vulkan 1.4 (`vkmark` 1,204 / 1,276 FPS peak), Geometry & Mesh Shaders, PyTorch SM 12.1 (`67.3 TFLOPS` FP8), CUDA `13.0`/`13.5` (`17.44 µs` kernel latency on `620.85.02`), 2-node DeepSeek-V4.1-Flash `TP=2` bare-metal parity |

---

## 4. Hypervisors & Transports

| Hypervisor | Status | Transport & External Documentation |
|---|---|---|
| **KVM + QEMU** | **Reference** | [Linux VFIO](https://docs.kernel.org/driver-api/vfio.html) / [VFIO-mdev](https://docs.kernel.org/driver-api/vfio-mediated-device.html) (`mdev.ko` or `mdev_compat.c`) + `eventfd`/`irqfd` + optional `tools/vhost-blk-uring` ([QEMU Docs](https://www.qemu.org/docs/master/)) |
| **libvirt** | **Supported** | Same VFIO `mdev` transport via `<hostdev mode='subsystem' type='mdev'>` |
| **Xen** (incl. Argo / OpenXT) | **Target** | Xen device model + [Xen Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table) + [Xen Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals) ([Xen Docs](https://xenbits.xen.org/docs/)) |
| **Qubes OS / Qubes Air** | **Target** | Compartmentalized VMs; per-compartment GPU ([`High-Assurance-Platform-AI-and-Collaboration.md`](High-Assurance-Platform-AI-and-Collaboration.md)) |
| **Cloud Hypervisor / crosvm** | **Experimental** | Standard Linux VFIO / `vhost-user` transport; validation welcome |

---

## 5. Observed Driver & Firmware Anchors (Stability Labelling)

> **Vendor-internal interfaces:** Unlike Linux VFIO/IOMMUFD/KVM UAPI, NVIDIA's
> internal GSP-RM RPC layouts, class IDs, and GMMU entry encodings carry **no
> vendor guarantee of forward or backward compatibility**. Every supported
> combination is anchored to exact dated observations:

| Anchor | Guest Driver (Observed) | Host GSP Firmware (Observed) | Observation Window |
|---|---|---|---|
| **Turing `TU104` (Linux)** | Stock NVIDIA **`570.144`** (CUDA `12.8`), **`620.85.02`** (CUDA `13.5`), Rust **`nvdriver`** | `nvidia/tu102/gsp/gsp-570.144.bin` | 2026-10 through 2026-12 |
| **Turing `TU104` (Windows 10)** | Stock WHQL NVIDIA **`572.83`** (CUDA `12.8`), **`621.47`** (CUDA `13.5`), Rust **`nvdriver-windows`** | `nvidia/tu102/gsp/gsp-570.144.bin` | 2026-12 |
| **Blackwell `GB10` (Linux)** | Stock NVIDIA **`580.196.07`** (CUDA `13.0`), **`620.85.02`** (CUDA `13.5`) | `nvidia/580.178.04/gsp_ga10x.bin` (`.fwsignature_gb20y`) + `gb20b_boot_bundle.bin` | 2026-12 |

Currently, `vgsp.ko` selects Turing vs. Blackwell runtime behavior from PCI
device ID (`nv_vgpu_find_parent_gpu()` / `is_gb10b`); wiring declarative YAML
profiles under `config/` onto the live module load path is an active
portability goal.

---

## 6. Adding Support for a New GPU, Driver, or Hypervisor

We actively welcome external contributors adding new GPUs and platforms! Start
with:
1. [`Developer-Onboarding.md`](Developer-Onboarding.md) and [`../CONTRIBUTING.md`](../CONTRIBUTING.md).
2. [`../docs/06-portability/03-device-validation-and-porting-sequence.md`](../docs/06-portability/03-device-validation-and-porting-sequence.md): exact evidence bundle, ladder verification, and hardware safety checklist.
3. [`Riscv-GSP-RM-Debugger.md`](Riscv-GSP-RM-Debugger.md): off-hardware firmware triage (`./risc-v-gsp-rm-debugger.sh triage`).
