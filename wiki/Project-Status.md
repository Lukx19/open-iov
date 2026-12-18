# Project Status

**Current release: [Open-IOV vGSP 1.0.4](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.4), 14 December 2026.**
Status reviewed 16 December 2026. Use this release for KVM guests on the
[tested combinations](Hardware-Software-Matrix.md). The optional virtual GPU
for Linux host applications is on a separate development branch.

## What to install

| Goal | Start here | What to expect |
| --- | --- | --- |
| Give a guest a GPU | [Install and First Run](Install-and-First-Run.md) | Linux host module from source or the release DKMS package. The VM uses its normal Linux or Windows NVIDIA driver. |
| Run a small guest per job | [GPU Deployment Models](GPU-Deployment-Models.md) | One mdev and one memory budget per VM. The machine model must expose PCIe and VFIO. |
| Run the host and guests together | [Experimental Host Acceleration](Host-Video-Output.md) | Opt-in development build. The driver on the host binds to a software PCIe function. This is not in the 1.0.4 package. |
| Try a different board or firmware | [Porting vGSP](Porting-vGSP.md) | Compare with a working combination first. Discovery of a PCI ID alone does not establish support. |

## What changed since 1.0.0

* **Packaging.** [The DKMS builder](https://git.vgpu.io/open-iov.git/tree/packaging/dkms/build-deb.sh?id=1.0.4) packages the module source. [The DKMS configuration](https://git.vgpu.io/open-iov.git/tree/kernel/dkms.conf?id=1.0.4) requires Linux 6.6 or newer. The release includes `vgsp-dkms_1.0.4_all.deb` and a SHA-256 checksum. That version floor is not a test result for every later kernel.
* **Guest compatibility.** The [driver matrix](Guest-Drivers-and-Operating-Systems.md) includes Linux `620.85.02` and Windows 10 `621.47` on TU104. The board still runs its own GSP firmware. Queue framing, initialization payloads and control sizes are translated at the virtual interface.
* **Device selection.** The [parent lookup](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n470) can select a PCI address. The [type table](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n506) includes experimental GA102 and GB202 profiles as well as TU104 and GB10. The new profiles need physical validation.
* **Host lifecycle.** The release separates debug builds from operational builds, updates BAR1 snapshot handling and includes checks on control sizes and interrupt handling. See [The Host Module](Host-Module.md) and the [release changes](https://github.com/arthurrasmusson/open-iov/compare/1.0.0...1.0.4).

## What has been measured

These are separate reference runs from December 2026. Each result describes
the listed setup. They are not a simultaneous performance claim or a retest
of every configuration on the latest commit.

| Setup | Observation | Evidence and limits |
| --- | --- | --- |
| TU104, Linux `570.144` | 15/15 CUDA checks, FP16 GEMM 21.79 TFLOPS, device copies 300.6 to 318.3 GB/s | [Performance](Performance.md) and [Linux graphics and compute capture](https://files.vgpu.io/files/open-iov-vgsp-1080p60-showcase-20261205). |
| TU104, Windows 10 `572.83` | Stock WDDM, Direct3D 11/12, CUDA. Unigine Heaven D3D11 ran at 60 to 77 FPS. | [Windows graphics](DirectX.md) and [Looking Glass capture](https://files.vgpu.io/files/crysis-remastered-win10-vgsp-medium-20261211). |
| GB10, Linux `580.196.07` | OpenGL, Vulkan and CUDA ran on the unified memory platform. | [GB10 capture](https://files.vgpu.io/files/open-iov-vgsp-gb10-spark-1080p60-20261207). This is guest rendering, not physical host scanout. |
| Two TU104 guests | Six admission checks, zero matching words in the reuse sample, and zero canary mismatches under the tested load. | [What the tests establish](GMMU-Multi-Tenant-Protection.md). Workload checks and a clean teardown are separate results. |
| Two GB10 guests on separate hosts | Cold prefill at 8K and 32K reached 96% to 103% of the paired native measurements. | [Paired results and clock caveats](Performance.md), [RoCE](P2PDMA-and-RoCE-RDMA.md) and [storage](Vhost-Blk-Uring-Storage.md). |

## Development and open work

The [development branch](https://github.com/arthurrasmusson/open-iov/tree/exp/host-video-output)
has demonstrated a Linux host desktop alongside Windows and Linux KVM guests
on TU104, and a host compute client on GB10. The 16 December two-VM run on
`e573820` recorded GPU faults during teardown after workload checks passed.
Clean removal, fault counters and driver hand-back must be verified on the
same build before treating that configuration as release-ready.

Independent isolation review, scheduling fairness, Windows on additional GPU
families, discrete VRAM export for peer DMA, video engines, live migration
and additional hypervisor transports remain distinct work items. See the
[project plan](Project-Plan.md) for the evidence each needs.
