# GSP and GSP-RM

> The GPU System Processor hosts NVIDIA's Resource Manager in firmware. Since
> Turing, the guest driver's management path is *talking to that firmware*, not
> to silicon. This document explains that architecture and the interface we
> emulate.

## 1. What the GSP is

The **GSP** is a small embedded RISC-V processor (RV64IMAC) inside NVIDIA GPUs.
It runs a firmware image (for the 570.144 generation, a ~28 MB ELF) that
contains, among other things, a full port of NVIDIA's **Resource Manager (RM)**
: the component that owns GPU initialization, memory, engines, interrupts and
scheduling.

Why this matters: a GPU driver as complex as NVIDIA's is not written to
program silicon directly. It is written to talk to an **RM**, and on modern
GPUs a *copy* of the RM runs on the GSP. The driver is then an **RM client**:
it issues requests, receives callbacks, and observes state through a
well-defined protocol.

```
   ┌──────────────────────────── GUEST ────────────────────────────┐
   │  nvidia.ko                                                   │
   │    RM client path ── RPC ──┐                                  │
   │    GSP boot code           │                                  │
   └────────────────────────────┼──────────────────────────────────┘
                                │  shared memory queues + doorbells
   ┌────────────────────────────┼──────────────────────────────────┐
   │  GSP (firmware, RISC-V)    │                                   │
   │    RM core (RMCore)  ◄─────┘                                   │
   │    RM API  (object model, clients, handles)                    │
   │    Resource server (resserv): allocation & lifetime            │
   │    Memory manager, GMMU, FIFO/runlist, interrupts, PMU         │
   └───────────────────────────────────────────────────────────────┘
```

## 2. GSP Boot: Turing FWSEC/Booter vs. Blackwell SEC2 EMEM COT v2

Open-IOV supports **two distinct physical and emulated GSP boot architectures**,
both observed on stock NVIDIA driver/firmware stacks (vendor-internal boot
protocols; no forward/backward compatibility guarantee across major GPU
generations):

### 2.1 Turing (`TU104`, observed on `570.144`, `x86_64`)
1. **WPR2 setup**: carve a firmware-protected region of VRAM and write
   descriptors into BAR0 registers (`wiki/WPR-Management.md`).
2. **FWSEC**: verify firmware signatures and program FRTS (`errorCode = 0`).
3. **SEC2 Booter Load**: boot ROM loads the signed RISC-V image into WPR2 and
   halts with `MAILBOX0 = 0`.
4. **RISC-V Start & CPU Sequencer**: RISC-V reports active
   (`RISCV_STATUS = 0x00000035`), sends event `0x1002`
   (`NV_VGPU_MSG_EVENT_GSP_RUN_CPU_SEQUENCER`), then `GSP_INIT_DONE` (`0x1001`).

### 2.2 Blackwell SoC (`GB10 / GB20B`, observed on `580.178.04` / `580.196.07`, `aarch64`)
Blackwell GB10B (`0FB` coherent unified LPDDR5X, no discrete GDDR VRAM) replaces
the Turing FWSEC/Booter sequence with **SEC2 EMEM Chain-of-Trust v2 (COT v2)**:
1. **Sysmem WPR & Boot Args:** `GspFwWprMeta` (`gsp_fw_heap_size = 0x08500000`,
   133 MiB; `vgaWorkspaceSize = pmuReservedSize = nonWprHeapSize = 0`) and
   `GSP_FMC_BOOT_PARAMS` live in coherent host/guest sysmem alongside the
   `.fwsignature_gb20y` signature extracted from `580.178.04/gsp_ga10x.bin`.
2. **SEC2 EMEM MCTP+NVDM Packet:** The driver writes a single `NVDM_TYPE_COT`
   (`0x14`) payload (`version=1`, 384 B signature, 384 B public key, 48 B
   SHA-384 hash, FMC sysmem offset, boot args offset) into SEC2 EMEM
   (`NV_PSEC_EMEMC(0) = 0x840ac0`, `EMEMD(0) = 0x840ac4`, `QUEUE_HEAD/TAIL =
   0x840c00/0x840c04`).
3. **GSP-FMC → GSP-RM & Eager Golden GR0:** SEC2 verifies COT v2 and boots
   GSP-FMC → GSP-RM (`GSP_INIT_DONE`). On physical GB10, `vgsp.ko` immediately
   builds the golden GR0 context image inside `gsp_phys_backend_static_probe()`
   before GR-ELPG power-gating can fire (~10–15 s idle), keeping ELPG enabled
   with zero register corruption (`fe1b99cd`).
4. **Clean Suspend & Rebind:** `UNLOADING_GUEST_DRIVER` (fn `47`) suspends the
   real GSP-RM (`MAILBOX0 = 0x80000000`) in **~11 ms** on GB10B (**~229 ms** on
   TU104), tearing down WPR2 so the stock host `nvidia` driver rebinds without
   rebooting.

![Open-IOV Dual-Mode GSP-RM Control Plane](../../wiki/diagrams/rendered/Open-IOV-GSP-Dual-Mode-Protocol.png)

The cross-component concurrency detail (pinned `cmdq` header, 10 ms coalesced
status drain, 24-slot reply headroom, lock DAG) is in
[`09-full-system-picture.md`](09-full-system-picture.md) and
[`10-interaction-and-scheduling.md`](10-interaction-and-scheduling.md).

## 3. The transport: message queues and RPC

GSP-RM's transport is a shared-memory message queue pair:

```
  guest system memory (allocated by the guest driver, registered with us)
  ┌───────────────────────────────┐
  │ command queue (guest→"GSP")   │  512 KB element ring, 4 KB elements
  ├───────────────────────────────┤
  │ status queue  ("GSP"→guest)   │  512 KB element ring
  └───────────────────────────────┘
     + a page table describing the queue pages (the buffer is
       NV_MEMORY_NONCONTIGUOUS: each 4 KB page is an independent allocation)
```

Each element begins with a transport header (`authTag`, `aad`, checksum,
sequence, element count) followed by an **RPC message**:

```
struct rpc_message_header_v {
    u32 header_version; u32 signature; u32 length; u32 function;
    u32 rpc_result; u32 rpc_result_private; u32 sequence;
    union { u32 spare; u32 cpuRmGfid; };
};   // 32 bytes; payload follows in a union of message structs
```

Observations worth knowing (all verified on live hardware):

* `length` is `sizeof(header) + sizeof(fixed message struct)`, for messages
  with variable payloads (e.g. `GSP_RM_ALLOC` with parameters) it does **not**
  include the parameters. Do not use it to bound a payload.
* Function numbers are a flat enum shared by several protocols
  (GSP-client RPCs, vGPU plugin RPCs). Examples observed from a stock 570.144
  guest: `SET_GUEST_SYSTEM_INFO` (1), `FREE` (10), `UNLOADING_GUEST_DRIVER`
  (47), `GET_GSP_STATIC_INFO` (65), `UPDATE_BAR_PDE` (70),
  `CONTINUATION_RECORD` (71), `GSP_SET_SYSTEM_INFO` (72), `SET_REGISTRY` (73),
  `GSP_RM_CONTROL` (76), `GSP_RM_ALLOC` (103).
* Timing matters: a reply must be matched to the request sequence number;
  the driver runs a reply-matching state machine, and a slow reply is
  indistinguishable from a hang.

### 3.1 How `vgsp.ko` matches the replies to its own RM requests

Each host request waits on the status queue for a reply with the same RPC
`function`. Records of other functions (async events such as `0x1006` or
`0x1020`) are handled and consumed on the way, so they never block a reply.

* **Function only (all boards by default).** The 570.144 client sends
  `sequence` 0 and takes the first reply of the right function
  (`kernel_gsp.c:1735`). A reply that arrives after its request timed out can
  therefore be taken by the next request of the same function. Paths that
  can see this check the reply against their request: FREE compares the
  echoed handle, and other paths have their own checks.
* **GB10B (580 GSP-RM).** Every frame carries `rpc.sequence =` the transport
  seqNum, because 580+ GSP-RM checks that `CONTINUATION_RECORD` frames run
  N, N+1, .... Replies are still matched by function.
* **RTX A4000 (`VGSP_CAP_RPC_SEQ_MATCH`), decided at run time.** R620's
  client stamps every RPC and requires the reply to echo the sequence
  (`_kgspRpcDrainOneEvent`); nothing in the 570 sources shows whether the
  570.144 GSP-RM echoes it. When the rm-call ladder has a client and a
  device (stage 1 or stage 5), one `TIMER_GET_TIME` control is sent with a
  sequence to the device object, which does not export it, so GSP-RM
  answers with an error status and changes nothing. No other request that
  `vgsp.ko` sends or forwards has those handles and that command. The
  probe takes only its own reply: one with its sequence, or one that echoes
  its hClient, hObject and command.
  * If that reply echoes the sequence, the session becomes `strict`, even
    when the control itself failed. Every request
    takes its own non-zero sequences, one per frame (N, N+1, ...). A reply
    is taken only by the request whose range holds its sequence. A reply of
    the right function with another sequence is a late reply of an earlier
    request: it is dropped, logged (rate-limited) and counted, so no later
    wait can take it, and the wait goes on for its own reply. A reply
    without a sequence of a function that has echoed is dropped the same
    way. A reply without a sequence of a function that has never echoed
    cannot be attributed, not even to the request that waits: it may be
    the late reply of an earlier one. It is dropped and that request
    fails; the session leaves `strict` for `no-echo` (logged) and later
    requests are matched by function, as on every other board. From then
    on a reply that still carries a sequence answers a request sent while
    the session was strict and is dropped. A request takes the head and
    every continuation frame of its reply only with a sequence of its
    range N .. N + frames - 1; a frame with another sequence is dropped
    as above and the wait goes on, and the reply fails as incomplete
    only when no frame of the range comes in time. R620 answers with N,
    N + 1, ...; 570.144 GSP-RM stamps
    the head and the continuation frames of the reply to a request of
    several frames with the sequence of its last frame (seen with the
    80,904-byte `PERF_LIMITS_SET_STATUS_V2`).
  * If not, the session becomes `no-echo`. Requests carry 0 again and
    replies are matched by function, as before. A late reply to the probe
    is dropped for the rest of the session: one that echoes the probe's
    handles and command, whatever its sequence, or, if the probe got no
    reply, a `GSP_RM_CONTROL` reply with the probe's sequence, whatever its
    payload.

  The debugfs `gsp-phys-state` line `rpc_corr:` shows the state, the probe
  sequences and the count of dropped stale replies.

### 3.2 Channel errors on host lanes (`VGSP_CAP_CHAN_CONTAIN`, RTX A4000)

A guest's work runs on host channels ("host lanes") that `vgsp.ko` owns
in GSP-RM. When such a channel hits a channel error (a bad method, an MMU
fault, a context-switch timeout), GSP-RM resets the channel itself, as on
bare metal: with a GSP client, "RC error handling (Channel
Teardown sequence) is executed in GSP-RM" (570.144 `kernel_gsp.c`,
`_kgspRpcRCTriggered`). The CPU side gets an `OS_ERROR_LOG` (`0x1006`,
the Xid line) and may get an `RC_TRIGGERED` (`0x1004`).

On the RTX A4000 `vgsp.ko` contains the one host lane that such an error
names:

* Only an `OS_ERROR_LOG` record that passed its checksum and has a
  channel-fatal Xid (13, 31, 32, 43, 44, 45, 69, 109, copy and video
  engine errors) names a lane, by runlist and channel. The record layout
  differs between 570 and R580; the record must fit exactly one of them
  (runlist and channel in range, printable errString where that layout
  puts it).
* A copy engine Xid (`CEn_ERROR`) names a lane with a copy object on that
  runlist and channel: a copy lane, or a GR lane with a copy child (seen:
  `except=0x27 runlist=0 chid=72` on a GR lane with a `0xc7b5` child,
  while a copy lane on runlist 1 also had channel 72). Only when there is
  none and the record says runlist 0 does it name the lane of copy engine
  n with that channel on another runlist. Errors with channel
  `0xffffffff` (the FECS "Logging error" stream) name nothing.
* The record must name exactly one lane, or nothing is contained.
* Other channels that GSP-RM removes with the faulting one get their own
  record (Xid 45, `PREEMPTIVE_REMOVAL`, with the first Xid in
  `preemptiveRemovalPreviousXid`) and are contained by it. A lane without
  a record of its own keeps running.
* `RC_TRIGGERED` is only logged. It names an engine, which RM maps to a
  channel through its chid managers, and a channel or TSG scope.

A contained lane takes no more submits: `gsp_phys_hw_ring_submit()`
returns `-EIO`, and its GP_PUT and doorbell are written under the same
lock that marks a lane contained. The verbatim lane is faulted. For a
Linux guest `vgsp.ko` then tries, for a bounded time, to write the Xid
into the channel's error notifier and post its event. A Windows guest
has no notifier here: its fence stops and its own TDR recovers. The lane
keeps its host slot, and its batches in flight keep their VAS pinned,
until the guest frees the channel, because `vgsp.ko` cannot see when the
engine is done with them. Until then a forced unmap of that VAS waits, so
other lanes of the same guest VA space that need one wait too. When the
guest frees a channel that owns a host TSG, the lanes that joined that
TSG are torn down with it, as before. Status records already queued are consumed
before the preempt of a lane's teardown, so an error already queued for
it is seen and the preempt goes with `bWait=0`, followed by the usual
FREEs. An error that arrives after that decision still marks the lane
but does not change the preempt already sent. The lane stays registered until the FREEs are done. A new lane
does not join the TSG of a contained lane; one that joined just before
gets its own Xid 45 record if GSP-RM removes it.

The kernel log gets rate-limited `vgsp-contain:` lines: one per contained
host lane, one per failed guest lane, a best-effort scan of that lane's
batch buffer for packets on subchannels 5-7 (pinned pushbuffer pages
only), and one per `RC_TRIGGERED` record. The debugfs line `contain:`
counts contained lanes, errors that named no one lane, and `RC_TRIGGERED`
records. Other boards only log the error, as before.

### 3.3 Software subchannels of Windows guests (`VGSP_CAP_WDDM_SW_STRIP`, RTX A4000)

A Windows guest's KMD binds its software class `NV50_DEFERRED_API_CLASS`
(`0x5080`) on subchannels 5 and 6 and writes software methods (from `0x100`
up) there. It does this not only in a channel's init preamble: on the 3D queue
of a Vulkan process it also writes subchannel 6 method `0x200` around the
first wrap of the 32768-entry guest ring. The host lane binds no software
object, so such a method raises `NV_PPBDMA_INTR_0_DEVICE` (`except=0x20`,
Xid 32) and GSP-RM resets the channel; the guest sees DEVICE_LOST.

`verbatim_strip_wddm_sw_methods()` splits GPFIFO entries around such packets
without changing guest memory. With this capability it cuts, in every batch
of every lane of a Windows guest, `SET_OBJECT` and every method from `0x100`
up on subchannels 5 and 6. Host methods below `0x100` (WFI, FB_FLUSH,
MEM_OP_A-D, semaphores) are executed by the PBDMA on any subchannel and stay,
and subchannel 7 is left alone: cutting its host methods (seen: `0x24`,
`0x28`-`0x34`, `0x78`) drops flushes and waits and makes the 3D class fault
(Xid 69). The side effects of the cut software methods are not emulated, as
for the packets cut before. Without the capability, as on the other boards,
it cuts only `SET_OBJECT` on subchannels 5 and 6 and subchannel 5 method
`0x200`, and stops scanning a user channel after its first four batches.

### 3.4 Replies to a guest's FREE and DUP_OBJECT (RTX A4000)

The emulated GSP-RM answers a guest's `FREE` (10) and `DUP_OBJECT` (21)
from the request. The original emulation waited 2 ms (a busy `udelay`)
before each of these replies, against "an intermittent driver-side
reply-matching race in the cleanup path" that was never pinned down. Every
freed object paid for it. On the RTX A4000 a Vulkan fence destroy took
2.2 ms (native 0.22 ms), and `vk_chain`, which creates and frees its
fences and command buffers every cycle, took 29 ms per cycle (with kept
objects, 1.2 ms).

`free_reply_delay_us` sets the wait (-1 = auto, at most 2000). Auto is 0
for a Linux guest with a GA10x or AD10x identity on a board whose table
entry has `quick_free_reply` (`vgsp_quick_free_reply()` in `vgsp_board.h`,
only the RTX A4000, verified with R570 guests), and 2000 everywhere else,
Windows guests included. In the first Windows 572.83 run without the
wait, the guest stalled during an NVENC session's teardown and reset
its driver (28 December 2026; cause not established),
so Windows keeps it until a qualification without it passes.
`UNLOADING_GUEST_DRIVER` keeps its 2 ms. Without the wait on the A4000 with
Linux guests: fence destroy 0.20 ms, `vk_chain` 4.2-5.6 ms per cycle
(native 7-8 ms), `vk_pairs` producer cycle 16.2 -> 6.1 ms; the Linux suite
passes and there is no host fault.

## 4. RMCore, RM API and the resource server

Three concepts from the RM show up constantly in traces and in the guest's
driver. Understanding them makes every log readable.

### 4.1 RMCore

RMCore is the object system. Everything in the RM is an **object** with:

* a **class** (a 32-bit class ID, e.g. `0x2080` = `NV20_SUBDEVICE_0`,
  `0x906f`-family = channels, `0xc46f` = `TURING_CHANNEL_GPFIFO_A`),
* a **handle** allocated in a per-client handle space (e.g. `0xc1d00002`),
* a **parent** object (forming a tree rooted at a client).

Traces of `GSP_RM_ALLOC` are therefore traces of object creation, and traces
of `GSP_RM_CONTROL` are method calls on those objects.

### 4.2 RM API

The **RM API** is how in-kernel components (and user space via ioctls) allocate
objects and call controls. Two important variants exist in the client:

* `Alloc`: allocates an object with an implicit handle,
* `AllocWithHandle`: the caller chooses the handle.

For a GSP client, the *kernel-internal* API table is overridden so that some
calls become RPCs while others are handled locally. Knowing which is which is
the difference between "we see it in the trace" and "we must derive it another
way". Notably, memory objects are allocated **locally by the client RM** (the
pages are guest RAM), while *server-owned* ranges (see §5) are managed by the
GSP.

### 4.3 Resource server (`resserv`)

The resource server is the allocation authority: it owns the handle spaces,
enforces privileges, and tracks object lifetimes. Its directives include flags
that matter to us, for example `RMAPI_ALLOC_FLAGS_SERIALIZED` (the parameters
in an RPC are a serialized form that must be deserialized by the receiver) and
`RMAPI_ALLOC_FLAGS_SKIP_RPC` (the allocation is handled locally and never
reaches the server).

## 5. The client/server split (and why page tables are ours)

Modern RM has a **client/server** architecture:

* The **client** (guest `nvidia.ko`) owns per-process state and submits work.
* The **server** (GSP-RM on the GPU, under our emulation) owns GPU-global
  state: routing, page tables, scheduling domains, engine configuration.

For virtualized/partitioned setups, the client tells the server which VA
ranges it wants the *server* to own, and the server manages the deeper page
table levels for those ranges. We receive this contract explicitly in the
`NV90F1_CTRL_CMD_VASPACE_COPY_SERVER_RESERVED_PDES` control, which carries the
**physical addresses of the client's page-table levels** plus the VA range and
page shifts they cover:

```
levels[0] phys=0x1297ac000  pageShift=47   (root page directory)
levels[1] phys=0x1297ad000  pageShift=38
levels[2] phys=0x1297ae000  pageShift=29
```

In a real system, the server then *fills in* the lower levels for
server-owned ranges; the client never writes them. This is a central fact for
the forwarding work: **when the guest's UVM asks the "GPU" to map memory, the
mapping is expected to materialize in page tables that only we can write.**

## 6. Event channels and notifications

Beyond request/reply, the guest needs asynchronous events:

* **Event objects** (`NV01_EVENT_*` classes) are created by the client and
  registered with a *notification* configuration: MSI-X vector, or a memory
  "semaphore" the GPU can write.
* **Completion events** are delivered when objects change state (channels
  finish work, errors occur).
* `cl2080_notification.h` documents the notification layout; the emulation
  must deliver exactly the bit/handle/state triple the guest expects, on the
  exact vector.

Our MSI-X path is: emulation thread → `eventfd` → KVM → guest interrupt
vector. The PBA (pending bit array) is emulated so a masked vector's interrupt
is not lost.

## 7. What We Emulate & Forward Today (2026-12-08, `master @ a224386c`)

| Layer | Status | Notes & Observed Version Basis |
|---|---|---|
| GSP boot state machine (emulated + physical) | ✅ Live | Turing FWSEC/Booter (`570.144`) & Blackwell SEC2 EMEM COT v2 (`580.178.04`/`580.196.07`); clean 11–229 ms unload & host rebind |
| Message queue transport & pinned `cmdq` | ✅ Live | Non-contiguous queue PT, pinned `cmdq` header (`51,257 -> 0` `vfio_dma_rw` reads during prefill), 24-slot reply headroom in 63-slot `statq` |
| Multi-frame `CONTINUATION_RECORD` (fn `71`) | ✅ Live | Sequence-checked TX/RX (`rpc_sequence = tx_seq_num` on 580+ host RPCs; `sequence++` per guest continuation frame) for >64 KiB controls (e.g., `0x2080e0af` GPC lock, `0x2080a637`) |
| Static info & controls (`GSP_RM_CONTROL` 76) | ✅ Live | Backend-seeded static config + filtered forwarding (blocks slow `0x2080a6xx` PMGR polls & host-only `0x20801360` carveout queries on GB10B; sets `bDisableCompbitBacking=1` on TU104) |
| Object allocation (`GSP_RM_ALLOC` 103) | ✅ Live | Tracks clients, devices, VASpaces, TSGs, ContextShares, channels (`0xc46f`/`0xca6f`), GR/Compute/CE classes (`0xc597`/`0xc5c0`/`0xc5b5` and `0xce97`/`0xcec0`/`0xcab5`), and returns `NV_ERR_NOT_SUPPORTED` for `GF100_DISP_SW` (`0x9072`) |
| Event / notification delivery & non-stall IRQs | ✅ Live | Emulated MSI-X via `eventfd`/`irqfd`, 10 ms coalesced RM wake events, plus GB10B hardware non-stall IRQ wakeup (`CPU_INTR` W1C/W1S) |
| Real execution & page-table mirroring | ✅ Live | Verbatim execution on 28 GR0 / 32 CE physical lanes via 4-level Turing / 5-level Blackwell VAS mirrors ([`13-vexecution-plane.md`](13-vexecution-plane.md)) |
| Adversarial RPC fuzzing & strict quota enforcement | 🟡 Active | Required hardening milestone before untrusted multi-tenant production |

## 8. Where the firmware analysis lives

* `wiki/GSP-570.144W-Firmware-Analysis.md`: how the 28.5 MB image was
  decompiled, RPC dispatchers located, jump tables mapped.
* `wiki/Address-Reference.md`: firmware addresses for structures, functions
  and tables.
* `wiki/RPC-Message-Format.md`, `wiki/GSP-RPC-Emulation.md`: protocol details.
* `wiki/WPR-Management.md`: write-protected region semantics during boot.
* `kernel/gsp_rpc_client.c`: the firmware-derived handlers expressed as C.
