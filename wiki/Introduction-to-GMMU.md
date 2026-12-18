# Introduction to GMMU

**A GPU virtual address needs a context.** Suppose a Windows shader fetches
a texture byte at `0x40002A` while a Linux CUDA kernel reads a tensor byte at
the same address. The two numbers are identical. The two translations start
from different page tables, so the hardware can return different bytes.

The **GPU memory management unit (GMMU)** is the hardware that performs this
translation for GPU engines. The **GPU System Processor (GSP)** runs resource
management firmware. Creating a channel and translating a load through that
channel are different jobs.

![CPU loads, GPU loads and translated DMA have different starting points. The two GPU contexts below use the same address to reach different pages.](../assets/gmmu-isolation.svg)

## Three translations, three questions

| Access | Who selects the mapping? | What comes out? |
| --- | --- | --- |
| CPU load in a VM | The guest OS selects the process page tables. KVM manages a second stage with EPT, NPT or Arm stage 2. | A guest physical address, then a host physical page for ordinary guest RAM. |
| GPU load or store | The channel's active GPU address space selects a page-directory base (PDB). | A target memory space, called the aperture, plus a translated address and attributes. |
| Device DMA to system memory | The host establishes mappings for the device. An active translating IOMMU, such as an Arm SMMU, uses the corresponding DMA domain. | A system memory mapping the device can access. |

The rows are **not three mandatory serial lookups**. A GPU load from local
VRAM does not travel through the CPU's process page tables or the platform
IOMMU. A GPU access to system memory can traverse the GMMU and a translating
IOMMU. In an identity DMA domain the bus address may already name the host
page. A physical DMA domain need not be unique to each mediated device.
That is why correct per-owner page resolution in the host matters.

## How a pointer survives virtualization

Consider a queue entry pointing to commands that contain a descriptor that
points to a texture. Even a perfect translation of the queue entry would
leave the pointer inside the descriptor unresolved. A shader could also
compute a new pointer at runtime. Open-IOV therefore preserves the GPU
virtual address throughout this chain and changes the backing in the
hardware page tables.

1. The stock driver creates a virtual address space and publishes a root. The [directory handler](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n10355) records the association. The numeric handle alone is not unique across VMs.
2. The host [walks the guest tables](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2858). A guest entry describes a target in the guest's view. Its address is not automatically a usable host DMA address.
3. The [mirror builder](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n3277) resolves the backing in the owning device, constructs physical GPU mappings at the same virtual addresses and publishes updates. The mirror can use a different page size from the guest.
4. The physical engine accesses the address in the selected hardware context. A translation lookaside buffer (TLB) can cache the result. Software does not walk the tree on every GPU load.

![Building the hardware view and using it are separate operations. The Turing BAR1 fault path handles a CPU access, not a GPU instruction.](diagrams/rendered/Open-IOV-Three-MMU-Address-Translation.png)

## Why the two supported platforms differ

**Turing TU104, GMMUv2.** The ordinary 4 KiB walk uses four directory
indices and a page table index across a 49-bit address. The discrete GPU has
local GDDR6. Eligible guest video memory can be promoted from a system-memory
shadow to the physical framebuffer. The host tracks residency in 64 KiB
blocks. That is a software coherence unit, not a requirement that every
hardware page be 64 KiB.

**Blackwell GB10, GMMUv3.** The 57-bit walk adds a top directory and widens
the next index. GB10 has unified memory rather than a dedicated GDDR pool.
Linux pins system pages and maps them for the GPU. If the resulting DMA
range is contiguous, aligned and uniform in attributes, Open-IOV can replace
512 small entries with one 2 MiB leaf. Unified memory does not eliminate
GPU virtual addresses or the need to manage page lifetimes.

These are two separate portability questions. **Which entry format does the
GPU read?** and **where does the memory live?** The experimental GB202 path
is a useful counterexample to treating all Blackwell devices as unified
memory. See [Porting vGSP](Porting-vGSP.md).

## BAR1: when the CPU needs to see GPU memory

A PCI base address register (BAR) defines a window. A CPU offset in BAR1 is
not a raw offset in all physical VRAM. On the Turing path a guest CPU access
can fault in the host mapping. The [BAR1 fault handler](https://git.vgpu.io/open-iov.git/tree/kernel/bar1_mmu.c?id=1.0.4#n1046)
resolves the window's current backing. It may need a system-memory view of
an eligible resident block before inserting a host page into the CPU mapping.

When that view changes, [BAR1 invalidation](https://git.vgpu.io/open-iov.git/tree/kernel/bar1_mmu.c?id=1.0.4#n1304)
can retire CPU mappings so the next access resolves again. This is different
from invalidating the GPU TLB. Refreshing one cache does not automatically
refresh the other.

## Continue with the implementation

* [GMMUv2 and GMMUv3 Page Walks](GMMU-Page-Walks.md): bit ranges, entry strides, mixed page sizes, example values and the commit path.
* [GMMU Multi-Tenant Protection](GMMU-Multi-Tenant-Protection.md): how ownership, completion, invalidation and memory reuse interact.
* [UVM in the Guest](UVM-in-the-Guest.md) and [the execution plane](Execution-Plane.md): how driver mappings become engine work.
* [Linux DMA API guide](https://docs.kernel.org/core-api/dma-api-howto.html): why CPU physical addresses and device DMA addresses are different types.
