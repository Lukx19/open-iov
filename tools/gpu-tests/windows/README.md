# Guest GPU tests on Windows

The Windows set is built on a Linux host with the mingw-w64 cross compiler and
run in a Windows guest over SSH. It needs nothing from Microsoft or NVIDIA on
the host: no Windows SDK, Visual Studio, Vulkan SDK, CUDA toolkit or Video
Codec SDK. In the guest it needs only the NVIDIA driver.

| Test | Program | What it checks |
|---|---|---|
| `vk_lat`, `vk_semlat`, `vk_pairs`, `vk_upload`, `vk_mapbw`, `vk_churn`, `vk_bigalloc` | the Linux sources, unchanged | as on Linux (see `../README.md`); `vk_semlat` SKIPs, as it needs `VK_KHR_external_semaphore_fd` |
| `d3d11_test` | `d3d11_test.c` | D3D11 compute pattern and FP32 throughput, one-dispatch round trip, copy and upload bandwidth, render target clear; a texture and fence shared with Vulkan by NT handle in both directions; a buffer shared with CUDA in both directions |
| `nv_video` | `../nv_video.c` | NVENC then NVDEC, H.264 and HEVC, 4 parallel sessions, frames drawn by CUDA |
| `nv_video_d3d11` | `../nv_video.c -i d3d11` | the same with D3D11 NV12 textures as encoder input |
| `vk_raster` | `../vk_raster.c`, unchanged | rasterization benchmark, as on Linux; not in the default run, only with `-Only vk_raster` (`run.sh --windows --guest USER@HOST --only vk_raster`) |
| `vk_game` | `../vk_game.c`, unchanged | submission, frame pacing, object create/destroy, VRAM region and queue overlap costs, as on Linux; not in the default run, only with `-Only vk_game` |
| `vk_alloc`, `cu_alloc` | `../vk_alloc.c`, `../cu_alloc.c`, unchanged | small Vulkan and CUDA allocation, map and command pool costs, as on Linux; not in the default run, only with `-Only vk_alloc` or `-Only cu_alloc` |

## Host: what the cross build needs

Tested on Ubuntu 24.04 (GCC 13 mingw-w64, binutils 2.41.90, mingw-w64 11.0.1,
Vulkan headers 1.3.275):

```bash
sudo apt install gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64 libvulkan-dev openssh-client
make -C tools/gpu-tests windows            # or: tools/gpu-tests/windows/build.sh [OUTDIR]
```

* `gcc-mingw-w64-x86-64` brings the Windows headers and import libraries
  (`mingw-w64-x86-64-dev`: `d3d11`, `dxgi`, winpthreads). Tested with the
  default `win32` thread model of `x86_64-w64-mingw32-gcc`.
* `libvulkan-dev` provides the Vulkan headers; only `vulkan/` and `vk_video/`
  are used (`VULKAN_INCLUDE=DIR` points elsewhere). The import library for
  `vulkan-1.dll` is generated with `dlltool` from the functions the programs
  call.
* CUDA, NVENC and NVDEC are opened at run time (`nvcuda.dll`,
  `nvEncodeAPI64.dll`, `nvcuvid.dll`) through
  `../third_party/nv-codec-headers` (MIT).
* The programs are linked statically (`-static`), so the guest needs no
  MinGW runtime DLLs. Imports are only `KERNEL32`, `msvcrt`, `d3d11`, `dxgi`
  and `vulkan-1`.
* `WERROR=1` adds `-Werror`, `CROSS=PREFIX` selects another toolchain prefix
  (default `x86_64-w64-mingw32-`).

`build.sh` writes the `.exe` files, `run.ps1` and `setup-guest.ps1` to
`build/windows` (or the given folder).

## Guest VM: what the scripts expect

* **Windows 10 22H2 or Windows 11, x64** (19041 or newer). Tested: Windows 11
  Enterprise Evaluation 10.0.26300 with driver 572.83.
* **QEMU/KVM with UEFI:** `q35` machine and OVMF. Windows 11 setup also wants
  TPM 2.0 and Secure Boot (`swtpm` and the Secure Boot OVMF variables), or the
  `LabConfig` registry bypass (`BypassTPMCheck`, `BypassSecureBootCheck`,
  `BypassRAMCheck`) during an unattended installation.
* **The vGPU** passed in as a mediated device behind a PCIe root port, for
  example:

  ```
  -device pcie-root-port,id=rp0,chassis=1,slot=30,bus=pcie.0
  -device vfio-pci,id=hostdev0,bus=rp0,sysfsdev=/sys/bus/mdev/devices/UUID,display=off
  ```

* **An emulated display adapter as well (`-vga std`).** The vGPU has no
  display output. When it was the only display adapter, Windows reset its
  driver about every 30 s while idle (System log: nvlddmkm event 153
  "Resetting TDR occurred"), and Vulkan, CUDA and NVENC programs failed with
  device lost or invalid device errors. With `-vga std` Windows keeps the
  console on the "Microsoft Basic Display Adapter" and the vGPU runs
  compute, D3D11, Vulkan and video without a display. Keep the PCI layout
  fixed (see `EnableGpuFirmware` below).
* **SSH from the host:** any network that reaches the guest's port 22, for
  example QEMU user networking with a forwarded port:
  `-netdev user,id=n0,hostfwd=tcp:127.0.0.1:2224-:22 -device e1000e,netdev=n0`.
* **An account in the Administrators group** with key authentication (the
  key goes into `C:\ProgramData\ssh\administrators_authorized_keys`).
* **The NVIDIA Windows driver** for the board that the vGPU presents
  (tested: 572.83 WHQL, the RTX/Quadro workstation driver for the RTX A4000),
  installed in the guest while the vGPU is attached. It provides
  `nvcuda.dll`, `nvEncodeAPI64.dll`, `nvcuvid.dll` and `vulkan-1.dll`.
  `nv_video` uses NVENC API 12.1, which needs driver R530 or newer.
* **`EnableGpuFirmware=1`** (DWORD) in the driver key of the NVIDIA adapter
  (`HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\NNNN`).
  The Windows driver uses the GPU firmware (GSP) on a WDDM adapter only with
  this value, and the vGPU works only with it; without it the adapter stops
  with Code 43. Windows creates a new adapter instance, without the value,
  whenever the vGPU appears at another PCI location (for example after adding
  or removing an emulated device), so set it again after such a change. It
  takes effect after a clean restart: shut down from inside the guest.

## Guest setup with `setup-guest.ps1`

1. Install Windows and the NVIDIA driver. Driver setup may report Code 43
   until step 3 is done.
2. Copy `setup-guest.ps1` and the host's public key (for example
   `id_ed25519.pub`) into the guest: shared folder, a small ISO, or an RDP
   session's clipboard.
3. In an elevated PowerShell:

   ```powershell
   powershell -NoProfile -ExecutionPolicy Bypass -File setup-guest.ps1 -PublicKeyFile C:\id_ed25519.pub
   ```

   It installs and starts the OpenSSH server (the Windows optional feature,
   which downloads from Windows Update; without Internet access install the
   Win32-OpenSSH MSI from <https://github.com/PowerShell/Win32-OpenSSH/releases>
   first), opens TCP port 22, makes PowerShell the SSH shell, authorises the
   key for administrators, sets `EnableGpuFirmware=1` for every NVIDIA adapter
   instance, on a guest with 8 logical processors sends the adapters'
   interrupts to processors 1-7 (see below; `-KeepInterruptAffinity` leaves
   the policy as it is) and turns off sleep and hibernation.
4. Shut down from inside the guest (`Stop-Computer`) and start the VM again.
5. Check from the host:

   ```bash
   ssh -p 2224 -i KEY USER@127.0.0.1 \
       'powershell -NoProfile -ExecutionPolicy Bypass -File C:\setup-guest.ps1 -CheckOnly'
   ```

   Every `CHECK` line must say `PASS`: Windows version, NVIDIA adapter
   without errors, an emulated display adapter, `EnableGpuFirmware=1` on the
   present adapter, the five DLLs and a running `sshd`. The exit status is 0
   when every check passed.

By default Windows sends the GPU's MSI to all processors. With 8 vCPUs that
was logical destination 0xff, which KVM treats as a broadcast: it cannot
deliver it from the context that signals the interrupt and queues the
delivery to a work item instead. The interrupt affinity policy that
`setup-guest.ps1` sets on such a guest (`IrqPolicySpecifiedProcessors`, mask
0xfe) gives a destination KVM delivers at once. On the RTX A4000 with an
8-vCPU Windows 11 guest (572.83) that took the `vk_lat` round trip from 59.5
to 52.2 us with `-m wait` and from 51.4 to 49.2 us with `-m poll` (`nop`
jobs). Other processor counts were not measured; the script leaves them
alone. `-CheckOnly` reports the policy as a `NOTE` line (`set`, `default`,
or `other` with its mask), not as a check.

The same script can run unattended from `FirstLogonCommands` in
`autounattend.xml` (copy it and the key onto the installation media), then
needs only the restart in step 4 after the driver is installed.

Accept the guest's SSH host key once (`ssh -p 2224 USER@127.0.0.1`) before
using `run.sh`: it runs `ssh` in batch mode.

## Running

```bash
tools/gpu-tests/run.sh --windows --guest USER@127.0.0.1 --port 2224 --key KEY \
    [--bench bench.txt] [--logs DIR] [--only "d3d11_test nv_video"]
```

`run.sh --windows` builds the set with `build.sh` (`build.log` in the logs
folder),
copies the programs and `run.ps1` into a new temporary folder in the guest,
runs `run.ps1` there and prints its TAP, fetches the benchmark numbers and
per-test logs and removes the folder. A run takes about 90 s.

By hand in the guest, from the folder that holds the `.exe` files:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File run.ps1 [-Only "vk_lat nv_video"] `
    [-Bench bench.txt] [-Logs logs] [-TimeoutSec 60]
```

Each program can also run alone (`nv_video.exe -s 1,4,8 -n 120 -B -` is a
longer video benchmark; `-h` lists the options).
