# Project Status

**Current release: [Open-IOV vGSP 1.0.11](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.11), 27 December 2026.**
Status reviewed 27 December 2026. Use this release for KVM guests across
**Turing (TU104)**, **Ampere (GA102/GA104)**, **Ada Lovelace (AD102/AD10x)**,
**Blackwell PCIe (GB202)**, and **Blackwell SoC (DGX Spark GB10)** on Linux
`6.6` through unmodified Linux `7.5` - see the
[tested combinations](Hardware-Software-Matrix.md) - or enable
[host video output](Host-Video-Output.md) (built in by default via
`VGSP_HOST_VIDEO=1`; runtime opt-in via `vgsp_host_video=1`, with legacy
`vgsp_exp_host_video=1` alias preserved).

## What to install

| Goal | Start here | What to expect |
| --- | --- | --- |
| Give a guest a GPU | [Install and First Run](Install-and-First-Run.md) | Linux host module from source or the `vgsp-dkms_1.0.11_all.deb` / EL10 `.rpm` DKMS packages (`VGSP_HOST_VIDEO=1` built in, `vgsp_host_video=0` runtime default). The VM uses its normal Linux or Windows NVIDIA driver. |
| Run a small guest per job | [GPU Deployment Models](GPU-Deployment-Models.md) | One mdev and one memory budget per VM. The machine model must expose PCIe and VFIO. |
| Run the host and guests together | [Host Video Output](Host-Video-Output.md) | Built in by default in `1.0.11`; opt in at load time with `vgsp_host_video=1`. The driver on the host binds to a software PCIe function (`8000:00:00.0`). |
| Try a different board or firmware | [Porting vGSP](Porting-vGSP.md) | Compare with a working combination first. Discovery of a PCI ID alone does not establish support. |

## What changed in 1.0.11

* **Host-video low-jitter / tear-free display pipeline and async lane lifecycle:**
  * Dedicated `vgsp-disp` kthread (`120-220 us` active / `2-4 ms` idle) taking host `NV_PDISP` vblank and flip-notifier polling off `gsp_emu_0`, with cached `disp_inst` ctxdma lookups, `1 ms` ktime flip retries, immediate `gsp-verbatim` wakeups, and separate critical event-burst accounting.
  * Lowered default host-display GDDR6 promotion floor from `32 MiB` to `2 MiB` with lockless BAR2 VIDMEM pinning/demotion, O(1) `gsp_phys_verbatim_fb_all_gddr6()` scanout skip, `PDISP_RG_DPCA` raster-beam safe fallback for CPU-backed scanout surfaces, and Blackwell `EN1` (`0x611ef0`) head-timing IRQ support.
  * Moved host-video physical HW lane bring-up (`gsp_phys_hw_vas_create`, `gsp_phys_hw_lane_build`, `gsp_phys_hw_ce_lane_build`, initial VAS sync) onto an ordered async workqueue (`VERBATIM_LANE_BUILDING`) outside `verbatim_lock`, dropped `verbatim_lock` across lane teardown (`VERBATIM_LANE_TEARING_DOWN`) and in-place VAS mirror teardown (`gsp_phys_hw_vas_destroy(&vas->hw_vas)`), enabled `lazy_on_kick` for host wire-USERD channels, added per-VAS GDDR6 prepromote quiesce (`500 us` cap + `2 MiB` host multi-lane promote budget) and single batched reconcile TLB invalidation, and switched `verbatim_kthread_fn()` to sub-ms `250 us` `hrtimeout` wakeups when a host client is active while eliminating the `50 ms` busy-spin trap.
* **Multi-kernel DKMS `.deb` and `.rpm` packaging fixes:**
  * Switched all `kernel/Makefile` kernel-header feature probes to Kbuild `$(srctree)` (with `KDIR=${kernel_source_dir} KVER=${kernelver}` in `kernel/dkms.conf`), fixing multi-kernel DKMS builds and split-header trees when the target kernel differs from `uname -r`.
  * Added `/usr/lib/modprobe.d/vgsp-dkms.conf` (`blacklist vgsp`) to `packaging/dkms/build-deb.sh` (matching `vgsp-dkms.spec`) so udev does not auto-load `vgsp.ko` with default parameters at boot while keeping explicit `modprobe vgsp ...` intact, dropped the deprecated `CLEAN=` directive from `kernel/dkms.conf`, and broadened `vgsp-dkms.spec` `%check` to verify every conditional C object source.
* **Head-to-head A/B live verification on Linux 7.5 (`TU104`, `1.0.10` vs `1.0.11`, headless EGLDevice + `vgsp-disp`; external HDMI monitor physically disconnected):**
  * **Display poll gap during 3-round GL+CUDA+Vulkan process churn (`vgsp-disp` vs `gsp_emu_0`):** `>15 ms` gaps **`42 -> 0`** (`100%` eliminated), max gap **`63.131 ms -> 1.003 ms`** (`63x` lower).
  * **Concurrent 60 Hz EGL frame latency during 3-round process churn (`480` frames):** mean `4.595 ms -> 1.367 ms` (`-70.3%`), p50 `1.476 ms -> 0.366 ms` (`-75.2%`), p95 `20.106 ms -> 6.129 ms` (`-69.5%`), p99 `43.829 ms -> 18.698 ms` (`-57.3%`), max `54.183 ms -> 25.117 ms` (`-53.6%`), `dt_sd` `9.678 ms -> 3.410 ms` (`-64.8%`), frames `>16 ms` `31 -> 7` (`-77.4%`), frames `>25 ms` `19 -> 1` (`-94.7%`).
  * **Steady-state 60 Hz EGL frame latency (`240` frames):** mean `1.438 ms -> 0.322 ms` (`4.5x` faster), p50 `1.411 ms -> 0.320 ms` (`4.4x` faster), p99 `1.528 ms -> 0.497 ms`.
  * **Total `vgsp` kthread CPU:** idle (`5 s`) `13.18% -> 6.19%` (`-53.0%`); steady-state 60 Hz (`4 s`) `16.72% -> 10.23%` (`-38.8%`).
  * **Coexistence & Linux 7.5 regression:** `08-host-video.sh` `8/8` PASS, simultaneous Host Video + Linux guest `2g` (`gl_tri`, `gl_rate` `4,314 / 74,966` fps, `vram_scan` `0/67M`) + Win10 guest `4g` (`D3D11 17/17`, D3D12, OpenGL, CUDA, Vulkan + concurrent Host CUDA/GL) PASS, Linux 7.5 `driver_override=open-iov-gsp-phys` PASS (`denied=0`), `DMAR_FAULTS=0`, `guest_ram: active=0`, `faults: seen=0`, `tainted=12288` unchanged, clean zero-reboot bare-metal `nvidia` rebind PASS.
  * **Live DKMS `.deb` / `.rpm` E2E & Run B3 multi-tenant verification (`modprobe vgsp`, `1.0.11`, `srcversion=44980550358BA12CA787E79`):** `vgsp-dkms_1.0.11_all.deb` upgraded via `apt-get install` with zero deprecation warnings, skipped `5.15.0-89-generic` (`rc=77`), and built/MOK-signed/installed `vgsp/1.0.11` across all 4 kernels (`6.8.0-139/151/155-generic`, `7.4.0-linux75-ga79543c10b20`) plus `/usr/lib/modprobe.d/vgsp-dkms.conf`; `vgsp-dkms-1.0.11-1.el10.noarch.rpm` / `.src.rpm` passed `rpmbuild --rebuild` (`30/30` `%check`) and full `almalinux:10` container `dnf install` + EPEL 10 `dkms 3.5.1` build/sign/install (`kernel-devel 6.12.0-264.29.1.el10_3.x86_64`) + clean `dnf remove`; live Run B3 via DKMS `modprobe vgsp` on unmodified Linux 7.5 passed `driver_override=open-iov-gsp-phys` (`denied=0`), `test_multi_tenant.py` (`1,2` VMs: sysfs `6/6`, 1-VM `6,166.9 GFLOP/s` / `296.71 GB/s` D2D, zero-scrub `leaked_words=0`, 1-VM scaling `5,033.6 GFLOP/s` Jain `1.000`, 2-VM `6,561.3 GFLOP/s` Jain `0.990`, 32-stream containment PASS), KVM `intr-view` `5/5` trap-free hits, `DMAR_FAULTS=0`, `guest_ram: active=0`, `faults: seen=0`, `tainted=12288` unchanged, and clean bare-metal `nvidia` rebind.

## What changed in 1.0.10

* **Unmodified Linux 7.5 host kernel compatibility (zero kernel patches, zero regressions on Linux 6.8):**
  * Opted `gsp_phys_driver` (`open-iov-gsp-phys`) into Linux 7.5 Driver Core `support_driver_override = true` (`VGSP_HAVE_DRIVER_SUPPORT_OVERRIDE`), allowing clean `driver_override` binding without `allow_driver_override`, zero `Denied matching` errors, and zero `TAINT_DRIVER_OVERRIDE`.
  * Adapted KVM external write-tracking (`kernel/intr_view.c`) to the Linux 7.5 `struct file *` API (`VGSP_HAVE_KVM_PAGE_TRACK_FILE`), preserving trap-free guest interrupt reads (`5/5` hits on both Linux 7.5 and Linux 6.8).
  * Fixed Linux 7.5 `vmap_pages_range_batched()` 2-MiB huge-PMD promotion in `vgsp_host_video.c` by seeding `[0x600000, 0x800000)` with placeholder pages so `hybrid_bar0` always retains 4-KiB PTEs (`PG_LEVEL_4K`), and added dual-window 16-MiB/32-MiB BAR2 leaf PTE scanning across Turing, Ampere, Ada, and Blackwell.
  * Stripped `.BTF` in `elf-audit` and passed Rust `MITIGATION_RETHUNK`/`RETPOLINE`/`FRAME_POINTER` flags for `VGSP_RUST=1` (`0` objtool warnings).
  * Fixed translated-IOMMU discrete SYSMEM/NISO DMA mapping (`dma_map_page` + `gsp_phys_sysmem_flush_init()` across Turing, Ampere, Ada, and Blackwell), eliminating VT-d DMAR faults (`DMAR_FAULTS=0`).
* **Windows 11 on RTX 5090 (`GB202`, `10de:2b85`, NO PCI ID spoof, GitHub Issue #24):**
  * Added `VGSP_CAP_WINDOWS` + GB202 board PCI IDs, full physical BAR0 PTOP/device-info/fuse copy (`0x22400..0x22fff`, `0x820000..0x823fff`), 57-bit Blackwell `COPY_SERVER_PDES` WDDM VAS handling, R620+ control translation and `0xcbcb` HAGS stripping, VER3 SYSMEM leaf PTE `PCF UNCACHED` (`BIT(3)` when `VOL=1`) fixing stale 96-MiB L2 semaphore reads, VER3 GDDR7 promotion masking, WDDM KMD/VidMm paging VAS/CE exclusion + Blackwell user CE promotion, and Blackwell WDDM NVKV `eng_masks[3,4,9]` omission.
  * Live-verified on **Windows 11 25H2 (build 26200)** with BOTH stock **`621.47`** (CUDA 13.5) and stock WHQL **`572.83`** (CUDA 12.8): Error 0, `nvidia-smi` online, `d3d11_test` `10/10` PASS, `win_d3d12_gl_cuda` `3/3` PASS (D3D12 + OpenGL 4.6 + CUDA), Vulkan `5/5` PASS, `0` TDRs, `faults: seen=0`.
* **GB202 16-GiB ReBAR `vgsp_host_video=1` Host + Guest coexistence:**
  * Accepted sparse (`0x8`/`0x18`) and 512-MiB leaf `PD1` entries in `bar1_validate_pd3()`, prioritized dedicated async DMA `COPY4`/`COPY5` on Blackwell, and fixed VER3 BAR2 PTE latching. Live-verified on RTX 5090 (`16 GiB` ReBAR): simultaneous Host (`79.8 TFLOP/s`, `1,601.9 GB/s`) + Linux guest `gb202-8g` (`84.8 TFLOP/s`, `1,672.8 GB/s`) = `164.6 TFLOP/s` aggregate, `faults: seen=0`.
* **Multi-kernel & 4-GPU live regression on `1.0.10` (`0` GPU faults):**
  * **TU104 Linux 7.5 (`7.4.0-linux75`):** `17/17` live checks PASS (`DMAR_FAULTS=0`, `tainted=12288`, `intr-view` `5/5`), 1-VM `5,182.5`/`5,508.9 GFLOP/s` (`293.8`/`296.1 GB/s`), 2-VM `6,610.5 GFLOP/s` (Jain `0.990`), `leaked_words=0`, `vgsp_host_video=1` `8/8` + Host CUDA/VK/EGL-GL + simultaneous Linux + Win10 5-API PASS, clean rebind.
  * **TU104 Linux 6.8 (`6.8.0-155-generic`):** `17/17` live checks PASS + native `make test-fast` `72/72` PASS (`DMAR_FAULTS=0`, `intr-view` `5/5`), 1-VM `5,193.8`/`5,011.1 GFLOP/s` (`299.9`/`297.4 GB/s`), 2-VM `6,570.0 GFLOP/s` (Jain `0.988`), `vgsp_host_video=1` `8/8` + simultaneous Linux + Win10 5-API PASS, clean rebind.
  * **RTX 3090 (`GA102`):** 1-VM `27.1 TFLOP/s` (`798.8 GB/s`), 2-VM `46.0 TFLOP/s` (Jain `0.980`), `leaked_words=0`, `tools/gpu-tests` `11/11` PASS, clean rebind (`27.5 TFLOP/s`, `812.4 GB/s`), `faults: seen=0`.
  * **RTX 4090 (`AD102`):** 1-VM `75.5 TFLOP/s` (`932.3 GB/s`), 2-VM `155.1 TFLOP/s` (Jain `0.999`), `leaked_words=0`, `tools/gpu-tests` `11/11` PASS, clean rebind (`71.9 TFLOP/s`, `986.1 GB/s`), `faults: seen=0`.
  * **RTX 5090 (`GB202`):** Win11 25H2 `621.47` + `572.83` PASS, Linux MT 1-VM `83.6 TFLOP/s` (`1,929.5 GB/s`), 2-VM `161.0 TFLOP/s` (`3,861.0 GB/s`, Jain `0.999`), `leaked_words=0`, 16-GiB ReBAR `vgsp_host_video=1` Host+Guest `164.6 TFLOP/s`, `tools/gpu-tests` `11/11` PASS, clean rebind (`86.4 TFLOP/s`, `2,398.6 GB/s`), `faults: seen=0`.

## What changed in 1.0.9

* **WDDM and Host Video frame-pacing, latency, and CPU overhead reduction:**
  * Expanded GDDR6 migration bounce buffer to `1 MiB` (`4x256 KiB`) and FB sliding window to `32 MiB` (`16` PDEs), cutting BenQ `2560x1440` display scanout TLB invalidates ~99% (`762 -> 0..12`).
  * Offloaded host-video scanout mirroring from `gsp_emu_0` onto a dedicated `WQ_HIGHPRI` `vgsp-scanout` workqueue, rate-limited periodic `disp_inst_mem` / BAR2 syncs in `gsp-sema-svc`, replaced `HZ=250` jiffy flip/notifier timers with `ktime_get_ns()` (`250 us` notifier polling, `14 ms` periodic / `2 ms` flip scanout), lowered host-display `gsp_emu_0` polling, and reduced `GSP_EMU_POLL_BUSY_US` from `100 us` to `15 us` (dropping `gsp_emu_0` CPU `-73%`).
  * Cached `gsp_phys_dma_domain_identity()` across physical claim lifetime, added O(1) slot hints in `gsp_phys_verbatim_tick_all()`, lowered default `gsp_phys_gddr6_min_off` to `2 MiB` for Windows WDDM guests (while keeping host display clients at `32 MiB`), pinned non-GB10B 256 KiB GPFIFO rings directly from shmem, enabled WDDM GR0 non-stall IRQ forwarding, restricted `gsp_phys_verb_pte_smart` to `GB10B` and WDDM guests, and skipped redundant `svc_note_pte_dirty()` bumps on GDDR6-only fast zero fills.
  * Localhost TU104 Win10 (`621.47`) native `2560x1440` Heaven D3D11 on BenQ `HDMI-1-0` improved from `11.67 UPS` (`p50=82.2 ms` on `1.0.6`) to `25.5-26.5 UPS` (`p50=34.0-35.0 ms`, `stdev=16.1 ms`) with zero-extra-buffer VSync and simultaneous Linux guest (`620.85.02`) + Host Video (`620.73.04`) CUDA/EGL/Vulkan coexistence.
* **5-GPU re-validation on `1.0.9` (`0` GPU faults across all 5 architectures):**
  * **DGX Spark (`GB10`, `aarch64` Linux `7.0` MOK-signed):** `25,944.6 GFLOP/s` 1-VM (`227.19 GB/s` D2D), `50,036.5 GFLOP/s` 2-VM (`192.9%`, `423.46 GB/s` D2D, Jain `1.000`), `leaked_words=0`, fault containment PASS, clean bare-metal rebind, `dsv41.service` active.
  * **RTX 3090 (`GA102`):** `24,811.0 GFLOP/s` 1-VM, `49,571.2` 2-VM (Jain `1.000`), `89,288.7` 4-VM (`3,049.51 GB/s` D2D, Jain `0.925`), Vulkan 7/7, OpenGL 2/2 (`43,564` frames), `vram_scan` `0/67M`, simultaneous `vgsp_host_video=1` Host (`23,398.4`) + Guest (`28,610.5`), clean rebind (`25,221.3`), `faults: seen=0`.
  * **RTX 4090 (`AD102`):** `73,153.1 GFLOP/s` 1-VM, `139,345.4` 2-VM (Jain `1.000`), `283,356.3` 4-VM (`3,617.05 GB/s` D2D, Jain `0.993`), Vulkan 7/7, OpenGL 2/2 (`50,495` frames), `vram_scan` `0/67M`, simultaneous `vgsp_host_video=1` Host (`77,457.1`) + Guest (`73,519.8`), clean rebind (`73,843.4`), `faults: seen=0`.
  * **RTX 5090 (`GB202`):** `87,109.1-89,074.7 GFLOP/s` 1-VM (`1,985.8-2,043.1 GB/s` GDDR7 D2D), `175,792.3` 2-VM (Jain `0.9999`), `340,821.4` 4-VM (`7,209.16 GB/s` D2D, Jain `0.9990`), Vulkan 7/7, OpenGL 2/2, `vram_scan` `0/67M`, `47.24 GB` zero-scrub, clean rebind (`86,625.6 GFLOP/s`, `2,149.49 GB/s` D2D), `faults: seen=0`. Live-verified GB202 `vgsp_host_video=1` `8000:00:00.0` FSP-EMEM probe + `nvidia-drm` init + simultaneous guest CUDA (`88,266.3 GFLOP/s`; GB202 VER3 host BAR2 PTE scanner remains follow-up work), and live Windows 10 guest boot with unmodified `nvdriver-windows v0.3.0` (GB202 FSP COT + GMCAPI + VER3 VAS + promoted CE `0xcab5` submission with `0` GPU faults) and official `621.47` adapter enumeration.

## What changed in 1.0.8

* **Live bare-metal validation across RTX 3090 (GA102), RTX 4090 (AD102), and RTX 5090 (GB202):**
  * **RTX 3090 (`GA102`, `10de:2204`):** `25,244.1 GFLOP/s` 1-VM (`99.9%` of bare metal `25,274.5`), D2D `829.11 GB/s`, 1/2/4-VM multi-tenant (Jain `0.999998` / `0.9562`), `zero_scrub leaked_words=0`, Vulkan `7/7`, OpenGL `2/2`, `vram_scan` `0/67M`, simultaneous `vgsp_host_video=1` Host (`27,999.4`) + Guest (`25,236.5`), clean zero-reboot bare-metal rebind, `faults: seen=0`.
  * **RTX 4090 (`AD102`, `10de:2684`):** full Ada Lovelace support (`AD102`/`AD10x` family, `0x9000` bootloader + scrubber, 64 MiB per-lane slice + 512 MiB PMA ctx arena, `ADA_A`/`ADA_COMPUTE_A`). `75,955.8 GFLOP/s` 1-VM (`99.9%` of bare metal `76,052.7`), D2D `896.6–958.0 GB/s`, 1/2/4-VM multi-tenant (`307,074.1` agg, Jain `0.9994`), `zero_scrub leaked_words=0`, Vulkan `7/7`, OpenGL `2/2` (`5,799 / 36,321 FPS`), `vram_scan` `0/67M`, simultaneous `vgsp_host_video=1` Host (`78,618.6`) + Guest (`79,287.4`), clean zero-reboot bare-metal rebind, `faults: seen=0`.
  * **RTX 5090 (`GB202`, `10de:2b85`):** 5-level Blackwell VER3 BAR2/BAR1/GMMU walks, `BLACKWELL_B` (`0xce97`/`0xcec0`), dynamic `KGR_GET_CONTEXT_BUFFERS_INFO` (1664 B), 64 MiB per-lane slice + 512 MiB GDDR7 PMA ctx arena, `VGSP_CAP_RUNLIST_TOKEN` (`GR0 + COPY0..9`) + `BIT(30)` ESCHED doorbell, VER3 compressible-kind sanitization, discrete `WFI + L2_FLUSH_DIRTY` GR tails, `CA6F` `host_get_cached`, and post-quiesce PCIe FLR for zero-reboot FSP-COT reload. `87,015.9 GFLOP/s` 1-VM (`100.3%` of bare metal `86,799.3`), D2D `1,865–1,944 GB/s`, 1/2/4-VM multi-tenant (`341,353.5` agg, Jain `0.9998`), `47.24 GB` zero-scrub `leaked_words=0`, Vulkan `7/7`, OpenGL `2/2` (`5,869 / 58,080 FPS`), `vram_scan` `0/67M`, `faults: seen=0`.
* **DGX Spark (`GB10`, `aarch64` Linux `7.0.0-1019-nvidia`) zero-regression:** `25,938.6 GFLOP/s` 1-VM, `49,848.8 GFLOP/s` 2-VM (Jain `0.999`), `leaked_words=0`, fault containment PASS, clean bare-metal rebind, `dsv41.service` `DeepSeek-V4.1-Flash-1214` serving cleanly, `faults: seen=0`.
* **Host Video Output promoted out of experimental:** built in by default (`VGSP_HOST_VIDEO=1`), runtime opt-in `vgsp_host_video=1` (legacy `vgsp_exp_host_video=1` alias preserved).
* **Upstream `nova-core` ABI v2 dual-backend + opt-in Rust isolation core:** live-booted on Linux `7.4.0` (`CONFIG_RUST=y`, exported patch in `patches/nova-core/`), plus opt-in `#![no_std]` Rust isolation core (`VGSP_RUST=1`, `0` by default) and PR #17 `NV_PFB_NISO_FLUSH_SYSMEM_ADDR` early-claim + teardown hardening (credit: `@mkmark`, `@zachshallbetter`).
* **Direct identity DMA probe (`gsp_phys_probe_direct_identity_dma`):** empirically verifies 1:1 DMA when no IOMMU domain exists while keeping translated IOMMU fail-closed, unlocking nested-virt cloud VMs and `iommu=off` hosts.

## What changed since 1.0.0

* **Experimental host acceleration (1.0.5).** Merged behind a dual feature flag (`VGSP_EXP_HOST_VIDEO=0` / `vgsp_exp_host_video=0` by default). Enables stock unmodified host `nvidia` + `nvidia-modeset` + `nvidia-drm` on virtual PCIe `8000:00:00.0` alongside isolated KVM guests. Default builds compile out every host-video symbol and parameter (`47/47` `make test-fast`, `elf-audit` PASS).
* **Multi-hour soak hardening (1.0.5).** Hardened `gsp-verbatim`, `gsp-sema-svc`, and `bar1_mmu` for multi-hour simultaneous multi-OS and multi-tenant workloads (`kvzalloc`/`kvmalloc` for high-order VAS/scan buffers, strict client-scoped VAS aliases, WDDM alias slot reuse & PDB-first lane resolution, `mmap_write_lock` PTE zap serialization, per-channel CE init-release state, time-sliced RAM scans with `kernel_read()` readahead, atomic GB10B 2 MiB huge-leaf splits, pre-dedup GFX VAS filtering & recycled-PDB eviction).
* **Packaging (1.0.4–1.0.5).** [The DKMS builder](https://git.vgpu.io/open-iov.git/tree/packaging/dkms/build-deb.sh?id=1.0.5) packages the module source. [The DKMS configuration](https://git.vgpu.io/open-iov.git/tree/kernel/dkms.conf?id=1.0.5) requires Linux 6.6 or newer. Release `1.0.5` includes `vgsp-dkms_1.0.5_all.deb` and a SHA-256 checksum. That version floor is not a test result for every later kernel.
* **Guest compatibility.** The [driver matrix](Guest-Drivers-and-Operating-Systems.md) includes Linux `570.144`..`620.85.02` and Windows 10 `572.83`..`621.47` on TU104, plus `580.196.07` and `620.85.02` on GB10. The board still runs its own GSP firmware. Queue framing, initialization payloads and control sizes are translated at the virtual interface.
* **Device selection.** The [parent lookup](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.5) can select a PCI address (`gsp_phys_bdf`). The type table includes experimental GA102 and GB202 profiles as well as TU104 and GB10. The new profiles need physical validation.
* **Host lifecycle.** Release builds separate debug controls from operational builds (`VGSP_DEBUG=0`, `0` `W=1` / `checkpatch.pl` errors across `kernel/`). See [The Host Module](Host-Module.md) and the [release changes](https://github.com/arthurrasmusson/open-iov/compare/1.0.4...1.0.5).

## What has been measured

These are verified reference and release runs from December 2026. Each result
describes the listed setup.

| Setup | Observation | Evidence and limits |
| --- | --- | --- |
| TU104 `EXP=0`, two Linux guests (`1.0.5`, 17 Dec 2026) | 6/6 sysfs checks, `zero_scrub` `leaked_words=0`, 1-VM `4383.8 GFLOP/s` (Jain `1.000`), 2-VM `3176.7 GFLOP/s` (`80.0%`, Jain `0.996`), 32-stream containment PASS, `faults: seen=0`, clean bare-metal `nvidia-smi` rebind without reboot. | [What the tests establish](GMMU-Multi-Tenant-Protection.md). |
| TU104 `EXP=1`, 3-hour 3-OS hybrid soak (`1.0.5`, 17 Dec 2026) | 297/297 consecutive cycles (`10,802 s`): Host `620.73.04-open` (BenQ `2560x1440@60.5Hz` Reverse PRIME `+343,541` flips + CUDA/VK/GL + `08-host-video.sh` 61/61 × 8/8) + Win10 `621.47` (D3D11 `17/17`×297, D3D12/VK/GL/CUDA×297, Heaven 75×) + Linux `620.85.02` (CUDA/VK/GL×297, Heaven 74×) with both Looking Glass viewers live. `2,707,297` RPCs, flat `ioremap_live=28` and VRAM, `faults: seen=0`, `0` critical/unexpected kernel warnings. | [Experimental Host Acceleration](Host-Video-Output.md). |
| Two GB10 nodes (`1.0.5`, 17 Dec 2026) | 90-min `EXP=0` `DeepSeek-V4.1-Flash-1017` `TP=2` (49/49 PASS) + `EXP=0` 2-VM multi-tenant (`39,375.7 GFLOP/s`, `444.16 GB/s` agg D2D, Jain `0.941`, `leaked_words=0`) + `EXP=1` host+VM coexistence (`25,757.1 GFLOP/s`) + 90-min `EXP=1` `TP=2` (49/49 PASS, `pp32k` up to `2999.7 tok/s`), `faults=0/0`, clean rebind on both nodes. | [Performance](Performance.md), [RoCE](P2PDMA-and-RoCE-RDMA.md) and [storage](Vhost-Blk-Uring-Storage.md). |
| TU104, Linux `570.144` (5 Dec 2026) | 15/15 CUDA checks, FP16 GEMM 21.79 TFLOPS, device copies 300.6 to 318.3 GB/s. | [Performance](Performance.md) and [Linux graphics and compute capture](https://files.vgpu.io/files/open-iov-vgsp-1080p60-showcase-20261205). |
| TU104, Windows 10 `572.83` (11 Dec 2026) | Stock WDDM, Direct3D 11/12, CUDA. Unigine Heaven D3D11 ran at 60 to 77 FPS; Crysis Remastered Mission 1 ran with `0` faults. | [Windows graphics](DirectX.md) and [Looking Glass capture](https://files.vgpu.io/files/crysis-remastered-win10-vgsp-medium-20261211). |

## Open work

Independent isolation review, configurable GPU scheduling policies, granular
mdev profiles across additional GPU families, physical validation of GA102/GB202,
upstream `nova-core` evaluation, Windows on additional GPU families, discrete
VRAM export for peer DMA, video engines, live migration and additional
hypervisor transports remain distinct work items. See the
[project plan](Project-Plan.md) for the evidence each needs.
