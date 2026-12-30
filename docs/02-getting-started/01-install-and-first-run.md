# Install and First Run

> **Goal:** Build `vgsp.ko` (`1.0.5`), verify host unit/regression tests,
> create a virtual GPU (`mdev`), and run **stock, unmodified NVIDIA Linux or
> Windows 10 drivers** inside a KVM/QEMU guest on **x86_64 Turing (`570.144`..`620.85.02`
> Linux / `572.83`..`621.47` Windows 10 WDDM)** or **aarch64 Blackwell DGX Spark GB10
> (`580.196.07` / `620.85.02`)**, with zero VirtIO/software GPU fallback (`-vga none`).
>
> **Safety prerequisite:** Before claiming a physical host GPU for live
> execution, read the supervised operational safety checklist and clean-release
> rules in [`../eng-ops.md`](../eng-ops.md) (Part II) and
> [`../RUNBOOK.md`](../RUNBOOK.md). Never enable `gsp_phys_repower`.

Status: **`v1.0.5` (2026-12-17)**.

---

## 1. Prerequisites

### Host (Validated Reference & Supported Platforms)

| Requirement | Reference: x86_64 Turing (`TU104`) | Supported: aarch64 Blackwell (`DGX Spark GB10`) |
|---|---|---|
| **OS & Kernel** | Ubuntu 22.04 / 24.04, Linux `6.8` (native `mdev.ko`) | Ubuntu 24.04 `aarch64`, Linux `7.0.0-1019-nvidia` (in-module `kernel/mdev_compat.c` compiled automatically when `!CONFIG_VFIO_MDEV`) |
| **GPU Silicon** | Turing RTX 2080 / 2080 SUPER / 2080 Ti (`10de:1ed3` / TU104) | NVIDIA GB10 / GB20B (`10de:2e12`, SM 12.1, 0FB coherent unified memory) |
| **Host Firmware** | Stock `nvidia/570.144` GSP image (`gsp_tu10x.bin`) | Stock `nvidia/580.178.04/gsp_ga10x.bin` (carries `.fwsignature_gb20y`) + extracted `gb20b_boot_bundle.bin` |
| **IOMMU** | `intel_iommu=on` or `amd_iommu=on` ([Linux VFIO docs](https://docs.kernel.org/driver-api/vfio.html)) | ARM SMMUv3 + `CONFIG_VFIO`, `CONFIG_IOMMUFD` |
| **Secure Boot** | Optional | Enroll Open-IOV MOK key (`mokutil --import`) so signed `vgsp.ko` loads under Secure Boot ([Linux module signing](https://docs.kernel.org/admin-guide/module-signing.html)) |
| **Display / GPU Isolation** | Keep host desktop on iGPU (e.g., Intel UHD `i915`) so physical NVIDIA GPU sits at `0 MiB` before claim | Stop `nvidia-persistenced` / `gnome-remote-desktop` so host `nvidia` unbinds cleanly |
| **Hypervisor** | `qemu-system-x86_64` + KVM (libvirt optional) | `qemu-system-aarch64` + KVM (`virtio-iommu-pci`) |

See [`../06-portability/hardware-software-matrix.md`](../06-portability/hardware-software-matrix.md)
for the complete support ladder (including the community Rust RTX 3090 fork at
`luke/open-iov-rs`).

### Guest

* **Linux (`x86_64` or `aarch64`):** Ubuntu 24.04 running the **stock,
  unmodified NVIDIA Linux driver** (`570.144` on Turing; `580.196.07` on GB10).
* **Windows 10 (`x86_64` Turing):** Stock Windows 10 `x86_64` VM running the
  **stock, WHQL-signed NVIDIA Windows driver (`572.83`)** with **Looking Glass
  KVMFR** (`ivshmem-plain` + SPICE audio/input/clipboard, `-vga none`, OVMF).
* **Zero Open-IOV code in the guest**: no patched drivers, no custom guest
  agent, and `-vga none` in QEMU so no VirtIO/QXL/software GPU exists in the VM.

---

## 2. Install via DKMS (Debian / Ubuntu `.deb`, EL10 `.rpm`) or Build From Source

### Option A: Out-of-tree DKMS `.deb` package (Debian / Ubuntu)

Download `vgsp-dkms_<version>_all.deb` from the GitHub Release page (or build it
locally with `make dkms-deb VERSION=1.0.5`), then install:

```bash
sha256sum -c vgsp-dkms_1.0.5_all.deb.sha256
sudo apt install ./vgsp-dkms_1.0.5_all.deb
dkms status vgsp
```

DKMS installs the release sources (`VGSP_DEBUG=0`, `VGSP_HOST_VIDEO=1` built-in default, runtime opt-in `vgsp_host_video=1`) to `/usr/src/vgsp-<version>/`
and automatically rebuilds `vgsp.ko` across kernel upgrades.

### Option A2: Out-of-tree DKMS `.rpm` package (Enterprise Linux 10)

For RHEL 10 and its rebuilds (AlmaLinux 10, Rocky Linux 10, CentOS Stream 10,
Oracle Linux 10). DKMS comes from
[EPEL 10](https://docs.fedoraproject.org/en-US/epel/getting-started/): on
AlmaLinux, Rocky Linux and CentOS Stream, `sudo dnf install epel-release`
enables it; on RHEL and Oracle Linux, follow the EPEL guide. Build
`vgsp-dkms-<version>-1.el10.noarch.rpm` locally with
`make dkms-rpm VERSION=1.0.5` (needs `rpm-build` on EL/Fedora, or `rpm` on
Debian/Ubuntu), then install:

```bash
sudo dnf install epel-release
sudo dnf install ./vgsp-dkms-1.0.5-1.el10.noarch.rpm
dkms status vgsp
```

EPEL's `dkms` pulls in `gcc`, `make` and the `kernel-devel` matching each
installed kernel. The package builds `vgsp.ko` for the running kernel at
install time, and DKMS rebuilds it when new kernels are installed and at boot
(`dkms.service`).

* **Secure Boot:** DKMS signs `vgsp.ko` with its own key. Enroll that key once
  with `sudo mokutil --import /var/lib/dkms/mok.pub`, reboot, and confirm the
  enrollment in the MOK manager.
* **No automatic loading:** `vgsp.ko` declares PCI aliases for the GPUs it
  drives, so udev (and DKMS on EL10, which modprobes newly installed modules)
  would otherwise load it with default parameters, and a later
  `modprobe vgsp gsp_phys_gpu=1 ...` would then silently do nothing. The
  package ships `/usr/lib/modprobe.d/vgsp-dkms.conf` (`blacklist vgsp`);
  explicit `modprobe`/`insmod` and `scripts/stack_manager.sh` still load the
  module. Create an empty `/etc/modprobe.d/vgsp-dkms.conf` to allow automatic
  loading again.
* **Validation status:** the package is tested in AlmaLinux 10.3, Rocky Linux
  10.3 and CentOS Stream 10 containers on `x86_64` (DKMS build against the EL10
  `6.12` kernel with GCC 14, module signing, the kernel-install hook, upgrades
  and removal). It has not yet been run on EL10 GPU hosts or on `aarch64`.

### Option B: Clone, Build & Verify From Source (Rootless Fast Gate)

```bash
# Clone release tag 1.0.5 from GitHub or the self-hosted mirror:
git clone --branch 1.0.5 https://github.com/arthurrasmusson/open-iov.git
# Mirror: git clone --branch 1.0.5 https://git.vgpu.io/open-iov.git
cd open-iov

# 1. Build vgsp.ko (auto-detects Linux 6.8 native mdev vs Linux 7.0 mdev_compat)
make kernel

# 2. Build userspace library and host tests
make userspace

# 3. Run rootless static & regression suite (47/47 assertions must pass)
make test-fast

# 4. Optional (for high-IOPS virtual NVMe / Engram LLM workloads):
make -C tools/vhost-blk-uring
```

On Secure Boot hosts (such as DGX Spark Linux `7.0`), sign `kernel/vgsp.ko`
with your enrolled MOK key using `/usr/src/linux-headers-$(uname -r)/scripts/sign-file`.

---

## 3. Load `vgsp.ko` & Create a Virtual GPU (`mdev`)

### Path A: Standalone Emulated Control Plane (Quick Bring-Up)

```bash
./scripts/stack_manager.sh status        # inspect loaded modules and mdevs
./scripts/stack_manager.sh load-stack    # vfio/mdev prereqs -> vgsp.ko
./scripts/stack_manager.sh mdev-create   # create a mediated vGPU device
./scripts/stack_manager.sh mdev-list     # inspect /sys/bus/mdev/devices/
```

### Path B: Supervised Physical Backend (Full Hardware Compute & 3D Execution)

To execute guest CUDA, PyTorch, vLLM, OpenGL 4.6, and Vulkan 1.4 workloads on
real physical silicon, `vgsp.ko` claims exclusive ownership of the physical GPU
(while the distribution `nvidia` driver remains installed and unmodified,
temporarily unbound) and boots the physical GSP-RM session:

* **Turing TU104 (`x86_64`, Linux & Windows 10):** Load with physical backend
  enabled (`gsp_phys_gpu=1 gsp_phys_hazard_ack=1 gsp_phys_boot=1
  gsp_phys_fw=nvidia/tu102/gsp/gsp-570.144.bin gsp_phys_gddr6_vram=1
  gsp_phys_perf_boost=1 gsp_phys_verbatim_gl=2 gsp_phys_verbatim_ce=1
  gsp_phys_verbatim_cuda=1 bar1_mmu=1`), adding `vdisp_display_fuse=1
  vdisp_pci_dev=0x1e81 vdisp_pci_subdev=0x13a0` for Windows 10 WDDM virtual
  display / Looking Glass guests, arm the RM-call ladder (`5 -> 3 -> 4` via
  `/sys/kernel/debug/vgsp/gsp-phys-rm-call`), and create a Turing profile mdev
  (`pci-nvidia-vgpu-turing-{1g,2g,4g}`).
* **Blackwell GB10 (`aarch64`, DGX Spark):** Ensure `power/control=on` on
  `000f:00:00.0` & `000f:01:00.0`, extract `gb20b_boot_bundle.bin` via
  `scripts/extract_gb20b_bundle.py`, load MOK-signed `vgsp.ko` with
  `gsp_phys_gpu=1 gsp_phys_hazard_ack=1 gsp_phys_boot=1
  gsp_phys_fw=nvidia/580.178.04/gsp_ga10x.bin gsp_phys_verbatim_gl=2
  gsp_phys_verbatim_cuda=1 gsp_phys_verbatim_ce=1 gsp_phys_verb_pte_smart=1`,
  and create an mdev from `pci-nvidia-vgpu-gb10-{4g,8g,16g,128g}` (or
  `nvidia-nvidia-vgpu-gb10-128g`).
* **Multi-tenant validation (optional):** Run
  `sudo python3 tools/test_multi_tenant.py --arch turing --mode all --vm-counts 1,2`
  to verify global sysfs VRAM budget accounting, overcommit rejection,
  post-teardown zero-scrub (`leaked_words=0`), 2-VM concurrent isolation, and
  noisy-neighbor fault containment.

> **Module parameter stability notice:** The `gsp_phys_*` bring-up parameters
> are documented development controls while canonical defaults stabilize; see
> [`../../wiki/Interfaces-and-Stability.md`](../../wiki/Interfaces-and-Stability.md)
> and [`../eng-ops.md`](../eng-ops.md) (Part II) for exact supervised cycle
> recipes and clean-release checks.

---

## 4. Launch a KVM/QEMU Guest

Attach the created mdev UUID as a standard VFIO PCIe device behind a PCIe root
port, with `-vga none` (strict anti-fallback policy) and 2 MiB-aligned shared
guest RAM:

```xml
<!-- libvirt XML snippet -->
<hostdev mode='subsystem' type='mdev' model='vfio-pci'>
  <source>
    <address uuid='<mdev-uuid>'/>
  </source>
</hostdev>
```

* **Root-port requirement (x86_64):** Always place the `vfio-pci` mdev behind a
  `pcie-root-port`, not directly on `pcie.0`; QEMU rewrites PCIe link
  capabilities on root-complex-integrated endpoints.
* **Interrupt latency (x86_64):** Most of a small job's round trip is the
  guest handling the completion interrupt. Two QEMU settings shorten it:
  * On AMD hosts (AVIC), pass `-global kvm-pit.lost_tick_policy=discard`.
    With the default reinject policy, KVM keeps AVIC off for the whole VM
    (`APICV_INHIBIT_REASON_PIT_REINJ`; Intel APICv has no such inhibit).
    Modern Windows and Linux guests do not keep time with PIT ticks; a
    legacy guest that does can lose time with `discard`.
  * For Windows guests, enable the Hyper-V enlightenments, including
    `hv-avic`, which tells Windows not to use SynIC AutoEOI, so KVM can
    keep AVIC/APICv on:
    `-cpu host,hv-relaxed,hv-vapic,hv-spinlocks=0x1fff,hv-vpindex,hv-runtime,hv-synic,hv-stimer,hv-time,hv-frequencies,hv-ipi,hv-tlbflush,hv-avic`.
    In libvirt, enable the same features in `<features><hyperv mode='custom'>`
    (`<avic state='on'/>` needs libvirt 8.10 or later), and in `<clock>` add
    `<timer name='hypervclock' present='yes'/>` (that is `hv-time`, which
    `stimer` needs) and `<timer name='pit' tickpolicy='discard'/>`.

  Measured on an RTX A4000 host (Ryzen 7950X3D, AVIC on), 10 runs:
  * Windows 11 Vulkan dispatch-and-wait went from 476 to 283 us (median).
  * An Ubuntu guest went from 61 to 59 us.
* **aarch64 DGX Spark note:** Attach `virtio-iommu-pci` and back guest RAM with
  2 MiB THP-enabled `tmpfs` (`memory-backend-file,...,share=on,prealloc=on,align=2M`)
  to unlock Blackwell 2 MiB `PD0.big` huge-leaf PTEs, dual-rail ConnectX-7 RoCE
  ([`../03-architecture/15-p2pdma-and-roce-rdma.md`](../03-architecture/15-p2pdma-and-roce-rdma.md)),
  and optional `tools/vhost-blk-uring` storage
  ([`../03-architecture/16-vhost-blk-uring-storage.md`](../03-architecture/16-vhost-blk-uring-storage.md)).

---

## 5. Install the Stock NVIDIA Driver in the Guest

Inside the guest VM, install NVIDIA's completely unmodified stock driver:

```bash
# x86_64 Turing guest (reference anchor: 570.144)
sudo apt update && sudo apt install -y linux-headers-generic build-essential
sudo sh ./NVIDIA-Linux-x86_64-570.144.run
sudo reboot

# aarch64 DGX Spark GB10 guest (supported anchor: 580.196.07 open kernel modules)
sudo apt update && sudo apt install -y nvidia-driver-580-open
sudo reboot
```

### Linux guests: page tables in system memory (RTX A4000)

By default the guest driver keeps its GPU page tables in video memory. It
writes each one through a BAR2 window that it remaps and invalidates first,
and each of these invalidates makes the host walk the matching VA spaces
that have channels again. On the RTX
A4000 this makes a 256 MiB `vkAllocateMemory` take about 300 ms (2.8 ms on
the bare-metal GPU). With page tables in system memory the guest driver
writes them directly, and the physical GPU still walks only the host's
mirror of them:

```bash
# Inside the Linux guest; add to an existing NVreg_RegistryDwords with ';'
echo 'options nvidia NVreg_RegistryDwords="RMInstLoc=0x01000001"' | \
    sudo tee /etc/modprobe.d/nvidia-vgsp.conf
# Only if nvidia.ko is in the initramfs: sudo update-initramfs -u
sudo reboot
grep RegistryDwords /proc/driver/nvidia/params   # must show RMInstLoc=0x01000001
```

`RMInstLoc` bits 1:0 place the page table entries and bits 25:24 the page
directories of GPU contexts (`NV_REG_STR_RM_INST_LOC_PTE` and `_PDE` in
`src/nvidia/interface/nvrm_registry.h` of NVIDIA's open kernel modules);
the value 1 (`_COH`) means coherent system memory. The BAR page tables
(bits 3:2 and 27:26) stay where they are. Page tables then take guest RAM
instead of guest video memory. Measured with the
570.144 guest driver on the RTX A4000. The Linux suite (14/14) and
`vk_game` pass with it. `tools/gpu-tests` medians, bare metal / default /
system-memory page tables:

| Operation | Bare metal | Default | System memory |
|---|---|---|---|
| `vk_game` allocate 256 MiB | 2.80 ms | 298 ms | 26.4 ms |
| `vk_game` free 256 MiB | 1.57 ms | 87.8 ms | 10.5 ms |
| `vk_game` allocate 16 MiB | 0.27 ms | 24.9 ms | 5.35 ms |
| `vk_game` create 1024x1024 image | 0.14 ms | 11.2 ms | 4.69 ms |

Other boards have not been measured with it.

---

## 6. Verify Hardware Execution & Anti-Fallback Proof

Inside the guest, confirm that **only** the physical-backed `vgsp` GPU is
present and that compute + 3D execute on real silicon:

```bash
# 1. Anti-fallback proof: only the NVIDIA GPU exists (zero virtio/llvmpipe)
lspci -nn | grep -iE 'vga|3d|display'
ls -l /sys/class/drm/
nvidia-smi

# 2. Graphics verification
glxinfo -B | grep -iE 'renderer|version|direct'
vulkaninfo --summary

# 3. Compute verification (CUDA / PyTorch / vLLM)
python3 -c "import torch; print(torch.cuda.get_device_name(0), torch.cuda.is_available())"
```

**Expected live results (2026-12-08):**
* **Turing TU104 (`570.144`):** `nvidia-smi` reports RTX 2080 SUPER / CUDA 12.8;
  `glxinfo` reports OpenGL 4.6.0 NVIDIA; `vulkaninfo` reports discrete Vulkan
  1.4.303; CUDA 15/15 battery passes (`bad=0`); PyTorch FP16 GEMM ~21.8 TFLOPS
  & GDDR6 D2D ~300 GB/s; vLLM CUDA Graphs ~104/439 tok/s; DOOM GL ~244 FPS,
  DOOM Vulkan ~89 FPS, Half-Life 2 DXVK 93–114 FPS.
* **Blackwell GB10 (`580.196.07`):** `nvidia-smi` reports NVIDIA GB10 / P0
  2418 MHz; `glmark2` 1,556 (3,139 FPS peak); `vkmark` 1,204 (1,276 FPS peak);
  PyTorch SM 12.1 FP8 ~65–67 TFLOPS & BF16 ~36.5 TFLOPS; simultaneous OpenGL +
  Vulkan + PyTorch with `0` host faults.

---

## 7. Observing `vgsp.ko` Telemetry & Clean Teardown

All kernel logs use the **`vgsp`** / **`vgsp-<subsystem>:`** prefix:

```bash
sudo dmesg -w | grep -iE 'vgsp|bar1|verbatim'
```

### Clean Teardown & Host Driver Hand-Back (No Reboot)

```bash
# 1. Power off the guest VM cleanly
# 2. Remove the mdev device (mdev_compat enforces -EBUSY if VFIO fd is still open)
echo 1 | sudo tee /sys/bus/mdev/devices/<mdev-uuid>/remove

# 3. Unload vgsp.ko (suspends physical GSP-RM cleanly in 11 ms GB10 / 229 ms TU104,
#    drops WPR2, and rebinds the stock host nvidia driver)
sudo rmmod vgsp
nvidia-smi   # confirms host GPU is back under stock host nvidia.ko
```

---

## 8. Host Video Output (Built-In Default, Runtime Opt-In)

`vgsp.ko` includes a host virtual PCIe device (`8000:00:00.0`) that allows the
unmodified stock host `nvidia.ko` + `nvidia-modeset.ko` + `nvidia-drm.ko` stack
to drive physical HDMI/DP outputs and host CUDA/OpenGL/Vulkan while
simultaneously serving KVM/VFIO guests. It is **built in by default**
(`VGSP_HOST_VIDEO=1`, included in DKMS and release builds) and disabled at
runtime until enabled via `vgsp_host_video=1` (legacy alias
`vgsp_exp_host_video=1` is preserved; pass `VGSP_HOST_VIDEO=0` at build time to
compile it out).

1. **Build `vgsp.ko` normally** (host video is already compiled in):
   ```bash
   make -C kernel VGSP_DEBUG=0 -j$(nproc)
   ```
2. **Load `vgsp.ko` with the runtime flags enabled** (appending to your board's
   Path B physical options):
   ```bash
   vgsp_host_video=1 vgsp_host_vram_mb=1280 vgsp_host_disp_passthrough=1
   ```
   Confirm `8000:00:00.0` appears in `lspci -Dnn` and `/sys/kernel/debug/vgsp-host/state`
   reports `active=1`.
3. **Load the stock host NVIDIA stack in staged order** (keep `/etc/modprobe.d/99-vgsp-host-nvidia.conf`
   setting `options nvidia NVreg_DynamicPowerManagement=0x00`):
   ```bash
   sudo modprobe nvidia NVreg_DynamicPowerManagement=0x00
   sudo systemctl start nvidia-persistenced
   nvidia-smi   # confirms 00008000:00:00.0
   sudo modprobe nvidia-modeset
   sudo modprobe nvidia-drm modeset=1 fbdev=0
   bash tests/acceptance/t/08-host-video.sh
   ```
4. **Native 2-monitor GNOME Reverse PRIME (with an Intel iGPU):** configure
   `/etc/X11/xorg.conf.d/10-intel-only.conf` with primary `Device "Intel"`
   (`Driver "modesetting"`, `AutoAddGPU "false"`) and `GPUDevice "Nvidia"`
   (`Driver "nvidia"`, `BusID "PCI:0@32768:0:0"`), restart `gdm3`, and arrange
   your external HDMI/DP monitor in GNOME Displays.

See [`../10-post-1.0/host-video-output-design.md`](../10-post-1.0/host-video-output-design.md)
and [`../../wiki/Host-Video-Output.md`](../../wiki/Host-Video-Output.md) for the
full architecture, verification record, and caveats.

---

## 9. Troubleshooting Index

| Symptom | Where to Look |
|---|---|
| `vgsp.ko` refuses to load on Linux 7.0 Secure Boot | Sign `kernel/vgsp.ko` with your enrolled MOK key (`mokutil --list-enrolled`) |
| `vgsp-dkms` installed on EL10 but `vgsp` is not loaded | Expected: automatic loading is blacklisted (Option A2); load it explicitly with `modprobe vgsp ...` |
| DKMS package installed but no `vgsp.ko` for a kernel | `dkms status vgsp`; install that kernel's headers (`kernel-devel-<kver>` / `linux-headers-<kver>`), then `sudo dkms install -m vgsp -v <version> -k <kver>` |
| `echo 1 > .../remove` returns `-EBUSY` | QEMU still holds an open VFIO device fd; stop the VM first |
| Guest sees wrong PCIe link speed/width | Attach `vfio-pci` behind a `pcie-root-port`, not directly on `pcie.0` |
| Guest `nvidia.ko` probe fails | Capture host `dmesg`, guest `dmesg`, guest `lspci -vvv` → [`../03-architecture/07-driver-lifecycle-field-guide.md`](../03-architecture/07-driver-lifecycle-field-guide.md) |
| Physical backend unload / WPR2 check | [`../eng-ops.md`](../eng-ops.md) Part II & [`../RUNBOOK.md`](../RUNBOOK.md) |
| Low guest random NVMe IOPS during LLM prefill | Replace QEMU `virtio-blk-pci` with `tools/vhost-blk-uring` over 2 MiB THP `tmpfs` → [`../03-architecture/16-vhost-blk-uring-storage.md`](../03-architecture/16-vhost-blk-uring-storage.md) |
