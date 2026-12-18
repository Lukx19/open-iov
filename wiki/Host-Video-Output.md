# Experimental Host Acceleration

**Experimental opt-in feature in [release 1.0.5](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.5), 17 December 2026.**
Disabled by default at both build time (`VGSP_EXP_HOST_VIDEO=0`) and load time
(`vgsp_exp_host_video=0`), this feature lets unmodified stock Linux host drivers
and applications use the same GPU as mediated KVM guests. Default builds and
`vgsp-dkms_1.0.5_all.deb` leave it compiled out. For ordinary VMs use
[Install and First Run](Install-and-First-Run.md).

## How the host becomes a client

`vgsp.ko` owns the physical PCI function and boots its GSP. It also creates a
software PCI domain. Linux discovers a **different** function, for example
`8000:00:00.0`, and the normal `nvidia` driver binds there. There is no host
VM. Host applications use the usual driver interfaces. Guest devices still
attach through VFIO mdev.

| Operation | Host client | KVM guest |
| --- | --- | --- |
| Device discovery | Software PCI bus on the host | Guest PCIe root port and QEMU VFIO device |
| Memory resolution | Host DMA mapping for that client | Guest VFIO mapping or registered guest RAM |
| Display | On the TU104 experiment, a physical output with Reverse PRIME | A virtual display can be viewed through Looking Glass |
| Execution | Hardware channels and host-built GPU mappings | Hardware channels and host-built GPU mappings |

### Follow the implementation at e573820

1. [Feature registration](https://git.vgpu.io/open-iov.git/tree/kernel/vgsp_host_video.c?id=e573820#n130) controls creation of the optional function. [Startup](https://git.vgpu.io/open-iov.git/tree/kernel/vgsp_host_video.c?id=e573820#n5240) establishes its lifetime relative to the physical backend.
2. [PCI configuration](https://git.vgpu.io/open-iov.git/tree/kernel/vgsp_host_video.c?id=e573820#n2672) describes BARs and capabilities. A host driver probes them just as it would on a PCI device, so the reported link and interrupt layout matters before a CUDA context exists.
3. [Host address resolution](https://git.vgpu.io/open-iov.git/tree/kernel/vgsp_host_video.c?id=e573820#n2368) resolves the current host I/O address. A guest RAM lookup is the wrong operation for this client. The [GB10 large-window path](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=e573820#n2791) has separate host and VFIO pin paths.
4. [Display notification polling](https://git.vgpu.io/open-iov.git/tree/kernel/vgsp_host_video.c?id=e573820#n1764) follows completion slots. A vblank interrupt can continue while the displayed frame is stuck. Check actual flip progress and a changing scanout under animation.

## Build and load order

Both the build and load settings are required. In a clean `1.0.5` source checkout:

```bash
git clone --branch 1.0.5 https://github.com/arthurrasmusson/open-iov.git
cd open-iov
make test-fast
make -C kernel VGSP_EXP_HOST_VIDEO=1 VGSP_DEBUG=0
modinfo -p kernel/vgsp.ko | grep vgsp_exp_host_video
```

*(With `vgsp-dkms_1.0.5_all.deb`, add `VGSP_EXP_HOST_VIDEO=1` to `MAKE[0]` in
`/usr/src/vgsp-1.0.5/dkms.conf` and run `sudo dkms install --force vgsp/1.0.5`.)*

Build the opt-in variant last. Check that `vgsp_exp_host_video` is present
and sign that final module if needed. Enabling the runtime option does not
add the code to an ordinary build.

1. Prepare the board's [physical startup](Install-and-First-Run.md) with an independent console. The active desktop must not own the physical GPU. Coordinate an actual display session change with its user.
2. At physical startup add `vgsp_exp_host_video=1 vgsp_exp_host_vram_mb=1280 vgsp_exp_host_disp_passthrough=1` to the reviewed options. Wait for physical RM readiness and the new virtual PCI function (`8000:00:00.0`). A successful boot of the physical GSP is only the first half of this check.
3. Bind the stock host `nvidia` driver (`NVreg_DynamicPowerManagement=0x00`) to the **virtual** function, then use `nvidia-uvm` for CUDA. For the tested TU104 display configuration, start `nvidia-persistenced` before loading `nvidia-modeset` and `nvidia-drm` with `modeset=1 fbdev=0`.
4. The reference X11 GNOME session kept the integrated GPU (`modesetting`, `AutoAddGPU "false"`) as the primary desktop provider and added `GPUDevice "Nvidia"` (`BusID "PCI:0@32768:0:0"`) as a Reverse PRIME sink. Verify providers, output geometry and ongoing frame delivery. The GB10 experiment is for compute, not this output path.

## Verify each boundary

```bash
lspci -Dnnk -s 8000:00:00.0
nvidia-smi --query-gpu=name,pci.bus_id --format=csv
sudo cat /sys/kernel/debug/vgsp-host/state
sudo grep '^faults:' /sys/kernel/debug/vgsp/gsp-phys-state
```

For display, run `xrandr --listproviders` and `xrandr --query` in the
existing X11 session. Run `bash tests/acceptance/t/08-host-video.sh` to
check binding, CUDA initialization, display forwarding, DRM and faults.
A skip is not a pass. The test does not prove external pixels change or a
CUDA kernel produced the correct answer. Check those independently.

The `v1.0.5` TU104 release soak (`17 December 2026`) ran **297/297 consecutive
cycles (3 hours, `10,802 s`)** with stock `620.73.04-open` on the host (native
BenQ `2560x1440@60.5Hz` Reverse PRIME, `+343,541` flips, CUDA/VK/GL) alongside
stock `620.85.02` Linux and `621.47` Windows 10 guests with both
[Looking Glass](Looking-Glass-KVMFR.md) viewers active (`2,707,297` RPCs, flat
`ioremap_live=28` and VRAM, `faults: seen=0`, `0` critical/unexpected kernel
warnings). On two DGX Spark GB10 nodes, `v1.0.5` passed both bare-metal host+VM
coexistence (`25,757.1 GFLOP/s`) and a 90-minute `EXP=1` `DeepSeek-V4.1-Flash-1017`
`TP=2` soak (`49/49` cycles, `pp32k` up to `2999.7 tok/s`, `faults=0/0`). Do not
unload the physical owner while a host client or guest is still active.
