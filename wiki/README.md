# Open-IOV Wiki Sources

> **Canonical entry point:** [`../docs/README.md`](../docs/README.md).
> The Markdown files in this directory are the tracked sources for the public
> wiki at [https://open-iov.org](https://open-iov.org/); converted to
> MediaWiki wikitext by [`../tools/site/md2wiki.py`](../tools/site/md2wiki.py)
> and published by [`../tools/site/publish.py`](../tools/site/publish.py) (see
> [`../tools/site/README.md`](../tools/site/README.md)). High-DPI PlantUML
> diagram sources live in [`diagrams/`](diagrams/). The address illustrations
> share their [SVG sources](../assets/) with the README.

---

## Reading paths

The release guide covers [1.0.4](https://github.com/arthurrasmusson/open-iov/releases/tag/1.0.4).
Historical measurements retain the versions on which they were made.

* **Run a VM:** [Check the hardware](Hardware-Software-Matrix.md) → [choose a deployment](GPU-Deployment-Models.md) → [build, attach, verify and release](Install-and-First-Run.md).
* **Follow one GPU load:** [Address spaces](Introduction-to-GMMU.md) → [decode GMMUv2 and GMMUv3](GMMU-Page-Walks.md) → [map, invalidate and reuse](GMMU-Multi-Tenant-Protection.md).
* **Read the code:** [System map](System-Overview.md) → [firmware requests](GSP-and-GSP-RM.md) → [execution](Execution-Plane.md) → [port a new combination](Porting-vGSP.md).

## Published wiki pages

### Start Here & Fundamentals
- [Project Status](Project-Status.md): releases, observations, experiments and open work
- [GPU Deployment Models](GPU-Deployment-Models.md): full guests, single-application microVMs and host clients
- [Project Goals](Project-Goals.md): mission, non-goals, and goal-by-goal status
- [Project Plan](Project-Plan.md): phases, gates, and next milestones
- [Install and First Run](Install-and-First-Run.md): build, load, stock guest drivers (`TU104` & `GB10`)
- [Virtualization Fundamentals](Virtualization-Fundamentals.md): first-principles CPU, memory, and I/O virtualization theory
- [Virtual I/O Internals](Virtual-IO-Internals.md): deep dive into Linux VFIO, `mdev`, `IOMMUFD`, EPT/Stage-2, `irqfd`/`ioeventfd`, SR-IOV, SIOV
- [FAQ](FAQ.md): frequently asked questions

### Architecture & Execution
- [System Overview](System-Overview.md): end-to-end dual-architecture mental model
- [GSP and GSP-RM](GSP-and-GSP-RM.md): Turing FWSEC/Booter & Blackwell SEC2 COT v2 dual-mode protocol
- [The Host Module (`vgsp.ko`)](Host-Module.md): virtual device, `bar1_mmu.c`, `mdev_compat.c`, internal threads & lock DAG
- [The Guest Stack and CUDASW](Guest-Stack-and-CUDASW.md): unmodified guest kernel + userspace layers
- [The vGSP Execution Plane (vEP)](Execution-Plane.md): verbatim GR0/CE lanes, pinned fast paths, 64-deep pipelining
- [Introduction to GMMU](Introduction-to-GMMU.md): 4-level Turing VER2 & 5-level Blackwell VER3 page tables + 2 MiB `PD0.big`
- [UVM in the Guest](UVM-in-the-Guest.md): unified memory, channel manager, tracking semaphores
- [GMMUv2 and GMMUv3 Page Walks](GMMU-Page-Walks.md): worked indices, leaf encodings, sparse entries and physical backing
- [GMMU Multi-Tenant Protection](GMMU-Multi-Tenant-Protection.md): quotas, mapping ownership, teardown and evidence limits
- [Physical GPU Backend and Guest Wiring](Physical-GPU-Backend.md): physical claim, Host PMA GDDR6, P0 boost, clean suspend/rebind
- [Guest Driver Lifecycle: A Field Guide](Driver-Lifecycle-Field-Guide.md): boot to CUDA with real control IDs and log signatures
- [Performance](Performance.md): verified TU104, GB10, and 2-node `DeepSeek-V4.1-Flash` bare-metal A/B benchmarks
- [Interfaces and Stability](Interfaces-and-Stability.md): standardized platform APIs vs. observed vendor-internal behaviors

### Multi-Node AI, RDMA & Virtual Storage
- [P2PDMA and RoCE RDMA](P2PDMA-and-RoCE-RDMA.md): dual-rail VFIO ConnectX-7 RoCE (`216.85 Gb/s`), 2 MiB THP shared RAM, discrete-VRAM P2PDMA / `dma-buf` roadmap
- [vhost-blk-uring Virtual Storage](Vhost-Blk-Uring-Storage.md): zero-coroutine multi-queue `io_uring` `vhost-user-blk` daemon (`tools/vhost-blk-uring`, `a224386c`) & companion `vgsp.ko` scheduling

### CUDA & 3D Graphics
- [CUDA Userspace Driver](CUDA-Userspace-Driver.md): `libcuda.so` deep dive
- [The Execution Frontier](Execution-Frontier.md): closed compute/3D milestones & remaining hardening frontiers
- [Graphics Execution](Graphics-Execution.md): verbatim OpenGL 4.6, Vulkan 1.4 & DXVK-Native pipeline
- [OpenGL](OpenGL.md): Turing & Blackwell stock NVIDIA OpenGL 4.6 results
- [Vulkan](Vulkan.md): Turing & Blackwell stock NVIDIA Vulkan 1.4 + DXVK results
- [DirectX](DirectX.md): Windows 10 WDDM and Direct3D 11/12 on Turing
- [Experimental Host Acceleration](Host-Video-Output.md): development branch, virtual host PCIe and Reverse PRIME
- [Virtual Display](Virtual-Display.md): zero-copy BAR1 capture (`NVA080`) & Looking Glass KVMFR

### Firmware Interoperability & Tooling
- [GSP 570.144W Firmware Analysis](GSP-570.144W-Firmware-Analysis.md)
- [Address Reference](Address-Reference.md)
- [risc-v-gsp-rm-debugger](Riscv-GSP-RM-Debugger.md): host-side RISC-V firmware runtime workbench (dev-only)
- Historical protocol analyses (kept for the record):
  [RPC Message Format](RPC-Message-Format.md),
  [BAR Emulation Specification](BAR-Emulation-Specification.md),
  [WPR Management](WPR-Management.md), [Migration Protocol](Migration-Protocol.md),
  [GSP RPC Emulation](GSP-RPC-Emulation.md), [Error Codes](Error-Codes.md),
  [vGPU-IO Integration Guide](vGPU-IO-Integration-Guide.md)

### Portability, Ecosystem, Projects & Contributing
- [Hardware and Software Matrix](Hardware-Software-Matrix.md): reference TU104, supported GB10, experimental GA102 and GB202
- [Porting vGSP](Porting-vGSP.md): separate silicon, memory, firmware, driver and transport changes
- [Guest Drivers and Operating Systems](Guest-Drivers-and-Operating-Systems.md): tested Linux/Windows driver and firmware pairs, Rust driver interoperability and A/B benchmarks
- [Developer Onboarding and Contributing](Developer-Onboarding.md): how to build, test, and contribute
- [Projects](Projects.md): ecosystem projects, `luke/open-iov-rs`, Looking Glass KVMFR, LIME, hypervisors
- [Looking Glass KVMFR](Looking-Glass-KVMFR.md): zero-copy shared-memory display relay (`IVSHMEM` / `LGMP`)
- [LIME Is Mediated Emulation](LIME-Is-Mediated-Emulation.md): virtualized ABI-isolation architecture
- [High Assurance Platform + AI and Collaboration](High-Assurance-Platform-AI-and-Collaboration.md): compartmentalized AI edge & collaboration
- [Glossary](Reference-Glossary.md)

---

## Historical Imports (Not Published From Here)

`GPU_Driver_Internals.md`, `GPU_Firmware.md`, `GPU_SBOM.md`,
`Virtual_IO_Internals.md` (superseded by live [`Virtual-IO-Internals.md`](Virtual-IO-Internals.md)),
`Glossary.md` (superseded by live [`Reference-Glossary.md`](Reference-Glossary.md)),
and `open-iov.org/` are 2021–2023 historical archive snapshots kept for reference.

## Publishing

Regenerate PNGs with `make -C wiki/diagrams` (PlantUML, Graphviz,
`rsvg-convert` and the Inter font family). Check each changed image at the
width specified in [`titles.json`](../tools/site/titles.json). The main page
uses [the README illustration](../assets/readme-topology.png) under the wiki
file name `Open-IOV-vGSP-Topology.png`.

Sources here are converted and published via [`../tools/site/`](../tools/site/README.md).
Site-only pages (`Main Page`, `Documentation`, `About`, `Community`, sidebar, templates)
live in [`../tools/site/pages/`](../tools/site/pages/). Every publish is recorded in
[`.publish-manifest.json`](.publish-manifest.json) and verified by
`tools/site/check_site.py`.
