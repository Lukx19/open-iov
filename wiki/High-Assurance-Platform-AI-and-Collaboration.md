# High Assurance Platform + AI and Collaboration

> **Scope.** The compartmentalized **High Assurance Platform + AI** deployment
> model that Open-IOV is built to enable, isolating untrusted AI-agent
> harnesses from local model inference, KV caches, and desktop/infrastructure
> compartments, plus how we collaborate with open-source projects, commercial
> teams, hardware vendors, and security auditors.
> Canonical source:
> [`../docs/08-ecosystem/high-assurance-platform-ai-and-collaboration.md`](../docs/08-ecosystem/high-assurance-platform-ai-and-collaboration.md).

**Architecture proposal, reviewed 16 December 2026.** Individual components
have been exercised; this is not a certification of the complete platform.

![Open-IOV Multi-Tenant Hardware Isolation: Platform IOMMU/SMMUv3 + Disjoint GMMU PDBs](diagrams/rendered/Open-IOV-Multi-Tenant-Isolation.png)

---

## 1. Motivation: Isolating Untrusted AI Agents From Local Models

Modern autonomous AI agents (coding agents, browser/computer-use agents,
tool-calling orchestrators) execute generated code and parse untrusted inputs.
Local inference servers, meanwhile, hold proprietary model weights, private
context, and KV caches. Running both in a flat container/process environment
shares a single host kernel and GPU driver boundary.

**High Assurance Platform + AI** proposes separating these roles across
VM boundaries on one node or a cluster:

* **Inference VM:** Runs stock vLLM, SGLang, or TensorRT-LLM over an Open-IOV
  mediated GPU with owner-scoped mappings. The platform DMA domain is a
  separate consideration from the GPU page directory.
* **Agent VM(s):** Execute untrusted code inside strictly capability-constrained
  VMs that reach the Inference VM only over a local, policy-controlled API
  channel. The design goal is to avoid mapping model state into an agent VM.
* **Desktop / Infrastructure VMs:** Run in separate compartments with optional
  OpenGL/Vulkan/CUDA acceleration via their own mediated vGPUs.
* **Attestable Boot Chain:** Designed to compose with measured boot
  ([TrenchBoot](https://trenchboot.org/)) and mandatory access control
  ([Xen](https://xenbits.xen.org/docs/) / [OpenXT Argo](https://openxt.org/) /
  [Qubes OS Air](https://www.qubes-os.org/doc/)).
* **Zero Patches Anywhere:** Stock NVIDIA drivers, stock inference servers, and
  unmodified hypervisors.

---

## 2. Trust boundaries and platform roadmap

| Milestone | Status | Details |
|---|---|---|
| Bare-metal-class CUDA, PyTorch, vLLM, OpenGL 4.6 & Vulkan 1.4 inside isolated Linux VMs | `[live]` | Verified on x86_64 Turing (`570.144`) and aarch64 Blackwell GB10 (`580.196.07`), including 2× DGX Spark `DeepSeek-V4.1-Flash-1017` (`TP=2`, ConnectX-7 RoCE `216.85 Gb/s` + `vhost-blk-uring`) at **96%–103%** BM prefill & **113%–144%** BM decode |
| Adversarial security hardening & boundary audit | `[wip]` | Fuzzing guest GSP-RM RPCs, pushbuffer sanitizers, and GMMU mirrors; strict per-channel reset containment; formal third-party audit before untrusted multi-tenant production |
| Capacity, fairness and scope | Mixed | [Memory admission](GMMU-Multi-Tenant-Protection.md) is implemented. Fairness and protection within a single shared application context are different problems. |
| Windows WDDM / DirectX guests | Tested on TU104 | [Windows 10 with stock drivers](DirectX.md). Other operating system and GPU combinations need separate tests. |
| Xen / OpenXT (Argo) / Qubes OS Air transports | `[planned]` | Emulation core is decoupled from VFIO/KVM transport |
| TrenchBoot measured boot-to-inference chain | `[planned]` | Hardware root-of-trust attestation |

---

## 3. Collaboration Models & Open-Source Licensing

Open-IOV is **BSD-3-Clause** for userspace libraries, tools (including
`tools/vhost-blk-uring`), scripts, and configuration, **GPL-2.0** for Linux
kernel modules (`kernel/**`), and **CC-BY-4.0** for published documentation: 
with no per-VM fees and no restrictive CLAs:

* **Hypervisor & OS maintainers (KVM, Xen, Qubes OS, OpenXT, Cloud Hypervisor):**
  Adopt Open-IOV as an independent IP block without hypervisor forks.
* **AI infrastructure teams:** Test and benchmark isolated vLLM, SGLang,
  TensorRT-LLM, RoCE RDMA, and `vhost-blk-uring` deployments
  ([`P2PDMA-and-RoCE-RDMA.md`](P2PDMA-and-RoCE-RDMA.md),
  [`Vhost-Blk-Uring-Storage.md`](Vhost-Blk-Uring-Storage.md)).
* **Security researchers & auditors:** Audit the host/guest boundary and break
  our validation rules: findings and fixes are published openly with credit.
* **Commercial integrators & GPU porters:** Ship Open-IOV commercially under
  BSD-3-Clause / GPL-2.0, sponsor GPU/driver targets, or contribute profiles
  via [`Developer-Onboarding.md`](Developer-Onboarding.md).

---

## 4. Related Pages

* [`Projects.md`](Projects.md): ecosystem projects, community RTX 3090 Rust fork, Looking Glass KVMFR, LIME.
* [GMMU Multi-Tenant Protection](GMMU-Multi-Tenant-Protection.md): isolation scope, mapping lifetime and open questions.
* [`Developer-Onboarding.md`](Developer-Onboarding.md): how to build, test, and contribute.
* [`../docs/08-ecosystem/high-assurance-platform-ai-and-collaboration.md`](../docs/08-ecosystem/high-assurance-platform-ai-and-collaboration.md): full architecture & trust-boundary table.
