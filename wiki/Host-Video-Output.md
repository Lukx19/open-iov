# Experimental Host Acceleration

**Development branch only, 16 December 2026.** The
[host-video branch](https://github.com/arthurrasmusson/open-iov/tree/exp/host-video-output)
lets native Linux applications use the same GPU as mediated guests. Release
1.0.4 does not provide this host function. For ordinary VMs use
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

Both the build and load settings are required. In a clean source checkout:

```bash
git switch exp/host-video-output
make test-fast
make -C kernel VGSP_EXP_HOST_VIDEO=1 VGSP_DEBUG=0
modinfo -p kernel/vgsp.ko
```

Build the opt-in variant last. Check that `vgsp_exp_host_video` is present
and sign that final module if needed. Enabling the runtime option does not
add the code to an ordinary build.

1. Prepare the board's [physical startup](Install-and-First-Run.md) with an independent console. The active desktop must not own the physical GPU. Coordinate an actual display session change with its user.
2. At physical startup add `vgsp_exp_host_video=1` to the reviewed options. Wait for physical RM readiness and the new virtual PCI function. A successful boot of the physical GSP is only the first half of this check.
3. Bind the stock host `nvidia` driver to the **virtual** function, then use `nvidia-uvm` for CUDA. For the tested TU104 display configuration the persistence service preceded `nvidia-modeset` and `nvidia-drm` with `modeset=1 fbdev=0`.
4. The reference X11 session kept the integrated GPU as the desktop provider and the NVIDIA output as a Reverse PRIME sink. Verify providers, output geometry and ongoing frame delivery. The GB10 experiment is for compute, not this output path.

## Verify each boundary

```bash
lspci -Dnnk -s 8000:00:00.0
nvidia-smi --query-gpu=name,pci.bus_id --format=csv
sudo cat /sys/kernel/debug/vgsp-host/state
sudo grep '^faults:' /sys/kernel/debug/vgsp/gsp-phys-state
```

For display, run `xrandr --listproviders` and `xrandr --query` in the
existing X11 session. On the branch, `bash tests/acceptance/t/08-host-video.sh`
checks [binding, CUDA initialization, display forwarding, DRM and faults](https://git.vgpu.io/open-iov.git/tree/tests/acceptance/t/08-host-video.sh?id=e573820#n30).
A skip is not a pass. The test does not prove external pixels change or a
CUDA kernel produced the correct answer. Check those independently.

The December TU104 demonstration used `620.73.04` on the host and stock
`620.85.02` Linux and `621.47` Windows 10 guest drivers. Separate
[Looking Glass](Looking-Glass-KVMFR.md) viewers presented the guests.
Their capture rate, host flip rate and application rendering rates measure
different events. See [Project Status](Project-Status.md) for open teardown
validation. Do not unload the physical owner while a host client or guest
is still active.
