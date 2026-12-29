#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 01-build.sh - the full build is the first regression gate.  No root needed.
set -u
T_ID=build
. "$(dirname "$0")/../lib.sh"

build_one() {   # build_one <name> <make args...>
    local name="$1"; shift
    local log
    log=$(log_file "build-$name")
    if ( cd "$REPO" && timeout -k 10 900 make "$@" -j"$(nproc)" ) >"$log" 2>&1; then
        t_ok "make $* succeeds"
    else
        t_not_ok "make $* succeeds" "see $log"
    fi
}

build_one kernel kernel
build_one userspace userspace
build_one tests tests

for f in kernel/vgsp.ko kernel/tests/gsp_emulation_test.ko \
         userspace/tests/test_vgpu_userspace \
         userspace/tests/test_vgsp_regressions; do
    [ -f "$REPO/$f" ] && t_ok "build artifact: $f" || t_not_ok "build artifact: $f" "missing"
done

if "$REPO/userspace/tests/test_vgsp_regressions" >/dev/null 2>&1; then
    t_ok "host unit regressions (test_vgsp_regressions) PASS"
else
    t_not_ok "host unit regressions (test_vgsp_regressions) PASS" "unit test failed"
fi

# Guest GPU tests (tools/gpu-tests): every program whose headers are installed
# builds warning-free; groups without headers are reported as SKIP.
gt_out="$ART/gpu-tests-build"
gt_log=$(log_file build-gpu-tests)
if ( cd "$REPO/tools/gpu-tests" && timeout -k 10 300 make WERROR=1 OUT="$gt_out" ) >"$gt_log" 2>&1; then
    t_ok "tools/gpu-tests build with -Werror"
else
    t_not_ok "tools/gpu-tests build with -Werror" "see $gt_log"
fi
for group in vk gl; do
    case "$group" in
        vk) hdr=/usr/include/vulkan/vulkan.h; probe=vk_chain ;;
        gl) hdr=/usr/include/EGL/egl.h; probe=gl_tri ;;
    esac
    if [ ! -f "$hdr" ]; then
        t_skip "tools/gpu-tests $group programs built" "$hdr not installed"
    elif [ -x "$gt_out/$probe" ]; then
        t_ok "tools/gpu-tests $group programs built"
    else
        t_not_ok "tools/gpu-tests $group programs built" "$gt_out/$probe missing"
    fi
done
# The Windows set cross-compiles warning-free (mingw-w64, optional).
if have_cmd x86_64-w64-mingw32-gcc && [ -d /usr/include/vulkan ]; then
    gw_log=$(log_file build-gpu-tests-windows)
    if WERROR=1 timeout -k 10 300 "$REPO/tools/gpu-tests/windows/build.sh" "$gt_out/windows" \
        >"$gw_log" 2>&1; then
        t_ok "tools/gpu-tests Windows set cross-compiles with -Werror"
    else
        t_not_ok "tools/gpu-tests Windows set cross-compiles with -Werror" "see $gw_log"
    fi
else
    t_skip "tools/gpu-tests Windows set cross-compiles with -Werror" \
        "mingw-w64 or Vulkan headers not installed"
fi
if have_cmd clang-format; then
    if make -C "$REPO/tools/gpu-tests" check-format >"$(log_file format-gpu-tests)" 2>&1; then
        t_ok "tools/gpu-tests sources follow tools/.clang-format"
    else
        t_not_ok "tools/gpu-tests sources follow tools/.clang-format" "see $(log_file format-gpu-tests)"
    fi
else
    t_skip "tools/gpu-tests sources follow tools/.clang-format" "clang-format not installed"
fi

# Hardware-independent unit tests of kernel helpers that build in userspace.
ut_out="$ART/unit"
mkdir -p "$ut_out"
ut_log=$(log_file unit-scrub-push)
if cc -std=gnu11 -Wall -Wextra -Werror -I "$REPO/kernel" \
        -o "$ut_out/scrub_push_test" "$REPO/tests/unit/scrub_push_test.c" >"$ut_log" 2>&1 &&
        "$ut_out/scrub_push_test" >>"$ut_log" 2>&1; then
    t_ok "unit: scrub channel method header decoding"
else
    t_not_ok "unit: scrub channel method header decoding" "see $ut_log"
fi
ut_log=$(log_file unit-kern-vas)
if cc -std=gnu11 -Wall -Wextra -Werror -I "$REPO/kernel" \
        -o "$ut_out/kern_vas_test" "$REPO/tests/unit/kern_vas_test.c" >"$ut_log" 2>&1 &&
        "$ut_out/kern_vas_test" >>"$ut_log" 2>&1; then
    t_ok "unit: kernel VAS records (full table, collisions, FREE order, reuse)"
else
    t_not_ok "unit: kernel VAS records (full table, collisions, FREE order, reuse)" "see $ut_log"
fi
ut_log=$(log_file unit-clk-policy)
if cc -std=gnu11 -Wall -Wextra -Werror -I "$REPO/kernel/include" \
        -o "$ut_out/clk_policy_test" "$REPO/tests/unit/clk_policy_test.c" >"$ut_log" 2>&1 &&
        "$ut_out/clk_policy_test" >>"$ut_log" 2>&1; then
    t_ok "unit: GPU clock policy and load-following steps"
else
    t_not_ok "unit: GPU clock policy and load-following steps" "see $ut_log"
fi
ut_log=$(log_file unit-board-caps)
if "$REPO/tests/unit/lane-bounds.sh" "$REPO" >"$ut_out/lane_bounds.h" 2>"$ut_log" &&
        cc -std=gnu11 -Wall -Wextra -Werror -I "$REPO/kernel/include" -I "$ut_out" \
        -o "$ut_out/board_caps_test" "$REPO/tests/unit/board_caps_test.c" >>"$ut_log" 2>&1 &&
        "$ut_out/board_caps_test" >>"$ut_log" 2>&1; then
    t_ok "unit: board capabilities, VRAM budgets and lane limits"
else
    t_not_ok "unit: board capabilities, VRAM budgets and lane limits" "see $ut_log"
fi
if have_cmd clang-format; then
    if clang-format --style="file:$REPO/tools/.clang-format" --dry-run --Werror \
            "$REPO"/tests/unit/*.c >"$(log_file format-unit)" 2>&1; then
        t_ok "tests/unit sources follow tools/.clang-format"
    else
        t_not_ok "tests/unit sources follow tools/.clang-format" "see $(log_file format-unit)"
    fi
else
    t_skip "tests/unit sources follow tools/.clang-format" "clang-format not installed"
fi

# The shipped module may embed the public repo path (Kbuild does), but it
# must not carry a private study tree or private notes reference.
if strings "$REPO/kernel/vgsp.ko" | grep -qE 'nvidia-570\.144-reference|PRIVATE-|ARCHAEOLOGY'; then
    t_not_ok "vgsp.ko carries no private study references" "strings match"
else
    t_ok "vgsp.ko carries no private study references"
fi

# Default build (VGSP_HOST_VIDEO=1) must compile cleanly with W=1 and expose
# runtime opt-in vgsp_host_video plus legacy compat alias vgsp_exp_host_video.
hv1_log=$(log_file "build-kernel-host-video-default")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_DEBUG=0 W=1 ) >"$hv1_log" 2>&1; then
    hv1_warns=$(grep -iE 'warning:|error:' "$hv1_log" | grep -vE 'compiler differs|Skipping BTF' || true)
    if [ -z "$hv1_warns" ] && \
       modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_host_video' && \
       modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_exp_host_video'; then
        t_ok "default build (VGSP_HOST_VIDEO=1) W=1 succeeds with 0 warnings and exposes vgsp_host_video (+ legacy alias)"
    else
        t_not_ok "default build (VGSP_HOST_VIDEO=1) W=1 succeeds with 0 warnings and exposes vgsp_host_video (+ legacy alias)" "see $hv1_log"
    fi
else
    t_not_ok "default build (VGSP_HOST_VIDEO=1) W=1 succeeds with 0 warnings and exposes vgsp_host_video (+ legacy alias)" "see $hv1_log"
fi

# Opt-out build (VGSP_HOST_VIDEO=0) must compile cleanly with W=1 and omit all
# host video symbols and module parameters.
hv0_log=$(log_file "build-kernel-host-video-off")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_HOST_VIDEO=0 VGSP_DEBUG=0 W=1 ) >"$hv0_log" 2>&1; then
    hv0_warns=$(grep -iE 'warning:|error:' "$hv0_log" | grep -vE 'compiler differs|Skipping BTF' || true)
    if [ -z "$hv0_warns" ] && ! modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_host_video'; then
        t_ok "make VGSP_HOST_VIDEO=0 W=1 succeeds with 0 warnings and omits vgsp_host_video"
    else
        t_not_ok "make VGSP_HOST_VIDEO=0 W=1 succeeds with 0 warnings and omits vgsp_host_video" "see $hv0_log"
    fi
else
    t_not_ok "make VGSP_HOST_VIDEO=0 W=1 succeeds with 0 warnings and omits vgsp_host_video" "see $hv0_log"
fi

# Restore default build (VGSP_HOST_VIDEO=1 VGSP_NOVA_CORE=1 VGSP_DEBUG=0).
restore_log=$(log_file "build-kernel-restore-base")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_DEBUG=0 ) >"$restore_log" 2>&1; then
    t_ok "default build (VGSP_HOST_VIDEO=1) restored cleanly"
else
    t_not_ok "default build (VGSP_HOST_VIDEO=1) restored cleanly" "see $restore_log"
fi

# Verify nova-core auxiliary-bus client builds cleanly both enabled (default)
# and compiled out (VGSP_NOVA_CORE=0) under W=1.
if modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_phys_backend'; then
    t_ok "default vgsp.ko exposes vgsp_phys_backend (nova-core auxiliary client enabled)"
else
    t_not_ok "default vgsp.ko exposes vgsp_phys_backend (nova-core auxiliary client enabled)" "missing parameter"
fi

nova0_log=$(log_file "build-kernel-nova0")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_NOVA_CORE=0 VGSP_DEBUG=0 W=1 ) >"$nova0_log" 2>&1; then
    nova0_warns=$(grep -iE 'warning:|error:' "$nova0_log" | grep -vE 'compiler differs|Skipping BTF' || true)
    if [ -z "$nova0_warns" ] && ! modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_phys_backend'; then
        t_ok "make VGSP_NOVA_CORE=0 W=1 succeeds with 0 warnings and omits vgsp_phys_backend"
    else
        t_not_ok "make VGSP_NOVA_CORE=0 W=1 succeeds with 0 warnings and omits vgsp_phys_backend" "see $nova0_log"
    fi
else
    t_not_ok "make VGSP_NOVA_CORE=0 W=1 succeeds with 0 warnings and omits vgsp_phys_backend" "see $nova0_log"
fi

# Restore default build (VGSP_NOVA_CORE=1 VGSP_EXP_HOST_VIDEO=0 VGSP_DEBUG=0).
restore2_log=$(log_file "build-kernel-restore-default")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_DEBUG=0 ) >"$restore2_log" 2>&1; then
    t_ok "default build (VGSP_NOVA_CORE=1) restored cleanly"
else
    t_not_ok "default build (VGSP_NOVA_CORE=1) restored cleanly" "see $restore2_log"
fi

# The KVM interrupt register view (intr_view.c) is on by default on x86 and
# can be built out with VGSP_KVM_INTR_VIEW=0: that build must have 0 warnings
# and no gsp_intr_view, and the default build must have it again afterwards.
case "$(uname -m)" in
x86_64 | i?86)
    if modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'gsp_intr_view'; then
        t_ok "default vgsp.ko exposes gsp_intr_view (KVM interrupt view on x86)"
    else
        t_not_ok "default vgsp.ko exposes gsp_intr_view (KVM interrupt view on x86)" "missing parameter"
    fi
    iv0_log=$(log_file "build-kernel-intr-view-off")
    if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_KVM_INTR_VIEW=0 VGSP_DEBUG=0 W=1 ) >"$iv0_log" 2>&1; then
        iv0_warns=$(grep -iE 'warning:|error:' "$iv0_log" | grep -vE 'compiler differs|Skipping BTF' || true)
        if [ -z "$iv0_warns" ] && ! modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'gsp_intr_view'; then
            t_ok "make VGSP_KVM_INTR_VIEW=0 W=1 succeeds with 0 warnings and omits gsp_intr_view"
        else
            t_not_ok "make VGSP_KVM_INTR_VIEW=0 W=1 succeeds with 0 warnings and omits gsp_intr_view" "see $iv0_log"
        fi
    else
        t_not_ok "make VGSP_KVM_INTR_VIEW=0 W=1 succeeds with 0 warnings and omits gsp_intr_view" "see $iv0_log"
    fi
    iv_restore_log=$(log_file "build-kernel-restore-intr-view")
    if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_DEBUG=0 ) >"$iv_restore_log" 2>&1 &&
            modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'gsp_intr_view'; then
        t_ok "default build restored with gsp_intr_view after VGSP_KVM_INTR_VIEW=0"
    else
        t_not_ok "default build restored with gsp_intr_view after VGSP_KVM_INTR_VIEW=0" "see $iv_restore_log"
    fi
    ;;
*)
    t_skip "make VGSP_KVM_INTR_VIEW=0 W=1 succeeds with 0 warnings and omits gsp_intr_view" "not x86"
    ;;
esac

# Opt-in Rust isolation core tests & kernel build (skipped cleanly if rustc/cargo absent).
if command -v cargo >/dev/null 2>&1 && command -v rustc >/dev/null 2>&1; then
    rust_test_log=$(log_file "rust-cargo-test")
    if ( cd "$REPO/kernel/rust" && cargo test --offline ) >"$rust_test_log" 2>&1; then
        t_ok "Rust isolation crate unit tests (cargo test) PASS"
    else
        t_not_ok "Rust isolation crate unit tests (cargo test) PASS" "see $rust_test_log"
    fi

    rust_ko_log=$(log_file "build-kernel-rust1")
    if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_RUST=1 VGSP_DEBUG=0 W=1 ) >"$rust_ko_log" 2>&1; then
        rust_warns=$(grep -iE 'warning:|error:' "$rust_ko_log" | grep -vE 'compiler differs|Skipping BTF' || true)
        if [ -z "$rust_warns" ] && nm "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_rs_nova_validate_spec'; then
            t_ok "make VGSP_RUST=1 W=1 links #![no_std] Rust isolation core into vgsp.ko with 0 warnings"
        else
            t_not_ok "make VGSP_RUST=1 W=1 links #![no_std] Rust isolation core into vgsp.ko with 0 warnings" "see $rust_ko_log"
        fi
    else
        t_not_ok "make VGSP_RUST=1 W=1 links #![no_std] Rust isolation core into vgsp.ko with 0 warnings" "see $rust_ko_log"
    fi

    # Restore clean default C build (VGSP_RUST=0).
    rust_restore_log=$(log_file "build-kernel-rust-restore")
    if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_RUST=0 VGSP_DEBUG=0 ) >"$rust_restore_log" 2>&1; then
        t_ok "default C build restored after Rust opt-in"
    else
        t_not_ok "default C build restored after Rust opt-in" "see $rust_restore_log"
    fi
else
    t_skip "Rust isolation crate unit tests (cargo test) PASS" "cargo/rustc not installed"
    t_skip "make VGSP_RUST=1 W=1 links #![no_std] Rust isolation core into vgsp.ko with 0 warnings" "cargo/rustc not installed"
    t_skip "default C build restored after Rust opt-in" "Rust opt-in build skipped"
fi

t_finish
