# Experimental Host Video Output on `vgsp.ko` (`v1.0.5`)

> **Status:** Experimental, merged to `master` in **`v1.0.5`** (2026-12-17).
> **Built in by default, runtime opt-in:** Compiled into default and DKMS
> release builds (`CONFIG_VFIO_VGSP_HOST_VIDEO=y` / `VGSP_HOST_VIDEO=1`; pass
> `VGSP_HOST_VIDEO=0` to compile out) and disabled at module load until enabled
> via `vgsp_host_video=1` (legacy alias `vgsp_exp_host_video=1` preserved for
> backward compatibility).
> including `vgsp-dkms_1.0.5_all.deb`) compile out every experimental symbol,
> hook, and parameter (`elf-audit` PASS: `61` operational params, `0` leaked
> host-video symbols).

---

## 1. Goal & Non-Negotiable Constraints

Enable a bare-metal Linux host to run the **completely unmodified, stock
distribution `nvidia.ko` + `nvidia-modeset.ko` + `nvidia-drm.ko` stack** on a
**virtual `vGSP` PCI device** while `vgsp.ko` owns the physical GPU and
simultaneously serves KVM/VFIO guest VMs:

1. **Zero patches to host `nvidia.ko`** (works with stock `nvidia-driver-570` /
   `nvidia-open` on Ubuntu `x86_64` and DGX OS `aarch64`).
2. **Zero patches to the Linux kernel** (uses only upstream exported kernel
   APIs: `pci_create_root_bus`, `pci_msi_create_irq_domain`,
   `generic_handle_irq`, `allocate_resource`, `vmap_pfn`, `register_kprobe` /
   `register_kretprobe`, and `register_kmmio_probe` on `x86_64`).
3. **Real physical HDMI / DP / USB-C DP / eDP video output** on the host
   desktop (`Xorg` / `Wayland` / `kmscon`) scanning out zero-copy from the host
   client's physical GDDR6 VRAM partition while KVM guests remain isolated in
   their own VRAM partitions and GMMU page tables.
4. **Zero impact on baseline `vgsp.ko`**: every experimental symbol, struct
   field, parameter, and hook is compiled out completely when
   `VGSP_EXP_HOST_VIDEO=0`.

---

## 2. How Every October 2026 Blocker Is Solved

The earlier post-1.0 design (`experimental-host-acceleration.md` §0.1) failed
because it tried to back a synthetic PCI BAR directly with System RAM. This
design resolves all ten findings using standard mainline kernel mechanics:

| Blocker | Solution in `vgsp_host_video.c` |
|---|---|
| `ioremap()` rejects System RAM (`__ioremap_check_ram`) | Allocate an unclaimed BAR0-sized (`16 MiB` TU104 / `64 MiB` GB10B) non-RAM PCI MMIO window (`vbar0_res`) via `allocate_resource()`, and carve `BAR1`/`BAR3` directly from the real physical GPU's `phys_pdev->resource[1,3]` (`request_resource`, exact `drivers/pci/controller/vmd.c` pattern). |
| `request_mem_region()` fails `-EBUSY` on RAM or claimed BARs | `vbar0_res` is a free bridge window (not `IORESOURCE_BUSY`). When `vgsp_exp_host_video=1`, `gsp_phys_gpu.c` claims only physical `BAR0`, leaving `BAR1`/`BAR3` available for `nvidia.ko` and `nvidia-drm.ko` to `request_mem_region()` and `ioremap_wc()` real physical VRAM natively. |
| Isolated BAR0 vs direct physical display MMIO + ARM64 cache coherency | O(1) atomic `kretprobe(__ioremap_caller / __ioremap_prot)` + `kprobe(iounmap)` redirects non-display BAR0 mappings directly to the host client's isolated WB `bctx->bar0_shadow` (zero ARM64 cache-attribute alias, never touches physical GSP/SEC2/WPR2), while pre-mapped physical `NV_PDISP`/`NV_UDISP` (`[0x610000, 0x700000)`) maps directly to real physical GPU BAR0 as device MMIO. Optional module-notifier `kretprobe`s on `nvidia:osDevWriteReg032`/`osDevReadReg032` handle port-style SEC2 EMEM COT registers (`0x840ac0..0x840c84`) on GB10B and full-BAR0 display register forwarding. |
| `platform_msi_*` crashes PCI | Use `pci_msi_create_irq_domain()` (Linux `<= 6.12`) or `msi_create_parent_irq_domain()` + `msi_lib_init_dev_msi_info()` (Linux `>= 6.13` / `7.0`) + `irq_work`-scheduled `generic_handle_irq()` so stock `nvidia.ko`'s real ISR runs in genuine hardirq context (`_osVerifyInterrupts()` passes natively). |
| Synthetic root bridge oopses on `x86` & `arm64` ACPI | Use `pci_alloc_host_bridge()` + `bridge->dev.parent = &phys_pdev->dev` + explicit `bridge->domain_nr = 0x8000` + `pci_scan_root_bus_bridge()`, passing `struct pci_sysdata` on `x86_64` and a zeroed `struct pci_config_window` (`parent = NULL`, mainline `pci-hyperv` pattern) on `arm64`. |
| IOMMU/SMMUv3 DMA & `AT_GPU` contiguity | Install `vgsp_host_dma_ops` on `vpdev->dev` delegating DMA (`alloc`/`free`/`map_page` or `map_phys`/`map_sg`/`sync_*`) directly to `&phys_pdev->dev`, so host display pushbuffers & UMA sysmem heaps are hardware-IOMMU-mapped for the physical GPU; `vgsp_host_mem_rw()` translates IOVAs via `iommu_iova_to_phys()` when a translating IOMMU domain is active. |
| Multi-client GSP-RM & execution bridge | Already proven & shipped in `1.0.4` (simultaneous multi-VM isolated VASes, TSGs, GDDR6 VRAM partitions, verbatim GR/CE/CUDA/GL/D3D11). |
| Host display output on physical HDMI/DP | Physical `NV_PDISP`/`NV_UDISP` (`[0x610000, 0x700000)`) passes through directly to silicon AND `vgsp_host_disp_forward_{alloc,ctrl}()` forwards host client display allocations (`0x0073`, `0xc570..0xcb7e`) and controls (`NV0073_CTRL_*`, `NVC570..CB70_CTRL_*`, `NV2080_CTRL_CMD_DISP_*` `0x208004xx`, `INTERNAL_DISPLAY_*` `0x20800a40..7f`) to the real physical GSP-RM with per-client handle translation and bounds-checked `+host_vram_pma_base` FB offset translation. |
| Coupling to `vfio_dma_rw()` / `vfio_pin_pages()` | Centralized `vgsp_is_host_client(vgpu)` routes host-client memory accesses directly to `vgsp_host_mem_rw()` (`iommu_iova_to_phys` + `pfn_valid` + `kmap_local_page`), leaving guest VFIO paths untouched. |

---

## 3. System Architecture

```text
  Unmodified Stock Host Stack:
  [ Xorg / Wayland / CUDA / Looking Glass ]
                     |
  [ nvidia-drm.ko -> nvidia-modeset.ko -> nvidia.ko ]  (UNMODIFIED!)
                     |  PCI probe on 8000:00:00.0 (VGA 0x030000, cloned GPU ID)
                     v
  +----------------------------------------------------------------------+
  | vgsp.ko (CONFIG_VFIO_VGSP_EXP_HOST_VIDEO=y, vgsp_exp_host_video=1)   |
  |                                                                      |
  |  [1] Software PCI Host Bridge (vmd.c pattern, domain 0x8000)         |
  |      - PCI config space (VGA 0x030000, PCIe + MSI + PM caps)         |
  |      - pci_msi_create_irq_domain() -> irq_work -> generic_handle_irq |
  |      - BAR0: unclaimed 16 MiB PCI MMIO aperture (vbar0_res)          |
  |      - BAR1: lower 128 MiB child slice of real phys_pdev BAR1        |
  |      - BAR3: child slice of real phys_pdev BAR3                      |
  |                                                                      |
  |  [2] Hybrid BAR0 Redirector (vmap_pfn + kretprobe + kmmio)           |
  |      - kretprobe(__ioremap_caller / ioremap_prot) -> O(1) swap to    |
  |        pre-built hybrid_bar0_vmap + off                              |
  |      - kprobe(iounmap) -> restores orig_vaddr (zero leak)            |
  |      - Pages 0x610000..0x6fffff -> REAL phys BAR0 (NV_PDISP/UDISP)   |
  |      - All other pages          -> isolated bar0_shadow RAM          |
  |      - x86_64 kmmio on 5 trigger windows (GSP/SEC2/VF/UFLUSH/UMODE)  |
  |                                                                      |
  |  [3] Host vGPU Client (is_host_client = true)                        |
  |      - Direct host RAM access via vgsp_host_mem_rw() (no VFIO)       |
  |      - Dedicated host GDDR6 VRAM partition (disjoint from guests)    |
  |      - Display alloc/ctrl RPCs -> forwarded to REAL physical GSP-RM  |
  |        with handle translation & +host_vram_pma_base bounds checks   |
  |      - Compute / 3D / CE -> verbatim physical execution (isolated)   |
  +----------------------------------------------------------------------+
                     |                            |
                     v                            v
    [ Real Physical GPU 0000:01:00.0 ]     [ KVM Guest VMs (mdev/VFIO) ]
    - Physical GSP-RM (rm_init_done=1)     - Linux / Windows 10 guests
    - Real HDMI / DP / eDP display out     - Own isolated VRAM & GMMU
    - Real GDDR6 VRAM & GR/CE engines
```

---

## 4. Isolation & Fail-Closed Guarantees

1. **Physical GSP-RM protection**: Host `nvidia.ko` NEVER sees the real physical
   GSP Falcon (`0x110000`), SEC2 (`0x840000`), PMC (`0x000000`), PFB/WPR2
   (`0x1fa000`), or PFIFO/runlist registers. All non-display BAR0 pages map to
   the host client's private `bar0_shadow`.
2. **VRAM partitioning**: Host scanout & display instance-memory `ADDR_FBMEM`
   offsets are strictly bounds-checked against `[0, host_vram_size)` before
   translating by `+host_vram_pma_base`. Guest VRAM partitions remain outside
   the host client's aperture.
3. **Host RAM validation**: `vgsp_host_mem_rw()` validates every page PFN with
   `pfn_valid()` and rejects `PageReserved` MMIO PFNs.
4. **Clean teardown**: `vgsp_host_video_stop()` runs at the top of
   `gsp_phys_gpu_release()` BEFORE WPR2 teardown: removes the virtual PCI root
   bus (`pci_stop_root_bus` + `pci_remove_root_bus`), unregisters `kmmio` and
   `kprobe`/`kretprobe`, unmaps `hybrid_bar0_vmap`, cleans up the host `vgpu`
   emulation thread, frees the MSI IRQ domain, and releases `vbar0_res`.
5. **Default build untouched**: With `VGSP_EXP_HOST_VIDEO=0`, `vgsp_host_video.o`
   is not built and all hooks compile away to empty `static inline` stubs.

---

## 5. Phased Implementation & Verification Ladder

- **Phase H1 (Device & Hybrid BAR0 bring-up - implemented on this branch)**:
  - Dual-gated Kconfig/Makefile, `vgsp_host_video.{h,c}`, `vmd.c`-style virtual
    PCI domain `8000:00:00.0`, software MSI domain, `vmap_pfn()` hybrid BAR0
    (`NV_PDISP`/`NV_UDISP` direct + isolated `bar0_shadow`), `kretprobe`
    `ioremap`/`iounmap` redirector, `x86_64` `kmmio` 5-window traps, host RAM
    accessor, and debugfs `/sys/kernel/debug/vgsp/host-video-state`.
  - **Gate H1**: `VGSP_EXP_HOST_VIDEO=0` passes `W=1`, `elf-audit`, `make
    test-fast`, `checkpatch.pl` (0 errors); `VGSP_EXP_HOST_VIDEO=1` builds with
    0 `W=1` warnings and 0 `checkpatch.pl` errors; loading `vgsp.ko
    vgsp_exp_host_video=1` creates `8000:00:00.0` visible in `lspci` with
    valid BAR0/BAR1/BAR3 and cleanly unloads with `rmmod vgsp`.
- **Phase H2 (Stock `nvidia.ko` probe & GSP-RM init on `8000:00:00.0`)**:
  - `modprobe nvidia` binds stock `nvidia.ko` to `8000:00:00.0` (while
    `0000:01:00.0` stays bound to `open-iov-gsp-phys`), completes virtual GSP
    boot & `msgq` RPC init, and answers `nvidia-smi` on the host!
- **Phase H3 (Physical HDMI/DP Display Forwarder - implemented on this branch)**:
  - Host client display RM allocations (`0x0073`, `0xc570/3/a/b/d/e/f`,
    `0xc670/d/e`, `0xc970/d/e`) and controls (`NV0073_CTRL_*`,
    `NVC570_CTRL_*`, `NV2080_CTRL_CMD_DISP_*`,
    `NV2080_CTRL_CMD_INTERNAL_DISPLAY_*`) forward to physical GSP-RM with
    handle & VRAM offset translation, while `nvidia-modeset.ko` +
    `nvidia-drm.ko` drive physical `NV_PDISP`/`NV_UDISP` directly for real
    HDMI/DP scanout (`/dev/dri/cardX` connectors + EDID + modeset).
- **Phase H4 (Coexistence & Soak)**:
  - Simultaneous host desktop + CUDA on `8000:00:00.0` alongside Linux &
    Windows 10 KVM guests on `mdev`s, zero faults, clean `rmmod nvidia*` ->
    `rmmod vgsp` teardown.

---

## 6. Live Bare-Metal Validation Record (2026-12-14)

- **DGX Spark (`GB10`, `aarch64`, DGX OS Ubuntu 24.04, Linux `7.0.0-1019-nvidia`,
  Secure Boot ON, MOK-signed `vgsp.ko` with `VGSP_EXP_HOST_VIDEO=1`, stock
  unmodified `nvidia-580-open` `580.178.04`)**:
  - Physical GPU `000f:01:00.0` owned by `open-iov-gsp-phys`; virtual host
    device `8000:00:00.0` (`[10de:2e12]`, VGA `0x030000`, `BAR0 = 64 MiB @
    0x20000000`) bound natively by unmodified stock `nvidia.ko` +
    `nvidia-modeset.ko` + `nvidia-drm.ko` (`modeset=1`).
  - Full SEC2 EMEM COT boot + virtual GSP-RM init + `_osVerifyInterrupts()`
    passed (`msi_virq=429`, `irq_injections=327`, `reg_port_traps=482`,
    `ioremap_redirects=6`, `iounmap_restores=4`).
  - Physical display GSP-RM forwarding verified live (`disp_alloc_fwd=1`,
    `disp_ctrl_fwd=36`).
  - `/dev/dri/card1` + `/dev/dri/renderD128` registered on `8000:00:00.0`,
    `nvidia-smi` succeeded (`NVIDIA GB10`, `43C`, `P0`, `00008000:00:00.0`),
    and full teardown (`rmmod nvidia_drm nvidia_modeset nvidia && rmmod vgsp`)
    completed cleanly without reboot.
- **Turing (`TU104`, RTX 2080 SUPER Max-Q, `x86_64`, Ubuntu 24.04, Linux
  `6.8.0-155-generic`, stock unmodified `nvidia` `570.211.01` +
  `nvidia-modeset.ko` + `nvidia-drm.ko modeset=1 fbdev=0`, external physical
  HDMI monitor wired to the NVIDIA GPU)**:
  - Physical GPU `0000:01:00.0` stays bound to `open-iov-gsp-phys`; virtual
    host PCI device `8000:00:00.0` (`[10de:1ed3]`, VGA `0x030000`, `BAR0 = 16
    MiB`, `BAR1 = 128 MiB`, `BAR3 = 32 MiB`) bound natively by unmodified stock
    `nvidia.ko` + `nvidia-modeset.ko` + `nvidia-drm.ko` (`modeset=1 fbdev=0`),
    exposing `/dev/dri/card0`, `/dev/dri/renderD129`, and
    `/sys/class/drm/card0-HDMI-A-1` (`status=connected`, 256-byte EDID) while
    leaving the Intel iGPU desktop (`DISPLAY=:1`, `/dev/dri/card1`) and
    `systemd-logind` completely undisturbed.
  - **Safe staged load order (avoids Linux 6.8 `drm_dev_register()` `.load`
    race):** load `nvidia` -> verify `nvidia-smi` succeeds on `8000:00:00.0` ->
    load `nvidia-modeset` -> verify `NVKMS_IOCTL_ALLOC_DEVICE` succeeds ->
    load `nvidia-drm modeset=1 fbdev=0`.
  - Single-mapping `x86_64` hybrid BAR0 `vmap()` patches the 240 `NV_PDISP` /
    `NV_UDISP` PTEs (`[0x610000, 0x700000)`) directly to physical GPU BAR0
    (`pgprot_noncached(PAGE_KERNEL)`), redirects BAR3 (virtual BAR2) to
    `bars[3].vaddr` with automatic BAR2 leaf-PTE synchronization to `bars[1]`,
    and resolves contiguous BAR1 VIDMEM `ioremap`s atomically.
  - Host client safety & zero-spin fixes: `gsp_sema_service.c` matches
    `(vgpu, h_client, h_object)` on all `svc.chan[]` snapshot write-backs and
    slot allocators (eliminating infinite re-adoption/log-flood/event-storm
    when stock `nvidia.ko` opens two concurrent `hObject=0x2` scrubber channels
    under different internal clients); `vgsp_host_iova_to_hpa()` prevents host
    clients from ever calling `vfio_pin_pages()` or
    `iommu_get_domain_for_dev(NULL)` in `gsp_phys_gpu.c` /
    `gsp_phys_verbatim.c`; `gsp_phys_chunk_alloc()` skips `> 4 MiB` contiguous
    attempts to avoid order-14 `__alloc_pages` warnings.
  - Display instance memory (`NV2080_CTRL_CMD_INTERNAL_DISPLAY_WRITE_INST_MEM`)
    re-hashes `NV_UDISP` Context-DMA hash-table entries from the host client's
    handle to physical GSP-RM's internal client (`instmemHashFunc_v03_00`) and
    translates `NV_DMA_TARGET_NODE_PHYSICAL_NVM` base/limit offsets by
    `+host_vram_pma_base` into the host client's isolated `2048 MiB` GDDR6 slice.
  - Live physical HDMI monitor (`BenQ GW2765 (HDMI-0)`, `dpy=0x2000`, 256-byte
    EDID, `2560x1440` / `1920x1080` / `1280x720`) verified with both stock
    `libdrm` `drmModeSetCrtc` on `/dev/dri/card0` (live hardware raster
    scanlines `h3=1080 -> 832 -> 517`) and `NVKMS_IOCTL_SET_MODE`
    (`1920x1080@60Hz`, live hardware scanlines `h3=161 -> 969 -> 655`,
    `disp_alloc_fwd=308`, `disp_alloc_fb=0`, `disp_ctrl_fwd=1853`,
    `disp_inst_syncs=282`, `3,468` MSIs, `0` dropped events) alongside host
    `nvidia-smi` (`00008000:00:00.0`, `Disp.A = On`).
  - **Simultaneous KVM guest coexistence verified**: Windows 10 vGPU VM
    (`pci-nvidia-vgpu-turing-4g`, stock WHQL `621.47`, `4096 MiB` disjoint
    GDDR6 slice, `d3d_test.exe` D3D11 + CUDA PASS, `nvidia-smi.exe` PASS) ran
    concurrently while streaming full `1920x1080` desktop frames from Looking
    Glass (`KVMFR` v34) onto the physical external HDMI monitor with
    **`faults: seen=0`**.
  - **Xorg `nvidia_drv.so` + Reverse PRIME + host UVM hardening (built,
    gate-verified, fresh-boot live-verified 2026-12-15):**
    - Late-570 monotonic RPC sequence detection in `gsp_rm_handle_get_static_info()`
      (`sequence != 0 -> cont_seq_inc = true`) fixes `Xid 119` 6 s timeouts on
      `CONTINUATION_RECORD` (`fn 71`) replies for stock `570.211.01`.
    - `gsp_rm_vgpu_disp_enabled(ctx)` excludes host clients from synthetic vGPU
      `BINAPI` virtual-display responses (`0x20810103`/`0105`/`0108`/`0109`,
      `GET_VIRT_MODE`, `0xa080`/`0xa083`) while preserving the full bare-metal
      class list (`GET_CLASSLIST_V2` without `0xa080..0xa084`), so stock
      `nvidia_drv.so` uses physical `NV_PDISP` (`HDMI-0`, real EDID & modes)
      instead of capped `1920x1080` virtual `DFP-0`.
    - Coherent `BAR2 <-> FB` PTE-remapping state machine (`bar2_sync_lock`,
      per-slot `last_valid`/`last_fb_pa`/`last_crc`) flushes dirty bytes to old
      `fb_pa` on slot eviction/unmap, seeds `bars[3]` from new `fb_pa` before
      read-modify-write, and mirrors BAR1-written pages back without clobber.
    - Physical `NV_PDISP` `WRITE_AWAKEN` flip-completion event forwarder
      (`vgsp_host_poll_disp_events()` + `vgsp_host_disp_owns_object()` + 256/s
      host event burst cap) monitors hardware `NV_UDISP` `GET` and completion
      notifiers on `0xc57d`/`0xc57e` channels and delivers 1:1
      `GSPRM_RPC_EVENT_POST_EVENT` wake-ups to `nvidia-modeset`/`nvidia-drm`.
    - `vgsp_host_iova_to_hpa()` pins `compound_head(pg)` via
      `get_page_unless_zero()` so `__GFP_COMP` order-N `nvidia.ko` allocations
      and imported `i915` PRIME `dma-buf` folios pin with `pin_errs=0`.
  - **Fresh-boot live verification (2026-12-15, `localhost`, TU104, stock
    unmodified `570.211.01`):** after a clean boot with `vgsp.ko` loaded at
    `vgsp_exp_host_video=1 vgsp_exp_host_vram_mb=2048` and the staged stock
    stack (`nvidia` + `nvidia-persistenced` -> `nvidia-modeset` ->
    `nvidia-drm modeset=1 fbdev=0`) on `8000:00:00.0`: host `nvidia-smi`
    reports `Disp.A = On` (`8 MiB / 2048 MiB`), host `cuInit(0)` completes
    without hanging, and `NVKMS_IOCTL_ALLOC_DEVICE` passes (570.211.01 expects
    a 1488-byte `NvKmsAllocDeviceParams`). A standalone Xorg :2 with
    `nvidia_drv.so` on `PCI:0@32768:0:0` and `UseDisplayDevice "HDMI-0"`
    reports the real `BenQ GW2765` (256-byte EDID, manufacturer `BNQ`,
    `2560x1440` / `1920x1080` / `1280x1024` modes) with `0` `Xid 119`
    timeouts and `0` pin errors. Simultaneously, the Windows 10 vGPU VM
    (`pci-nvidia-vgpu-turing-4g`, stock WDDM `572.83`, `4096 MiB` GDDR6
    slice) passes guest `nvidia-smi` (`149 MiB / 4096 MiB`) and
    `d3d_test.exe` (`D3D11 fl=0xb100`, `cuInit rc=0`) beside host
    `nvidia-smi` with **`faults: seen=0`**, `0` event-burst caps and a quiet
    kernel log.
  - **Userspace BAR0/BAR1 `mmap()` redirection, GDDR6 scanout mirroring, and
    native 2-monitor GNOME Reverse PRIME (2026-12-15, `3c1bcc9`):**
    - Added `nv_vgpu_bar1_resolve_page_atomic()` (`kernel/bar1_mmu.c`) and
      `kprobe` redirection on `remap_pfn_range()` + `vmf_insert_pfn_prot()`
      (`kernel/vgsp_host_video.c`) so host userspace `mmap(/dev/nvidia0)` and
      `nvidia-drm` GEM fault mappings resolve `vbar0_res` (`NV_PDISP`/`NV_UDISP`
      direct physical MMIO; non-display windows such as `NV_USERMODE` to
      `bar0_shadow` WB) and `vbar1_res` (`bars[1].vaddr` / host SYSMEM WB)
      instead of unclaimed PCI holes / unmapped physical BAR1 (`0xbad0acec`).
      Multi-page RAM `remap_pfn_range()` calls map page 0 and let stock
      `nvidia_fault()` populate pages `1..N-1` per-page via
      `vmf_insert_pfn_prot()`. Marked host FBMEM wire USERD authoritative
      (`bar1_wire` in `kernel/gsp_phys_verbatim.c`), fixing the earlier
      accelerated-Xorg `USERD-MISS-DIAG` -> `Class 0x241` GR fault and Xorg
      wedge permanently.
    - Tracked up to 32 active `NV_UDISP` `PHYSICAL_NVM` scanout/cursor
      Context-DMAs (`>= 16 KiB`) and mirrored authoritative `bars[1].vaddr`
      stripes (below `gsp_phys_gddr6_min_off()` or non-GDDR6 blocks) to
      physical GDDR6 via 4-way unrolled 64-bit stripe hashing + CE DMA
      (`gsp_phys_gddr6_copy_to_fb()`), while leaving `>= min_off`
      `GDDR6_BLK_GDDR6` surfaces zero-copy on physical GDDR6.
    - **Live verified on TU104 (`570.211.01`):**
      - Hardware-accelerated `nvidia_drv.so` (no `NoAccel`) at native
        `2560x1440@59.95Hz` latches wire USERD on try #1, executes real GR0
        batches at `0.0%` idle CPU, passes `NVIDIA EGL 1.5` / `OpenGL ES 3.2`
        (`readpixel=26,51,76,255`, `window surface swap OK`), and mirrors
        exact `15 MiB` scanout updates to physical GDDR6 with live Head 3
        raster scanlines (`faults: seen=0`).
      - Native 2-monitor **Reverse PRIME** (`4480x1440`: Intel `modesetting`
        `PCI:0:2:0` primary `eDP-1` `1920x1080+0+0` + explicit `GPUDevice`
        `nvidia` `PCI:0@32768:0:0` `NVIDIA-G0` `Sink Output` auto-bound to
        `HDMI-1-0` `BenQ GW2765` `2560x1440+1920+0`, with `AutoAddGPU "false"`
        so cold boots without `8000:00:00.0` fall back cleanly to Intel
        `eDP-1` alone and keep `0000:01:00.0` isolated) verified live
        simultaneously alongside the Windows 10 vGPU VM (`572.83`, `92 MiB /
        4096 MiB`, `d3d_test.exe` PASS, host `nvidia-smi` `Disp.A = On`
        `67 MiB / 2048 MiB`, **`faults: seen=0`**).

---

## 7. User Guide: Enabling Experimental Host Video Output (`v1.0.5`)

1. **Build `vgsp.ko` with `VGSP_EXP_HOST_VIDEO=1`:**
   ```bash
   git clone --branch 1.0.5 https://github.com/arthurrasmusson/open-iov.git
   cd open-iov
   make test-fast                                       # verifies baseline (restores EXP=0)
   make -C kernel VGSP_EXP_HOST_VIDEO=1 VGSP_DEBUG=0 -j$(nproc)
   modinfo -p kernel/vgsp.ko | grep vgsp_exp_host_video # confirms opt-in build
   ```
   *(For `vgsp-dkms_1.0.5_all.deb`, add `VGSP_EXP_HOST_VIDEO=1` to `MAKE[0]` in
   `/usr/src/vgsp-1.0.5/dkms.conf` and run `sudo dkms install --force vgsp/1.0.5`.)*
2. **Load `vgsp.ko` with `vgsp_exp_host_video=1`:**
   Append `vgsp_exp_host_video=1 vgsp_exp_host_vram_mb=1280 vgsp_exp_host_disp_passthrough=1`
   to the physical backend options, arm the Turing RM ladder (`5 -> 3 -> 4`), and
   confirm `8000:00:00.0` in `lspci -Dnn` and `active=1` in `/sys/kernel/debug/vgsp-host/state`.
3. **Load the stock unmodified host NVIDIA stack in staged order:**
   Create `/etc/modprobe.d/99-vgsp-host-nvidia.conf` with
   `options nvidia NVreg_DynamicPowerManagement=0x00`, then:
   ```bash
   sudo modprobe nvidia NVreg_DynamicPowerManagement=0x00
   sudo systemctl start nvidia-persistenced
   nvidia-smi   # confirms 00008000:00:00.0
   sudo modprobe nvidia-modeset
   sudo modprobe nvidia-drm modeset=1 fbdev=0
   bash tests/acceptance/t/08-host-video.sh
   ```
4. **Native 2-monitor GNOME Reverse PRIME (`/etc/X11/xorg.conf.d/10-intel-only.conf`):**
   Keep primary `Device "Intel"` (`Driver "modesetting"`, `Option "AutoAddGPU" "false"`)
   and add explicit `GPUDevice "Nvidia"` (`Driver "nvidia"`, `BusID "PCI:0@32768:0:0"`).
   Restart `gdm3` and arrange the external HDMI/DP monitor in GNOME Displays.

---

### 7.1 RTX A4000 with host driver R595 (`VGSP_CAP_HOST_FB_SYSMEM`)

Host driver `595.99.02` on the RTX A4000 places its root page directory at
FB offset 0. vgsp reads a PDB of 0 as "no page directory", so the VA space
of every host GL client (a DUP of the driver's VA space) stays unknown and
EGL hangs in `eglMakeCurrent`. With `VGSP_CAP_HOST_FB_SYSMEM` (RTX A4000
entry only) the host client gets two changes:

* **FB region from 2 MiB**, as guests with `VGSP_CAP_FB_ORIGIN_2M` already
  have (static info layout, also without a live snapshot, and the NVKV
  region), so the root page directory is never at offset 0. Host drivers
  with the R570/575 layout (`fb_origin0`) keep the region at 0.
* **No GDDR6 promotion:** `vgsp_gddr6_min_off_pick()` makes no block
  eligible, whatever `gsp_phys_gddr6_min_off` says. Host processes map
  BAR1 through kprobes in atomic context, which cannot move a GDDR6 block
  back to the shadow, so a promoted block would give the CPU a stale copy
  (hung UVM channel setup, missing text and blank windows in GNOME).

The physical display slice is unchanged: a scanout surface on a physical
head is still copied from host RAM to it by the scanout mirror, which
tracks surfaces up to 64 MiB (`VGSP_HOST_SCANOUT_MAX_STRIPES`). Without
GDDR6 promotion a larger surface (for example 7680x4320 at 32 bpp) has no
path to the physical head.

Cost: host GPU work runs from host RAM over PCIe (a CUDA device copy
reaches about 39 GB/s instead of 114 GB/s). Verified on the RTX A4000 with
CUDA, EGL and GNOME on the slice (shell, X11 GL, GTK4 GL clients). Other
boards keep the previous host-client behaviour; the RTX 3090 was validated
with host driver `620.73.04`.

Copy-engine latency: every verbatim copy-engine submission (host readbacks
such as `glReadPixels` and screen capture for remote desktop, texture
uploads, guest copies) used to be decoded on the polling thread for the
`VERB-CE-COPY` witness (`gsp_phys_verb_detile_witness`), and a matching
block-linear-to-pitch copy had up to 4 x 128 KiB hashed, although only its
log lines had a budget. That added 4 to 16 ms to each copy and took the
`gsp-verbatim` thread to about 90% of a core. The witness now hashes only
the first 16 matching block-linear-to-pitch copies and probes only the first
4096 copy-engine submissions per module load. Measured on the RTX A4000
(host driver `595.99.02`, 3 guests running), a 1920x1080 RGBA `glReadPixels`
from an EGL pbuffer went from 75 ms to 2.6 ms (median); 1 MiB readbacks,
which fit in one staging chunk, stayed at 1.0 ms.

#### 7.1.1 Experimental: GDDR6 for the host client (`gsp_phys_host_gddr6=1`)

Why promotion breaks the host client, while guests are fine:

* A guest's BAR1 CPU mapping belongs to vfio, so vgsp can zap it and
  demote the block in a sleepable fault. The host's mappings belong to
  `nvidia.ko`; vgsp only sees them through atomic kprobes
  (`remap_pfn_range`, `vmf_insert_pfn`, `ioremap`), which can pin a block
  but not move it.
* Each BAR1 MMU invalidate used to drop the client's BAR1 pins. For a
  guest that is safe, because the vfio mappings were zapped first. Host
  mappings stay live, so their blocks (CE rings, USERD, GNOME surfaces)
  were promoted under a live CPU mapping.
* The host client's BAR1 is half the physical BAR1 (16 GiB on the RTX
  A4000), larger than its video memory, so driver 595 keeps all of it
  mapped (static BAR1) and no block could ever leave host RAM.
* The host BAR2 sync demoted at most 32 pages per sync and mirrored the
  rest from a stale shadow.

With `gsp_phys_host_gddr6=1`, on boards with `VGSP_CAP_HOST_FB_SYSMEM`
only, the host client keeps the GDDR6 floor and:

* keeps its BAR1 pins across MMU invalidates;
* demotes and pins each block newly mapped by a BAR1 invalidate before
  the invalidate completes;
* has its BAR1 capped to 256 MiB (`vgsp_host_bar1_mb`), so the driver maps
  BAR1 on demand;
* a block first reached by a host CPU mapping in a kprobe is pinned there,
  and demoted by `task_work` before the task returns to user space (a
  workqueue for a kernel thread); the request takes the live host client
  when it runs and drops a request made for an earlier host client;
* a promotion publishes only blocks still in SYSMEM, so a pin taken during
  its copy keeps the block in the shadow;
* the BAR2 sync demotes in batches of 32 pages until a batch comes back
  short or fails (up to 63 batches, then a pass that only mirrors); a BAR2 page still in GDDR6 (a failed
  demotion, or a sync from a kprobe, which cannot sleep) is neither merged
  nor mirrored and is retried at a later sync;
* a block whose demotion failed goes on a per-client retry list (32
  entries) that every later BAR1 invalidate and demotion request works
  off; if the list is full, the block can stay stale until a later
  demotion reaches it (an error is logged).

Limits: another thread of the same process can touch the new mapping
before the task work runs, and the kernel-thread path is asynchronous.
Demotions use the host client's forced quiescence: the host has no exact
channel tracking, so the wait is bounded (8 ms) and skips lanes inflight
for 10 ms or more. A long-running kernel that writes a block at the moment
the CPU first maps it can lose those writes. This is the main reason the
parameter stays experimental and off by default.
Keep the parameter off for production until this is closed. Measured on the
RTX A4000 with host driver `595.99.02`: CUDA device copy about 280 GB/s,
EGL, GNOME on the slice and 3 guests running, no stale reads seen.

## 8. Final `v1.0.5` Release Soak Record (2026-12-17, `b079af0d`)

- **Localhost Turing `TU104` `EXP=0` Default-Off Regression Gate:**
  - `test_multi_tenant.py --arch turing --mode all --vm-counts 1,2`: sysfs 6/6 PASS,
    `baseline_1vm 3971.8 GFLOP/s` (D2D `296.07 GB/s`), `zero_scrub leaked_words=0`,
    `scaling_1vm 4383.8 GFLOP/s` (`110.4%`, Jain `1.000`), `scaling_2vm 3176.7 GFLOP/s`
    (`80.0%`, agg D2D `152.40 GB/s`, Jain `0.996`), 32-stream noisy-neighbor PASS,
    `faults: seen=0 wait_unmatched=0`, clean `0000:01:00.0` `nvidia-smi` rebind without reboot.
- **Localhost Turing `TU104` `EXP=1` 3-Hour Uninterrupted Simultaneous 3-OS Soak:**
  - **297/297 consecutive cycles PASS (`10,802 s`)** running Host `620.73.04-open`
    (BenQ `2560x1440@60.5Hz` Reverse PRIME `+343,541` hardware flips, CUDA med `4.80 s`,
    VK med `3.23 s`, GL med `1.06 s`, `08-host-video.sh` 61/61 × 8/8, `ioremap_live=28` flat)
    + Windows 10 `621.47` (D3D11 `17/17`×297, D3D12/VK/GL/CUDA×297, Unigine Heaven 38 D3D11 +
    37 GL) + Linux `620.85.02` (CUDA/VK×297, `glxgears`×223, Heaven GL×74) simultaneously while
    both Looking Glass clients stream live; `2,707,297` GSP RPCs, `60.27 GB to_fb`,
    `45.61 GB from_fb`, `72.23 GB zero`, `133,834 tlb_inval`, flat VRAM (`H=71M W=137M L=9M`),
    **`faults: seen=0`**, **0** critical/unexpected kernel warnings (`journalctl -k -p warning`),
    **0** Linux guest `BUG`/`Oops`/`Bad page state`/`Xid`.
- **2× DGX Spark Blackwell `GB10` (`aarch64`, Linux `7.0.0-1019-nvidia`, Secure Boot ON):**
  - Phase 1 `EXP=0` 90-min `DeepSeek-V4.1-Flash-1017` `TP=2` (49/49 PASS, `pp32k=2948.2` tok/s)
    + Phase 1b `EXP=0` 2-VM MT (`39,375.7 GFLOP/s`, agg D2D `444.16 GB/s`, Jain `0.941`,
    `leaked_words=0`) + Phase 2a `EXP=1` host+VM coexistence (`25,757.1 GFLOP/s`,
    `leaked_words=0`) + Phase 2b `EXP=1` 90-min `TP=2` (49/49 PASS, `pp32k=2967.1` max `2999.7`
    tok/s), **`faults=0/0`**, `0` `iommufd` warnings, clean rebind on both nodes.
