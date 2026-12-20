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

# Hardware-independent unit tests of kernel helpers that build in userspace.
ut_out="$ART/unit"
mkdir -p "$ut_out"
ut_log=$(log_file unit-pte-smart)
if cc -std=gnu11 -Wall -Wextra -Werror -I "$REPO/kernel" \
        -o "$ut_out/pte_smart_test" "$REPO/tests/unit/pte_smart_test.c" >"$ut_log" 2>&1 &&
        "$ut_out/pte_smart_test" >>"$ut_log" 2>&1; then
    t_ok "unit: page table walk skip decisions (gsp_phys_verb_pte_smart)"
else
    t_not_ok "unit: page table walk skip decisions (gsp_phys_verb_pte_smart)" "see $ut_log"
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

# Experimental opt-in build (VGSP_EXP_HOST_VIDEO=1) must compile cleanly with
# W=1 and expose the dual-gated module parameter.
exp_log=$(log_file "build-kernel-exp-host-video")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_EXP_HOST_VIDEO=1 VGSP_DEBUG=0 W=1 ) >"$exp_log" 2>&1; then
    exp_warns=$(grep -iE 'warning:|error:' "$exp_log" | grep -vE 'compiler differs' || true)
    if [ -z "$exp_warns" ] && modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_exp_host_video'; then
        t_ok "make VGSP_EXP_HOST_VIDEO=1 W=1 succeeds with 0 warnings and exposes vgsp_exp_host_video"
    else
        t_not_ok "make VGSP_EXP_HOST_VIDEO=1 W=1 succeeds with 0 warnings and exposes vgsp_exp_host_video" "see $exp_log"
    fi
else
    t_not_ok "make VGSP_EXP_HOST_VIDEO=1 W=1 succeeds with 0 warnings and exposes vgsp_exp_host_video" "see $exp_log"
fi

# Interrupt view opt-in build (VGSP_INTR_VIEW=1) must compile cleanly with
# W=1 and expose gsp_intr_view.
iv_name="make VGSP_INTR_VIEW=1 W=1 succeeds with 0 warnings and exposes gsp_intr_view"
iv_log=$(log_file "build-kernel-intr-view")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_INTR_VIEW=1 VGSP_DEBUG=0 W=1 ) >"$iv_log" 2>&1; then
    iv_warns=$(grep -iE 'warning:|error:' "$iv_log" | grep -vE 'compiler differs' || true)
    if [ -z "$iv_warns" ] && modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'gsp_intr_view'; then
        t_ok "$iv_name"
    else
        t_not_ok "$iv_name" "see $iv_log"
    fi
else
    t_not_ok "$iv_name" "see $iv_log"
fi

# Clean default build (VGSP_EXP_HOST_VIDEO=0) must succeed and compile out all
# experimental host video symbols and module parameters completely. The
# interrupt view (VGSP_INTR_VIEW=0) is compiled out too.
restore_log=$(log_file "build-kernel-restore-base")
if ( cd "$REPO/kernel" && make clean && timeout -k 10 900 make -j"$(nproc)" VGSP_DEBUG=0 ) >"$restore_log" 2>&1; then
    t_ok "clean default build (VGSP_EXP_HOST_VIDEO=0) succeeds"
else
    t_not_ok "clean default build (VGSP_EXP_HOST_VIDEO=0) succeeds" "see $restore_log"
fi

if modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_exp_host_video'; then
    t_not_ok "baseline vgsp.ko omits vgsp_exp_host_video parameter" "parameter leaked into default build"
else
    t_ok "baseline vgsp.ko omits vgsp_exp_host_video parameter"
fi

if modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'gsp_intr_view'; then
    t_not_ok "baseline vgsp.ko omits gsp_intr_view parameter" "parameter leaked into default build"
else
    t_ok "baseline vgsp.ko omits gsp_intr_view parameter"
fi

t_finish
