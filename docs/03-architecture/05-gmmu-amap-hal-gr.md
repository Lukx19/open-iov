# GMMU, AMAPlib, HALs, Runlists, and GR

> The engine side: how addresses translate, how work is scheduled, and what
> "GR" actually is. Read this when you need to know what the guest's work
> *means*.

## 1. GMMU: the GPU memory management unit

The GMMU translates GPU virtual addresses (VAs) used by hardware engines into
physical addresses (VRAM offsets, coherent system memory, or peer memory).
Open-IOV implements native walkers and host VAS mirrors for **two GMMU
generations** (both vendor-internal hardware formats observed and verified live
on silicon; not vendor-guaranteed stable across future architectures):

![The Three MMUs in Open-IOV: CPU MMU, GPU GMMU (VER2 & VER3), and Platform IOMMU/SMMU](../../wiki/diagrams/rendered/Open-IOV-Three-MMU-Address-Translation.png)

### 1.1 Turing VER2 (4-Level, 49-bit VA: Observed on TU104 / `570.144`)

| Level | HW Name | Entries | VA Bits | Entry Size | Notes |
|---|---|---|---|---|---|
| 0 | `PDE3` | 4 | `48:47` | 8 B | Root directory base (PDB) |
| 1 | `PDE2` | 512 | `46:38` | 8 B | Pointer PDE |
| 2 | `PDE1` | 512 | `37:29` | 8 B | Pointer PDE (`NO_ATS` set here) |
| 3 | `PDE0` | 256 | `28:21` | 16 B dual / 8 B leaf | Dual BIG (64 KiB PT) + SMALL (4 KiB PT), or 2 MiB leaf (`bit 0 = 1`) |
| 4 | `PTE` | 32 / 512 | `20:16` / `20:12` | 8 B | Leaf PTE: `VID` PA in `32:8 << 12`, `SYS` PA in `53:8 << 12` |

* **Sparse PTEs (DXVK / Vulkan):** Turing encodes sparse tiles as
  `VALID = 0, VOL = 1` (`0x8ULL`) across 4 KiB, 64 KiB, and 2 MiB shapes so
  unbound reads return zero and writes drop silently in hardware rather than
  raising `FAULT_PTE` (`038e573b`).
* **Host Demand-Paged BAR1 GMMU (`kernel/bar1_mmu.c`):** Guest CPU accesses to
  PCI BAR1 fault into a `VM_PFNMAP` VMA whose `.fault` handler walks the
  guest's Turing VER2 BAR1 `PDB3`, inserts host PFNs (`VIDMEM` shadow / pinned
  `SYSMEM` / shared zero sparse page), and zaps VMAs on `MMU_INVALIDATE`
  coordinated by monotonic `bar1_epoch` against the GDDR6 PMA residency table.
  A `VIDMEM` page is mapped only when no 64 KiB block of it is in GDDR6 and
  it is pinned (`BAR1_PIN`) for the current epoch. A failed copy back from
  GDDR6 is retried 8 times and a pin that races BAR1 invalidates 64 times;
  then the fault fails (`SIGBUS`; KVM stops the guest with "Bad address")
  and `BAR1 page at video memory ... not mapped` is logged, instead of
  mapping a stale shadow page. BAR1 region and BAR2 reads and writes of a
  range a batch may still use do not move it: each 64 KiB block is accessed
  where it lives (GDDR6 through the migration copy engine), since a copy back
  under a running batch could lose the batch's later writes. Other failures
  return the error; a failed BAR2 read returns all ones (`BAR2 read ...
  failed`). While a guest page table cannot be read (a failed copy back, a
  migration TLB invalidate or a guest RAM pin), the VAS sync leaves its
  windows alone (their pages stay pinned) and tries again on the next sync.
  A WDDM semaphore release first brings the host mappings up to date; if a
  table is still unread, the release is written anyway and logged
  (`writing WDDM release ... while a guest page table is unread`), since a
  refused or held fence makes the guest reset the GPU. If memory to queue an
  unpin cannot be allocated, the page stays pinned for good rather than
  being released before the TLB invalidate. When the invalidate after a
  promotion to GDDR6 fails, the replaced shadow pages stay pinned until a
  later invalidate of the VAS succeeds (`released N pages kept after a
  failed invalidate`); a VAS whose channel was not freed keeps them for
  good, since it can outlive the vGPU and its shadow.
* **Demand-paged BAR2 window (`bar2_mmap`, `kernel/bar1_mmu.c`):** The
  GA10x/AD10x/GB202 guest RM writes its own video memory (page tables,
  instance blocks) through BAR2 (PCI BAR3), translated through the guest's
  BAR2 page tables (root from `UPDATE_BAR_PDE`). Trapped, each 8-byte write
  leaves the guest to QEMU and costs several µs; a Linux guest writes a page
  table of 512 entries this way for each allocation and about 76,000 entries
  per 256 MiB allocated and freed. With `bar2_mmap` (fixed at load; auto: on
  for all BAR2-trapped discrete GPUs `GA10x`, `AD10x`, `GB202` via
  `vgsp_bar2_mmap_default()`; 1 enables it on any of these
  guest identities) QEMU maps BAR3 and each page faults once: video memory
  is pinned out of GDDR6 at the BAR1 epoch and mapped from the shadow, guest
  RAM is pinned until the next zap, and a page with no root or no mapping
  gets the flat BAR3 shadow, as the trapped path. Every guest
  `MMU_INVALIDATE`, a new BAR2 root and every BAR1 unpin drop the mapped
  pages (only when a page was mapped since the last zap): the guest
  invalidates the BAR2 TLB after it changes BAR2 page tables, so a page
  mapped through an old entry is not used after that. With
  `bar2_zap_range` (default 1) a zap drops only the range of BAR3
  addresses faulted since the last one. Dropping the whole mapping looked
  through every QEMU mapping and unmapped all of BAR3 from KVM, about
  45 µs each time while the guest spun. A Linux guest remaps its BAR2
  window and invalidates about 340 times per 256 MiB it allocates and
  frees. A fault from a second process, or a BAR3 mapping moved by
  `mremap` since the last zap, still drops everything, as
  `bar2_zap_range=0` always does. A guest RAM target
  that cannot be pinned directly maps the shadow and logs `BAR2 page ...
  maps guest memory ...`, and so does a page faulted through a table in
  guest RAM before the guest RAM file is configured (`BAR2 page ...
  faulted before guest RAM was configured`); the next guest
  `MMU_INVALIDATE` drops such a page. A guest whose RAM is not a configured
  file (plain anonymous memory) needs `bar2_mmap=0`. The mapping must be
  shared and is not inherited by a fork. Other boards keep the trapped
  path.
* **Host TLB invalidates (`gsp_phys_tlb_direct`, `kernel/gsp_phys_booter.c`):**
  After vgsp changes the host page tables that mirror a guest address
  space, it invalidates the host TLB before a guest `MMU_INVALIDATE`
  completes and before a replaced page is released. On GA10x/AD10x hosts
  this was a `DMA_INVALIDATE_TLB` control answered by GSP-RM in about
  250 µs, about 130 times per 256 MiB a Linux guest allocates and frees.
  Where `gsp_phys_tlb_direct` selects it (auto: all non-Blackwell discrete
  GPUs `TU104`, `GA10x`, `AD10x` via `vgsp_tlb_inval_direct_default()`;
  1 on any `TU104`/`GA10x`/`AD10x` host; 0 keeps the control),
  vgsp writes the `MMU_INVALIDATE` register itself, as kernel RM issues its
  own invalidates: every address space, all VAs, with `SYS_MEMBAR` and a
  global ack, the value the Blackwell path writes. It first waits for an
  invalidate GSP-RM may have pending and leaves the PDB registers alone.
  Every host request to GSP-RM holds the same lock, so GSP-RM issues none
  for vgsp meanwhile. If the register stays busy for 100 ms or reads all
  ones, vgsp logs `MMU_INVALIDATE[...] busy` (or `not answering`) and the
  invalidate fails: the caller keeps the replaced pages pinned, and a lane
  being built is torn down. It does not ask GSP-RM instead, whose control
  reports success even when its own invalidate failed. After a wait for a
  host request's reply fails (no reply in time, or a queue error), GSP-RM
  may still be working on it, so invalidates go through GSP-RM again,
  queued after it (ratelimited: `a GSP-RM reply is outstanding`), until a
  later reply matched by its sequence shows GSP-RM is past it; on hosts
  whose replies are matched by function alone that lasts until the next
  GSP-RM session.
* **Host page directory (`gsp_phys_hw_host_pd`, `kernel/gsp_phys_booter.c`):**
  Each new 2 MiB window of a mirrored guest address space needs its page
  table installed in the host address space's page directory. On TU104/GA10x/AD10x
  hosts that was a `DMA_UPDATE_PDE_2` control answered by GSP-RM in about
  250 µs: one per window, about 128 per 256 MiB, all inside the walk that
  maps the guest's new memory. Where `gsp_phys_hw_host_pd` selects it
  (auto: all non-Blackwell discrete GPUs `TU104`, `GA10x`, `AD10x` via
  `vgsp_host_page_dir_default()`; 1 on any `TU104`/`GA10x`/`AD10x`
  host; 0 keeps the control), the address space is allocated
  `IS_EXTERNALLY_OWNED`, as on Blackwell, and vgsp writes the GMMU v2 page
  directory itself: PD3 (the root it already gives GSP-RM), PD2, PD1 and
  the small-page half of the PD0 dual entry, all in coherent system memory,
  with the big-page half left invalid as the control leaves it. The page
  table's PTEs are written before its PDE, host lanes' windows included,
  and the TLB is invalidated after each batch. GSP-RM's `DMA_INVALIDATE_TLB`
  does not invalidate an address space whose directory it does not own, so
  the mode needs the direct invalidate (`gsp_phys_tlb_direct`): with it off
  the mode is not selected, and while a GSP-RM reply is outstanding an
  invalidate of such an address space fails (`no direct TLB invalidate for
  host page directory`) and the caller keeps the pages. On GA10x/AD10x a
  failed commit of a mirror pass, whatever failed in it, also holds new
  bursts on the address space, as a failed reconcile invalidate does, until
  an invalidate of it succeeds; while it keeps failing, the lane watchdog
  faults the lane as for a failing reconcile invalidate. A host lane takes
  its control and context windows out of the directory when it is
  destroyed or its construction fails, since other lanes keep the address
  space alive; if a clear or that invalidate fails, the lane's pages are
  kept. Directory pages are kept until the address space is destroyed.
  The GDDR6 migration copy engine's address space is created the same way.
  GSP-RM binds no channel of an externally owned address space to its
  group's context, so a host lane that joins another lane's group
  (an async compute queue, or a stream sharing a context share) binds it
  itself with a VA-only `PROMOTE_CTX` and a MAIN promote that does not
  initialize, as UVM binds each channel; without that the first switch to
  the channel faults (Xid 44). On the RTX A4000 this cut a 2 x 256 MiB
  Vulkan allocation from about 345 to about 65 ms, with multi-queue
  semaphore latency unchanged. The choice is read when an address space
  is created.
* **Joined groups (`kernel/gsp_phys_booter.c`):** A host lane that joins
  another lane's group runs in that lane's TSG and, unless it made its
  own, on its context share, with the context memory that lane promoted.
  vgsp counts the joined lanes of each TSG and context share. The lane
  that owns one frees it, with that memory, only when no joined lane uses
  it: it waits up to 5 s for joined lanes that are still being torn down.
  If a joined channel could not be freed, it may still run on that
  context, so the owner keeps its group, memory and slot (`a joined
  channel of group ... was not freed, the group and its memory are
  kept`), and so does a context-share owner's own TSG owner. No new lane
  joins a group in that state. A lane whose channel FREE failed frees
  none of the RM objects the channel depends on: its context share, TSG,
  instance block, context memory and registered pages stay allocated.
  Debug builds can leave the next joined channels allocated, as if their
  FREE failed, with `hw_chan_keep_joined`.
* **Coherent Host PMA GDDR6 VRAM (`gsp_phys_gddr6_vram=1`):** Guest `VIDMEM`
  pages at or above `gsp_phys_gddr6_min_off` (`32 MiB`; `2 MiB` for Linux
  guests with exact channels on boards with `VGSP_CAP_PERF_DEFAULTS`,
  `64 KiB` on discrete GPUs with `VGSP_CAP_LOW_FB_GDDR6` as well,
  whose R570 guests give the low memory to programs too; Windows guests
  `32 MiB`, or `64 KiB` where `gsp_phys_gddr6_wddm_low` selects it, by
  default on all discrete GPUs (`vgsp_wddm_low_fb_gddr6_default()`); a set
  `gsp_phys_gddr6_min_off`, fixed at load, is used but never below that
  `64 KiB`, else `2 MiB`; none for the host-video client on boards
  with `VGSP_CAP_HOST_FB_SYSMEM`, unless `gsp_phys_host_gddr6=1`) are promoted into
  real physical host GDDR6 (`[0x04000000, gsp_fw_rsvd_start)`) with
  L2-cacheable `VIDMEM` leaf PTEs (`300.6 GB/s` D2D) and per-64 KiB
  residency tracking (`SYSMEM` / `GDDR6` / `BAR1_PIN` / `PT_PIN`). The
  table is sized from the guest's video memory, up to 64 GiB
  (`GSP_GDDR6_BLK_MAX` blocks); memory
  above that stays in the shadow and is never promoted or pinned. A move
  back to the shadow copies at most 256 MiB at a time. Pages that a move
  took back to the shadow under a live mapping (the CPU or the software copy
  path needed the block, maybe for another page in it, such as the scrub of
  a freed page) are promoted again by a later walk with `verbatim_lock`:
  after 100 ms, and each further move of the same window doubles the wait,
  up to 3.2 s, so a block that the software path keeps using does not move
  back and forth. A software zero fill of a range with a block in GDDR6
  zeroes the blocks in GDDR6 on the GPU and the others in the shadow,
  without moving one, so a freed ring that ends next to a pinned block (its
  USERD) no longer sends a whole range back to the shadow. A range that is
  partly in the shadow is zeroed in place only past the checks a move makes;
  when a frozen VAS maps a block of it or a batch is still running, the fill
  takes the old path, which may move blocks back to the shadow. The
  software path's semaphore writes, other fills and copies move only idle
  blocks to the shadow, and write it with the block table held until the
  write is done (`gsp_phys_verbatim_fb_access_now()`,
  `gsp_phys_verbatim_fb_hold_shadow()`), so a promotion cannot copy the
  shadow into GDDR6 between the move and the write and lose it. A block a
  batch uses is read or written where it lives at once, through the
  migration copy engine (`gsp_phys_verbatim_fb_fill_in_place()`), not
  moved or waited for (a block that stays busy would make every write
  wait; only the zero fill on the GPU above keeps its own wait first): a
  move then could lose a write of the batch that lands in GDDR6 after the
  copy. Such a write goes to the block's shadow copy too, which is not
  authoritative while the block is in GDDR6, so the software path's
  read-back of its own write sees it; a semaphore write to video memory
  that could not be done at all fails to its caller as before and is no
  longer re-resolved to another address. The
  semaphore service reads push text, ring entries and semaphore values
  that a guest VA names where each block lives: from the shadow when no
  block of the range is in GDDR6 and none moved during the copy, else in
  place through the migration copy engine, without moving a block. When a
  move holds the block table, or the copy engine fails, the read fails and
  nothing else answers for that memory: the push (in the decode and in the
  utility sweep, with the entries after it) is read again on a later pass,
  a semaphore wait holds its entry, an acquire that orders a readback
  or a software copy-engine publication counts as not yet satisfied, and a
  release the service authors and compares first (a deferred launch
  release, the GR fallback release) moves the word back to the shadow, as
  its write would, and reads it there; a word that cannot leave GDDR6 is
  not written. Pool semaphores are read the same way.
  Holds while a move runs do not count toward the wait gate's give-up
  budget; holds after a copy engine failure do. Reads that only test a
  guess (ring candidates) use the shadow and refuse a block in GDDR6.
  A block in which a VAS mirror reads a guest page table is
  pinned (`PT_PIN`) so the walk can trust the shadow. Each block counts the
  mirrors that read a table in it.
  A mirror drops its counts at teardown, and also after a walk that went
  through its whole table tree with `verbatim_lock` held, for blocks where
  that walk found none of its tables any more: the guest freed or moved
  them. Such a walk starts at least 100 ms after the start of the last walk
  of the mirror that swept (`VERBATIM_PT_SWEEP_NS`); only it records the
  blocks it finds, and other walks only compare, so a small job's walk stays
  short. A freed table stays pinned until the next sweep that completes,
  which an idle mirror or failing walks can put off. A PD0 snapshot or a
  fast compare, which checks a table in the shadow without reading it,
  counts as found, and is taken only while the table's block is counted for
  the mirror; otherwise the walk reads the table, which pins and counts it
  again. The sweep runs on the version 2 page-table format only (measured on
  GA104).
  The USERD block of a channel is pinned the same way and counted per channel
  from its allocation until the RM frees the channel or its client (at
  most 512 channels per vGPU; a handle that already has a count, or one
  past the limit, keeps its block pinned for good). A USERD whose block
  cannot leave GDDR6 (its copy back fails, or a raised floor or a
  disabled pool keeps a resident block out of reach) fails the channel's
  allocation in the guest (`NV_ERR_INSUFFICIENT_RESOURCES`); a channel
  move to such a USERD is refused (the lane stays on its old ring), and
  the lane does not latch it (it tries again after the scan backoff): the
  host would otherwise read the channel's pointers from a stale copy. A
  block that no mirror reads, no live channel keeps its USERD in, and
  nothing else pinned (a USERD the allocation did not count, a moved
  USERD, the ring, PRAMIN, the WDDM KMD system VAS, a frozen mirror)
  becomes `BAR1_PIN` at the current BAR1 epoch. The next BAR1 invalidate
  zaps any guest CPU mapping of it and releases it, and data the guest
  later keeps there can move to GDDR6 (`N page-table blocks no mirror
  reads any more can move to GDDR6 again`, `block N of a freed channel's
  USERD can move to GDDR6 again`). Before, such blocks stayed in the
  shadow for the guest's lifetime. Surfaces placed on memory that once held
  page tables (after a program such as `vk_bigalloc`) ran from host
  memory: `vk_raster` depth fell from 319 to 158 Gpix/s on the A4000. So
  did 4 KiB pages of render targets placed next to the USERDs of channels
  that had exited (a CUDA program at guest boot): `vk_raster` blend fell to
  53 Gpix/s and 4x MSAA varied by 4x between runs. Setting
  `bDisableCompbitBacking = 1` in `MEMSYS_GET_STATIC_CONFIG` routes 3D OpenGL/
  Vulkan surfaces directly into uncompressed physical GDDR6 (`ed723114`).
* **Guest compression (`gsp_phys_compr_guest`, default 1; verified on the
  RTX A4000, `VGSP_CAP_GUEST_COMPR`):** the decision is made at run time
  from what the physical RM reports, so no board needs code of its own.
  When its `MEMSYS_GET_STATIC_CONFIG` says raw comptagline mode with
  compbit backing and its compbit store is in video memory with the raw
  policy (`vgsp-compr: host compression in raw mode ...`), the hardware
  finds the compbits of a page from its physical address and no comptags
  are allocated. The GDDR6 pool must also be clear of the compbit store.
  Then a guest whose board has `VGSP_CAP_GUEST_COMPR` (or any board with
  `gsp_phys_compr_guest=2`, to verify it) is told its video memory region
  supports compression (`vgsp-compr: guest video memory supports
  compression`), and its pages in GDDR6 keep their compressible kinds
  `0x08`-`0x0e` with comptagline 1 in the host PTEs
  (`verbatim_gddr6_kind_bits()`). Pages in the sysmem shadow cannot be
  compressed: their PTEs, and the PTEs of a page moved back to the shadow,
  get the uncompressed kind (`verbatim_sanitize_kind()`). Every other case
  (host clients, Blackwell, `gsp_phys_compr_guest=0`, a host not in raw
  mode) strips the kinds as before. The host keeps, per 4 KiB guest page,
  the compressible kind the page last got on a host PTE (`gddr6_ck`; an
  entry goes back to 0 only when the vGPU's slice is released and
  scrubbed), and the migration copy engine copies a page through that
  kind: each page of a copy gets its own kind in the migration window, with
  one TLB invalidate per window change, so a move out of GDDR6 decompresses
  the page and a move back writes it through the kind. Every write into
  such a pool carries `DISABLE_PLC`. Zero fills and slice scrubs write kind
  `0x09` with `DISABLE_PLC`, which clears the compbits as well, as the RM
  scrubber does. A guest page that gets a compressible kind of another
  class (generic `0x08`/`0x09`, or a different Z kind) is logged and
  counted (`changes compressible kind`; the total at slice release). Hardware
  check: `tools/gpu-tests` `vk_compr` with the `VGSP_DEBUG` switch
  `gddr6_demote_all` (moves every block of a vGPU out of GDDR6 before the
  next burst); `gddr6_compr_plain=1` copies uncompressed instead and must
  make `vk_compr` fail.
* **Compression diagnostics (`VGSP_CAP_COMPR_INFO`, RTX A4000 only, no
  parameter):** without guest compression, guests run without framebuffer
  compression: `verbatim_sanitize_kind()` maps the compressible kinds
  `0x08`-`0x0e` to their uncompressed equivalents in the host PTEs. (A GA10x
  guest's `MEMSYS_GET_STATIC_CONFIG` is forwarded to the physical RM, so the
  guest may well believe compression is available; its `FB_GET_INFO_V2`
  comes from the TU104 table.) The host logs at load (`vgsp-compr:` lines)
  what the physical RM reports: its
  `MEMSYS_GET_STATIC_CONFIG` (comptagline mode, CBC and PLC flags, L2, LTC
  and LTS counts), `FB_GET_COMPBIT_STORE_INFO` (policy and FB range of the
  compbit store), the FB topology of `FB_GET_INFO_V2`, and the GR, ROP and
  ZCULL values of the KGR snapshots. The GDDR6 pool is placed without asking
  the RM, so before its first write it is checked against the compbit store
  range: a store below the pool's top (the RM keeps the CBC at the bottom of
  FB when GSP is in use) moves the pool above it, any other overlap (or a
  move while slices of an earlier pool are kept) leaves the host without a
  GDDR6 pool. Kept slices are offsets from the base of the pool they came
  from, so while any is kept a new pool reuses that base and size, or the
  host goes without a GDDR6 pool when they no longer fit. Once per guest, the forwarded `MEMSYS_GET_STATIC_CONFIG`
  reply and the compression and L2 values of the `FB_GET_INFO_V2` reply are
  logged (`vgsp-compr: guest is told ...`). A torn down VAS mirror logs how
  many 4 KiB host PTE writes for guest video memory went into GDDR6 and how
  many onto the sysmem shadow, how many guest PTEs had a compressible kind,
  and how many PTEs later moved into GDDR6 or back onto the shadow. When
  any went onto the shadow, a second line gives the reason for each such
  write (below `gsp_phys_gddr6_min_off`, no GDDR6 slice, and the block's
  state: `SYSMEM`, `BAR1_PIN` or `PT_PIN`) and how many fell in each
  256 MiB of guest video memory (the last range takes the rest). These
  host queries, the KGR snapshot getters before them and the ZBC queries
  below are optional diagnostics, and run only while every RM reply is
  provably matched to its request: the boot echo probe found that GSP-RM
  echoes `rpc.sequence` (STRICT) and replies come through vgsp.ko's own
  status queue. In a NO_ECHO session or on the nova-core transport the
  compression and ZBC queries are skipped (one `vgsp-boot: rm-call: A4000
  stage-3 diagnostics ... skipped` line) and the KGR getters are sent as on
  every other board. When a diagnostic gets no reply within the RPC
  timeout, its late reply is dropped by its sequence, no further diagnostic
  query is sent in that GSP-RM session, and stage 3 goes on.
* **ZBC tables from the host (`VGSP_CAP_ZBC_TABLE`, RTX A4000 only,
  `gsp_phys_zbc_table=1`, default 0):** the guest's
  `GET_ZBC_CLEAR_TABLE_SIZE` (`0x90960106`) and `GET_ZBC_CLEAR_TABLE_ENTRY`
  (`0x90960107`) normally get a fixed reply (index range `[0..1]`, every
  index in use with one fixed color), which `libnvidia-eglcore` needs to
  see a non-empty table. With the parameter set, stage 3 allocates a short-lived
  `GF100_ZBC_CLEAR` object (`0x9096`, handle `0xcaf000d0`) on the host
  subdevice, reads the physical color, depth and stencil tables (getters
  only; `vgsp-zbc:` lines list every entry), frees the object, and answers
  the guest from those tables, as the RM's own vGPU guests get them. The
  object is freed whenever its alloc was sent and not refused, also after a
  lost alloc reply; if that FREE fails, the object stays in the stage-3 RM
  client until the GSP-RM session ends, which releases it, and the tables
  are not read again in that session. An
  index outside a host table is answered as an unused entry. A table that
  could not be read keeps the fixed reply. This changes no rendering while
  guest compression is off; with it on, the hardware matches a compressed
  surface's clears against the physical tables, so the reply only tells
  the guest which clears are fast.

### 1.2 Blackwell VER3 (5-Level, 57-bit VA: Observed on DGX Spark GB10 / `580.178.04`–`580.196.07`)

| Level | HW Name | VA Bits | Role |
|---|---|---|---|
| 0 | `PDE4` | `56:48` | 57-bit top root (accepts 1-entry 8 B roots on `COPY_SERVER_PDES`) |
| 1–3 | `PDE3..PDE1` | `47:21` | Intermediate 9-bit page directories |
| 4 | `PDE0` (`PD0.big` / `PD0.small`) | `28:21` | 2 MiB huge-leaf PTE (`PD0.big`) or pointer to 4 KiB / 64 KiB PT |
| 5 | `PTE` | `20:12` | Leaf PTE carrying Blackwell Page Control Flags (`PCF`) |

Key Blackwell VER3 observations proven on live GB10 silicon (`0e1b9619`,
`8676b681`, `0a1c4976`, `44743f20`, `3fa61e99`, `a5174935`):
* **0FB Coherent Unified Memory:** GB10 has no discrete GDDR VRAM; all guest
  and host GPU allocations live in coherent unified LPDDR5X (`SYSMEM_COH` /
  `SYSMEM_NON_COH`) mapped through ARM SMMUv3.
* **Blackwell `PCF` L2-Bypass Encoding:** `NV_MMU_VER3_PTE_PCF[0]` controls L2
  bypass (`PRIVILEGE_RW_ATOMIC_UNCACHED_ACE -> 0x1d`, `REGULAR_UNCACHED -> 0x0d`,
  `MAIN=0x09d`, `PATCH=0x08d`). Missing uncached ACE on GR0 context buffers
  trapped FECS method `0x7d` output in the 24 MiB L2 cache away from GSP RISC-V.
* **2 MiB Huge-Leaf PTEs + Contiguous SMMUv3 `sg_table`:** When a full 2 MiB
  guest window maps contiguous 2 MiB THP guest RAM with matching attributes,
  `vgsp.ko` coalesces all 512 × 4 KiB pages into a single `dma_map_sgtable()`
  mapping and one Blackwell `PD0.big` 2 MiB leaf PTE, scaling VAS mirroring up
  to **128 GiB** (65,536 windows, page-ownership hash of 2^20 buckets allocated at module load (8 MiB; 2^18 or 2^16 if that allocation fails), pinned
  guest PT cache `pt_cache_ht`).
* **Blackwell Sparse PTEs:** Encoded as `PCF = 1` (`0x8ULL`).
* **Blackwell `CA6F` (`0xca6f`) Ring-Wrap Tracking:** `BlackwellBControlGPFifo`
  removed hardware `GPGet` from `USERD` (`0x00..0x8b` reads `0`); `vgsp.ko`
  tracks ring progress from hardware tail-semaphore completions so channels wrap
  cleanly past entry 4,095 (delivering a 50×–64× 3D speedup).

### 1.3 What "Aperture" Means Across Both Platforms

* **System memory (`ADDR_SYSMEM = 1`):** Guest RAM pinned via VFIO and mapped
  into the host GPU's IOMMU/SMMUv3 domain (`dma_map_page` / `dma_map_sgtable`).
* **Video memory (`ADDR_FBMEM = 2`):** On Turing TU104, dynamically migrated
  between the per-mdev host shadow (`bars[1].vaddr`) and physical host PMA
  GDDR6 in 64 KiB blocks. On Blackwell GB10 (`0FB`), absent: all allocations
  use coherent unified sysmem.

## 2. AMAPlib and the HALs

NVIDIA's driver abstracts hardware in layers:

```
driver logic (memmgr, FIFO, engines)
   │
   ├─ HAL layer: per-generation C functions that program registers and formats
   │     e.g. gmmu HAL (page-table formats, invalidations),
   │          engine HALs (CE/GR methods), host HAL (doorbells/PUT)
   │
   └─ AMAPlib: the "address mapping" library shared by RM and simulations
         (DRAM swizzling, bank/channel mapping, physical-to-aperture rules)
```

Developers study two component families to understand these layers:

* **AMAPlib**: the shared "address mapping" component used by the RM and by
  hardware simulations: DRAM swizzling, bank/channel mapping, aperture rules.
* **The HALs**: per-generation C code that programs registers and formats
  page-table entries and engine commands.

Our knowledge of them comes from reverse engineering and decompilation of
driver and firmware behaviour, plus measurement of live devices. What is
published here is our observations, numeric IDs and layouts, which is what
another engineer needs.

Why we care:

* When we **populate page tables ourselves** (server-owned ranges), we must
  produce entries the hardware and the guest both accept: AMAPlib/HAL code is
  the specification.
* When we **forward work**, page tables we write must match what real engines
  expect, including big-page encodings and invalidation semantics.

## 3. Channels, GPFIFO, USERD, doorbells

A **channel** is a hardware execution context. Its components:

| Piece | Where | Purpose |
|---|---|---|
| **GPFIFO** | GPU memory (sysmem or vidmem) | ring of entries; each points to a push buffer |
| **Push buffer** | GPU memory | the actual method stream the engine executes |
| **USERD** | vidmem (per channel) | channel control block: PUT/GET pointers, doorbell-related state |
| **Instance block** | vidmem or sysmem | the hardware context (engine state, page directory base, etc.) |
| **Runlist / TSG** | scheduled by the host | the list of channels currently eligible to run |

The submission flow (what a driver does, and what the guest therefore does):

```
write methods into a push buffer          (CPU, via a mapping)
write a GPFIFO entry pointing at the push (CPU)
update the channel's PUT pointer          (CPU → USERD or doorbell register)
   ... the scheduler eventually runs the channel; the engine fetches the push
   ... on completion the engine writes the GET pointer and/or a semaphore
```

Two details that repeatedly matter in practice:

* **The push buffer format** is a sequence of method/data pairs preceded by
  *incrementing-method headers* that encode the method offset (`address >> 2`),
  a subchannel and a count. A decoder for this format is the first tool you
  need to read a trace (our `scan_seq` module parameter found UVM's pushes by
  searching for the decoded data pattern).
* **Engine classes** are the vocabulary of pushes: `TURING_DMA_COPY_A`
  (0xc5b5) for copy engines, `TURING_CHANNEL_GPFIFO_A` (0xc46f) for channel
  objects, `GP100_UVM_SW` (0xc076) for UVM's software object, etc.

## 4. Runlist and scheduling

The GPU schedules channels through a **runlist**: a list of channel
descriptors the scheduler walks, giving each channel a time slice. A **TSG**
(Time-Slice Group) bundles channels that share a scheduling slot: this is the
mechanism for fair sharing and for interleaving contexts.

For virtualization this is a focal point:

* In an alternative implementation, the host vGPU manager owns the runlist and interleaves
  guest channels with host channels.
* In our target architecture, *we* own the schedule: guest channels must be
  mapped onto real GPU scheduling primitives with correct isolation (a guest
  must never observe or influence another guest's channels).
* The guest driver observes scheduling only indirectly: PUT/GET progress,
  semaphores, and fault timing. Faithful *semantics* (not exact timing) is the
  requirement.

## 5. GR: the graphics/compute engine

**GR** is the engine that executes shaders: both graphics pipelines and CUDA
compute kernels. It is the reason a GPU is a GPU.

What GR needs to run work:

* **A context** (the "golden context" + per-context state): register state,
  memory layout, page directory, shader code.
* **A channel** with a push buffer that issues *method* calls to GR:
  loading shader code, binding surfaces, launching grids (`QMD`s in modern
  architectures), and signaling completion.
* **Memory** containing the shader binary (SASS), kernel parameters,
  descriptors and data.
* **Interrupts/semaphores** to signal completion and errors.

For CUDA specifically:

```
cuLaunchKernel
   → CUDA driver builds a GR push (grid config, QMD, parameters)
   → submits on the process's GR channel
   → GR executes the shader on real hardware
   → completion semaphore / event; UVM handles memory effects
```

**Consequence for Open-IOV:** CUDA kernel execution is *real hardware
execution*. No emulation of GR can be correct and fast enough; the only viable
path is forwarding the guest's GR work to real hardware (see
[`06-host-module-and-hybrid-model.md`](06-host-module-and-hybrid-model.md) and
the challenges document). This is also why "CUDA works" is a much stronger
statement than "`nvidia-smi` works".

## 6. Copy engines (CE) and other engines

* **CE (copy engines)**: DMA between memory regions; also used for UVM's
  internal work (page tables, memsets, semaphores). UVM cannot even initialize
  without working CE channels, which is why our CE capability reporting was
  the first big unblock (`CE_GET_PHYSICAL_CAPS`, `CE_GET_CE_PCE_MASK`).
* **SEC2**: secure copy engine used by UVM for protected operations.
* **NVENC/NVDEC/NVJPG/OFA**: video and image engines; roadmap for graphics
  and video phases.

Engine types are enumerated by the client during init (`FIFO_GET_DEVICE_INFO_TABLE`)
and reported in engine/capability queries. A guest's channel is bound to one
engine type (e.g. `COPY0 = 0x9`, `GR = 0x1`).

**Engine inventory is a correctness surface, not just data.** The userspace
driver builds its per-engine records from the device/engine information the
kernel driver reports, and filters them against the class list; a missing or
zeroed record is not ignored - it becomes an allocation with class `0` and the
whole context setup rolls back. This was exactly the CUDA bring-up blocker
until the engine inventory was completed: the async copy engine (COPY14,
engine descriptor `0x793ceb0e`, instance 14) was absent from the emulated
engine list, while a bare-metal oracle reports it as the seventh engine
alongside GR and CE0..4; it is now included. See
[`../../userspace/cuda/docs/05-570.144-decompilation.md`](../../userspace/cuda/docs/05-570.144-decompilation.md)
section 3.7 for the record layout the driver's engine walker consumes.

## 7. Practical reading list inside this repository

| Topic | Where |
|---|---|
| Page-table formats and HAL concepts | this tree's architecture notes plus the decompiled analysis notes |
| Class/method definitions (classes, methods, notifications) | our decompilation notes and reformatted tables in `wiki/` |
| Channel allocation parameter structures | reformatted in the field guide and in the reference wiki pages |
| GMMU controls and static info | `wiki/Address-Reference.md`, `wiki/RPC-Message-Format.md` |
| Notification formats | the reference wiki pages |
| Firmware structure and dispatchers | `wiki/GSP-570.144W-Firmware-Analysis.md` |

**Rule:** tracked documentation describes components and behaviour, with our
own observations, IDs and layouts.
