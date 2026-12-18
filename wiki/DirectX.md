# DirectX & Windows WDDM Guests

> **Scope.** The Windows 10 guest path on Open-IOV (`vgsp.ko` **`v1.0.0`**):
> completely unmodified, Microsoft/NVIDIA WHQL-signed `nvlddmkm.sys` (`572.83`)
> executing **Direct3D 11, Direct3D 12, OpenGL 4.6, Vulkan 1.4, and CUDA 12.8**
> verbatim on physical Turing RTX silicon with **Looking Glass KVMFR** and zero
> guest patches (`-vga none`).
> Canonical sources: [`../docs/03-architecture/02-guest-stack-and-cudasw.md`](../docs/03-architecture/02-guest-stack-and-cudasw.md)
> and [`../docs/06-portability/hardware-software-matrix.md`](../docs/06-portability/hardware-software-matrix.md).

The table below preserves the **11 December 2026** measurements on `572.83`.
Windows 10 WHQL **`621.47`** (`CUDA 13.5`) is also verified in `v1.0.5` across
Direct3D 11 (`17/17` glitch probe), Direct3D 12, Vulkan 1.4, OpenGL 4.6, CUDA,
Unigine Heaven 4.0, and Crysis Remastered (`1920x1080`), including a **3-hour
297/297-cycle simultaneous 3-OS soak** (`0` GPU faults). See the
[driver comparison](Guest-Drivers-and-Operating-Systems.md) and
[experimental host acceleration](Host-Video-Output.md) for details.

---

## 1. Windows Graphics Stack on `vgsp.ko`

```text
Direct3D 12 / 11 / 9, OpenGL 4.6, Vulkan 1.4, or Windows CUDA application
  -> DXGI (swap chains, adapters, Looking Glass DXGI Desktop Duplication)
  -> User-Mode Driver (UMD): nvd3dumx / nvwgf2umx / nvoglv64 / nvcuda
  -> Kernel-Mode Driver (KMD): stock WHQL-signed nvlddmkm.sys (WDDM / dxgkrnl)
  -> Open-IOV vgsp.ko (PCIe / BAR0-3 / MSI-X / GSP-RM / Verbatim Execution Plane)
```

Key architectural milestones implemented in `vgsp.ko` `1.0.0` for WDDM:

1. **Multi-VAS physical GDDR6 PMA coherence:** Windows `dxgkrnl` / `VidMm`
   maintains a KMD paging VAS (`0xff000870`) alongside per-process D3D/DXGI
   address spaces (including `dwm.exe` and `looking-glass-host.exe`). `vgsp.ko`
   tracks monotonic `gddr6_state_gen` across `SYSMEM <-> GDDR6` promotions and
   demotions and reconciles cross-VAS PTEs before hardware submission.
2. **GR address slots and user COPY1/async-CE promotion:** Scaled host GR0
   lanes and per-VAS VA slices to 128 (`256 MiB` Turing PMA context arena),
   keeping privileged VidMm paging CE on `gsp_sema_service` while promoting
   non-KMD user CE queues (`eng=10..13`, including D3D11 COPY1 initial-data
   block-linear/3D LUT texture uploads) onto physical hardware CE lanes.
3. **Self-modifying GPFIFO packet-boundary sync cuts & host-slot reservation:**
   Tracks method-packet boundaries across WDDM self-modifying command buffers
   and reserves host GPFIFO headroom so preemption/sync-wait splits never split
   a method packet or overflow `hfree`.
4. **Zero-copy desktop presentation (`-vga none` + Looking Glass KVMFR):**
   `vdisp_display_fuse=1` presents the virtual displayless topology expected by
   `nvlddmkm.sys`, and DXGI Desktop Duplication streams frames directly over
   `ivshmem-plain` to Looking Glass (`vsync=yes`, `doubleBuffer=yes`, SPICE
   input/clipboard/audio).

---

## 2. Verified Bring-Up Ladder (`v1.0.0`)

| Stage | Acceptance Check | State (2026-12-11) |
|---|---|---|
| **W1: PCIe / ROM / MSI-X Probe** | Windows Device Manager loads stock WHQL `nvlddmkm.sys` (`572.83`) with zero Code 43 | **`[live]`** |
| **W2: VIDPN & Display Presentation** | Windows 10 desktop renders live via Looking Glass KVMFR (`-vga none`, `60 FPS` vsync + SPICE audio) | **`[live]`** |
| **W3: Windows CUDA Compute** | `nvidia-smi.exe` + CUDA 12.8 PTX kernels verified (`0` faults) | **`[live]`** |
| **W4: Direct3D 11 / 12, OpenGL & Vulkan Rendering** | **Unigine Heaven 4.0** D3D11 (`60–77 FPS`) & OpenGL (`38+ FPS`); **Crysis Remastered (Medium, `1280×800`)** full Mission 1 desktop-to-beach gameplay & `RESTART LEVEL` with **0 graphical glitches and 0 GPU/MMU faults** ([capture](https://files.vgpu.io/files/crysis-remastered-win10-vgsp-medium-20261211)) | **`[live]`** |
| **W5: Other combinations** | Windows 11 and Blackwell WDDM need their own validation. A TU104 mixed-OS example is documented under [experimental host acceleration](Host-Video-Output.md). | Target for additional combinations |

---

## 3. Hard Project Rules Maintained

* **Zero guest modifications:** Stock, Microsoft/NVIDIA WHQL-signed
  `nvlddmkm.sys` for the stock path. No custom guest vGPU driver is required.
* **Shared host mediator:** Linux and Windows guests share the exact same
  `vgsp.ko` host module and verbatim execution plane (WDDM auto-detected via
  `GSP_SET_SYSTEM_INFO`).
* **Looking Glass integration:** See [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md)
  and [`Install-and-First-Run.md`](Install-and-First-Run.md).

---

## 4. Related Pages

* [`Graphics-Execution.md`](Graphics-Execution.md) · [`OpenGL.md`](OpenGL.md) · [`Vulkan.md`](Vulkan.md) · [`Virtual-Display.md`](Virtual-Display.md)
* [`Looking-Glass-KVMFR.md`](Looking-Glass-KVMFR.md) · [`LIME-Is-Mediated-Emulation.md`](LIME-Is-Mediated-Emulation.md)
* [`Hardware-Software-Matrix.md`](Hardware-Software-Matrix.md)
