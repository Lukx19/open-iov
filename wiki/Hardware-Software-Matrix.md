# Hardware and Software Matrix

**1.0.12 release track, reviewed 27 December 2026.** Match the board, host
kernel, physical GSP firmware and guest driver. A matching marketing name
alone is insufficient. Check the host with `lspci -Dnn` and `uname -r`.

## Which board do I have?

| Hardware and example PCI ID | Status | Memory path and host |
| --- | --- | --- |
| Turing TU104, RTX 2080 SUPER, `10de:1ed3` | Reference | x86-64 Linux 6.8 and stock unmodified Linux 7.5 (`DMAR_FAULTS=0`, zero `TAINT_DRIVER_OVERRIDE`, `rpc_corr: strict`). GMMUv2, discrete GDDR6, demand-paged BAR1. Linux and Windows 10 guests + promoted `vgsp_host_video=1` Reverse PRIME. |
| Blackwell GB10, DGX Spark, `10de:2e12` | Supported | Arm64 Linux `7.0.0-1019-nvidia`. GMMUv3, coherent unified LPDDR5X and Arm SMMUv3. Linux guests, 2-VM multi-tenant (`25.9k` 1-VM / `50.0k` 2-VM, Jain `1.000`), and `TP=2` DeepSeek. |
| Ampere GA102/GA104: RTX 3090 `10de:2204`, RTX A4000 `10de:24b0` (+ GA10x consumer/workstation parity) | Supported | x86-64 Linux 6.8-7.5. GMMUv2, discrete GDDR6/GDDR6X Host PMA, raw-mode guest GDDR6 compression, HW `NVENC`/`NVDEC`. Live-validated on RTX 3090 (`24.7k` 1-VM / `49.2k` 2-VM Jain `1.000`, `run.sh 14/14` incl. `nv_video`, `vk_compr`/`vk_raster`/`vk_game`, `vgsp_host_video=1` host+guest, clean rebind, `0` faults) and RTX A4000 (`15.5k` 1-VM / `31.0k` 2-VM Jain `1.000`, `run.sh 14/14`, `vk_compr`/`vk_raster`/`vk_game`, Linux + Win10 WDDM, `0` faults). |
| Ada Lovelace AD102/AD106: RTX 4090 `10de:2684`, RTX 4060 Ti 16GB `10de:2803` (+ AD103/AD104/AD106/AD107 family) | Supported | x86-64 Linux 6.8-7.5. GMMUv2, discrete GDDR6/GDDR6X Host PMA + 512 MiB PMA ctx arena + `<2 MiB` AD10x ctx PT extension + dynamic multi-VRAM scaling + multi-instance `NVENC0..2`/`NVDEC0..2` + raw-mode guest compression. Live-validated on RTX 4090 48GB (`22x2G` dynamic `44 GiB`, `73.2k` 1-VM / `146.8k` 2-VM Jain `1.000`, `run.sh 14/14` incl. floor-swept `NVENC1/NVENC2`, `vk_compr`/`vk_raster`/`vk_game`, `vgsp_host_video=1`, clean rebind, `0` faults) and RTX 4060 Ti 16GB `0x2803` (`19.1k` 1-VM / `37.9k` 2-VM Jain `1.000`, `run.sh 14/14` incl. `nv_video`, `vk_compr`/`vk_raster`/`vk_game`, `vgsp_host_video=1`, clean rebind, `0` faults). PCI IDs also added for RTX 4070M (`0x2820`/`0x2860`), RTX 4060 (`0x2808`/`0x2882`), RTX 4060/4050M, and RTX 2000/3000 Ada. |
| Blackwell GB202, RTX 5090, `10de:2b85` (+ PRO 5000/6000 IDs) | Supported | x86-64 Linux 6.8-7.5. 5-level GMMUv3 (`PCF UNCACHED` SYSMEM), discrete GDDR7 Host PMA (`31.7 GiB`, `1.98-2.40 TB/s` D2D) + FSP-COT v2 + R580 CE fast-scrub + post-quiesce PCIe FLR. Live-validated on RTX 5090: Linux 1/2-VM MT (`83.7k` / `168.8k` Jain `1.000`), `run.sh 13/13` non-video, `vk_raster x3`, `vk_game 7/7`, `vram_scan 15s`, `vgsp_host_video=1` Host+Guest (`79.0-81.5k` + `81.3k GFLOP/s`), Windows 11 25H2 stock `572.83` & `621.47` (D3D11/D3D12/GL/Vulkan/CUDA PASS, 0 TDRs, no PCI ID spoof), clean rebind, `0` faults. |
| Other boards, including Hopper and Grace-Hopper/Blackwell datacenter systems | Targets | Require a board-specific boot path, memory and engine checks, and measured compatibility. |

**Reference** is the primary regression platform. **Supported** means
documented end-to-end operation on the named hardware. **Experimental** means
implementation work exists but the full validation is outstanding. A
**target** is a design goal. See the [community testing guide](../docs/06-portability/04-rtx-3090-5090-testing-guide.md)
for the two discrete ports.

## Which versions go together?

The host talks to the physical GSP. A guest talks to a virtual GSP. Their
version numbers can differ. These are observed combinations, not continuous
version ranges. [Guest Drivers and Operating Systems](Guest-Drivers-and-Operating-Systems.md)
records the workloads and separate Rust-driver experiments.

| Host GPU and physical firmware | Guest | Observed guest driver builds |
| --- | --- | --- |
| TU104, `570.144` | Linux x86-64 | `570.144`, `620.85.02` |
| TU104, `570.144` | Windows 10 x86-64 | `572.83`, `621.47` |
| GA102 / GA104 / AD102 / AD106, `570.144` | Linux x86-64 | `570.144`, `580.196.11` |
| GB202, `570.144` | Linux x86-64 | `580.196.11` |
| GB202, `570.144` | Windows 11 25H2 x86-64 | `572.83`, `621.47` |
| GB10, `580.178.04` | Linux Arm64 | `580.196.07`, `620.85.02` |

The [host virtual device](Host-Video-Output.md) is built into `vgsp.ko` by default
(`VGSP_HOST_VIDEO=1`) and enabled at runtime with `vgsp_host_video=1` (legacy
`vgsp_exp_host_video=1` alias preserved).
The TU104 host display soak used stock `620.73.04-open` on virtual PCIe `8000:00:00.0`
alongside Linux `620.85.02` and Windows 10 `621.47` guests (`297/297` cycles, 3 hours,
`0` faults). The GB10 host soak used `580.178.04` for compute (`0` faults). Neither
is a requirement for the default guest path.

## How many virtual GPUs will fit?

Read the current `available_instances` and `description` under each
`mdev_supported_types` directory before creating a device. Count the memory
already assigned to other types. On the reference TU104, a 4 GiB guest and a
2 GiB guest exhaust the 6 GiB admission budget. Six 1 GiB slots are an
alternative layout, not six extra slots.

The [profile definitions](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n506)
and [budget calculation](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n115)
also explain why a product's memory size, an address-space limit and available
guest memory differ. The GB10 profile named `gb10-128g` is accounted as
114688 MiB (112 GiB) in this release. A 128 GiB mirror capacity does not
reserve 128 GiB of RAM for an application.

## What runs the VM?

* **KVM and QEMU** are the reference stack. [libvirt](https://libvirt.org/formatdomain.html#host-device-assignment) exposes the same device through `hostdev type='mdev'`. See [Install and First Run](Install-and-First-Run.md).
* **Linux integration** depends on the kernel configuration. The 6.8 reference uses native mdev; the tested 7.0 configuration uses the [compatibility implementation](../kernel/mdev_compat.c). The DKMS minimum kernel is 6.6, not a claim of validation for every newer kernel.
* **Other VMMs** need a compatible PCIe device model, guest-memory lifetime and interrupt delivery. Cloud Hypervisor and crosvm need validation. Xen, Qubes and OpenXT remain targets. See [Porting vGSP](Porting-vGSP.md).

The kernel uses [PCI identification and architecture predicates](https://git.vgpu.io/open-iov.git/tree/kernel/include/nvidia-vgpu-vfio.h?id=1.0.4#n44).
Editing a configuration example does not add a device to the module.
