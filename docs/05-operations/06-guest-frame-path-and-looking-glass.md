# Guest frame path and Looking Glass status (2026-10-21)

This page records the state of the "show the guest's GPU output on the host"
goal: what is proven, what is built, and exactly which pieces remain. It is
written from live evidence on the vGPU-IO stack (guest CUDA green, ivshmem
devices present, kvmfr module loaded on the host).

## 1. What is proven

* **Guest GPU rendering works through CUDA.** `tools/cuda-ab/frame_producer.cu`
  renders an animated Julia set on the guest GPU (800x600 RGBA, ~10 fps),
  copies the frame to host memory and publishes it into the ivshmem BAR
  (`/sys/bus/pci/devices/0000:00:03.0/resource2`, the 128 MiB kvmfr device
  QEMU backs with `/dev/shm/kvmfr-<uuid>`), with a small header
  (`magic/version/width/height/stride/format/seq/timestamp`) at offset 1 MiB.
* **The host can read those frames.** `tools/lg/frame_reader.py` maps the same
  shm file and writes each new sequence number out as a PPM, i.e. a real
  GPU-rendered guest frame lands on the host. This is the full transport path
  (guest GPU -> guest sysmem -> ivshmem -> host), independent of any display
  protocol.
* **The ivshmem devices are visible in the guest** (`lspci`: two
  "Inter-VM shared memory" functions; `resource2` of `0000:00:03.0` is the
  128 MiB window, `0000:00:04.0` the 2 MiB cursor window), and the guest can
  mmap them (root required for the sysfs resource files).
* **EGL enumerates the NVIDIA device in the guest.** With
  `EGL_EXT_platform_device`/`EGL_EXT_device_enumeration` present,
  `eglQueryDevicesEXT` returns 3 devices and `eglInitialize` on the NVIDIA
  device succeeds (`vendor=NVIDIA version=1.5`).

## 2. What is blocked, and why

* **Guest GL contexts do not allocate.** `eglMakeCurrent` on an offscreen
  pbuffer fails with `EGL_BAD_ALLOC` (0x3003) on every platform tried
  (device, surfaceless, default). Xorg's own failure is the same class:
  `(EE) NVIDIA(GPU-0): Failed to allocate VASpace object` then
  `Failing initialization of X screen`. The driver cannot allocate GPU virtual
  address space for a GL context/surface through the vGPU, so both the X
  display path and the EGL offscreen path stop at the same wall. This is the
  single remaining blocker for guest OpenGL (and therefore for GZDOOM /
  doomsday rendering in the guest).
* **The Looking Glass client (B4) cannot consume our frames directly.**
  `looking-glass-client` (installed at `/usr/local/bin/looking-glass-client`,
  runs under Xvfb with the `libbfd` shim in `/tmp/opencode/lgcompat`) supports
  two transports, LGMP and SPICE. Its `app:shmFile` option still expects an
  **LGMP session** (the `KVMFR` session header plus the shared-memory message
  queues), not a raw framebuffer. Upstream's frame *producer* (`host/`) is the
  Windows DXGI/IDD path. So a Linux guest-side producer must either implement
  the LGMP session protocol or we keep the frame reader as the host-side
  substitute (which is what `frame_reader.py` is).
* **GZDOOM is not packaged for Ubuntu noble** (`apt-cache policy gzdoom` has
  no candidate); `doomsday` + `freedoom` are installed as the fallback, but
  doomsday cannot start a renderer without a working GL context (blocker
  above).

## 3. Exact remaining pieces (in order of leverage)

1. **Fix the guest GL VASpace allocation.** This is an RM/vGPU-side gap: the
   driver's `nv_vgpu` VASpace allocation for a GL context fails. Fixing it
   unlocks Xorg, EGL offscreen GL, doomsday/GZDOOM, and the standard Looking
   Glass guest path (the guest's GL capture driver would then work as
   upstream expects).
2. **Implement the LGMP session producer** (or a small Linux capture client)
   that writes frames into the ivshmem region with the KVMFR session header
   and the frame queue protocol the client expects. The transport half is
   already proven; this is protocol work in the guest (or a host-side
   substitute that speaks LGMP).
3. **Packaging**: GZDOOM would need a source build or a flatpak/snap; the
   doomsday fallback is installed and only blocked by (1).

## 4. Reproduce

```bash
# guest (root, because the sysfs resource is root-only):
sudo /tmp/frame_producer 60 800 600 10        # 60 frames, 800x600, 10 fps

# host:
python3 tools/lg/frame_reader.py --frames 5 --out /tmp/opencode/frames
# -> SAVED seq=N 800x600 fmt=0 -> /tmp/opencode/frames/frame-NNNN.ppm

# guest EGL probe (shows the enumeration success and the MakeCurrent wall):
gcc -O2 -o egl_frame tools/guest-diag/egl_frame.c -lEGL -lGLESv2
./egl_frame
```

## 5. Session-13 update (2026-10-21, r432→r441)

* The single-frame path is unchanged and still proven: guest `frame_producer`
  (CUDA Julia) -> kvmfr ivshmem BAR -> host `frame_reader.py` ->
  `/tmp/opencode/frames/frame-0001.png` (320x240, 1431 colours).
* `tools/lg/frame_sequence.sh` captures an **animated** sequence end to end
  (reader first, then N frames from the guest). It is blocked by the
  GR no-execute wedge: when the lane is wedged the render launches write zero
  pages and the producer republishes stale identical frames (observed: 6/6
  identical MD5s on r438; r439 published 5 identical plus one frame left in
  the BAR by the previous boot). A multi-frame animation needs a healthy
  lane; the frame pipeline itself is not the blocker.
* The GL wall is untouched: `Xorg :0` -> `(EE) NVIDIA(GPU-0): Failed to
  allocate VASpace object`, guest dmesg `NVRM: vaspaceapiConstruct_IMPL:
  Could not construct VA space. Status ffff`, i.e. `vmmCreateVaspace` inside
  the guest's own RM. Next step: reproduce with the guest RM's
  `ResmanDebugLevel` raised (a guest module reload, the service's m177 path)
  to capture which inner call returns the generic error.

## 6. Windows IDD block-linear copy (2027-01-02)

The Looking Glass IDD driver on a Windows guest (ForceIndirectCopy) reads
the desktop surface with a single Copy Engine request, `LAUNCH_DMA=0x301`:
the source is BLOCKLINEAR (bit 7 clear), the destination is PITCH (bit 8),
multi-line (bit 9), and there is no remap. On the A4000 the surface
parameters were `SET_SRC_BLOCK_SIZE=0x1040` (one GOB wide, 16 GOBs tall),
`SET_SRC_WIDTH=5120` bytes, `SET_SRC_HEIGHT=800`, `LINE_LENGTH_IN=5120`,
`LINE_COUNT=800` and `PITCH_OUT=5120`. Flat 4 MiB pitch copies into the
IVSHMEM staging surface follow it.

The software CE used to copy the block-linear source as if it were linear,
so the LG client showed a scrambled image. The service now decodes this
case (`svc_op_bl_source()`) and runs `svc_copy_bl2pitch()`:

* A block is one GOB (64 B x 8 rows, 512 B) wide and `8 << gy` rows tall.
  Blocks are row-major with `ceil(width / 64)` blocks per block row.
* Inside a GOB the byte offset of `(x, y)` is
  `((x >> 5) & 1) << 8 | ((y >> 2) & 1) << 7 | ((x >> 4) & 1) << 6 |
  ((y >> 1) & 1) << 5 | (y & 1) << 4 | (x & 15)`. It was verified offline
  against a surface captured from the guest, then live.
* Only `gx == 0`, `gz == 0`, `gy <= 5`, Fermi-8 GOBs (`gh == 1`),
  `SET_SRC_DEPTH` 0 or 1, `SET_SRC_LAYER` 0 and a zero packed
  `SET_SRC_ORIGIN` (0x73c) are accepted, with at most 16384 rows of at most
  1 MiB. `LINE_COUNT` counts only with `MULTI_LINE_ENABLE`. The geometry
  and the address arithmetic (source end, every destination row including
  a negative `PITCH_OUT`, the 49-bit GPU VA limit) are checked before the
  first byte moves; a covered layout that fails them is refused without
  writing. An uncovered layout (another block shape, a NON_INC or
  immediate run over the source methods that the decoder cannot follow)
  keeps the previous linear behaviour. `SRC_ORIGIN_X/Y` are decoded from
  INC, NON_INC, ONE_INC and immediate methods alike: the Windows driver
  sets them with a NON_INC or ONE_INC run.
* Virtual source and destination pages are translated one at a time while
  the copy runs, through the VAS the submitting channel declared, never
  the cross-VAS walk: a WDDM process cannot reach another process's pages,
  and a WDDM channel with no declared VAS gets no translation. A page that
  does not translate stops the copy there, so a copy can end partly
  written (the written byte count is reported). A physical destination is
  written at the guest-physical address the copy names.
* One block row is staged at a time (at most 32 MiB, only the block
  columns the copy needs), with a scheduling point after each block row;
  a copy stages and writes at most 160 MiB each.
* Reads go through `gsp_phys_verbatim_fb_access_now()`. The render target
  lives in GDDR6, so the raw shadow read used by the older detile helpers
  returns zeros. The M1 detile helper (`svc_detile_page_read`) uses the
  same coherent read now.

Windows display mode matters. With the IDD monitor in *extend* mode the LG
client shows an empty second desktop (a thin strip at the top, black below),
which looks like a copy bug but is not. Switch the guest to *clone* mode
(`DisplaySwitch.exe /clone`, run as the console user) to see the real
desktop.

The IDD copy channel also moves. About every two minutes the guest driver
gives it a new 65536-entry GPFIFO and USERD with a deferred
`NV2080_CTRL_CMD_FIFO_UPDATE_CHANNEL_INFO`, run by method 0x200 in its
push. Until the change below the A4000 gave this channel no verbatim lane
(the semaphore service ran it in software, as it still does for the other
channels without a lane), and the service ignored the move: the service kept reading the
old ring, the copies the guest put in the new ring never ran, the IDD
logged `Failed to acquire CommandSlot(Copy:N)` and the LG client froze
about 10 s after each swap chain assignment. The service now keeps such a
move on the channel (`REMOVE_API` drops it), and once the pump has consumed
the entry that runs the method it continues at the GP_GET of the new
USERD. Entries left in the old ring are not run, as on the hardware, and a
new USERD that cannot be read or holds indexes outside the new ring leaves
the channel where it was. Both changes above apply to every board, but
only the A4000 was tested; other boards are listed in the fork's
untestable-problems issue.

On the RTX A4000 the IDD copy queue now runs on a hardware copy engine
(`VGSP_CAP_WDDM_USER_CE_8K`). Outside Blackwell, which already used 8192,
a WDDM user copy queue on engine 12 or 13 needed 16384 GPFIFO entries for
a hardware lane, and the IDD's D3D12 copy queue has 8192, so its frame
copies ran in
software: the LG stream stayed at about 36 frames a second with the
semaphore service thread at 92% of a core. On the copy engine the stream
averaged about 40 (32 to 50) frames a second with vkcube in the guest, and
the thread dropped to 17%. The KMD VAS 0xff000870 and process 4 stay
excluded, and a paging-marked VAS keeps the 16384-entry threshold. Other
boards keep 16384 until they are tested.
