# Porting vGSP

**Keep the guest-visible contract stable while adapting the implementation
that supplies it.** The same host codebase serves x86-64 Turing and Arm64
Blackwell. Their firmware, memory controllers and command formats differ.
Use the [tested combinations](Hardware-Software-Matrix.md) as starting points.
Code links below are pinned to 1.0.4.

## Which part is changing?

| Independent variable | What to compare first | Implementation to read |
| --- | --- | --- |
| Host kernel or VMM | mdev registration, device open/close, DMA mapping lifetime and MSI-X routing | [Parent registration](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n651), [compatibility path](https://git.vgpu.io/open-iov.git/tree/kernel/mdev_compat.c?id=1.0.4#n376), [VFIO ioctls](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n1270) |
| Board or GPU generation | PCI identity, BAR geometry, firmware staging, memory topology and engine classes | [Architecture predicates](https://git.vgpu.io/open-iov.git/tree/kernel/include/nvidia-vgpu-vfio.h?id=1.0.4#n44), [device profiles](https://git.vgpu.io/open-iov.git/tree/kernel/main.c?id=1.0.4#n506), [physical claim](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_gpu.c?id=1.0.4#n3471) |
| Physical GSP build | Supported board and image pair, boot arguments, ready notification, queue layout and object creation | [Boot staging](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n4045), [physical startup](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n4224), [initialization wait](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n7821) |
| Guest driver | Queue element header, initialization messages, lengths, control payloads and class inventory | [Command polling](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n11265), [GMCAPI handler](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n11089), [control header selection](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n6747) |
| Address format or memory system | Directory depth, aperture encodings, page size, DMA contiguity and invalidation | [Entry decoders](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2157), [mirror](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n3277), [physical commit](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n67682) |

## Example 1: one GPU family, two memory paths

GB10 and GB202 are both Blackwell. They share a page-table generation, but
GB10 uses unified system memory and GB202 is a discrete PCIe GPU. Testing
`is_blackwell` answers the **format** question. Testing `is_0fb` answers the
**backing** question. A single switch on the marketing family would conflate
those two decisions. Compare the [GB10 layout](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_boot.c?id=1.0.4#n477)
with the [GB202 layout](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_boot.c?id=1.0.4#n699).
The existence of the latter path is not a physical support result.

## Example 2: new guest, unchanged physical firmware

A stock TU104 guest using `620.85.02` can talk to the virtual interface
while the board runs `570.144`. The guest's queue framing and resource
requests belong to the **server** side of vGSP. The physical GPU's boot and
resource operations belong to the **client** side. They need not encode a
request with identical bytes.

For example, consider a control with 64 bytes of parameters after the
control header. A body of 88 bytes fits the 24-byte layout. A body of 104
bytes fits the 40-byte layout. The [header selector](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n6747)
compares these lengths after excluding the outer RPC header. A recognized
header does not validate the parameters inside it. The [control handler](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n8328)
still has to interpret the command, resolve handles and return the layout
the guest expects. Compare the [driver matrix](Guest-Drivers-and-Operating-Systems.md)
for specific examples.

## How to evaluate a new physical firmware

1. **Freeze a working pair.** Record the PCI ID, board, host CPU, kernel, module revision and options, firmware version and digest, guest driver, VM configuration and output of a known calculation. Keep the working artifacts available.
2. **Change one input.** A guest driver update is not a reason to change physical firmware. For a firmware port, check the hardware pairing first and hold the guest and workload fixed where possible.
3. **Locate the first difference.** Compare firmware staging and readiness before virtual queue setup, virtual queue setup before RM allocation, and resource creation before engine submission. Record the first differing message type, length or result. An offline [firmware workbench](Riscv-GSP-RM-Debugger.md) can help explain instruction or data behavior; it cannot establish hardware support.
4. **Adapt the owning component.** Keep board startup in the physical backend, driver-visible layouts in the server and address decoding in the walkers. Verify all paths that consume a changed field, including teardown. A configuration example under `config/` is not a live hardware port.
5. **Compare on hardware.** Run the [validation sequence](../docs/06-portability/03-device-validation-and-porting-sequence.md) under supervision. Require correct results, fault observations after teardown and clean hand-back. Recheck the old pair. Publish the actual matrix entry and any unsupported cases.

Use [Interfaces and Stability](Interfaces-and-Stability.md) to distinguish
documented APIs from observed internal layouts. A new firmware becomes a
supported combination through evidence, not through its version number.
