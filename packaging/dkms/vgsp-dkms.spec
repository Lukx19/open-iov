# SPDX-License-Identifier: BSD-3-Clause
#
# Out-of-tree DKMS RPM for vgsp.ko on Enterprise Linux 10 (RHEL 10,
# AlmaLinux 10, Rocky Linux 10, CentOS Stream 10, Oracle Linux 10).
# DKMS comes from EPEL 10.
#
# From a release tag:   spectool -g -R vgsp-dkms.spec && rpmbuild -ba vgsp-dkms.spec
# From a working tree:  make dkms-rpm VERSION=<version>   (packaging/dkms/build-rpm.sh)

%global dkms_name       vgsp
%global upstream_url    https://github.com/arthurrasmusson/open-iov
%{!?_modprobedir:%global _modprobedir %{_prefix}/lib/modprobe.d}

Name:           vgsp-dkms
Version:        1.0.14
Release:        1%{?dist}
Summary:        Open-IOV vGSP VFIO mediated virtual GPU kernel module (DKMS)

# kernel/** is GPL-2.0 (see LICENSE); include/nv-vgpu-vfio-interface.h is MIT.
License:        GPL-2.0-only AND MIT
URL:            https://open-iov.org
Source0:        %{upstream_url}/archive/%{version}/open-iov-%{version}.tar.gz

BuildArch:      noarch

# BUILD_EXCLUSIVE_KERNEL_MIN in dkms.conf needs dkms >= 3.0.11. On EL10, dkms
# itself pulls in gcc, make and kernel-devel-matched for the installed kernels.
Requires:       dkms >= 3.0.11

%description
Out-of-tree DKMS source package for the vgsp kernel module, the Open-IOV
virtual GPU System Processor (vGSP) host VFIO mediated device driver for
GSP-capable NVIDIA GPUs. Enables unmodified Linux and Windows guest drivers
over KVM/QEMU with per-tenant VRAM isolation and physical silicon execution.

DKMS builds a release module (VGSP_DEBUG=0) for the running kernel and
rebuilds it on kernel updates. The module is not loaded automatically; see
README.vgsp-dkms.

%prep
%autosetup -n open-iov-%{version}

%build
cat > README.vgsp-dkms <<'EOF'
Open-IOV vGSP DKMS Kernel Module (vgsp %{version})
==================================================

This package installs the out-of-tree Open-IOV vGSP VFIO mediated device
kernel module sources into %{_usrsrc}/%{dkms_name}-%{version}/ and builds
vgsp.ko (release build, VGSP_DEBUG=0) via DKMS. DKMS rebuilds the module
when new kernels are installed (kernel-install plugin) and at boot
(dkms.service).

Check DKMS status:
  dkms status vgsp

Build for a kernel other than the running one:
  sudo dkms install -m %{dkms_name} -v %{version} -k <kernel-version>

Secure Boot:
  DKMS signs the module with its own key. Enroll the key once, then reboot
  and complete the enrollment in the MOK manager:
    sudo mokutil --import /var/lib/dkms/mok.pub

Loading:
  vgsp.ko is blacklisted for automatic loading by
  %{_modprobedir}/vgsp-dkms.conf: it declares PCI aliases for the GPUs it
  drives, so udev and DKMS would otherwise load it with default parameters,
  and a later "modprobe vgsp gsp_phys_gpu=1 ..." would then do nothing.
  Explicit loads still work, for example:
    sudo modprobe vgsp
  See https://open-iov.org for GPU-specific firmware and operational flags.
  To allow automatic loading, create an empty /etc/modprobe.d/vgsp-dkms.conf.

Project documentation:
  %{upstream_url}
  https://open-iov.org
EOF

%install
dest=%{buildroot}%{_usrsrc}/%{dkms_name}-%{version}
install -d "${dest}/include" "${dest}/architecture" "${dest}/version"

# Clean kernel module sources only (no build artifacts or unit test modules).
install -pm 0644 kernel/Makefile kernel/Kconfig kernel/*.c kernel/*.h "${dest}/"
rm -f "${dest}"/*.mod.c "${dest}/golden-mme-"*.h
install -pm 0644 kernel/include/*.h "${dest}/include/"
install -pm 0644 kernel/architecture/*.c kernel/architecture/*.h "${dest}/architecture/"
install -pm 0644 kernel/version/*.c kernel/version/*.h "${dest}/version/"

# Version-stamped dkms.conf.
sed -e 's/^PACKAGE_VERSION=.*/PACKAGE_VERSION="%{version}"/' kernel/dkms.conf > "${dest}/dkms.conf"
chmod 0644 "${dest}/dkms.conf"

install -d %{buildroot}%{_modprobedir}
cat > %{buildroot}%{_modprobedir}/vgsp-dkms.conf <<'EOF'
# Installed by vgsp-dkms. vgsp.ko declares PCI aliases for the GPUs it drives,
# so udev and DKMS (modprobe_on_install) would otherwise load it automatically
# with default parameters. Load it explicitly instead (modprobe/insmod or
# scripts/stack_manager.sh). To allow automatic loading, create an empty
# /etc/modprobe.d/vgsp-dkms.conf to override this file.
blacklist vgsp
EOF
chmod 0644 %{buildroot}%{_modprobedir}/vgsp-dkms.conf

%check
dest=%{buildroot}%{_usrsrc}/%{dkms_name}-%{version}
grep -qx 'PACKAGE_VERSION="%{version}"' "${dest}/dkms.conf"
# Every C object kbuild links into vgsp.ko must have its source staged.
objs=$(grep -E '^(vgsp-y[[:space:]]*[:+]?=|[[:space:]]+[[:alnum:]_/]+\.o)' "${dest}/Makefile" | grep -v 'rust/' | grep -o '[[:alnum:]_/]*\.o' | sort -u)
test -n "${objs}"
for obj in ${objs}; do
    test -f "${dest}/${obj%%.o}.c" || { echo "missing source for ${obj}" >&2; exit 1; }
done

%post
dkms add -m %{dkms_name} -v %{version} -q --rpm_safe_upgrade || :
# Build and install for the running kernel. --force rebuilds a module version
# that is already built (same-version package updates). Kernels installed
# later are handled by DKMS's kernel-install plugin and dkms.service.
if [ -e "/lib/modules/$(uname -r)/build/Makefile" ]; then
    dkms build -m %{dkms_name} -v %{version} --force || :
    dkms install -m %{dkms_name} -v %{version} --force || :
else
    echo "vgsp-dkms: no kernel headers for $(uname -r); install kernel-devel-$(uname -r)," \
         "then run: dkms install -m %{dkms_name} -v %{version}" >&2
fi

%preun
# Unregister this version from all kernels. On a same-version package update,
# --rpm_safe_upgrade makes DKMS skip this so the new build stays installed.
dkms remove -m %{dkms_name} -v %{version} -q --all --rpm_safe_upgrade || :

%files
%license LICENSE
%doc README.vgsp-dkms
%{_usrsrc}/%{dkms_name}-%{version}/
%{_modprobedir}/vgsp-dkms.conf

%changelog
* Tue Dec 29 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.14-1
- Merge and generalize PR #29 (credit: Lukas Jelinek / @Lukx19) across all supported consumer and workstation GPUs (TU104, GA10x, AD10x, GB202, GB10B): host-written GMMU v2 page directories (gsp_phys_hw_host_pd), direct VF MMU_INVALIDATE register writes (gsp_phys_tlb_direct, 0xb830b0), demand-paged BAR2/BAR3 mmap with range-only zap (bar2_mmap + bar2_zap_range), KVM VFIO_DEVICE_IOEVENTFD kernel doorbell handling (kernel/doorbell_eventfd.c), per-vGPU RCU FB page-ownership array (fb_own_array), idle-VAS invalidate deferral and WDDM release skip, lockless unmatched invalidate fast path, 10 us active RPC polling + register activity tracking, local ZBC reference latch, poll_yield for lazy-preemption hosts, deferred KVM intr_view resend, WDDM low-FB GDDR6 promotion from 64 KiB, physical PTIMER synchronization (NV_PTIMER_TIME_0/1 + NV_USERMODE_TIME_0/1 0xbb0080), stuck joined-channel group retention, and new vk_alloc/cu_alloc/bpftrace timeline tools
- Live A/B verified (1.0.13 vs 1.0.14) across 6 GPUs (TU104BM Linux 7.5 + Windows 10, RTX 3070 GA104, RTX 3090 GA102, RTX 4060 Ti 16GB AD106, RTX 4090 AD102, RTX 5090 GB202) with 0 GPU faults: texture upload 23x-153x faster on Linux (3.3x on Win10), 256 MiB alloc/free up to 27x/148x faster, Win10 small-job latency 2.15x lower (387 -> 180 us), multi-tenant + zero-scrub + 32-stream containment + vgsp_host_video=1 coexistence + clean bare-metal rebind PASS across all boards

* Tue Dec 29 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.13-1
- Merge and generalize PR #27 (credit: Lukas Jelinek / @Lukx19) across all supported consumer and workstation GPUs (TU104, GA10x, AD10x, GB202, GB10B): automatic discrete GPC clock floor (VGSP_CLK_FLOOR_AUTO via PERF_LIMIT_INPUT_PSTATE P0 POINT_MAX plus board override 1920 MHz on RTX A4000, CLK_GET_PUBLIC_DOMAIN_INFO_V2 1x/2x scaling, opt-in load-following gsp_phys_clk_idle_ms, and zero-safe clock scaling unit tests), 250 us warm polling tier (gsp_phys_verb_warm_ms=250), immediate guest FREE/DUP_OBJECT replies (VGSP_CAP_QUICK_FREE_REPLY), non-Blackwell WDDM paging CE lanes (VGSP_CAP_WDDM_PAGING_CE fixing Windows NVENC regression since 1.0.10), live GDDR6 reads for gsp_sema_service, strict USERD GDDR6 pin validation, and multi-frame GSP-RM reply stamping
- Fix host-video CeUtils zero-scrub coherency in gsp_phys_verbatim_fb_zero_if_gddr6() so freed host VIDMEM blocks return cleanly to SYSMEM for subsequent BAR1 ioremapped nvidia-uvm rings/USERDs (verified with 08-host-video.sh 8/8 and 3x back-to-back GL+CUDA+VK churn on TU104 Linux 7.5 with 0 warnings and 0 faults)
- Live-verified across 6 GPUs (TU104BM Linux 7.5 incl. Windows 10 Crysis Remastered + USB gamepad, RTX 3070 GA104, RTX 3090 GA102, RTX 4060 Ti 16GB AD106, RTX 4090 AD102, RTX 5090 GB202) with 0 GPU faults

* Sun Dec 27 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.12-1
- Merge and generalize PR #20 (credit: Lukas Jelinek / @Lukx19) across all supported consumer and workstation architectures (TU104, GA10x, AD10x, GB202, GB10B): lifetime safety, reconcile TLB batching, 64 GiB GDDR6 promotion, raw-mode guest GDDR6 compression, page-table/USERD block reclaim, WDDM dynamic channel moves and SW method strip, strict RM reply sequence matching, single-lane channel containment, 64 KiB low-FB GDDR6 promotion, board capability and kern-VAS unit tests, and vk_raster/vk_compr/vk_bigalloc/vk_game guest tests
- Add Ada Lovelace AD103/AD104/AD106/AD107 PCI IDs (including RTX 4060 Ti 8G/16G, RTX 4070 Laptop, RTX 4060, RTX 2000 Ada) and GB202 PRO IDs, plus <2 MiB AD10x MAIN context PT extension (fixing AD106 GOLDEN 0xc997 hang)
- Emulate Hopper/Blackwell NVC8B5_LAUNCH_DMA bit 23 fast-scrub in svc_scrub_ce_data() (fixing R580 PMA scrubber on GB202)
- Wire multi-instance NVENC0..2 and NVDEC0..2 descriptors, runlist tokens, allocation instance IDs, Blackwell video classes (0xcfb0/0xcfb7), and per-instance nonstall vectors (fixing floor-swept NVENC1/NVENC2 on RTX 4090)
- Add dynamic multi-VRAM pool discovery with consistent per-type max_instances scaling (verified on 16 GiB RTX 4060 Ti and 48 GiB RTX 4090 22x2G)
- Live-verified across 6 GPUs (TU104 Linux 7.5, RTX A4000 GA104, RTX 3090 GA102, RTX 4060 Ti 16GB AD106, RTX 4090 48GB AD102, RTX 5090 32GB GB202) with 0 GPU faults

* Sun Dec 27 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.11-1
- Move host NV_PDISP vblank/flip-notifier polling onto a dedicated vgsp-disp kthread (eliminating >15 ms display poll gaps during process churn: 42 -> 0, max gap 63.1 ms -> 1.0 ms)
- Lower host display GDDR6 promotion floor to 2 MiB with lockless BAR2 VIDMEM pinning, O(1) scanout skip, raster-beam fallback, and Blackwell EN1 head-timing IRQ support
- Move host-video physical HW lane bring-up onto an ordered async workqueue outside verbatim_lock, drop verbatim_lock across lane and in-place VAS mirror teardown, batch reconcile TLB invalidates, and add sub-ms host hrtimeout wakeup (cutting steady 60 Hz EGL frame latency 1.44 ms -> 0.32 ms, churn p95 20.1 ms -> 6.1 ms, idle kthread CPU 13.2% -> 6.2%)
- Fix multi-kernel DKMS header probes in kernel/Makefile using Kbuild $(srctree) (and pass KDIR/KVER in dkms.conf) and add /usr/lib/modprobe.d/vgsp-dkms.conf blacklist parity to .deb packages

* Sun Dec 27 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.10-1
- Add unmodified Linux 7.5 compatibility: Driver Core support_driver_override opt-in (zero TAINT_DRIVER_OVERRIDE), KVM page-track struct file * API (preserving trap-free intr_view), huge-vmap 4-KiB hybrid BAR0 PTE fix, BTF strip in elf-audit, and Rust mitigation flags
- Fix translated-IOMMU discrete SYSMEM/NISO DMA mapping and sysmem flush across Turing, Ampere, Ada, and Blackwell (DMAR_FAULTS=0)
- Fix Windows 11 on RTX 5090 (GB202, 10de:2b85, GitHub Issue #24) for both stock 572.83 and 621.47 drivers (D3D11/D3D12/OpenGL/Vulkan/CUDA PASS, 0 TDRs, 0 GPU faults)
- Fix GB202 16-GiB ReBAR vgsp_host_video=1 BAR1/BAR2 latching and dedicated async DMA CE selection (simultaneous Host + Guest 164.6 TFLOP/s PASS)
- Live-verified across Linux 7.5 + Linux 6.8 (TU104 17/17 PASS each) and RTX 3090, RTX 4090, RTX 5090 with 0 GPU faults

* Wed Dec 23 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.9-1
- Expand GDDR6 migration bounce buffer (1 MiB) and 32 MiB FB sliding window, cutting display scanout TLB invalidates ~99%
- Offload host-video scanout sync to dedicated WQ_HIGHPRI workqueue, replace HZ=250 jiffy VSync timers with ktime_get_ns(), and lower host display polling latency
- Cache DMA identity checks, add O(1) verbatim lane tick slot hints, default WDDM GDDR6 floor to 2 MiB, guard smart PTE skip to GB10B/WDDM, and skip redundant pte_dirty on GDDR6-only zero fills
- Re-validated across all 5 GPU generations (TU104, GA102, AD102, GB202, GB10) with 0 GPU faults

* Wed Dec 23 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.8-1
- Live-validated Ampere GA102 (RTX 3090), Ada Lovelace AD102 (RTX 4090), and Blackwell GB202 (RTX 5090) multi-tenant CUDA, Vulkan 7/7, OpenGL 2/2, zero-scrub, and clean zero-reboot rebind
- Promote host video output to built-in default (VGSP_HOST_VIDEO=1, runtime opt-in vgsp_host_video=1)
- Add upstream nova-core ABI v2 auxiliary-bus dual-backend + Linux 7.4 Rust patch, opt-in #![no_std] Rust isolation core (VGSP_RUST=1), and PR #17 sysmem flush hardening (credit: @mkmark, @zachshallbetter)

* Tue Dec 22 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.7-1
- Add Ampere GA10x support (RTX A4000/A5000/A6000, RTX 3070/3080/3090 family), sub-ms verbatim submit latency, non-stall IRQs, exact channels, GDDR6 scrub/quarantine, and WDDM scan hardening (credit: Lukas Jelinek / Lukx19 and mkmark)

* Sat Dec 19 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.6-1
- Remove all embedded Turing firmware/registry hex headers; load firmware via request_firmware()

* Thu Dec 17 2026 Arthur Hanson Rasmusson <arthur@vgpu.io> - 1.0.5-1
- Bump default version to 1.0.5 and exclude local golden-mme-*.h headers

* Mon Dec 14 2026 Jonáš Svatoš <jonas.svatos@nfa.cz> - 1.0.4-1
- Initial DKMS RPM for Enterprise Linux 10, mirroring vgsp-dkms .deb 1.0.4
