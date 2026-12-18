# The vGSP Execution Plane (vEP)

The **vGSP execution plane** takes the method stream a guest driver has
prepared and submits supported work to physical GPU engines. The expensive
part is making the addresses and lifetimes correct. The host does not run a
software implementation of each shader or CUDA instruction. Code links are
pinned to 1.0.4. Timings below describe the recorded `a224386c` configuration.

![The vGSP Verbatim Execution Plane (vEP): Guest Work to Physical Silicon](diagrams/rendered/Open-IOV-vGSP-Execution-Plane.png)

---

## 1. Evolution: From Early Single-Slot Ladder to Verbatim Execution

Early bring-up prototypes decoded individual CUDA/GL pushbuffers in software
and re-emitted translated launches through a single-in-flight ordered workqueue.
That proved hardware contact, but serialized submissions and struggled with
complex Vulkan/DXVK/CUDA-Graph method streams.

The current architecture replaces per-launch translation with
the **Verbatim Execution Plane (`kernel/gsp_phys_verbatim.c`)**:
1. **Mirror the guest's GPU virtual address space (VAS)** onto a disjoint host
   hardware VAS backed by real physical **GDDR6** (Turing Host PMA) or
   **2 MiB-coalesced unified LPDDR5X** (Blackwell GB10 + ARM SMMUv3).
2. **Replay guest pushbuffers verbatim** on dedicated USER-privilege physical
   graphics/compute (GR) and copy engine (CE) channels, preserving exact
   guest GPU virtual addresses so shaders, QMDs, constant banks, descriptors,
   and CUDA Graphs require zero binary rewriting.
3. **Pin frequently read metadata** (user doorbell state, queue entries and
   page-table pages) to avoid repeated VFIO memory accesses on the fast path.

### Read a submission from producer to consumer

1. The guest builds a pushbuffer, writes an entry to the GPU FIFO (GPFIFO) ring and advances its producer index in the channel's user data (USERD). A [doorbell](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2128) wakes the worker. The ring, not the wakeup count, determines the work available.
2. The [worker](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n10463) services channels. A lane is the host's record for a promoted guest channel. The host can allocate its physical resources lazily. See [copy promotion](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n5303) and [graphics promotion](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n5382).
3. [Synchronize the mirror](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n3277). The guest GPU pointer stays the same, while its backing is resolved against the owner. [Commit the entries](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n67682) before the hardware can consume a new pointer.
4. [Submit to the physical ring](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n67791). A host tail semaphore records completion separately from guest synchronization. This distinction matters when a ring wraps or the guest frees a channel.
5. [Retire the lane](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n4998) and release pins after outstanding work is accounted for. An empty producer slot does not establish that an earlier DMA finished.

**How many lanes?** In 1.0.4 the [logical arrays](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n259)
have 128 GR and 128 CE entries. The [physical slot layout](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_booter.c?id=1.0.4#n65934)
distinguishes 128 GR slots, 64 CE slots and 32 CE virtual-address slots.
The first 28 GR address slots fit in the low window; the remainder use an
extension. These are bookkeeping limits, not independent engines or a count
of simultaneous VMs. Pipeline depth is a separate bound on in-flight tails.

---

## 2. The Four Pillars of the Verbatim Hot Path

### 2.1 Zero-`vfio_dma_rw` Pinned Fast Paths & Dedicated Polling Kthread
* **Dedicated `gsp-verbatim` kthread (`gsp_phys_verbatim_thread=1`):** Decoupled
  from `gsp-sema-svc` housekeeping (which previously introduced 158–353 ms
  polling blackouts). BAR0 doorbell writes atomically bump
  `verbatim_doorbell_pokes`, waking `gsp-verbatim` in `<2 µs`.
* **Pinned Lane Pages (`GSP_VERBATIM_AP_LANE`, `e2cb8671`):**
  * Pinned `USERD` poll: **`0.22 µs`** (vs. `5.9 µs` via `vfio_dma_rw`, **27× faster**).
  * Pinned `GPFIFO` ring read: **`0.62 µs`** (vs. `38.36 µs`, **62× faster**).
  * Cleanly unpinned on lane teardown and `VFIO_IOMMU_UNMAP_DMA`.
* **Per-VAS Pinned Guest PT Cache (`pt_cache_ht`, `54ea89b7`):** Eliminates
  ~45k `vfio_dma_rw()` calls per submit during large-model synchronization via
  zero-copy `memcmp()` against cached pinned guest page-table pages.

### 2.2 Address-space mirroring and large pages
* **Scale:** Up to **8 GiB** per VAS (4,096 windows) on Turing TU104 and
  **128 GiB** per VAS (65,536 windows, lazy 4 KiB PTs) on Blackwell GB10
  (`nvidia-vgpu-gb10-128g`, `3fa61e99`).
* **Ownership and unmap tracking (`0788e632`, `94b4dbdf`):** A 65,536-bucket
  2 MiB page-ownership hash (`verbatim_page_ht`) and segregated PT-page
  aperture (`GSP_VERBATIM_AP_PT`) eliminate O(N²) spinlock stalls and 50k-window
  scans on 4 KiB unmaps.
* **Selective synchronization (`90619178`, `00e766fa`, `884db8f4`):** Tracks
  `vas->live_wins` and applies a `100 ms` post-dirty settle window (`600 s`
  clean fallback on GB10B), cutting CUDA Graph capture time **18.4×** (`92 s -> 5 s`)
  with zero spurious `FULL-MIRROR` stalls during inference.
* **Sparse PTEs (`038e573b`, `8676b681`):** The [decoder](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2220) treats an invalid v3 entry with `PCF=1` as sparse. `PCF=3` can instead allow a larger mapping to supply the bytes. See [page walks](GMMU-Page-Walks.md).

### 2.3 Shared Host TSGs, 64-Deep Pipelining & Safety Guards
* **Shared Host TSG + ContextShare (`0c96d961`):** Sibling guest CUDA streams
  sharing `(hClient, hTsg, hCtxShare, hVas)` bind to a shared physical host
  TSG + ContextShare so local-memory windows match across streams without
  `SKEDCHECK05_LOCAL_MEMORY_TOTAL_SIZE` faults.
* **64-Deep GPFIFO Pipelining on GB10B (`e2cb8671`, `a224386c`):** On
  hardware-coherent GB10B (`gsp_phys_verb_gb10b_l2flush=0`, avoiding redundant
  24 MiB `L2_FLUSH_DIRTY` writebacks per eager launch), each tail pushbuffer
  is 11 dwords (`44 B`), fitting **64 disjoint 64 B slots** inside `VA_PB_TAIL`
  (`GSP_VERBATIM_PIPE_MAX = 64`). Measured eager 200-op pipelined overhead:
  **`18.3 µs/op`**; CUDAGraph(200 ops): **`2.75 µs/op`**.
* **Method & Kind Sanitization (`ed723114`):** `verbatim_sanitize_kind()` maps
  compressed Turing kinds `0x08..0x0e` to exact uncompressed equivalents, and
  `verbatim_patch_2d_zeta_clear()` splices `NV902D_SET_DST_COLOR_RENDER_TO_ZETA_SURFACE`
  (`0x02b8`) around unguarded Vulkan depth-pool clears (`0` faults across DOOM
  Vulkan & Half-Life 2).

### 2.4 Engine-Authored Completions & Hardware Non-Stall Wakeup
* **Submit/Done Round-Trip:** `11–20 µs` on `gsp-verbatim`.
* **GB10B Hardware Non-Stall IRQ Wakeup (`44743f20`):** Directly asserts
  emulated `CPU_INTR` W1C/W1S non-stall interrupts into guest MSI-X, cutting
  `torch.cuda.Event(blocking=True)` latency from a `101.1 ms` poll timeout down
  to **`~4.1 ms`** (bare-metal parity).
* **Blackwell `CA6F` Ring-Wrap Tracking (`a5174935`):** Tracks hardware
  `host_get_cached` from tail-semaphore completions because Blackwell's
  `0xca6f` USERD removed `GPGet` (`50×–64×` 3D speedup).

---

## 3. Stability & Observed-Behaviour Boundary

* **Observed vendor-internal behaviour (not guaranteed forward-compatible):**
  Turing `0xc46f`/`0xc597`/`0xc5c0`/`0xc5b5` (`570.144`, 2026-10..12) and
  Blackwell `0xca6f`/`0xce97`/`0xcec0`/`0xcab5` (`580.178.04`/`580.196.07`,
  2026-12) GPFIFO/USERD/method layouts, `VA_PB_TAIL` slot packing, and
  `NV902D` `0x02b8` behavior.
* **Open work:** The memory budget controls admission. Fair scheduling,
  fault containment and independent isolation review need separate evidence.
  [Project Status](Project-Status.md) records the teardown validation still open.

---

## 4. Related Pages

* [`Host-Module.md`](Host-Module.md): internal threads, idle backoff, and lock DAG.
* [`Introduction-to-GMMU.md`](Introduction-to-GMMU.md): 4-level VER2 & 5-level VER3 PTE formats.
* [`Graphics-Execution.md`](Graphics-Execution.md): how OpenGL, Vulkan, and DXVK ride these exact lanes.
* [`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md) & [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md): multi-node 2× DGX Spark scaling & `vhost-blk-uring`.
