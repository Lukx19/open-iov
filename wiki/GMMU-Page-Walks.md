# GMMUv2 and GMMUv3 Page Walks

**How does one GPU pointer select a byte?** This walkthrough follows the
TU104 and GB10 formats used in [Open-IOV 1.0.4](Project-Status.md). It uses
synthetic addresses so the arithmetic can be checked without a GPU. The
formats are observations for these implementations, not a stable ABI for
future hardware. Start with [the three translation scopes](Introduction-to-GMMU.md)
if GPU, CPU and DMA addresses are unfamiliar.

## 1. Split the virtual address

The channel's active address space supplies a **page-directory base** (PDB).
An index selects a **page-directory entry** (PDE), which usually points to
another table. The final **page table entry** (PTE) names a page and its
attributes. A leaf ends the walk. The remaining low address bits select the
byte within that page. Bit ranges below are inclusive, with bit 0 the least
significant bit.

![A 4 KiB translation on both generations, followed by a comparison of the fields inside a system-memory leaf entry. The address bits used to find an entry are different from the bits stored inside it.](../assets/gmmu-page-walk.svg)

| Selection | Turing GMMUv2, full 49-bit example | Blackwell GB10 GMMUv3, 57 bits | Slot stride |
| --- | --- | --- | --- |
| PD4 root | Absent | `56` | 8 B |
| PD3 | `48:47` (root) | `55:47` | 8 B |
| PD2 | `46:38` | `46:38` | 8 B |
| PD1 | `37:29` | `37:29` | 8 B |
| PD0 | `28:21` | `28:21` | 16 B for the pair |
| Small page table | `20:12` | `20:12` | 8 B |
| Byte within 4 KiB | `11:0` | `11:0` | 1 B |

**Why the extra level?** For the 4 KiB walk, v2 uses
`2 + 9 + 9 + 8 + 9 + 12 = 49` bits. For v3 the split is
`1 + 9 + 9 + 9 + 8 + 9 + 12 = 57`. Seven extra bits come from widening PD3
and one comes from PD4. The 57-bit root index is **one bit**, not nine.
The terms four and five levels here count directories only. A small-page
walk also reads a PTE. A cached translation can avoid these reads entirely.

Compare the [single-address walker](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2888)
with the [v3 semaphore walker](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_sema_service.c?id=1.0.4#n5174).
The former derives the v2 root width from the supplied root entry count.
The table shows a four-entry root. For v3 the code bounds the PD4 index by
the actual number of entries. A one-entry root only covers index zero.
Address width is not an allocation size or a promise that every root is full.

## 2. Walk a 4 KiB mapping

For `0x40002A`, all directory indices above PD0 are zero. The operations
below are arithmetic on an example, not device accesses.

```text
PD0 index     = (0x40002A >> 21) & 0x0FF = 2
PD0 slot      = PD0 base + 2 * 16        = PD0 base + 0x20
Small pointer = word at PD0 base + 0x28
PTE index     = (0x40002A >> 12) & 0x1FF = 0
Byte offset   =  0x40002A        & 0xFFF = 0x02A = 42
```

Decode the small pointer to find the page table, then read entry zero.
If that leaf names system page `0x12345000`, the translated address is
`0x1234502A`. The output belongs to the leaf's aperture. On a translated
DMA path it can be an I/O virtual address (IOVA), not a CPU physical pointer.
The same virtual address in another root could name a different page.

**Check the high bits as well.** The small example alone cannot distinguish
the two roots. Splitting the synthetic v3 address `0x1950140E05AB02A` gives
PD4 = 1, PD3 = 298, PD2 = 5, PD1 = 7, PD0 = 2, small index = 427 and
offset = 42. This tests the arithmetic of the full geometry; a root with
only one entry would reject it before PD3.

## 3. Why PD0 has two halves

One PD0 slot spans 2 MiB. The **big** word is at byte `+0` and the **small**
word is at `+8`. The big word can point at a 64 KiB page table or supply a
2 MiB leaf directly. Reading an 8-byte leaf from that word does not change
the 16-byte stride between PD0 slots.

![A PD0 slot covers 2 MiB. A valid 4 KiB mapping takes precedence. Remaining positions can use a 64 KiB table or a direct 2 MiB leaf.](diagrams/rendered/Open-IOV-GMMU-Leaf-Selection.png)

| Leaf | How the walker gets there | Index and offset | Coverage of one 2 MiB window |
| --- | --- | --- | --- |
| [4 KiB](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2929) | Follow the small pointer. | Index `20:12`, offset `11:0` | 512 entries, 4096 B of leaf data |
| [64 KiB](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2967) | Follow the big pointer when it is a table. | Index `20:16`, offset `15:0` | 32 entries, 256 B of leaf data |
| [2 MiB](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2954) | The big word itself is a leaf, bit 0 set. | No further index, offset `20:0` | One leaf in the PD0 slot |

For a less trivial example, map virtual window `0x400000` to a contiguous
range beginning at `0x12400000`. Access `0x5AB02A`, which is `0x1AB02A`
bytes into the window. These are three **alternative** representations:

| Representation | Entry selected | Decoded page base | Offset | Result |
| --- | --- | --- | --- | --- |
| 4 KiB | 427, table byte `0xD58` | `0x125AB000` | `0x02A` | `0x125AB02A` |
| 64 KiB | 26, table byte `0xD0` | `0x125A0000` | `0xB02A` | `0x125AB02A` |
| 2 MiB | PD0 slot 2, big word | `0x12400000` | `0x1AB02A` | `0x125AB02A` |

The larger leaf saves table entries and gives a cached translation more
reach. The price is that the whole span must agree on attributes and backing.
One different small mapping can require a finer representation.

## 4. Decode the entry, not the pointer that selected it

The table above split a virtual address. This table describes a **64-bit
entry read from memory**. First determine whether the word is a directory
pointer or a leaf, then decode its aperture and format. Do not interpret
every nonzero word as a page address.

| Field in an ordinary leaf | GMMUv2 on TU104 | GMMUv3 in the GB10 path |
| --- | --- | --- |
| Present | Bit `0` | Bit `0` |
| Aperture | `2:1` | `2:1` |
| Page controls | Volatile `3`, encrypted `4`, privileged `5`, read-only `6`, atomic-disable `7` | Page control flags (PCF) `7:3`, interpreted together with validity |
| Memory kind | `63:56` | `11:8` |
| System-memory page number | `53:8`, shifted left by 12 after extraction | `51:12`, already in address position |

See [aperture and address decoding](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2157)
and [physical entry construction](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n13344).
For a directory pointer, aperture 0 is invalid and 1 selects video memory.
For a leaf, 0 selects video memory and 1 is a peer aperture, not accepted as
ordinary backing by this walker. Values 2 and 3 select coherent and
non-coherent system memory. A VRAM offset of zero can be valid.

For the two example system-memory words below, bit 0 is set, aperture is 2
and kind is zero. The page base is identical although the words differ:

```text
v2 word 0x0123450D: ((word >> 8) & 0x3FFFFFFFFFFF) << 12 = 0x12345000
v3 word 0x1234500D:   word & 0x000FFFFFFFFFF000           = 0x12345000
```

The v2 video-memory path takes the page number from `32:8` instead. The
pointer to the **big page table** also has its own alignment: v2 system
memory uses field `53:4` shifted left eight; v3 uses `51:8` in place. The
[separate decoder](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2204)
preserves the low bits needed for a 256-byte table. A 4 KiB pointer mask
would discard them.

## 5. Sparse, absent and special mappings

* **Valid small page.** The [bulk mirror](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n3667) records effective 4 KiB slots first. Larger mappings fill only positions that remain undecided. A 64 KiB entry represents 16 adjacent slots.
* **Sparse page.** An explicitly sparse entry represents an unbacked range with defined behavior, such as zero reads for a sparse graphics resource. It must not fall through to an unrelated large mapping. The [sparse predicate](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2220) checks validity first. V2 uses the volatile bit in an invalid entry. V3 checks the entire PCF field.
* **No small mapping.** On v3 `0x08` means invalid with PCF 1 (sparse). `0x18` means invalid with PCF 3 (no valid 4 KiB page). Both have bit 3 set. Only the second permits looking for a covering big mapping. A valid word ending in `0x0D` is neither of these.
* **Special target.** A scheduler-reflected entry uses kind `0x0F` and need not name RAM. The [subpage conversion](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2254) preserves this case instead of incrementing an address for each subpage.

## 6. From a guest translation to a physical mapping

The [single-address lookup](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2858)
answers a software question about one address. The
[synchronizer](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n3277)
builds an engine-visible view. Its input is a set of guest mappings. Its
output contains addresses valid for the physical device. These jobs have
different requirements, especially for sparse entries and page lifetime.

On GB10 the [large-window candidate](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2693)
must contain 512 eligible system-memory entries with matching low 12 bits.
The module pins the pages, builds a scatter-gather table and maps it for
DMA. [The contiguity check](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2774)
tests the **DMA addresses**: the first is 2 MiB aligned, successive segments
meet without a gap and their total is exactly 2 MiB. Multiple segments can
pass. Transparent huge pages can help but do not themselves prove this.
If the candidate fails, the mirror can use small pages instead.

The [publication routine](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n67682)
also differs between the formats. For Blackwell table updates it fills the
leaf table and orders the writes before installing the pointer. For the v2
path it fills the leaf table after the directory update returns. It orders
the writes and performs the requested translation invalidation; Blackwell
also requests invalidation for a nonempty directory update. A memory barrier
orders writes. A TLB invalidation retires cached translations. Neither alone
proves previously submitted GPU work has finished.

Follow [ownership through teardown](GMMU-Multi-Tenant-Protection.md) for the
other half of the design. See [Porting vGSP](Porting-vGSP.md) before
applying these field layouts to another board.
