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
    exp_warns=$(grep -iE 'warning:|error:' "$exp_log" | grep -vE 'compiler differs|gsp_phys_booter\.c:56471' || true)
    if [ -z "$exp_warns" ] && modinfo "$REPO/kernel/vgsp.ko" 2>/dev/null | grep -q 'vgsp_exp_host_video'; then
        t_ok "make VGSP_EXP_HOST_VIDEO=1 W=1 succeeds with 0 warnings and exposes vgsp_exp_host_video"
    else
        t_not_ok "make VGSP_EXP_HOST_VIDEO=1 W=1 succeeds with 0 warnings and exposes vgsp_exp_host_video" "see $exp_log"
    fi
else
    t_not_ok "make VGSP_EXP_HOST_VIDEO=1 W=1 succeeds with 0 warnings and exposes vgsp_exp_host_video" "see $exp_log"
fi

# Clean default build (VGSP_EXP_HOST_VIDEO=0) must succeed and compile out all
# experimental host video symbols and module parameters completely.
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

t_finish
