# Project Plan

**16 December 2026.** [Project Status](Project-Status.md) describes the 1.0.4
release and dated demonstrations. This page describes the evidence needed
for a new combination or capability. A target is not a delivery date.

## From PCI discovery to sustained use

1. **Enumeration.** The intended guest PCI function appears with the expected BARs, interrupts, memory profile and driver binding.
2. **Initialization.** The driver and virtual GSP exchange their boot messages. The runtime creates a context and channel. Device enumeration alone stops short of this check.
3. **Execution.** A known calculation returns the right bytes or a graphics workload produces the expected frame using the NVIDIA adapter. Record the driver versions and fault counters.
4. **Sustained use.** Repeat with queue wrap, allocation turnover and simultaneous compute and graphics. Compare latency and throughput with the same machine under matched conditions.
5. **Sharing and release.** Exercise mixed memory profiles, concurrent guests, teardown under load and reuse. Read counters after removing the final device, then demonstrate a working physical hand-back. A run missing the final observations is incomplete.

## Current work

| Area | What exists | What would move it forward |
| --- | --- | --- |
| [Host acceleration](Host-Video-Output.md) | Development-only virtual host PCI function, TU104 display path and GB10 compute observations. | Repeat guest-only and opt-in runs on the same source, including clean concurrent retirement, physical hand-back and sustained display progress. |
| [Memory and scheduling](GMMU-Multi-Tenant-Protection.md) | Admission, hardware mappings and sampled reuse checks. | Quantify contention and recovery across guests, review the full isolation boundary independently and demonstrate no stale state through removal. |
| [GPU ports](Porting-vGSP.md) | TU104 and GB10 as reference points. GA102 and GB202 have experimental implementation paths. | Dated board-specific results through all relevant steps above. New driver versions and physical firmware are distinct variables. |
| [Windows](DirectX.md) | Windows 10 on TU104, plus a mixed-OS workstation demonstration. | Validate other guest releases, boards and graphics combinations independently. |
| [Peer I/O](P2PDMA-and-RoCE-RDMA.md) | Unified-memory networking on GB10. | Demonstrate discrete GPU memory export, peer access and clean lifetime management before claiming the same capability there. |
| Other transports, video, migration | [Virtual I/O](Virtual-IO-Internals.md) and [migration concepts](Migration-Protocol.md). | Implement and validate the transport, engine or state transfer with its own end-to-end workload. |

## Contributing evidence

Start from [the contribution guide](Developer-Onboarding.md). Run the
rootless checks for the exact checkout. For a hardware report include the
module identity, host and guest versions, physical firmware, workload input,
expected result, counters and final owner. Preserve the baseline so a change
can be distinguished from a new combination.
