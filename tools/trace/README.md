# Host traces

`vgsp-timeline.sh` traces the GPU work under `vgsp.ko` on the host with
bpftrace: first a timeline of every event in a short window, then the
counts and call times over a longer run.

Only the KVM exits are filtered by process: every other event is counted
host-wide, for all vgpus and for host-side vgsp work such as video or
migration. To attribute the events to one guest, run that guest alone with
nothing else on the vgpu host while tracing.

```bash
# In the guest: a steady workload, for example
#   gpu-tests/build/vk_lat -m poll -j nop -s 10
# On the host, while it runs:
sudo tools/trace/vgsp-timeline.sh -d 2000 -w 5 -s 6 -o /tmp/timeline.txt
```

| Option | Meaning | Default |
|---|---|---|
| `-p PID` | QEMU process id; KVM exits of other processes are left out | the only `qemu-system-x86_64` |
| `-d DELAY_MS` | wait before the timeline window (0 to 3600000) | 1000 |
| `-w WINDOW_MS` | length of the timeline window (1 to 3600000) | 5 |
| `-s SECONDS` | length of the whole run (1 to 3600), at least delay plus window | 4 |
| `-o FILE` | output file | stdout |

Events (see `vgsp-timeline.bt`):

| Event | Probe point | Printed |
|---|---|---|
| guest doorbell (eventfd, trapped write or BAR0 shadow scan) | `gsp_sema_service_doorbell` | token |
| VAS synchronisation: page-table walk before a submit, after a guest MMU invalidate or in the background | `gsp_phys_verbatim_sync_vas_locked` | time |
| PTE-dirty note | `gsp_phys_verbatim_note_pte_dirty` | |
| ring submit | `gsp_phys_hw_ring_submit` | GP entries |
| host TLB invalidate | `gsp_phys_hw_tlb_invalidate` | time, result |
| host L2 invalidate | `gsp_phys_gpu_l2_invalidate` | time |
| guest MMU invalidate | `gsp_phys_verbatim_on_mmu_invalidate` | PDB, all PDBs |
| guest memory pin | `gsp_phys_gpa_to_hpa_pin_vgpu`, `nv_vgpu_memory_pin` | address, size |
| BAR2 write | `nv_vgpu_bar2_rw` | offset, length |
| RM control | `gsp_rm_gb10b_ctrl_should_forward` | command (counted per command) |
| host GSP RPC | `gsp_phys_backend_rpc` | function, time, result |
| completion interrupt | `gsp_emu_inject_completion_interrupt` | CPU |
| non-stall interrupt | `gsp_emu_raise_nonstall_irq` | vector |
| trapped interrupt-page write | `nv_vgpu_intr_view_write` | page offset |
| emulation thread idle wait (outermost call only) | `gsp_emu_idle_wait*` | time |
| KVM exit of QEMU | `kvm:kvm_exit` | vCPU, reason |

RM control commands and KVM exit reasons are printed in hex, in the
timeline and in the counts (the exit
reasons are the CPU's codes: on AMD `0x400` is a nested page fault, `0x78`
HLT, `0x7c` MSR; on Intel `0x30` is an EPT violation). Programs take a
moment to start: put the window (`-d`) after their set-up, or it shows the
set-up instead of the steady loop.

Times are in microseconds. The probes cost about 1-2 us per event, so the
timeline stretches a little and busy paths look slower than they are; use
the counts and the shape, not the absolute times, of busy paths. The script
refuses to start (exit 2) when a probe point is missing from the module, for
example after a rename or when the compiler inlined the function or left
only a renamed copy (`foo.constprop.0`; only the probes written with `*`
accept such copies); the RM
control probe sees the controls of the GA10x/AD10x/GB10x path.
