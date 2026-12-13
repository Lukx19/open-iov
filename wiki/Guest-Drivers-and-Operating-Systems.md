# Guest Drivers and Operating Systems

> **Unmodified guest OS and GPU driver compatibility matrix for Open-IOV `vgsp.ko` (`v1.0.2`, 2026-12-13).**
> Open-IOV requires **zero guest driver patches** and **zero guest kernel modifications**: guests run stock NVIDIA OpenRM / WHQL drivers or open-source Rust drivers (`nvdriver` / `nvdriver-windows`) directly over standard VFIO-mdev passthrough.

See also: [Hardware and Software Matrix](Hardware-Software-Matrix.md), [Install and First Run](Install-and-First-Run.md), [Performance](Performance.md), and [DirectX](DirectX.md).

---

## 1. Supported Guest Operating Systems

| Guest OS | Architecture | Host GPU Family | Status (`v1.0.2`) | Verified Workloads |
|---|---|---|---|---|
| **Ubuntu 24.04 LTS** (`6.8.0-155-generic`) | `x86_64` | Turing (`TU104`, RTX 20-series) | **Reference** | CUDA `12.8` / `13.5`, PyTorch, vLLM CUDA Graphs, OpenGL 4.6, Vulkan 1.4, DXVK-Native (Half-Life 2), multi-tenant 2-VM isolation + zero-scrub (`0` faults) |
| **Windows 10 (21H2 / 19044, WDDM 2.7)** | `x86_64` | Turing (`TU104`, RTX 20-series) | **Supported** | Direct3D 11 & 12, OpenGL 4.6, Vulkan 1.4, CUDA `12.8` / `13.5`, Looking Glass B8 DXGI (`KVMFR`), Unigine Heaven 4.0, Crysis Remastered (`0` faults) |
| **Ubuntu 24.04 LTS** (`6.8.0-155-generic`) | `aarch64` | Blackwell SoC (`GB10`, DGX Spark, SM `12.1`) | **Supported** | CUDA `13.0` / `13.5`, OpenGL 4.6, Vulkan 1.4, PyTorch SM `12.1`, 2-node `DeepSeek-V4.1-Flash-1017` `TP=2` over dual-rail ConnectX-7 RoCE + `vhost-blk-uring` (`0` faults) |
| **Windows 11 / Other Linux Distros** | `x86_64` / `aarch64` | Turing / Blackwell | **Community / Untested** | Standard VFIO-mdev PCIe device + WDDM / OpenRM; community validation reports welcome |

---

## 2. Verified Stock NVIDIA Guest Drivers

Open-IOV's dual-mode GSP-RM control plane dynamically detects the guest's wire protocol at boot — supporting legacy `v0` queues (`570`–`610`) as well as R620+ `MSGQ v2.0` + `MCTP v2` + `GMCAPI`/`NVKV` framing (`620`–`621`) and translating version-sensitive control payloads across mismatched host firmware and guest driver generations.

| Guest Driver Branch | OS & Arch | CUDA UMD | Verified Host Target | Host GSP Firmware | Status |
|---|---|---|---|---|---|
| **NVIDIA `570.144`** (OpenRM) | Linux `x86_64` | `12.8` | Turing `TU104` | `570.144` (`gsp-570.144.bin`) | **Reference** |
| **NVIDIA `620.85.02`** (OpenRM, R620) | Linux `x86_64` | `13.5` | Turing `TU104` | `570.144` (`gsp-570.144.bin`) | **Reference (`v1.0.2`)** |
| **NVIDIA WHQL `572.83`** (`nvlddmkm.sys`) | Windows 10 `x86_64` | `12.8` | Turing `TU104` | `570.144` (`gsp-570.144.bin`) | **Supported** |
| **NVIDIA WHQL `621.47`** (`nvlddmkm.sys`, R620) | Windows 10 `x86_64` | `13.5` | Turing `TU104` | `570.144` (`gsp-570.144.bin`) | **Supported (`v1.0.2`)** |
| **NVIDIA `580.196.07`** (OpenRM) | Linux `aarch64` | `13.0` | Blackwell `GB10` (DGX Spark) | `580.178.04` (`gsp_ga10x.bin`) | **Supported** |
| **NVIDIA `620.85.02`** (OpenRM, R620) | Linux `aarch64` | `13.5` | Blackwell `GB10` (DGX Spark) | `580.178.04` (`gsp_ga10x.bin`) | **Supported (`v1.0.2`)** |

### Cross-Version R620 Translation Highlights (`v1.0.2`)

* **Turing R620 (`620.85.02` Linux / `621.47` Windows)**: `vgsp.ko` translates R620 `MCTP v2` + `GMCAPI`/`NVKV` init, wide `FIFO_GET_DEVICE_INFO_TABLE` (`3468 B`), `GR_GET_GLOBAL_SM_ORDER` (`20 B` entries), and reports `TU104_MAX_WARPS_PER_SM = 32` (`64` warps/TPC) so R620 D3D11 UMDs emit legal `NVC597_SET_PS_WARP_WATERMARKS` (`<= 0x40`).
* **Blackwell `GB10` R620 (`620.85.02` `aarch64` over `580.178.04` GSP-RM)**: `vgsp.ko` parses the R620 `"FMC "` (`0x20434d46`) `GSP_FMC_BOOT_PARAMS` layout (`wpr` at `+0x48`, `libos` at `+0x88`), preserves `NV_MMU_PTE_KIND_SMSKED_MESSAGE` (`0x0f`) SKED-reflected work-creation PTEs across 4 KiB / 64 KiB / 2 MiB page sizes (enabling CUDA Graph `forkJoinScheduler` / `conditionalScheduler` / CDP on both GMMU v2 and v3), adds a 2-tier 512 MiB `PD0` snapshot cache, and translates `0x20800a41` (`8204 <-> 20492 B`), `0x20800a26` floorsweeping masks (`MAX_GPC 32 <-> 64`), `0x20800a30` PPC masks, `0x20800a22` / `0x2080121b` SM order (`18 B <-> 20 B`, including `>64 KiB` fallback), `0x20800102` GPU info, and R620-only CE/UVM/MIG controls cleanly.

---

## 3. Open-Source Rust Guest Drivers (`nvdriver` & `nvdriver-windows`)

Open-IOV `v1.0.2` runs **unmodified upstream** [`nvdriver`](https://github.com/nvdriver/nvdriver) (Linux) and supports **unmodified upstream** [`nvdriver-windows`](https://github.com/nvdriver/nvdriver-windows) (Windows WDDM) directly without requiring guest patches; our upstream PRs ([`#1441`](https://github.com/nvdriver/nvdriver/pull/1441) and [`#56`](https://github.com/nvdriver/nvdriver-windows/pull/56)) are optional enhancements:

| Rust Guest Driver | Guest OS | Target GPU | Unmodified Upstream Support (`v1.0.2`) | Optional Upstream PR |
|---|---|---|---|---|
| **[`nvdriver`](https://github.com/nvdriver/nvdriver)** (`nvidia_rs.ko` + `nvidia_rs_uvm_bridge.ko`) | Ubuntu 24.04 `x86_64` | Turing `TU104` (`turing-2g`, CUDA `13.5` UMD) | **Verified unmodified (`c1121e0`)**: `nvidia-smi`, `canary` (`0` mismatches), `bench` (`3945.7 GFLOPS`, `289.52 GB/s` D2D, `0` faults, `ZERO_OOPS`; `CAP_SYS_ADMIN` needed with `620.85.02` UMD for upstream `0x20802a0c`) | [nvdriver/nvdriver#1441](https://github.com/nvdriver/nvdriver/pull/1441) (`296.45 GB/s` D2D / `8100.9 GFLOPS` at P0 boost) |
| **[`nvdriver-windows`](https://github.com/nvdriver/nvdriver-windows)** (`nvdriver_wddm.sys`) | Windows 11 24H2/25H2 (WDDM 3.2) / Windows 10 (19044, WDDM 2.7) | Blackwell `GB202` (`0x2b85`) / Turing `TU104` (`0x1e04` / `0x1e81`) | **Host protocol supported (`905d972`)**: GB202 FSP-COT 12-byte NVDM (`0x16`/`0x20`) + R620 MCTP v2 + `GMCAPI`/`NVKV` + `0x1183a4`/`0xad00bc`/`0x92000` shadows (upstream targets Windows 11 WDDM 3.2) | [nvdriver/nvdriver-windows#56](https://github.com/nvdriver/nvdriver-windows/pull/56) (adds Windows 10 WDDM 2.7 paging fix + `TU104` `Status=OK`, DXGI/D3D11/`cuInit` PASS) |

### Host Interop Improvements in `vgsp.ko` (`v1.0.2`)

* **Unmodified `nvdriver` & `nvdriver-windows` Compatibility**: Scopes virtual-display `0x20810108` / `VGX` / `0xa080..0xa084` reporting strictly to Xorg display-HAL clients so unmodified headless `nvdriver` passes R620->R580 checks and skips `0xa080`; unifies `mdev->uuid` across `GET_GSP_STATIC_INFO`, `GMCAPI_CMD_GSP_INIT`, and `GPU_GET_GID_INFO` (`0x2080014a`) so `UVM_REGISTER_GPU` matches unconditionally; defaults GB10 PCI subsystem ID to NVIDIA reference `0x21ec`; accepts 12-byte FSP NVDM `0x16`/`0x20` queries and shadows `0x1183a4` & `0xad00bc`.
* **`NV906F_CTRL_GET_CLASS_ENGINEID` (`0x906f0101`)**: Per-channel object tracking resolves GR-shared CE objects allocated with empty params to `TU104_RM_ENGINE_CE0` (`9`), preventing `NV_PPBDMA_INTR_1_HCE_ILLEGAL_CLASS`.
* **Demand-Paged BAR0 PRAMIN VMA**: Maps `[0x700000..0x800000)` as an isolated 6th sparse VFIO mmap region with `BAR0_WINDOW` zap synchronization, eliminating multi-minute PRAMIN clear stalls during `nvdriver` boot.
* **BAR1-to-GDDR6 Promotion & VIDMEM `USERD` Pinning**: Unpins static 1:1 BAR1-zeroed VRAM before Host PMA GDDR6 promotion (`nv_vgpu_bar1_unpin_for_gddr6`) and pins VIDMEM `USERD` blocks, unlocking full GDDR6 bandwidth for `nvdriver`.

---

## 4. Same-Host A/B Benchmarks (`v1.0.2`, 2026-12-12)

### 4.1 Linux `x86_64` on Turing `TU104` (`turing-2g`, `2048 MiB`, CUDA `13.5`)

| Metric | Stock OpenRM `620.85.02` | Rust `nvdriver` (`nvidia_rs.ko` + PR #1441) | Ratio |
|---|---|---|---|
| **D2D Bandwidth (GDDR6)** | `294.84 GB/s` | **`296.45 GB/s`** | **100.5%** |
| **FP32 Compute (`bench`)** | `3975.0 GFLOPS` (base) | **`8100.9 GFLOPS`** (P0 boost; `3978` base) | **100%+** |
| **H2D / D2H Bandwidth** | `4.22 / 4.27 GB/s` | `4.12 / 4.11 GB/s` | 97% |
| **64 MB × 10 Canary** | `57.9 ms` (`0` mismatches) | `182.0 ms` (`0` mismatches) | PASS |
| **Kernel Stability** | `ZERO_OOPS`, `0` faults | `ZERO_OOPS`, `0` faults | PASS |

### 4.2 Linux `aarch64` on DGX Spark Blackwell `GB10` (`gb10-128g`, SM `12.1`)

| Metric (`gb10_bench`) | Stock OpenRM `580.196.07` (CUDA `13.0`) | Stock OpenRM `620.85.02` (CUDA `13.5`) |
|---|---|---|
| **D2D 256 MiB** | `245.26 GB/s` (`2.19 ms`) | `219.82 GB/s` (`2.44 ms`) |
| **H2D / D2H Pinned 64 MiB** | `56.22 / 56.20 GB/s` | `55.85 / 56.25 GB/s` |
| **4 KiB Kernel Launch Latency** | `19.94 µs` | **`17.44 µs`** |
| **4 KiB D2D / H2D Latency** | `20.72 / 30.37 µs` | **`18.33 / 17.59 µs`** |
| **Alloc + Map (2 MiB / 64 MiB)** | `1.111 ms` / `20.396 ms` | **`0.887 ms` / `1.953 ms`** |
| **cuBLAS FP32 / FP16 (`4096³`)** | `5.87 / 10.10 TFLOP/s` | `5.75 / 9.91 TFLOP/s` |

### 4.3 Windows 10 `x86_64` on Turing `TU104` (`turing-4g`, `4096 MiB`, Looking Glass B8 DXGI)

| Metric | Stock WHQL `621.47` (`nvlddmkm.sys`) | Rust `nvdriver-windows` (`nvdriver_wddm.sys` + PR #56) |
|---|---|---|
| **WDDM PnP & Stability** | `Status=OK`, `0` faults | `Status=OK`, `0` BSODs, `0` faults |
| **`nvidia-smi.exe`** | `621.47`, CUDA `13.5`, `4096 MiB` | `621.47` UMD, CUDA `13.5`, `4096 MiB` |
| **DXGI + D3D11 (`d3d_test.exe`)** | PASS (`FL 11_1`, `CreateTexture2D`/`ClearRTV`/`Flush`) | PASS (`FL 11_1`, `CreateTexture2D`/`ClearRTV`/`Flush`) |
| **CUDA Driver Init (`cuInit`)** | PASS (`4096 MiB`, `CC 7.5`, `48` SMs) | PASS (`cuInit=0`, `4096 MiB`, `CC 7.5`, `48` SMs) |
| **CUDA Compute & 3D Games** | `4554.6–5926.5 GFLOPS`, `canary 430 ms` (`0` mismatches), Unigine Heaven 4.0 & Crysis Remastered (`0` faults) | Awaits upstream Turing GSP-RM / `hw_exec` submission support in `nvdriver-windows` |

---

## 5. Quick Setup Notes by Guest Driver

* **Stock Linux OpenRM (`570.144` / `580.196.07` / `620.85.02`)**: Install with `-m=kernel-open`. When upgrading from a packaged `.ko.zst` driver on Ubuntu, remove stale `/lib/modules/$(uname -r)/updates/dkms/nvidia*.ko.zst` files before running `depmod -a && update-initramfs -u`.
* **Stock Windows 10 WHQL (`572.83` / `621.47`)**: Load `vgsp.ko` with `vdisp_display_fuse=1 vdisp_pci_dev=0x1e81 vdisp_pci_subdev=0x13a0`, place `pcie-root-port` before `virtio-serial-pci`, install stock `nv_dispi.inf`, and preserve `RmForceGridDisplayless=1` and `GridSupportQuadro=1` for Looking Glass B8 DXGI capture.
* **Rust `nvdriver` (Linux)**: Build unmodified upstream `make modules && make uvm-bridge` (PR `#1441` is optional), load with `compat_chardev_major=1 uvm_sysfs_compat=1 ga10x_gsp_rm=580 driver_version=620.85.02` (with `gsp_tu10x.bin` `580.178.04`), and bind the vGPU PCI BDF via `new_id`. Attach the VFIO mdev behind a QEMU `pcie-root-port` on `q35`.
* **Rust `nvdriver-windows` (Windows 11 / Windows 10)**: Enable `bcdedit /set testsigning on`, install the test-signed `nvdriver_wddm.inf` package (unmodified upstream targets Windows 11 24H2/25H2 WDDM 3.2; PR `#56` adds optional Windows 10 `19044` WDDM 2.7 + `TU104` support), wire `UserModeDriverName` / `OpenGLDriverName` / `D3D12DriverName` to the local `621.47` DriverStore UMDs, and stage `nvcubins.bin` alongside `nvdriver_wddm.sys` for `nvcuda64.dll` initialization.
