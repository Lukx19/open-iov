# Looking Glass KVMFR

**Looking Glass presents a guest desktop in a host window.** It transports
completed frames. It does not execute guest graphics commands or provide the
virtual GPU. A headless compute guest needs neither capture nor a viewer.

---

## 1. What Looking Glass Does

[Looking Glass](https://looking-glass.io/) is an open-source application that
streams rendered framebuffer output from a KVM virtual machine to a window on
the host display using **shared memory** rather than network video encoding.
In an Open-IOV deployment where the host desktop runs on an integrated GPU
(e.g., Intel UHD `i915` on `graphical.target`) while `vgsp.ko` mediates the
dedicated NVIDIA GPU into one or more guest VMs, Looking Glass provides the
interactive low-latency display path (alongside Open-IOV's zero-copy host
`gsp-phys-bar1` `mmap()` capture path; see
[`Virtual-Display.md`](Virtual-Display.md)).

---

## 2. Looking Glass Memory Protocol (LGMP) & IVSHMEM

[LGMP (`gnif/LGMP`)](https://github.com/gnif/LGMP) is a lockless shared-memory
frame-relay protocol built atop QEMU's
[Inter-VM Shared Memory Device (`IVSHMEM`)](https://www.qemu.org/docs/master/system/devices/ivshmem.html)
with a shared-memory file or the Linux `kvmfr` module as backing:

* The host allocates a shared memory region (`/dev/shm/looking-glass` or
  `/dev/kvmfr0`) exposed to the guest as a PCI `ivshmem-plain` device.
* The guest capture daemon copies rendered desktop frames into the shared
  framebuffer ring and signals frame-ready metadata.
* The host `looking-glass-client` reads frames directly from host RAM and
  presents them on the host display GPU (OpenGL/EGL/Wayland/X11) while
  forwarding mouse, keyboard, and clipboard input over SPICE (`vdagent`).

---

## 3. Xen & Networked RDMA Extensions

* **Xen Grant Tables:** On Xen hypervisors, LGMP can be adapted by replacing
  QEMU `IVSHMEM` with [Xen Grant Tables](https://wiki.xenproject.org/wiki/Grant_Table)
  for zero-copy cross-domain framebuffer sharing and
  [Xen Event Channels](https://wiki.xenproject.org/wiki/Event_Channel_Internals)
  for frame-ready notifications.
* **Telescope RDMA Proxy:** The [Telescope Looking Glass Proxy](https://telescope-proj.github.io/lgproxy/)
  explores extending LGMP framebuffers across high-bandwidth networks via
  Remote Direct Memory Access (RDMA).

---

## 4. Open-IOV Integration Notes

The capture program called **Looking Glass Host** runs inside the guest.
`looking-glass-client` runs on the Linux desktop. Follow the
[libvirt setup](https://looking-glass.io/docs/stable/install_libvirt/),
[guest capture](https://looking-glass.io/docs/stable/install_host/) and
[client](https://looking-glass.io/docs/stable/install_client/) instructions.

With multiple VMs, give each its own mdev UUID, frame region, capture
instance and viewer. The region is distinct from the file backing guest
RAM. Confirm that the selected guest capture backend supports the OS and
that the region accommodates the frame pitch, height and buffering. A
changing guest display with a stale viewer narrows the problem to capture
or transport; check that each viewer opens the matching region.

For the standard host desktop see [the integrated-GPU guide](../docs/05-operations/08-graphical-target-looking-glass.md).
The [development host device](Host-Video-Output.md) can instead participate
in native rendering or scanout. Neither configuration changes the direction
of frame transport.

## 5. Links & References

* [Looking Glass Project & Quickstart Guide](https://looking-glass.io/docs/stable/)
* [LGMP Protocol Repository](https://github.com/gnif/LGMP)
* [QEMU IVSHMEM Device Documentation](https://www.qemu.org/docs/master/system/devices/ivshmem.html)
* [`Projects.md`](Projects.md) · [`Virtual-Display.md`](Virtual-Display.md)
