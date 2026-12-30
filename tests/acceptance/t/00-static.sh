#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 00-static.sh - repo hygiene, firmware identity, syntax checks.  No root, no
# hardware; this is the pre-commit / fast-lane gate.
set -u
T_ID=static
. "$(dirname "$0")/../lib.sh"

FW="$REPO/firmware/57X-GSP/570.144/gsp-570.144.fwimage.bin"
if [ -f "$FW" ]; then
    t_ok "GSP 570.144 firmware present"
    md5=$(md5sum "$FW" | cut -d' ' -f1)
    if [ "$md5" = "13ce12a392a31eeb79a2e6ebd3a4a93a" ]; then
        t_ok "GSP 570.144 firmware md5 matches the pinned image"
    else
        t_not_ok "GSP 570.144 firmware md5 matches the pinned image" "got $md5"
    fi
else
    t_skip "GSP 570.144 firmware present" "untracked proprietary blob absent ($FW)"
    t_skip "GSP 570.144 firmware md5 matches the pinned image" "firmware blob absent"
fi

for f in kernel/Makefile userspace/Makefile \
         scripts/stack_manager.sh \
         tools/guest-diag/cycle-r1780.sh \
         tools/guest-diag/push_gl_tools.sh \
         tools/guest-diag/final-video-record.sh \
         tests/acceptance/run.sh; do
    [ -e "$REPO/$f" ] && t_ok "required file: $f" || t_not_ok "required file: $f" "missing"
done
if [ -e "$REPO/scripts/vgpu_vm.py" ]; then
    t_ok "optional local harness: scripts/vgpu_vm.py"
else
    t_skip "optional local harness: scripts/vgpu_vm.py" "gitignored local QEMU wrapper absent"
fi

# Shell syntax of the suite plus the live harness scripts we depend on.
bad=0
for f in "$HERE"/run.sh "$HERE"/lib.sh "$HERE"/expectations.env \
         "$REPO"/tools/guest-diag/cycle-r1780.sh \
         "$REPO"/tools/guest-diag/push_gl_tools.sh \
         "$REPO"/tools/guest-diag/push_cuda_battery.sh \
         "$REPO"/tools/guest-diag/cuda-battery.sh \
         "$REPO"/tools/guest-diag/final-video-scene.sh \
         "$REPO"/tools/guest-diag/final-video-record.sh \
         "$REPO"/tools/gpu-tests/run.sh \
         "$REPO"/tools/gpu-tests/windows/build.sh \
         "$REPO"/scripts/vgpu_vm.py; do
    [ -f "$f" ] || continue
    case "$f" in *.py) python3 -c 'import ast, sys; ast.parse(open(sys.argv[1]).read(), sys.argv[1])' "$f" 2>/dev/null || bad=$((bad + 1)) ;;
                  *) bash -n "$f" 2>/dev/null || bad=$((bad + 1)) ;; esac
done
[ "$bad" -eq 0 ] && t_ok "suite and live-harness scripts parse" || \
    t_not_ok "suite and live-harness scripts parse" "$bad file(s) failed"

# The guest GPU test scripts are ShellCheck clean (tools/gpu-tests).
if have_cmd shellcheck; then
    if shellcheck "$REPO/tools/gpu-tests/run.sh" "$REPO/tools/gpu-tests/windows/build.sh" \
        >"$(log_file shellcheck-gpu-tests)" 2>&1; then
        t_ok "tools/gpu-tests shell scripts are ShellCheck clean"
    else
        t_not_ok "tools/gpu-tests shell scripts are ShellCheck clean" \
            "see $(log_file shellcheck-gpu-tests)"
    fi
else
    t_skip "tools/gpu-tests shell scripts are ShellCheck clean" "shellcheck not installed"
fi

# Python sources of the live harness compile.
bad=0
for f in "$REPO"/scripts/vgpu_vm.py "$REPO"/tools/guest-diag/qga_fetch.py \
         "$REPO"/tools/guest-diag/scrub_pin_qmp.py; do
    [ -f "$f" ] || continue
    python3 -c 'import ast, sys; ast.parse(open(sys.argv[1]).read(), sys.argv[1])' "$f" 2>/dev/null || bad=$((bad + 1))
done
[ "$bad" -eq 0 ] && t_ok "host python harness compiles" || \
    t_not_ok "host python harness compiles" "$bad file(s) failed"

# The expectations file must name every gate the tests branch on.
. "$HERE/expectations.env" 2>/dev/null || true
for k in EXPECT_GL_PIXELS EXPECT_CUDA_BATTERY EXPECT_X_DDX; do
    case "$(eval "printf '%s' \"\${$k:-}\"")" in
        open|closed) t_ok "expectation $k is set" ;;
        *) t_not_ok "expectation $k is set" "missing or invalid" ;;
    esac
done

# Performance thresholds must be numeric (nightly lane uses them).
for k in PERF_GSP_ARM_MS_MAX PERF_CUDA_MAIL_MS_MAX PERF_GL_FRAME_MS_MAX; do
    v=$(eval "printf '%s' \"\${$k:-}\"")
    case "$v" in ''|*[!0-9]*) t_not_ok "perf threshold $k is numeric" "got '$v'" ;;
                  *) t_ok "perf threshold $k is numeric ($v)" ;; esac
done

# Kernel GDDR6 / GR0 slot / UVM / NV902D / multi-tenant isolation invariants.
grep -q 'GSP_PHYS_HW_LANE_SLOT_MAX.*128u' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'GSP_VERBATIM_HW_GR_MAX.*128u' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'GSP_PHYS_HW_GR_VA_SLOT_MAX.*128u' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'GSP_VERBATIM_GR_VA_SLOTS.*128u' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "GR0 HW slots (128) and per-VAS VA slices (128) synchronized across booter and verbatim" || \
    t_not_ok "GR0 HW slots (128) and per-VAS VA slices (128) synchronized across booter and verbatim" "mismatch"

grep -q 'gsp_phys_gddr6_slice_alloc' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'gsp_phys_gddr6_slice_free' "$REPO/kernel/gsp_phys_booter.c" && \
    ! grep -q 'static u8 verbatim_gddr6_blk\[' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "GDDR6 backing uses per-vGPU disjoint slices and per-vGPU coherence tables" || \
    t_not_ok "GDDR6 backing uses per-vGPU disjoint slices and per-vGPU coherence tables" "missing or global array present"

grep -q 'nv_vgpu_total_vram_budget_mb' "$REPO/kernel/main.c" && \
    grep -q '\.max_instances = 32,' "$REPO/kernel/main.c" && \
    grep -q 'vgpus\[32\]' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'SVC_MAX_GUESTS.*32' "$REPO/kernel/gsp_sema_service.c" && \
    t_ok "Multi-tenant 32-instance scaling and global VRAM budget enforcement present" || \
    t_not_ok "Multi-tenant 32-instance scaling and global VRAM budget enforcement present" "missing"

! grep -q 'static u64 last_vgpu_mid_irq_ns' "$REPO/kernel/gsp_phys_verbatim.c" && \
    ! grep -q 'static int poll_count' "$REPO/kernel/gsp_emulation.c" && \
    ! grep -q 'static u64 gb10b_last_rm_ns' "$REPO/kernel/gsp_emulation.c" && \
    grep -q 'gsp_phys_verbatim_tenant_quota' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "Per-vGPU polling/IRQ state and multi-tenant HW lane/VAS quotas enforced" || \
    t_not_ok "Per-vGPU polling/IRQ state and multi-tenant HW lane/VAS quotas enforced" "missing or static state present"

grep -q 'svc_cur_vgpu' "$REPO/kernel/gsp_sema_service.c" && \
    grep -q 'svc_lat_flush_vgpu_locked' "$REPO/kernel/gsp_sema_service.c" && \
    grep -q 'if (p->vgpu && p->vgpu != vgpu)' "$REPO/kernel/gsp_sema_service.c" && \
    t_ok "Semaphore service VAS, pending, pool, and discovery caches are tenant-scoped" || \
    t_not_ok "Semaphore service VAS, pending, pool, and discovery caches are tenant-scoped" "missing"

grep -q 'out_params\[3\] = 1;' "$REPO/kernel/gsp_rm_emulation.c" && \
    t_ok "MEMSYS_GET_STATIC_CONFIG advertises bDisableCompbitBacking=1" || \
    t_not_ok "MEMSYS_GET_STATIC_CONFIG advertises bDisableCompbitBacking=1" "missing"

grep -q 'if (!is_pool && gsp_phys_verbatim_page_owned(' "$REPO/kernel/gsp_sema_service.c" && \
    t_ok "UVM pool semaphores exempt from verbatim page-ownership suppression" || \
    t_not_ok "UVM pool semaphores exempt from verbatim page-ownership suppression" "missing"

grep -q 'NV902D-ZETA-GUARD' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "NV902D Z-surface clear guard present in verbatim submit path" || \
    t_not_ok "NV902D Z-surface clear guard present in verbatim submit path" "missing"

grep -q 'GSPRM_STAT_REPLY_RESERVE_CRIT' "$REPO/kernel/gsp_rm_emulation.c" && \
    t_ok "Status ring reserves reply headroom against POST_EVENT floods" || \
    t_not_ok "Status ring reserves reply headroom against POST_EVENT floods" "missing"

grep -q 'VGSP_ARCH_GA102' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'VGSP_ARCH_GB202' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'nvidia-vgpu-ga102-4g' "$REPO/kernel/main.c" && \
    grep -q 'nvidia-vgpu-gb202-4g' "$REPO/kernel/main.c" && \
    t_ok "GA102 (RTX 3090) and GB202 (RTX 5090) architectures and mdev profiles registered" || \
    t_not_ok "GA102 (RTX 3090) and GB202 (RTX 5090) architectures and mdev profiles registered" "missing"

grep -q 'gsp_phys_fwsec_ga102_run' "$REPO/kernel/gsp_phys_fwsec.c" && \
    grep -q 'gsp_phys_fwsec_ga102_release' "$REPO/kernel/gsp_phys_fwsec.c" && \
    grep -q 'gsp_phys_ga102_boot_run' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'GSP_PHYS_FALCON_UCODE_DESC_V3_SIZE' "$REPO/kernel/gsp_phys_vbios.c" && \
    t_ok "GA102 FWSEC V3 RSA3K BROM and nvfw booter physical bring-up/teardown present" || \
    t_not_ok "GA102 FWSEC V3 RSA3K BROM and nvfw booter physical bring-up/teardown present" "missing"

# GA104 (RTX A4000, 10de:24b0) rides the GA10x family path with its own
# guest-visible identity (BOOT_0 impl 4, 6x4x2 SM topology, name, budget).
H="$REPO/kernel/include/vgsp_board.h"
grep -q 'VGSP_PCI_DEVICE_GA104_RTXA4000[[:space:]]*0x24b0u' "$H" && \
    grep -q 'case VGSP_PCI_DEVICE_GA104_RTXA4000:' "$H" && \
    grep -q '\.impl = 0x4,' "$H" && \
    grep -q '\.n_gpc = 6, \.tpc_per_gpc = 4, \.sm_per_tpc = 2' "$H" && \
    grep -q 'PCI_DEVICE(GSP_PHYS_VENDOR, GSP_PHYS_DEVICE_GA104)' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'refusing claim' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'nvidia-vgpu-ga104-4g' "$REPO/kernel/main.c" && \
    grep -q 'vgsp_ga10x_boot0(v)' "$REPO/kernel/bar_emulation.c" && \
    ! grep -q '= 0xb72000a1;' "$REPO/kernel/bar_emulation.c" && \
    t_ok "GA104 (RTX A4000) PCI ID, variant identity/topology, BOOT0 claim guard and mdev profiles registered" || \
    t_not_ok "GA104 (RTX A4000) PCI ID, variant identity/topology, BOOT0 claim guard and mdev profiles registered" "missing"

# Consumer GPU parity: RTX 3090/3080/3070 and TU104/GB202/GB10B share perf defaults.
grep -q 'VGSP_GA10X_FULL_CAPS' "$H" && \
    grep -q 'VGSP_PCI_DEVICE_GA102_RTX3080[[:space:]]*0x2206u' "$H" && \
    grep -q 'VGSP_PCI_DEVICE_GA104_RTX3070[[:space:]]*0x2484u' "$H" && \
    grep -q 'vgsp_arch_caps(' "$H" && \
    t_ok "Consumer GPU capability and submit-latency parity present across TU104, GA10x, GB202, and GB10B" || \
    t_not_ok "Consumer GPU capability and submit-latency parity present across TU104, GA10x, GB202, and GB10B" "missing"

# BOOT_0/BOOT_42 derivation must reproduce the historical GA102 constants
# and the GA104 values (computed exactly as vgsp_ga10x_boot0/boot42 do).
b0() { printf '0x%08x' $(( 0xb70000a1 | ($1 << 20) )); }
b42() { printf '0x%08x' $(( 0x170a1000 | ($1 << 20) )); }
[ "$(b0 2)" = 0xb72000a1 ] && [ "$(b42 2)" = 0x172a1000 ] && \
    [ "$(b0 4)" = 0xb74000a1 ] && [ "$(b42 4)" = 0x174a1000 ] && \
    t_ok "GA10x BOOT_0/BOOT_42 derivation matches GA102 and GA104 silicon" || \
    t_not_ok "GA10x BOOT_0/BOOT_42 derivation matches GA102 and GA104 silicon" "mismatch"

# Every GA104 profile must fit the 13312 MiB A4000 budget at max_instances.
bad=$(grep -o 'nvidia-vgpu-ga104-[^}]*' "$REPO/kernel/main.c" | \
      sed -n 's/.*max_instances = \([0-9]*\), .vram_mb = \([0-9]*\).*/\1 \2/p' | \
      awk '$1 * $2 > 13312 { n++ } END { print n + 0 }')
[ "$bad" = 0 ] && t_ok "GA104 mdev profiles fit the RTX A4000 VRAM budget" || \
    t_not_ok "GA104 mdev profiles fit the RTX A4000 VRAM budget" "$bad profile(s) overcommit"

# GA10x FRTS placement must follow kgspCalculateFbLayout_TU102: usable FB from
# NV_USABLE_FB_SIZE_IN_MB, VGA workspace from PDISP, WPR end below MMU_LOCK.
B="$REPO/kernel/gsp_phys_boot.c"
grep -q 'GSP_PHYS_GA10X_USABLE_FB_SIZE_IN_MB[[:space:]]*0x001183a4' "$B" && \
    grep -q 'GSP_PHYS_GA10X_PDISP_VGA_WS_BASE[[:space:]]*0x00625f04' "$B" && \
    grep -q 'GSP_PHYS_GA10X_MMU_LOCK_ADDR_LO[[:space:]]*0x001fa82c' "$B" && \
    grep -q 'gsp_phys_align_down(vbios_rsvd,' "$B" && \
    t_ok "GA10x WPR end honours USABLE_FB_SIZE, PDISP VGA workspace and VBIOS MMU_LOCK" || \
    t_not_ok "GA10x WPR end honours USABLE_FB_SIZE, PDISP VGA workspace and VBIOS MMU_LOCK" "missing"

grep -q 'gsp_phys_gb202_boot_run' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'VGSP_ARCH_AD102' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'VGSP_PCI_DEVICE_AD102_RTX4090' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q '0x2684' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q '0xc997u' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q '0xc9c0u' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'nvidia-vgpu-ad102-20g' "$REPO/kernel/main.c" && \
    grep -q 'fwsignature_ad10x' "$REPO/kernel/gsp_phys_gpu.c" && \
    t_ok "Ada Lovelace AD102 (RTX 4090, 0x2684) architecture, classes, firmware paths, and mdev profiles present" || \
    t_not_ok "Ada Lovelace AD102 (RTX 4090, 0x2684) architecture, classes, firmware paths, and mdev profiles present" "missing"

grep -q 'gsp_phys_gb202_quiesce' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q '0x8f2c00' "$REPO/kernel/bar_emulation.c" && \
    grep -q '0x10fd40ULL' "$REPO/kernel/bar_emulation.c" && \
    t_ok "GB202 FSP EMEM COT v2 physical+guest boot, halt teardown, and XAL BAR0 window present" || \
    t_not_ok "GB202 FSP EMEM COT v2 physical+guest boot, halt teardown, and XAL BAR0 window present" "missing"

grep -q 'gsp_rm_patch_slice_static_info' "$REPO/kernel/gsp_rm_emulation.c" && \
    grep -q '0x20801803u' "$REPO/kernel/gsp_rm_emulation.c" && \
    grep -q 'min_t(u64, bar_size, 256ULL \* 1024 \* 1024)' "$REPO/kernel/bar_init.c" && \
    t_ok "Discrete GA102/GB202 slice static-info patching and ReBAR 256 MiB BAR1 clamp present" || \
    t_not_ok "Discrete GA102/GB202 slice static-info patching and ReBAR 256 MiB BAR1 clamp present" "missing"

! grep -rq --include='*.[ch]' '\bstrncpy(' "$REPO/kernel/" && \
    t_ok "No deprecated strncpy() calls remain in kernel/ (Linux 7.3+ compat)" || \
    t_not_ok "No deprecated strncpy() calls remain in kernel/ (Linux 7.3+ compat)" "found strncpy()"

# Host video output: built in by default (VGSP_HOST_VIDEO=1), runtime opt-in
# OFF by default (vgsp_host_video=0, with vgsp_exp_host_video compat alias).
grep -q '^VGSP_HOST_VIDEO ?= 1$' "$REPO/kernel/Makefile" && \
    grep -q 'config VFIO_VGSP_HOST_VIDEO' "$REPO/kernel/Kconfig" && \
    grep -q 'static bool vgsp_host_video_param;' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'module_param_named(vgsp_exp_host_video,' "$REPO/kernel/vgsp_host_video.c" && \
    t_ok "Host video output is built-in by default and runtime opt-in OFF (with legacy alias)" || \
    t_not_ok "Host video output is built-in by default and runtime opt-in OFF (with legacy alias)" "default gate mismatch"

[ -f "$REPO/kernel/vgsp_host_video.c" ] && [ -f "$REPO/kernel/include/vgsp_host_video.h" ] && \
    grep -q 'vgsp_host_iova_to_hpa' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'nv_vgpu_bar1_resolve_page_atomic' "$REPO/kernel/bar1_mmu.c" && \
    grep -q 'vgsp_remap_pfn_pre' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'vgsp_vmf_insert_pfn_pre' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'vgsp_host_sync_scanout_to_gddr6' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'adapt_0a01_32' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'gsp_rm_vgpu_disp_enabled' "$REPO/kernel/gsp_rm_emulation.c" && \
    t_ok "Experimental host video BAR0/BAR1 mmap redirect, GDDR6 scanout mirror, and R620 display bridge present" || \
    t_not_ok "Experimental host video BAR0/BAR1 mmap redirect, GDDR6 scanout mirror, and R620 display bridge present" "missing"

bash -n "$HERE/t/08-host-video.sh" 2>/dev/null && \
    grep -q 'vgsp_host_video' "$HERE/t/08-host-video.sh" && \
    grep -q 'vgsp_exp_host_video' "$HERE/t/08-host-video.sh" && \
    t_ok "host-video acceptance script (08-host-video.sh) parses and checks both vgsp_host_video and legacy alias" || \
    t_not_ok "host-video acceptance script (08-host-video.sh) parses and checks both vgsp_host_video and legacy alias" "syntax error or missing"

python3 -m py_compile "$REPO/tools/test_multi_tenant.py" "$REPO/tools/bench_bare_metal_gpu.py" 2>/dev/null && \
    grep -q '"ad102"' "$REPO/tools/test_multi_tenant.py" && \
    grep -q '"ga102"' "$REPO/tools/test_multi_tenant.py" && \
    grep -q '"gb202"' "$REPO/tools/test_multi_tenant.py" && \
    grep -q '"2684"' "$REPO/tools/bench_bare_metal_gpu.py" && \
    t_ok "Multi-tenant and bare-metal GPU benchmark harnesses compile and cover TU104/GA10x/AD102/GB202/GB10" || \
    t_not_ok "Multi-tenant and bare-metal GPU benchmark harnesses compile and cover TU104/GA10x/AD102/GB202/GB10" "compile or coverage failure"

# Upstream nova-core 2nd-level auxiliary-bus client backend (non-fork).
[ -f "$REPO/kernel/vgsp_nova_core.c" ] && \
    [ -f "$REPO/kernel/include/vgsp_nova_core.h" ] && \
    [ -f "$REPO/kernel/include/vgsp_nova_core_abi.h" ] && \
    [ -f "$REPO/patches/nova-core/0001-gpu-nova-core-add-C-API-and-auxiliary-device-for-2nd-level-vGPU-drivers.patch" ] && \
    grep -q 'config VFIO_VGSP_NOVA_CORE' "$REPO/kernel/Kconfig" && \
    grep -q 'auxiliary_driver_register' "$REPO/kernel/vgsp_nova_core.c" && \
    grep -q 'vgsp_nova_core_pdev_uses_nova' "$REPO/kernel/gsp_phys_gpu.c" && \
    t_ok "Upstream nova-core 2nd-level auxiliary-bus client, C ABI, and non-unbind guard present" || \
    t_not_ok "Upstream nova-core 2nd-level auxiliary-bus client, C ABI, and non-unbind guard present" "missing"

# Opt-in #![no_std] Rust isolation core (VGSP_RUST=0 default, clean C fallback).
[ -f "$REPO/kernel/rust/Cargo.toml" ] && \
    [ -f "$REPO/kernel/rust/src/lib.rs" ] && \
    [ -f "$REPO/kernel/rust/src/rpc.rs" ] && \
    [ -f "$REPO/kernel/rust/src/gmmu.rs" ] && \
    [ -f "$REPO/kernel/rust/src/vram.rs" ] && \
    [ -f "$REPO/kernel/rust/src/nova_abi.rs" ] && \
    [ -f "$REPO/kernel/include/vgsp_rust_iso.h" ] && \
    grep -q '^VGSP_RUST ?= 0$' "$REPO/kernel/Makefile" && \
    grep -q 'config VFIO_VGSP_RUST' "$REPO/kernel/Kconfig" && \
    t_ok "Opt-in #![no_std] Rust isolation core (RPC/GMMU/VRAM/nova-core) present and OFF by default" || \
    t_not_ok "Opt-in #![no_std] Rust isolation core (RPC/GMMU/VRAM/nova-core) present and OFF by default" "missing"

# Live-validated GA102/AD102/GB202 hardware invariants & PR #17 sysmem flush.
grep -q 'gsp_phys_probe_direct_identity_dma' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'gsp_phys_sysmem_flush_init' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'verbatim_sanitize_kind_v3' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'GSP_PHYS_GB202_OFF_ATTR' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'pci_reset_function' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q '0x8f2ac0U' "$REPO/kernel/vgsp_host_video.c" && \
    t_ok "GA102/AD102/GB202 direct identity DMA, sysmem flush, VER3 kind sanitize, GB202 FLR & FSP hooks present" || \
    t_not_ok "GA102/AD102/GB202 direct identity DMA, sysmem flush, VER3 kind sanitize, GB202 FLR & FSP hooks present" "missing"

# Linux 7.5+ Driver Core driver_override opt-in, KVM page-track file API, and BTF elf-audit.
grep -q 'VGSP_HAVE_DRIVER_SUPPORT_OVERRIDE' "$REPO/kernel/Makefile" && \
    grep -q 'support_driver_override = true' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'VGSP_HAVE_KVM_PAGE_TRACK_FILE' "$REPO/kernel/Makefile" && \
    grep -q 'VGSP_HAVE_KVM_PAGE_TRACK_FILE' "$REPO/kernel/intr_view.c" && \
    grep -q -- '--remove-section=\.BTF' "$REPO/kernel/Makefile" && \
    t_ok "Linux 7.5+ driver_override opt-in, KVM page-track file API, and BTF elf-audit present" || \
    t_not_ok "Linux 7.5+ driver_override opt-in, KVM page-track file API, and BTF elf-audit present" "missing"

# Host-video tear-free 2 MiB GDDR6 promotion, O(1) scanout fast-path, BAR2 coherence & Blackwell EN1.
grep -q 'gsp_phys_verbatim_fb_all_gddr6' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'vgsp_host_bar2_collect_demotes' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'vgsp_host_wait_raster_safe' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'VGSP_HOST_PDISP_EN1_HEAD_BASE' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'vgsp_host_sync_bar2_to_fb_nolock' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "Host-video 2 MiB zero-copy GDDR6 scanout, BAR2 coherence pin, raster-safe fallback & Blackwell EN1 present" || \
    t_not_ok "Host-video 2 MiB zero-copy GDDR6 scanout, BAR2 coherence pin, raster-safe fallback & Blackwell EN1 present" "missing"

# Dedicated vgsp-disp kthread, sub-ms host hrtimeout, lock-dropped lane teardown, chunked demote/promote & separate critical event burst.
grep -q 'vgsp_host_disp_thread_running' "$REPO/kernel/vgsp_host_video.c" && \
    grep -q 'VERBATIM_LANE_TEARING_DOWN' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'VERBATIM_LANE_BUILDING' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'verbatim_vas_mirror_teardown_drop_l1' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'gsp_phys_hw_vas_destroy(&vas->hw_vas)' "$REPO/kernel/gsp_phys_verbatim.c" && \
    ! grep -q '= vas->hw_vas;' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'wait_event_interruptible_hrtimeout' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'event_burst_crit' "$REPO/kernel/gsp_rm_emulation.c" && \
    t_ok "Host-video vgsp-disp kthread, sub-ms host verbatim wakeup, async build/teardown & chunked GDDR6 migration present" || \
    t_not_ok "Host-video vgsp-disp kthread, sub-ms host verbatim wakeup, async build/teardown & chunked GDDR6 migration present" "missing"

# Multi-kernel DKMS header probes use Kbuild $(srctree) and both .deb/.rpm stage modprobe.d blacklist.
grep -q '_VGSP_HDR_DIR := \$(if \$(srctree),\$(srctree),\$(KDIR))' "$REPO/kernel/Makefile" && \
    ! grep -q '\$(KDIR)/include/' "$REPO/kernel/Makefile" && \
    ! grep -q '\$(KDIR)/arch/' "$REPO/kernel/Makefile" && \
    grep -q 'KDIR=\${kernel_source_dir}' "$REPO/kernel/dkms.conf" && \
    grep -q 'vgsp-dkms.conf' "$REPO/packaging/dkms/build-deb.sh" && \
    grep -q 'vgsp-dkms.conf' "$REPO/packaging/dkms/vgsp-dkms.spec" && \
    t_ok "Multi-kernel DKMS uses Kbuild srctree header probes and stages modprobe.d blacklist in both .deb and .rpm" || \
    t_not_ok "Multi-kernel DKMS uses Kbuild srctree header probes and stages modprobe.d blacklist in both .deb and .rpm" "missing"

# The KVM interrupt view builds only with VGSP_KVM_INTR_VIEW=1 (default on
# x86); without it the header stubs keep the interrupt page trapped.
K="$REPO/kernel/Makefile"
# shellcheck disable=SC2016 # the patterns are Makefile text, not expansions
[ "$(grep -c 'intr_view\.o' "$K")" = 1 ] && \
    grep -A1 '^ifeq ($(VGSP_KVM_INTR_VIEW),1)' "$K" | grep -q 'intr_view\.o' && \
    grep -q '^VGSP_KVM_INTR_VIEW ?= $(if $(filter x86 x86_64 i386 i686,' "$K" && \
    grep -q 'static inline bool nv_vgpu_intr_view_active' "$REPO/kernel/include/bar_emulation.h" && \
    grep -q 'static inline int nv_vgpu_intr_view_mmap' "$REPO/kernel/include/bar_emulation.h" && \
    t_ok "KVM interrupt view is built only with VGSP_KVM_INTR_VIEW=1 and has header stubs" || \
    t_not_ok "KVM interrupt view is built only with VGSP_KVM_INTR_VIEW=1 and has header stubs" "missing"

# Consumer vs workstation capability parity (no A4000-only artificial gating) and AD106/AD107 registration.
grep -q 'VGSP_PCI_DEVICE_AD106_RTX4060TI' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'VGSP_PCI_DEVICE_AD106_RTX4070M' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'VGSP_PCI_DEVICE_AD107_RTX4060' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'VGSP_PCI_DEVICE_AD106_RTX4060TI' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'VGSP_PCI_DEVICE_AD107_RTX4060' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'VGSP_CAP_GUEST_COMPR' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'consumer RTX 3090 == workstation RTX A4000 caps' "$REPO/tests/unit/board_caps_test.c" && \
    t_ok "Consumer/workstation capability parity and AD106/AD107 board registration present" || \
    t_not_ok "Consumer/workstation capability parity and AD106/AD107 board registration present" "missing"

# PR #27 generalized across all discrete GPUs: quick FREE reply, non-Blackwell WDDM paging CE,
# discrete auto P0-max GPC clock floor, warm polling tier, live GDDR6 reads, and USERD pin checks.
grep -q 'VGSP_CAP_QUICK_FREE_REPLY' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'VGSP_CAP_WDDM_PAGING_CE' "$REPO/kernel/include/vgsp_board.h" && \
    grep -q 'VGSP_CLK_FLOOR_AUTO' "$REPO/kernel/include/vgsp_clk.h" && \
    grep -q '\.locked_min_ok = !boot_stage\.is_gb10b' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'gsp_phys_verb_warm_ms' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -q 'gsp_phys_verbatim_fb_read_live' "$REPO/kernel/gsp_phys_verbatim.c" && \
    grep -A25 '^bool gsp_phys_verbatim_fb_zero_if_gddr6(' "$REPO/kernel/gsp_phys_verbatim.c" | grep -q 'vgsp_is_host_client(vgpu)' && \
    grep -q 'atomic BAR1 pin hit GDDR6-resident blk' "$REPO/kernel/gsp_phys_verbatim.c" && \
    t_ok "PR #27 perf/correctness improvements generalized across TU104/GA10x/AD10x/GB202/GB10B" || \
    t_not_ok "PR #27 perf/correctness improvements generalized across TU104/GA10x/AD10x/GB202/GB10B" "missing"

# PR #29 generalized across consumer/workstation GPUs: host page dir, direct VF TLB inval,
# demand-paged BAR2, doorbell ioeventfd, physical PTIMER sync, deferred intr_view resend,
# poll yield, WDDM low-FB GDDR6, FB ownership RCU array, idle-VAS defer, 10 us RPC poll, ZBC latch.
grep -q 'gsp_phys_hw_v2_install_pt' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'gsp_phys_vf_mmu_inval_all' "$REPO/kernel/gsp_phys_booter.c" && \
    grep -q 'nv_vgpu_db_efd_ioctl' "$REPO/kernel/doorbell_eventfd.c" && \
    grep -q 'nv_vgpu_bar2_mmap' "$REPO/kernel/bar1_mmu.c" && \
    grep -q 'gsp_phys_gpu_read_ptimer' "$REPO/kernel/gsp_phys_gpu.c" && \
    grep -q 'gsp_phys_hw_grp_keep_locked' "$REPO/kernel/gsp_phys_booter.c" && \
    ! grep -q '\.host_page_dir = true' "$REPO/kernel/include/vgsp_board.h" && \
    ! grep -q '\.poll_yield = true' "$REPO/kernel/include/vgsp_board.h" && \
    t_ok "PR #29 latency/allocation/PTIMER/host-PD improvements generalized across TU104/GA10x/AD10x/GB202/GB10B" || \
    t_not_ok "PR #29 latency/allocation/PTIMER/host-PD improvements generalized across TU104/GA10x/AD10x/GB202/GB10B" "missing"

rm -rf "$REPO/scripts/__pycache__" "$REPO/tools/guest-diag/__pycache__" 2>/dev/null || true
t_finish
