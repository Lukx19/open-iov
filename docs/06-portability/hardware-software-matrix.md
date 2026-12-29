# Hardware and Software Matrix

> What Open-IOV runs on, what it targets, and exactly how support for a new
> hardware or software combination is added. Support here means *tested and
> documented*, not "should probably work".

## 1. Support ladder

| Level | Meaning |
|---|---|
| **Reference** | continuously tested; bugs block releases |
| **Supported** | tested per release; documented workarounds if any |
| **Experimental** | known to boot/test partially; may need configuration |
| **Target** | architecture designed for it; bring-up in progress |
| **Out of scope** | not planned |

## 2. Host platforms (`v1.0.13`, 2026-12-29)

| Platform | Status | Notes |
|---|---|---|
| x86_64 + NVIDIA Turing (`TU104`, RTX 2080 / 2080 SUPER / 2080 Ti) | **Reference** | Linux `6.8` and stock unmodified Linux `7.5` (`support_driver_override`, KVM `struct file *` page-track, `DMAR_FAULTS=0`, `rpc_corr: strict`), automatic VBIOS P0 max GPC floor (`735 -> 1846 MHz`, 1-VM CUDA `5,036 -> 9,908 GFLOP/s` `+96.7%`), stock Linux `570.144`..`620.85.02` & Windows 10 WHQL `572.83`..`621.47` guests (Crysis Remastered + Looking Glass + USB gamepad verified), Host PMA GDDR6 VRAM (`294-318 GB/s`), Direct3D 11/12, OpenGL 4.6, Vulkan 1.4, DXVK-Native, CUDA 12.8/13.5, PyTorch, vLLM CUDA Graphs, multi-tenant VRAM quotas + zero-scrub + 2-VM isolation, plus built-in opt-in **Host Video Output** (`vgsp_host_video=1`, dedicated `vgsp-disp` kthread, churn 60 Hz EGL `0.336 ms` mean / `0.459 ms` p95 / `0` frames >16 ms, `08-host-video.sh 8/8` + 3x GL+CUDA+VK churn PASS, `0` faults) |
| aarch64 + NVIDIA Blackwell `GB10` (`GB20B` / DGX Spark, `10de:2e12`, SM 12.1) | **Supported** | Linux `7.0.0-1019-nvidia` (in-module `kernel/mdev_compat.c`, Secure Boot MOK-signed), SEC2 EMEM COT v2 + `580.178.04/gsp_ga10x.bin`, 0FB unified memory, 5-level 57-bit GMMU v3 + atomic 2 MiB `PD0.big` + ARM SMMUv3 up to 128 GiB, stock guest `580.196.07`/`620.85.02`, 2-VM multi-tenant (`25,944.6` 1-VM / `50,036.5 GFLOP/s` 2-VM, Jain `1.000`, `leaked_words=0`), OpenGL 4.6 + Vulkan 1.4 + PyTorch + 2x DGX Spark `DeepSeek-V4.1-Flash` `TP=2` RoCE/`vhost-blk-uring`, `vgsp_host_video=1` host+VM coexistence, `0` faults |
| x86_64 + NVIDIA Ampere `GA102` (RTX 3090 `10de:2204`, `24 GiB` GDDR6X) & `GA104` (RTX A4000 `10de:24b0`, RTX 3070 `10de:2484`) + GA10x parity | **Supported** | Linux `6.8`-`7.5` (`570.144` physical GSP, stock R570/R580 guests): FWSEC V3 RSA3K PKC BROM, `nvfw` Booter Load/Unload, `NV_PFB_NISO_FLUSH_SYSMEM_ADDR` early-claim + teardown, 16 MiB GA10x lane layout, full generalized `VGSP_GA10X_FULL_CAPS` + `VGSP_CLK_FLOOR_AUTO` (`1920 MHz` board override on RTX A4000) + `VGSP_CAP_QUICK_FREE_REPLY` + `VGSP_CAP_WDDM_PAGING_CE`. Live-validated (`1.0.13`): RTX 3090 GPC `1860 -> 2020 MHz`, 1-VM `29.5 TFLOP/s` (`107.8%` BM, `+19.2%` vs `1.0.12`), 2-VM `57.7 TFLOP/s` (`1,587.4 GB/s`, Jain `1.000`), `run.sh 14/14` (`nv_video` `47.5/48.3 dB`), `vk_compr 36/36`, `vk_raster x3` (`211.3 Gpix/s`, `+16.8%` vs `1.0.12`), `vk_game` (`timeline_semaphore` destroy `211.0 us`), `vram_scan 15s` (`352` rounds, `0` wrong), `0` faults; RTX 3070 (`GA104`) GPC `1773 -> 1935 MHz`, 1-VM `19.0 TFLOP/s` (`108.2%` BM), 2-VM `37.4 TFLOP/s` (Jain `1.000`), `run.sh 14/14`, `vk_compr 36/36`, `vk_raster x3`, `vk_game` (`535.9 us`), `vram_scan 15s` (`157` rounds, `0` wrong), `0` faults; RTX A4000 community-verified on Linux & Windows 10 WDDM NVENC |
| x86_64 + NVIDIA Ada Lovelace `AD102` (RTX 4090 `10de:2684`, 24/48 GiB) & `AD106` (RTX 4060 Ti `10de:2803`/`0x2805`, 8/16 GiB) + `AD103`/`AD104`/`AD106`/`AD107` family | **Supported** | Linux `6.8`-`7.5` (`570.144` physical GSP, stock R570/R580 guests): `0x9000` bootloader + AD102 scrubber, `ADA_A`/`ADA_COMPUTE_A`, 64 MiB per-lane slice (`38 MiB` `ATTRIBUTE_CB`) + 512 MiB PMA ctx arena + `<2 MiB` AD10x MAIN ctx PT extension, multi-instance `NVENC0..2`/`NVDEC0..2`, raw-mode guest compression, dynamic multi-VRAM scaling (`ad102-2g..20g`), `VGSP_CLK_FLOOR_AUTO`, `VGSP_CAP_QUICK_FREE_REPLY`, and `VGSP_CAP_WDDM_PAGING_CE`. Live-validated (`1.0.13`): RTX 4090 GPC `2551 -> 2775 MHz`, 1-VM `77.1 TFLOP/s` (`101.7%` BM, `932.0 GB/s`), 2-VM `151.9 TFLOP/s` (`1,733.0 GB/s`, Jain `0.998`), `run.sh 14/14` (floor-swept `NVENC1/NVENC2` `47.5/48.3 dB`), `vk_compr 36/36`, `vk_raster x3` (`392.7 Gpix/s`), `vk_game` (`timeline_semaphore` destroy `223.2 us`), `vram_scan 15s` (`306` rounds, `0` wrong), `0` faults; RTX 4060 Ti 16GB (`0x2803`) GPC `2597 -> 2805 MHz`, 1-VM `20.7 TFLOP/s` (`108.8%` BM, `+8.5%` vs `1.0.12`), 2-VM `40.8 TFLOP/s` (Jain `1.000`, `501.8 GB/s`), `run.sh 14/14`, `vk_compr 36/36`, `vk_raster x3`, `vk_game` (`timeline_semaphore` destroy `510.5 us` vs `2,878 us` in `1.0.12`, `5.6x` faster), `vram_scan 15s` (`128` rounds, `0` wrong), `0` faults |
| x86_64 + NVIDIA RTX 5090 (Blackwell PCIe `GB202`, `10de:2b85`, `32 GiB` GDDR7) + PRO 5000/6000 IDs | **Supported** | Linux `6.8`-`7.5` (`570.144` physical GSP, stock Linux R580 & Windows 11 25H2 `572.83` / `621.47` guests, NO PCI ID spoof): FSP EMEM ch0 COT v2 + post-quiesce PCIe FLR, `0xca6f/0xcab5/0xce97/0xcec0`, dynamic `KGR_GET_CONTEXT_BUFFERS_INFO` (`1664 B`), 5-level 57-bit GMMU v3 (`PCF UNCACHED` SYSMEM) over `31.7 GiB` GDDR7 Host PMA + 512 MiB PMA ctx arena, `NVC8B5_LAUNCH_DMA` bit 23 fast-scrub emulation, `VGSP_CAP_QUICK_FREE_REPLY`, `VGSP_CLK_FLOOR_AUTO`, `VGSP_CAP_WINDOWS`, `VGSP_CAP_RUNLIST_TOKEN` (`GR0 + COPY0..9`) + `BIT(30)` ESCHED doorbell, VER3 compressible-kind sanitization, `gb202-4g..28g` profiles. Live-validated (`1.0.13`): Linux 1-VM `85.4 TFLOP/s` (`101.0%` BM, `1,920 GB/s` D2D), 2-VM `170.4 TFLOP/s` (`3,387.0 GB/s`, Jain `1.000`), `leaked_words=0`, `run.sh 13/13` non-video, `vk_compr 36/36`, `vk_raster x3` (`489.8 Gpix/s`), `vk_game` (`timeline_semaphore` destroy `308.0 us`, `13/13` 256M VRAM chunks = `3.25 GiB` `0` wrong), `vram_scan 15s` (`609` rounds, `0` wrong), `0` faults |
| x86_64 + Hopper / datacenter | **Target** | Requires MIG-aware policy for multi-tenancy |
| aarch64 + Grace-Hopper (`GH200`) / Grace-Blackwell (`GB200`/`GB300`) | **Target** | Builds directly on the verified GB10 aarch64 / Linux 7.0 / 5-level GMMU v3 port |
| Other NVIDIA generations | **Experimental** | Bring-up path documented in §5 |

The design direction is that **each new host platform should require
configuration + verification, not new code.** Today `vgsp.ko` supports
Turing (`TU104`), Ampere (`GA102`), Blackwell SoC (`GB10B`), and Blackwell PCIe
(`GB202`) from a single C codebase via runtime PCI device detection
(`enum vgsp_gpu_arch` / `nv_vgpu_find_parent_gpu()`), while external YAML
profile loading (`config/`) remains a design target (see §6).

## 3. Guest operating systems

| Guest | Status | Verified Capabilities |
|---|---|---|
| Linux `x86_64` (stock OpenRM `570.144` through `620.85.02`, `-vga none`) | **Reference** | Runtime wire-protocol auto-detection across all 7 OpenRM ABI epochs (`570`, `575`, `580`, `590`, `595`, `610`, `620+` incl. `MSGQ v2.0` register pointers, MCTP v1 `0x10` & MCTP v2 `0x18` framing, `GMCAPI`/`NVKV` init & suspend, 24B/40B `GSP_RM_CONTROL` headers, 5-layout `GspStaticConfigInfo` translation, `CONTINUATION_RECORD` sequence rules, `3212/3468B` FIFO, `2068/2112/2128B` INTR, `23072..81952B` KGR_SM_ORDER, and `368/376B` channel alloc layouts); live-verified with `nvidia-smi` + 64 MiB CUDA canary (`0` mismatches) + FP32/D2D bench on `570.144` (`4528–4706 GFLOP/s`, `314.8–318.1 GB/s`), `575.64.05` (`3979.6 GFLOP/s`, `315.7 GB/s`), `580.196.11` (`4203.4 GFLOP/s`, `318.2 GB/s`), `590.48.01` (`4372.7 GFLOP/s`, `313.9 GB/s`), `595.91.07` (`3978.9 GFLOP/s`, `318.1 GB/s`), `610.57.04` / CUDA 13.3 (`3988–4700 GFLOP/s`, `318.4 GB/s`, 5/5 reload cycles), and `620.85.02` / CUDA 13.5 (`4543.0 GFLOP/s`, `297.0 GB/s`); 15/15 CUDA 12.8 (`bad=0`), PyTorch (`21.79 TFLOPS`), vLLM CUDA Graphs (`104/439 tok/s`), OpenGL 4.6, Vulkan 1.4, DXVK-Native, multi-tenant isolation + zero-scrub (`leaked_words=0`), zero faults |
| Windows 10 `x86_64` (stock WHQL `572.83` & `621.47` `nvlddmkm.sys`, `-vga none`, Looking Glass KVMFR) | **Supported** | Direct3D 11 & 12, OpenGL 4.6, Vulkan 1.4, CUDA 12.8 / 13.5; Unigine Heaven 4.0 D3D11 (`60–77 FPS`) & OpenGL (`38+ FPS`); Crysis Remastered (`1280×800` & `1920×1080`) full Mission 1 desktop-to-beach gameplay & `RESTART LEVEL`; 297/297-cycle 3-hour simultaneous 3-OS soak (`0` graphical glitches, `0` GPU/MMU faults) |
| Linux `aarch64` (stock `nvidia.ko` `580.196.07`, `virtio-iommu-pci`) | **Supported** | OpenGL 4.6 (`glmark2` 1,556 / 3,139 FPS peak), Vulkan 1.4 (`vkmark` 1,204 / 1,276 FPS peak), Geometry & Mesh Shaders, PyTorch SM 12.1 (`67.3 TFLOPS` FP8, 101% BM), CUDA canary + bench (`8425.7 GFLOP/s`, `231–232 GB/s` D2D, zero-scrub `leaked_words=0`, 16-instance sysfs budget checks), simultaneous triple coexistence, 2-node `DeepSeek-V4.1-Flash` `TP=2` at 96%–103% BM prefill & 113%–144% BM decode |
| Other Unix (FreeBSD, ...) | Out of scope until demand | |

**Guest rule:** the guest never contains Open-IOV code. No guest agent, no
driver patch, no VirtIO/software GPU fallback.

## 4. Hypervisors and transports

| Hypervisor | Status | Transport |
|---|---|---|
| [KVM](https://docs.kernel.org/virt/kvm/api.html) + [QEMU](https://www.qemu.org/docs/master/) ([VFIO `mdev`](https://docs.kernel.org/driver-api/vfio-mediated-device.html)) | **Reference** | VFIO `mdev` (native `mdev.ko` on 6.8; `mdev_compat.c` on 7.0) + `eventfd`/`irqfd` + DMA + optional `tools/vhost-blk-uring` |
| libvirt (`mdev` attach) | **Supported** | Same VFIO `mdev` transport via libvirt `<hostdev type='mdev'>` XML |
| [Xen](https://xenbits.xen.org/docs/) (incl. Argo / [OpenXT](https://openxt.org/)) | **Target** | Xen device model + [Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table) + [Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals) |
| [Qubes OS](https://www.qubes-os.org/doc/) / Qubes Air | **Target** | Compartmentalized VMs; GPU per compartment |
| Cloud Hypervisor / crosvm | **Experimental** | Standard VFIO-based transport; needs validation |

The transport boundary (how the device registers with the hypervisor, how
guest memory is accessed, how interrupts are injected) is deliberately narrow
so new transports are a small, isolated implementation.

## 5. Adding a new combination

### 5.1 New GPU / hardware profile

1. Create a hardware profile: PCI IDs, BAR layout and sizes, memory geometry
   (FB size, BAR windows), engine inventory, interrupt topology, and the
   register values the guest driver validates during probe.
2. Run the evaluation ladder (see
   [`../05-operations/01-performance-correctness-security.md`](../05-operations/01-performance-correctness-security.md)).
3. Record the differences; prefer configuration over code.
4. Publish the profile, the evidence, and any workarounds.

**Risc-V GSP-RM debugger portability pipeline (experimental).**

<!-- change (2026-10-02): add the risc-v-gsp-rm-debugger portability pipeline to the new-GPU
procedure and point at the RUNBOOK/user guide; additive only. -->

Before the profile change lands, run the firmware-side pipeline from
`debug/risc-v-gsp-rm-vm/` and attach its output:
`./risc-v-gsp-rm-debugger.sh probe <image> --symbols <db> --record` for the first-touch map;
`./risc-v-gsp-rm-debugger.sh symbols export ...` for a provenance-carrying symbol DB;
`python3 harness/portability_matrix.py --target <reference> --target <candidate>
--out dumps/matrix-<candidate>` for per-pair sessions and `compare` reports;
then classify profile-versus-logic deltas with the decision table in
`debug/risc-v-gsp-rm-vm/docs/14-ADVERSARIAL-INTEROP-GUIDE.md` §4.1. The
command-level walkthrough is in the
[risc-v-gsp-rm-debugger user guide](../05-operations/04-risc-v-gsp-rm-debugger-user-guide.md); the
incident procedure, evidence expectations and rollback rules are in the
[Open-IOV Defensive Operations Runbook](../RUNBOOK.md) S5.

### 5.2 New firmware version

See [`../05-operations/02-debugging-and-maintenance-workflows.md`](../05-operations/02-debugging-and-maintenance-workflows.md) §4.1.
Firmware images are versioned under `firmware/<SERIES>-GSP/<VERSION>/` with
signatures and analysis artifacts. The defensive procedure, evidence bundle
and rollback rules for this path are in the
[Open-IOV Defensive Operations Runbook](../RUNBOOK.md) S1.

<!-- change (2026-10-02): cross-link the new firmware-version procedure to the
defensive-operations RUNBOOK S1; additive only. -->

### 5.3 New driver version

See the same document §4.2. The expected work per version is: run the trace,
diff the inventory, decode the differences against that version's reference
tree, add configuration/handlers, re-run the ladder.

## 6. Version matrix (maintained in the repository)

The version/hardware configuration lives in `config/`:

```
config/
  hardware/<arch>.yaml      # PCI IDs, BARs, memory geometry, engine lists
  versions/<driver>.yaml    # RPC/control inventories, capability tables
```

> **The `config/hardware/*.yaml` and `config/versions/*.yaml` files are
> design targets, not live configuration.** No code currently reads them:
> hardware/version selection is compile-time and the module is built for the
> TU104 profile. Treating the YAML surface as authoritative, or claiming
> "configuration-driven portability": is aspirational until the profiles are
> wired into the module's load path. There is no `profiles/` directory today;
> `config/` is the only profile surface.

**What "adding support" requires today** (TU104/570.144 is the reference):

1. New GPU: edit the compile-time hardware constants/table for the target
   (PCI IDs, BAR layout and sizes, memory geometry, engine inventory,
   interrupt topology, probe-time register values) and rebuild the module;
   the `config/hardware/*.yaml` file is documentation until the plumbing
   exists.
2. New driver/firmware family: capture the init trace, diff the
   RPC/control inventory, add version-keyed handlers, and register the
   firmware signature for runtime identification; the `config/versions/*.yaml`
   file is documentation until the plumbing exists.
3. Re-run the evaluation ladder and record the combination as
   "hardware X + driver family Y + firmware Z, tested at rung R on date D."
   Releases publish the table.

A profile is the *unit of support*: what is missing is the code that reads
the profile files, not the profile schema.

**Evidence expectations for adding support.**

<!-- change (2026-10-02): state the evidence required before a combination is
entered in the matrix, and link the RUNBOOK bundle checklist and risc-v-gsp-rm-debugger
portability pipeline; additive only. -->

A combination is entered in the matrix only with: the profile fields recorded;
the firmware/device pairing verified by hash and version string before any
debugging; a first-touch diff whose every changed address is explained as
profile or logic; a portability matrix report with per-pair `compare` results
and session hashes; the M1–M6 table with the reference-capture method and the
L2/L3 limits stated; and a supervised physical validation for the support
claim. "Tested and documented" is literal: an untested or simulator-only
combination stays **Target** or **Experimental**. The full bundle checklist
and fault tree are in the
[Open-IOV Defensive Operations Runbook](../RUNBOOK.md) §6–§7; the pipeline
commands are in the
[risc-v-gsp-rm-debugger user guide](../05-operations/04-risc-v-gsp-rm-debugger-user-guide.md).

### 6.1 Observed Driver & Firmware Anchors (Vendor-Internal, Not Guaranteed Forward-Compatible)

| Anchor Platform | Guest Driver (Observed) | Host Physical GSP Firmware (Observed) | Wire ABI Note |
|---|---|---|---|
| **Turing `TU104` (`x86_64` Linux)** | Stock NVIDIA **`570.144`** (CUDA `12.8`, md5 `ed5b2fc0044df6052df1d5113754c499`) | `nvidia/tu102/gsp/gsp-570.144.bin`; host oracle `570.211.01` | Observed `v03_00` GSP-RM RPC + Turing 4-level VER2 GMMU (2026-10..12) |
| **Turing `TU104` (`x86_64` Windows 10)** | Stock WHQL NVIDIA **`572.83`** (`nvlddmkm.sys`, WDDM, CUDA `12.8`) | `nvidia/tu102/gsp/gsp-570.144.bin` | Observed `v03_00` GSP-RM RPC + WDDM VidMm paging + 128 GR0 lanes + user COPY1/async-CE promotion (2026-12) |
| **Blackwell `GB10` (`aarch64` Linux)** | Stock NVIDIA **`580.196.07`** open kernel modules (CUDA `13.0`) | `nvidia/580.178.04/gsp_ga10x.bin` (`.fwsignature_gb20y`) + `gb20b_boot_bundle.bin` | Observed `v03_00` GSP-RM RPC + SEC2 EMEM COT v2 + Blackwell 5-level VER3 GMMU + `CA6F` GPFIFO (2026-12) |

* **Versioned vendor-internal surface:** The RM ioctl / class / control and
  GMMU interfaces are internal to each driver/firmware family: **not**
  vendor-documented stable ABIs. Every new driver series or silicon generation
  must be verified against the evaluation ladder and recorded with its exact
  date and version before claiming support. See
  [`../../userspace/cuda/docs/03-driver-and-gpu-interface.md`](../../userspace/cuda/docs/03-driver-and-gpu-interface.md).

### 6.2 Engine-list portability

The engine inventory, and how it is filtered by the class list (classDB), are
per-architecture and per-driver data. An earlier gap was concrete: a missing
async copy engine (`COPY14`) blocked context creation until the inventory was
completed, and it showed why the inventory belongs in the hardware
profile, validated against the host oracle per combination. For the
re-analysis workflow see
[`../../userspace/cuda/docs/07-version-upgrade-playbook.md`](../../userspace/cuda/docs/07-version-upgrade-playbook.md);
start at
[`../../userspace/cuda/READ-ME-FIRST.md`](../../userspace/cuda/READ-ME-FIRST.md).

## 7. Architecture properties that enable portability

| Property | Why it matters |
|---|---|
| No architecture-specific assumptions in the memory model | x86_64 and aarch64 hosts share the same code |
| RPC/handler layer keyed by version | new driver families are additive |
| Hardware constants in profiles | new GPUs are data |
| Transport behind a narrow interface | KVM today, Xen/Argo/Qubes tomorrow |
| Guest-independent design | Windows and Linux guests share the same host code |
| Firmware analysis toolchain is version-generic | new firmware is analyzed with the same scripts |

These are design properties, not a description of the current build: today the
module is compiled for one profile (TU104) and the `config/` YAML is not on the
load path (see §6).

## 8. Known portability risks

| Risk | Mitigation |
|---|---|
| Page-size/cache-attribute differences on aarch64 | keep memory model abstract; test on Grace early |
| Windows driver ROM/VBIOS expectations | explicit ROM/VBIOS provisioning in the device profile; measured bring-up |
| Xen interrupt/memory interfaces differ | narrow transport interface + Xen backend plan |
| Vendor ROMs and laptop firmware variants (GB10/Surface) | profile system supports per-device overrides |
| Driver-family drift (580/610+) | version-keyed handlers; matrix-driven testing |
