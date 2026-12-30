# Direct Non-Stall Interrupt and Its Single Acknowledgment Owner

**Status:** implemented. The standalone backend polls the card's interrupt
bit; the nova-core backend gets it from `nova-core` through a non-stall
callback. This note states what is forwarded, why a guest needs it and the
rule both backends follow: exactly one host component acknowledges the
interrupt.

## 1. What vgsp forwards

The graphics engine (GR0) of a TU10x, GA10x or AD10x card raises its
non-stall interrupt when a job releases a semaphore with an interrupt. The
card latches it in bit 0 of `CPU_INTR_LEAF(0)` at `BAR0 + 0xb81000` (write 1
to clear).

`gsp_phys_verb_hw_nonstall` (default 1) does this:

| Step | Where | What |
|---|---|---|
| 1. Take | `gsp_phys_hw_take_gr_nonstall()` in `kernel/gsp_phys_booter.c` | Each pass of the `gsp-verbatim` thread takes the event. Standalone backend: read the bit and, if set, clear it. nova-core backend: take the count that `gsp_phys_nova_nonstall_cb()` left. The thread counts it in `verbatim_hw_nonstall_gen`. |
| 2. Decide | the lane loop of `kernel/gsp_phys_verbatim.c` | A graphics batch of a Linux guest is still in flight, it was submitted at least 50 us ago, and the counter moved since the last guest interrupt: a job in the middle of the batch is done. |
| 3. Forward | same | Raise the guest's non-stall MSI-X vector at once. Otherwise the guest gets a pulse at most every 5 ms. |

Scope:

* Graphics lanes of Linux guests on boards where
  `verbatim_guest_wants_nonstall()` holds (exact channels or
  `VGSP_CAP_PERF_DEFAULTS`). Windows guests and copy engine lanes keep the
  5 ms pulse.
* Blackwell (GB10B, GB202) does not take the bit in the standalone backend.
* While a batch is in flight the thread spins for 100 us after activity, then
  sleeps 25 to 50 us, so the bit is seen tens of microseconds after the card
  sets it.

## 2. Why the guest needs the card's interrupt directly

A guest can submit several jobs as one batch and wait for a job in the middle
of it, for example on a Vulkan timeline semaphore. The host sees the end of a
batch through its tail semaphore. It does not see the end of a job in the
middle, so without the card's interrupt the guest learns about such a job
only from the 5 ms pulse.

Measured on the RTX A4000, guest driver 570.144:

| Case | 5 ms pulse only | With the card's interrupt |
|---|---:|---:|
| Vulkan timeline semaphore, CPU -> GPU -> CPU, per round | 4320 us | 283 us |
| Wait for an empty Vulkan job, with the interrupt view | 138 us | 25 us |

The second row is the guest's own interrupt handler: it reads the interrupt
registers 16 times per interrupt. The KVM interrupt view
(`CONFIG_VFIO_VGSP_KVM_INTR_VIEW`) removes the trap on those reads. It works
on the guest's virtual copy of the registers, not on the card.

Guest writes to the view still trap (KVM write tracking). KVM stores the raw
value in the view before vgsp emulates the write, so another vCPU can read a
wrong value in between. To cover that, an interrupt still pending after such
a write is signalled once more. A Windows guest (572.83) writes the view 7
times in each handler run, and the first write comes while the completion bit
is still pending, so the second signal made it run the handler twice for every
completion. With `gsp_intr_view_resend_us` (auto: 200 us across all
discrete GPUs via `vgsp_intr_view_resend_defer_default()`; 0 on `GB10B` or
when overridden, which signals at once as before) the second signal is requested for that time
and goes out only if the bit is still pending then. A handler that saw the
interrupt has cleared the bit by then, and clearing the bit ends the delay, so
the next interrupt of the same bit starts its own. A bit masked when the time
comes is unmarked, so the write that enables it again signals it.

## 3. Exactly one owner acknowledges the interrupt

The bit is write 1 to clear. Whoever clears it consumes the event. If two
parties read and clear it, each one misses the events the other one took, and
the guest waits for the 5 ms pulse again.

| Party | Touches the physical bit? | Notes |
|---|---|---|
| `gsp-verbatim` thread, standalone backend | Yes: reads and clears it | The only owner. |
| `nova-core`, nova-core backend | Yes: acknowledges it | The only owner. It calls the callback that `vgsp_nova_core_register_nonstall_cb()` registered for the GR0 non-stall bit; vgsp does not touch the bit. |
| Guest driver | No | It reads and acknowledges `CPU_INTR_LEAF/TOP` in the emulated BAR0 (shadow or interrupt view). Its writes never reach the card. |
| Host `nvidia.ko` | No | It is not bound to the card while vgsp runs. |
| Physical GSP-RM | No | The host enables no CPU interrupts of the card in the standalone backend, so nothing else consumes the bit. |

Rules for any backend:

1. Exactly one host component acknowledges the GR non-stall interrupt.
2. The guest never acknowledges a physical interrupt. It acknowledges only
   its virtual copy.
3. The event reaches `gsp-verbatim` within tens of microseconds, with no work
   queue or timer in between, and nothing of it is on the submission path.
