# Install and First Run

Start with **one powered-off Linux VM, one mediated device and one checked
CUDA result**. This guide uses [release 1.0.5](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.5).
Commands are for the Linux host unless labeled **guest**. The example device
is a 2 GiB profile on x86-64 TU104. Check the [matrix](Hardware-Software-Matrix.md)
for Arm64 GB10 and Windows guest differences. [Host acceleration](Host-Video-Output.md)
is an opt-in experimental feature disabled by default.

## 1. Identify the host and guest

```bash
uname -rm
lspci -Dnnk -d 10de:
nvidia-smi --query-gpu=name,pci.bus_id,driver_version --format=csv
```

Record the **physical PCI address** and the original driver. Keep the host
desktop on a separate graphics adapter or use a headless host. Enable CPU
virtualization and the IOMMU in platform firmware. Use a guest that already
boots and has a working console or SSH path independent of the virtual GPU.

For Ubuntu on x86-64 with libvirt:

```bash
sudo apt update
sudo apt install build-essential git linux-headers-$(uname -r) uuid-runtime \
  qemu-kvm libvirt-daemon-system libvirt-clients virt-manager
sudo virt-host-validate qemu
sudo virsh -c qemu:///system list --all
```

Use the QEMU/KVM **system** connection. An x86-64 Q35 machine with an
unused PCIe root port is a convenient starting point. On Arm64 use QEMU's
`virt` platform, Arm firmware and an Arm64 guest image.

## 2. Install the host module

Choose one method. Building or installing alone does not start the physical
backend. The [DKMS configuration](../kernel/dkms.conf) requires Linux 6.6
or newer; the tested kernels are listed in the matrix.

### Debian or Ubuntu package

Download `vgsp-dkms_1.0.5_all.deb` and `vgsp-dkms_1.0.5_all.deb.sha256`
from the [release](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.5)
into the same directory. Verify the checksum before installing.

```bash
sha256sum -c vgsp-dkms_1.0.5_all.deb.sha256
sudo apt install ./vgsp-dkms_1.0.5_all.deb
dkms status vgsp
modinfo -F filename vgsp
```

Look for an installed entry for the running kernel. DKMS builds from source
for each kernel. `all` in the package name does not mean one kernel binary
works on every CPU architecture.

### Source build

```bash
git clone --branch 1.0.5 https://github.com/arthurrasmusson/open-iov.git
cd open-iov
make kernel
make test-fast
modinfo -F vermagic kernel/vgsp.ko
modinfo -p kernel/vgsp.ko
```

Check for zero failed assertions (`47/47`) and a module built for `uname -r`. For a
package built locally, use `make dkms-deb VERSION=1.0.5`. Secure Boot requires
the final module to be [signed with an enrolled key](https://docs.kernel.org/admin-guide/module-signing.html).
The guest needs no Open-IOV packages.

## 3. Establish physical ownership

Use **Path B** in the [board-specific startup instructions](../docs/02-getting-started/01-install-and-first-run.md)
and the [supervised physical cycle](../docs/eng-ops.md). An emulation-only
load can enumerate a virtual device without enabling GPU execution. Start
with no clients using the selected card. Loading the physical backend changes
its driver binding, so plan the display and console before taking ownership.

| Platform | What changes at this step |
| --- | --- |
| TU104 | Use the matching Turing firmware and GDDR6 path. The reference RM sequence is `5` (adopt handles), `3` (build the channel), `4` (submit a check). Check the result of each stage before proceeding. |
| GB10 | Use the matched SoC firmware and boot bundle. See the [bundle extractor](../scripts/extract_gb20b_bundle.py). The guest uses `virtio-iommu-pci` and unified memory. Do not replay the TU104 setup on this board. |

For a DKMS install the load entry point is `modprobe vgsp`; for the local
build it is `insmod kernel/vgsp.ko`. Supply the reviewed board-specific
options at load time, including the chosen `gsp_phys_bdf` on a multi-GPU
host. Check the running state:

```bash
STATE=/sys/kernel/debug/vgsp/gsp-phys-state
sudo grep -E '^(stage|rm_call|faults):' "$STATE"
```

Require `rm_init_done=1` and `seen=0`. On the staged TU104 path also check
`stage=4` and `last_ret=0`. A refused claim or failed physical command is
a stop condition. Preserve the log and consult the [runbook](../docs/RUNBOOK.md).

## 4. Choose a profile and create the device

Replace `GPU` with the physical address from step 1. Use the exact directory
name that appears, including its prefix. The kernel can prefix the same type
differently depending on the parent driver.

```bash
GPU=0000:01:00.0
TYPES=/sys/bus/pci/devices/$GPU/mdev_supported_types
for p in "$TYPES"/*; do
  printf '%s: %s available\n' "${p##*/}" "$(cat "$p/available_instances")"
  cat "$p/description"
done
```

Choose a profile with at least one available instance. This example is a
transient device. Save `UUID` for the XML and for removal. It is distinct
from the domain's UUID and from both PCI addresses.

```bash
PROFILE=pci-nvidia-vgpu-turing-2g
UUID=$(uuidgen)
printf '%s\n' "$UUID" | sudo tee "$TYPES/$PROFILE/create"
test -d "/sys/bus/mdev/devices/$UUID"
```

The [admission calculation](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n138)
counts other profile sizes. See [memory ownership](GMMU-Multi-Tenant-Protection.md)
if the remaining capacity differs from your expectation.

## 5. Attach with libvirt or QEMU

For libvirt, set `VM` to an existing domain name. Edit it while powered off:

```bash
VM=ubuntu-gpu
sudo virsh -c qemu:///system edit "$VM"
```

Place this under `devices`. Replace the UUID. The **second** address is
guest topology: bus `0x02` refers to the unused root port with controller
index 2 in this Q35 example. It is not the physical host bus. Refer to
[libvirt host devices](https://libvirt.org/formatdomain.html#host-device-assignment)
and [PCI controller addressing](https://libvirt.org/pci-addresses.html).

```xml
<hostdev mode='subsystem' type='mdev' model='vfio-pci' display='off'>
  <source>
    <address uuid='a834ab4c-9df2-4a86-bcc6-28c670dbeca1'/>
  </source>
  <address type='pci' domain='0x0000' bus='0x02' slot='0x00' function='0x0'/>
</hostdev>
```

For direct QEMU, these are the equivalent **device arguments** for Q35.
Use a free slot. `display=off` disables QEMU display integration for that
device. `-vga none` suppresses the default emulated VGA adapter so a test
cannot accidentally use it.

```text
-device pcie-root-port,id=rp0,chassis=1,slot=30,bus=pcie.0
-device vfio-pci,bus=rp0,sysfsdev=/sys/bus/mdev/devices/$UUID,display=off
-vga none
```

On the Turing file-backed path, use a separate shared, preallocated RAM file
per VM. Start paused (`virsh start --paused` or QEMU `-S`), register the
actual low and high guest RAM ranges by mdev UUID once VFIO opens, then
resume. [The reference launcher](https://git.vgpu.io/open-iov.git/tree/tools/test_multi_tenant.py?id=1.0.4#n296)
shows the record format; its PCI hole and offsets belong to that machine.
On GB10, 2 MiB-aligned shared guest RAM can help the
[large-page path](GMMU-Page-Walks.md). Neither RAM setup is a Looking Glass
frame buffer.

![How an mdev is created, opened by QEMU, used for MMIO and interrupts, then removed.](diagrams/rendered/Open-IOV-VFIO-Mdev-Lifecycle.png)

## 6. Verify real work inside the guest

Start the configured VM or resume the paused guest. Install the normal
[driver for the guest OS](Guest-Drivers-and-Operating-Systems.md).
On **Linux in the guest**, use `lspci -nnk` and `nvidia-smi` to confirm
binding. With CUDA-enabled PyTorch, run a computation and read the result:

```python
import torch

x = torch.arange(1024, dtype=torch.float32, device="cuda")
result = (x + 1).sum().item()
assert result == 524800, result
print(torch.cuda.get_device_name(x.device), result)
```

The result must be `524800.0`. Reading it back requires the GPU operation to
finish. For graphics, check the adapter in `glxinfo -B` or `vulkaninfo
--summary` and render a frame. On **Windows**, check Device Manager and
`dxdiag`, then run a [Direct3D workload](DirectX.md). Add
[Looking Glass](Looking-Glass-KVMFR.md) only if a guest desktop is needed.

## 7. Verify retirement and hand-back

Shut down the guest. Remove the `hostdev` from persistent domain XML if the
UUID will not be recreated. Wait for QEMU to close its VFIO descriptor.
Back on the **host**, remove only that transient mdev:

```bash
printf '1\n' | sudo tee "/sys/bus/mdev/devices/${UUID:?set the mdev UUID}/remove"
sudo grep '^faults:' "$STATE"
```

Check `seen=0`, `wait_unmatched=0` and the restored profile availability.
Missing counters are not a pass. An `EBUSY` result means the device still
has a user. Leave the module loaded while another guest needs it.

For module-owned operation, after the last client is gone and the release
checks are clean, `sudo rmmod vgsp` requests physical teardown. Confirm
the original PCI address in `lspci -Dnnk` and `nvidia-smi`, with no reboot
between measurements. See [physical hand-back](Physical-GPU-Backend.md)
for the difference between a clean release and a device held for recovery.
