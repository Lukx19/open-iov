# Project Goals

**Let applications in different virtual machines use the same physical GPU
with the drivers they already use.** KVM/QEMU on Linux is the first supported
transport. A workload can be a desktop or a single job.

## What the design must preserve

| Goal | Design choice | How to tell whether it worked |
| --- | --- | --- |
| Application compatibility | Expose PCIe and the [GSP-RM protocol](GSP-and-GSP-RM.md) to the stock guest driver. | Driver probe, context creation and a checked workload, including the selected rendering device for graphics. |
| Real execution | Preserve GPU virtual addresses and submit supported work on [physical channels](Execution-Plane.md). | Check the result, the engine completion and fault counters. Compare against the same hardware on a matched workload. |
| Separate ownership | Admit an mdev against a shared budget, resolve its backing pages, and bind work to the corresponding address space. | Check capacity, simultaneous progress and data integrity, then [retirement and reuse](GMMU-Multi-Tenant-Protection.md). |
| Portable implementation | Change boot, message formats, address encoding and memory backing independently. | Run the [same tests on a second combination](Porting-vGSP.md) and rerun the original one. |
| Predictable operations | Keep the physical GPU's owner explicit from claim to hand-back. | After the last guest exits, confirm the original PCI function works with its normal host driver. |

## Boundaries

Open-IOV is designed as an **independent IP block**. A device implementation
can evolve separately from the hypervisor that hosts the VM.

Open-IOV presents a virtual management interface. It does not replace the
system hypervisor, implement a software CUDA renderer, patch drivers or
firmware, or emulate a licensing service. Device virtualization does not
partition every resource: GPU engines, memory bandwidth and some fault
paths remain shared. A memory budget is not a latency guarantee.

The [status page](Project-Status.md) records what has run. The
[project plan](Project-Plan.md) distinguishes remaining work from measured
capability. See [deployment models](GPU-Deployment-Models.md) for practical
choices and [contributing](Developer-Onboarding.md) for the source tree.
