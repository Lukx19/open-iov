# Project Status

**Current release: [Open-IOV vGSP 1.0.5](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.5), 17 December 2026.**
Status reviewed 17 December 2026. Use this release for KVM guests on the
[tested combinations](Hardware-Software-Matrix.md), or opt in to
[experimental host acceleration](Host-Video-Output.md) via its dual feature flag
(`VGSP_EXP_HOST_VIDEO=1` at build time and `vgsp_exp_host_video=1` at load time;
disabled by default).

## What to install

| Goal | Start here | What to expect |
| --- | --- | --- |
| Give a guest a GPU | [Install and First Run](Install-and-First-Run.md) | Linux host module from source or the `vgsp-dkms_1.0.5_all.deb` package (`VGSP_EXP_HOST_VIDEO=0` default). The VM uses its normal Linux or Windows NVIDIA driver. |
| Run a small guest per job | [GPU Deployment Models](GPU-Deployment-Models.md) | One mdev and one memory budget per VM. The machine model must expose PCIe and VFIO. |
| Run the host and guests together | [Experimental Host Acceleration](Host-Video-Output.md) | Opt-in build and load flags shipped in `1.0.5` (disabled by default). The driver on the host binds to a software PCIe function (`8000:00:00.0`). |
| Try a different board or firmware | [Porting vGSP](Porting-vGSP.md) | Compare with a working combination first. Discovery of a PCI ID alone does not establish support. |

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
