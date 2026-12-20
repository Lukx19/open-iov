# Direct Non-Stall Interrupt and Its Single Acknowledgment Owner

**Status:** implemented in the standalone backend for the RTX A4000 (GA104,
boards with `VGSP_CAP_PERF_DEFAULTS`). A Nova-Core based backend is
**deferred**. This note states what such a backend must provide. It is the
interrupt part of upstream issue
[#12](https://github.com/arthurrasmusson/open-iov/issues/12) (nova-core
2nd-level client) and answers the interrupt question of fork issue #5
(Nova-Core adoption review).

## 1. What vgsp forwards

The graphics engine (GR0) of a TU10x or GA10x card raises its non-stall
interrupt when a job releases a semaphore with an interrupt. The card latches
it in bit 0 of `CPU_INTR_LEAF(0)` at `BAR0 + 0xb81000` (write 1 to clear).
The host does not enable CPU interrupts of the card, so the bit stays set
until someone clears it.

Commit `bd0f3c9` (`gsp_phys_verb_hw_nonstall`, default 1) does this:

| Step | Where | What |
|---|---|---|
| 1. Take | `gsp_phys_hw_take_gr_nonstall()` in `kernel/gsp_phys_booter.c` | Each pass of the `gsp-verbatim` thread reads the bit and, if set, clears it. The thread counts it in `verbatim_hw_nonstall_gen`. |
| 2. Decide | `gsp_phys_verbatim_tick()` in `kernel/gsp_phys_verbatim.c` | A graphics batch is still in flight, it was submitted at least 50 us ago, and the counter moved since the last guest interrupt: a job in the middle of the batch is done. |
| 3. Forward | same | Raise the guest's non-stall MSI-X vector at once. Otherwise the guest gets a pulse every 5 ms, as before. |

Scope:

* Linux guests only. Windows guests, copy engine lanes and Blackwell (GB10B,
  GB202) keep the old behaviour.
* Only boards with `VGSP_CAP_PERF_DEFAULTS` (the RTX A4000). Other boards do
  not touch the bit and keep the 5 ms pulse. The A4000 is the only board this
  was measured on.
* While a batch is in flight the thread spins for 100 us after activity, then
  sleeps 25 to 50 us. So the bit is seen tens of microseconds after the card
  sets it.

## 2. Why the guest needs the card's interrupt directly

A guest can submit several jobs as one batch and wait for a job in the middle
of it, for example on a Vulkan timeline semaphore. The host sees the end of a
batch through its tail semaphore. It does not see the end of a job in the
middle. Before `bd0f3c9` the guest therefore learned about such a job only from
the 5 ms pulse.

Measured on the RTX A4000, guest driver 570.144:

| Case | Before | After |
|---|---:|---:|
| Vulkan timeline semaphore, CPU -> GPU -> CPU, per round (`bd0f3c9`) | 4320 us | 283 us |
| Wait for an empty Vulkan job, with the interrupt view (`561cfdb`) | 138 us | 25 us |

The second row is the guest's own interrupt handler: it reads the interrupt
registers 16 times per interrupt. The interrupt view (`VGSP_INTR_VIEW=1`)
removes the trap on those reads. It works on the guest's virtual copy of the
registers, not on the card.

Every microsecond between the card's interrupt and the guest's MSI-X adds to
each such wait. Without the card's interrupt, the pulse costs up to 5 ms per
wait.

## 3. Exactly one owner acknowledges the interrupt

The bit is write 1 to clear. Whoever clears it consumes the event. If two
parties read and clear it, each one misses the events the other one took. The
guest then waits for the 5 ms pulse again.

Today the owner is the `gsp-verbatim` thread of `vgsp.ko`:

| Party | Touches the physical bit? | Notes |
|---|---|---|
| `gsp-verbatim` thread | Yes: reads and clears it | The only owner. |
| Guest driver | No | It reads and acknowledges `CPU_INTR_LEAF/TOP` in the emulated BAR0 (shadow or interrupt view). Its writes never reach the card. |
| Host `nvidia.ko` | No | `vgsp.ko` claims the physical card and unbinds it. |
| Physical GSP-RM | No | The host enables no CPU interrupts of the card, so nothing else consumes the bit (`bd0f3c9`). |

Rules for any backend:

1. Exactly one host component acknowledges the GR non-stall interrupt.
2. The guest never acknowledges a physical interrupt. It acknowledges only
   its virtual copy.
3. Nobody else enables the vector and clears it, for example an interrupt
   handler of a host driver.

## 4. What a Nova-Core based backend would need

`nova-core` owns the interrupt tree of the card (`interrupt_tree.rs`). With
`vgsp.ko` as its 2nd-level client (upstream #12), the polling in step 1 above
would clear bits that `nova-core` may own. One of these must hold:

| Option | `nova-core` provides | `vgsp.ko` does |
|---|---|---|
| A. Delegate the leaf | A way to give the GR non-stall leaf to the client: `nova-core` neither enables nor acknowledges it. | Polls and clears it as today. |
| B. Forward events | The single acknowledgment in `nova-core`, and a callback to the client per non-stall event (for example `register_event_cb` of the #12 ABI). | Counts the callback in place of step 1. |

Either option needs:

* Per engine events: GR non-stall separate from other leaves.
* Latency in the tens of microseconds from the card's interrupt to the
  client. No work queue or timer in between.
* No other consumer of the event, also not `nova-drm`.
* Nothing from `nova-core` on the submission path. It is a source of events,
  not a step of each doorbell, GPFIFO update or page table walk.
* Consumer cards without SR-IOV must be able to use it.

## 5. Deferred

The Nova-Core implementation is **deferred**. The standalone backend keeps
the polling owner of section 3. A Nova backend must meet section 4 before it
can serve guests that use this path. Until then, a host with `nova-core`
bound to the card cannot use the direct non-stall interrupt.
