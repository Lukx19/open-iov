# The Execution Frontier

**Where did the work stop?** A PCI probe, a successful `cuInit`, a moving
ring index and a correct result establish different things. Follow one
known input from guest to hardware and back. The [project status](Project-Status.md)
separates measured results from pending validation.

## The shortest useful trace

| Last confirmed observation | What it establishes | What to check next |
| --- | --- | --- |
| QEMU opened the mdev | A client holds the device | [PCI regions and interrupts](Host-Module.md), and whether the guest bound the expected adapter. |
| `nvidia-smi` lists the GPU | The guest can make management queries | [RM allocation](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_rm_emulation.c?id=1.0.4#n5705), context creation and channel setup. |
| The driver posts a command | A guest queue has work | The [doorbell path](https://git.vgpu.io/open-iov.git/tree/kernel/gsp_phys_verbatim.c?id=1.0.4#n2128), ring indices, channel ownership and live address space. |
| The guest pointer resolves | One guest mapping can be decoded | [The hardware mirror](GMMU-Page-Walks.md), backing lifetime, table publication and invalidation. |
| The host submits the batch | The physical ring received a command | Completion progress, channel fault events and the engine-written result. A fetch cursor alone is insufficient. |
| A synchronized result is correct | This computation or frame succeeded | Repeat across queue wrap, memory turnover and a competing VM. Check each client's output. |
| Both VMs finish | Both workloads made progress | [Retirement and reuse](GMMU-Multi-Tenant-Protection.md), fault counters after removal and a working [physical rebind](Physical-GPU-Backend.md). |

## Why the last observation matters

On 16 December, a TU104 run on the development branch (`e573820`) completed
its concurrent workload checks but recorded three unmatched GPU faults during
removal. A counter sampled before shutdown would have missed them. Record the
baseline before work, after synchronization and after the last mdev closes.
Preserve evidence for the same module build and boot. Missing counters leave
the corresponding claim open.

## What remains to validate

Windows 10 on TU104 and Linux workloads on GB10 have hardware results.
Other Windows and GPU combinations, continued progress under contention,
robust guest retirement, discrete peer DMA and additional VMMs have their own
criteria. See the [project plan](Project-Plan.md), [execution plane](Execution-Plane.md)
and [performance method](Performance.md).
