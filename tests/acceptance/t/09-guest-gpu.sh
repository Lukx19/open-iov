#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 09-guest-gpu.sh - guest GPU tests (tools/gpu-tests) in a running guest.
#
# Uses a guest that is already up; this test never starts or stops one.
#   GPU_TEST_GUEST  ssh target, e.g. ubuntu@127.0.0.1 (unset: SKIP)
#   GPU_TEST_PORT   ssh port (default 22)
#   GPU_TEST_KEY    ssh identity file (optional)
# Every program becomes one assertion (its exit status; 77 = SKIP). The
# nightly lane also collects benchmark numbers into gpu-bench.txt.
set -u
T_ID=guest-gpu
# shellcheck source=../lib.sh
. "$(dirname "$0")/../lib.sh"

if [ -z "${GPU_TEST_GUEST:-}" ]; then
    t_skip "guest GPU tests" "GPU_TEST_GUEST not set"
    t_finish
    exit $?
fi

args=(--guest "$GPU_TEST_GUEST" --port "${GPU_TEST_PORT:-22}" --logs "$ART/gpu-tests")
if [ -n "${GPU_TEST_KEY:-}" ]; then
    args+=(--key "$GPU_TEST_KEY")
fi
if [ "${ACCEPT_NIGHTLY:-0}" = "1" ]; then
    args+=(--bench "$ART/gpu-bench.txt")
fi

tap_log=$(log_file guest-gpu-tap)
rc=0
timeout -k 10 900 bash "$REPO/tools/gpu-tests/run.sh" "${args[@]}" >"$tap_log" 2>&1 || rc=$?

if grep -q '^Bail out!' "$tap_log"; then
    t_not_ok "guest GPU tests build in the guest" "see $tap_log"
elif [ "$rc" -eq 2 ]; then
    t_not_ok "guest GPU tests reach the guest" "see $tap_log"
fi
while IFS= read -r line; do
    case "$line" in
        "ok "*"# SKIP "*)
            name=${line#ok * - }
            t_skip "guest ${name%% # SKIP*}" "${line##*# SKIP }"
            ;;
        "ok "*) t_ok "guest ${line#ok * - }" ;;
        "not ok "*)
            name=${line#not ok * - }
            t_not_ok "guest ${name%% (*}" "${name#* (}"
            ;;
    esac
done <"$tap_log"
if [ -f "$ART/gpu-bench.txt" ]; then
    t_info bench "benchmark numbers in $ART/gpu-bench.txt"
fi
t_finish
