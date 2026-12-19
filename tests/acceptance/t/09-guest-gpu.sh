#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 09-guest-gpu.sh - guest GPU tests (tools/gpu-tests) in a running guest.
#
# Uses a guest that is already up; this test never starts or stops one.
#   GPU_TEST_GUEST  ssh target, e.g. ubuntu@127.0.0.1 (unset: SKIP)
#   GPU_TEST_PORT   ssh port (default 22)
#   GPU_TEST_KEY    ssh identity file (optional)
# Every program becomes one assertion (its exit status; 77 = SKIP). A run
# without exactly one valid TAP plan, with a result missing, repeated,
# malformed or outside the plan, or whose runner fails without a failed
# program, is a failure of its own. The nightly lane also
# collects benchmark numbers into gpu-bench.txt.
set -euo pipefail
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

plan=""
plans=0
reported=0
failed=0
malformed=0
declare -A seen=()

# Records the number of result line $1 ("ok N ..." or "not ok N ...").
# Returns 1 for a number that is missing, not decimal or repeated.
record_result() {
    local num=${1#not ok }

    num=${num#ok }
    num=${num%% *}
    case "$num" in
        "" | *[!0-9]*) return 1 ;;
    esac
    if [ -n "${seen[$num]:-}" ]; then
        return 1
    fi
    seen[$num]=1
}

while IFS= read -r line || [ -n "$line" ]; do
    line=${line%$'\r'}
    case "$line" in
        "1.."*)
            plans=$((plans + 1))
            plan=${line#1..}
            continue
            ;;
        "ok "* | "not ok "*)
            if ! record_result "$line"; then
                malformed=$((malformed + 1))
                continue
            fi
            ;;
        *) continue ;;
    esac
    case "$line" in
        "ok "*"# SKIP "*)
            reported=$((reported + 1))
            name=${line#ok * - }
            t_skip "guest ${name%% # SKIP*}" "${line##*# SKIP }"
            ;;
        "ok "*)
            reported=$((reported + 1))
            t_ok "guest ${line#ok * - }"
            ;;
        "not ok "*)
            reported=$((reported + 1))
            failed=$((failed + 1))
            name=${line#not ok * - }
            reason=${name#* (}
            t_not_ok "guest ${name%% (*}" "${reason%)}"
            ;;
    esac
done <"$tap_log"

# One plan line "1..N" with a decimal N.
plan_ok=0
if [ "$plans" -eq 1 ]; then
    case "$plan" in
        "" | *[!0-9]*) ;;
        *) plan_ok=1 ;;
    esac
fi
# Every result number lies in 1..N.
in_plan=1
if [ "$plan_ok" -eq 1 ]; then
    for num in "${!seen[@]}"; do
        if [ "$((10#$num))" -lt 1 ] || [ "$((10#$num))" -gt "$((10#$plan))" ]; then
            in_plan=0
        fi
    done
fi

if grep -q '^Bail out!' "$tap_log"; then
    t_not_ok "guest GPU tests build in the guest" "see $tap_log"
elif [ "$plan_ok" -eq 0 ]; then
    t_not_ok "guest GPU tests report one valid TAP plan" \
        "$plans plan lines, runner exit $rc, see $tap_log"
elif [ "$malformed" -ne 0 ] || [ "$in_plan" -eq 0 ] ||
    [ "$reported" -ne "$((10#$plan))" ]; then
    t_not_ok "guest GPU tests report each of the $plan programs once" \
        "$reported valid, $malformed malformed or repeated, runner exit $rc, see $tap_log"
elif [ "$rc" -ne 0 ] && [ "$failed" -eq 0 ]; then
    t_not_ok "guest GPU test runner exits cleanly" "exit $rc, see $tap_log"
fi
if [ -f "$ART/gpu-bench.txt" ]; then
    t_info bench "benchmark numbers in $ART/gpu-bench.txt"
fi
t_finish
