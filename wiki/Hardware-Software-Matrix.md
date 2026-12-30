# Hardware and Software Matrix

**1.0.14 release track, reviewed 29 December 2026.** Match the board, host
kernel, physical GSP firmware and guest driver. A matching marketing name
alone is insufficient. Check the host with `lspci -Dnn` and `uname -r`.

## Which board do I have?

| Hardware and example PCI ID | Status | Memory path and host |
| --- | --- | --- |
| Turing TU104, RTX 2080 SUPER, `10de:1ed3` | Reference | x86-64 Linux 6.8 and stock unmodified Linux 7.5 (`DMAR_FAULTS=0`, zero `TAINT_DRIVER_OVERRIDE`, `rpc_corr: strict`). Host-written GMMUv2 page directories + direct `MMU_INVALIDATE`, KVM `doorbell_eventfd`, physical PTIMER sync (`0xbb0080`), discrete GDDR6, demand-paged BAR1, automatic VBIOS P0 max GPC floor. Live-validated (`1.0.14`): Linux `64K` alloc/free `14.5x/31.6x` faster, 1/2-VM `9.6k/19.1k` (Jain `1.000`), Win10 `vk_upload` `3.3x` faster (`34.1 ms`) & `vk_lat` poll `2.15x` faster (`180 us`, `d3d11_test 10/10`), `vgsp_host_video=1` `8/8` + 3x churn, `0` faults. |
| Blackwell GB10, DGX Spark, `10de:2e12` | Supported | Arm64 Linux `7.0.0-1019-nvidia`. GMMUv3, coherent unified LPDDR5X and Arm SMMUv3. Linux guests, 2-VM multi-tenant (`25.9k` 1-VM / `50.0k` 2-VM, Jain `1.000`), and `TP=2` DeepSeek. |
| Ampere GA102/GA104: RTX 3090 `10de:2204`, RTX 3070 `10de:2484`, RTX A4000 `10de:24b0` (+ GA10x parity) | Supported | x86-64 Linux 6.8-7.5. Host-written GMMUv2 page directories, direct `MMU_INVALIDATE` (`0xb830b0`), demand-paged BAR2/BAR3 mmap + range zap, KVM `doorbell_eventfd`, `fb_own_array`, idle-VAS invalidate deferral, physical PTIMER sync, raw-mode GDDR6 compression, HW `NVENC`/`NVDEC`. Live-validated (`1.0.14`): RTX 3090 (`vk_upload` `49.1x` faster `11.6 ms`, `256M` free `40.1x`, `vk_lat` poll `50.6 us`, `28.4k/56.3k` Jain `1.000`, `run.sh 14/14`, `08-host-video.sh 8/8` + coexist, clean rebind, `0` faults) and RTX 3070 (`vk_upload` `36.1x` faster `13.8 ms`, `256M` free `43.4x`, `vk_lat` poll `80.0 us` `2.15x`, `17.9k/36.9k` Jain `1.000`, `run.sh 14/14`, `08-host-video.sh 8/8` + coexist, clean rebind, `0` faults). |
| Ada Lovelace AD102/AD106: RTX 4090 `10de:2684`, RTX 4060 Ti 16GB `10de:2803`/`10de:2805` (+ AD103/AD104/AD106/AD107 family) | Supported | x86-64 Linux 6.8-7.5. Host-written GMMUv2 page directories, direct `MMU_INVALIDATE` (`0xb830b0`), demand-paged BAR2/BAR3 mmap + range zap, KVM `doorbell_eventfd`, `fb_own_array`, idle-VAS invalidate deferral, physical PTIMER sync, dynamic multi-VRAM scaling, multi-instance `NVENC0..2`/`NVDEC0..2`, raw-mode guest compression. Live-validated (`1.0.14`): RTX 4090 (`vk_upload` `23.6x` faster `12.0 ms`, `256M` alloc/free `11.7x/14.2x`, `74.7k/146.7k` Jain `0.999`, `run.sh 14/14`, `08-host-video.sh 8/8` + Host/Guest coexist, clean rebind, `0` faults) and RTX 4060 Ti 16GB `0x2805` (`vk_upload` `34.7x` faster `15.3 ms`, `256M` alloc/free `20.0x/32.0x`, `vk_lat` poll `50.9 us`, `20.4k/39.5k` Jain `1.000`, `run.sh 14/14`, `08-host-video.sh 8/8` + coexist, clean rebind, `0` faults). |
| Blackwell GB202, RTX 5090, `10de:2b85` (+ PRO 5000/6000 IDs) | Supported | x86-64 Linux 6.8-7.5. 5-level GMMUv3 (`PCF UNCACHED` SYSMEM), demand-paged BAR2/BAR3 mmap + range zap, KVM `doorbell_eventfd`, `fb_own_array`, idle-VAS invalidate deferral, 10 us active RPC poll, discrete GDDR7 Host PMA (`31.7 GiB`) + FSP-COT v2 + R580 CE fast-scrub + post-quiesce PCIe FLR. Live-validated (`1.0.14`): `vk_upload` `152.8x` faster (`7.08 ms`, frame `144.4x`), `256M` alloc/free `26.9x/147.6x` (`48.9/8.5 ms`), `bigalloc` `33.1x`, `cuda_init` `20.1x` (`70.4 ms`), `vk_lat` poll `27.3 us`, 1/2-VM `85.1k/169.5k` (`3,867 GB/s`, Jain `1.000`), `run.sh 13/13`, `vk_compr`, `vram_scan 15s`, `0` faults. |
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
