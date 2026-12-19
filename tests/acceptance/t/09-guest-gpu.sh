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
# without exactly one valid TAP plan (1..N, N from 1 to 9999), with a result
# missing, repeated, outside the plan or not of the form "ok N - NAME", or
# whose runner fails without a failed program, is a failure of its own. The nightly lane also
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

# Returns 0 when $1 is a count from 1 to 9999 without leading zeros, so it
# cannot overflow and "1" and "01" cannot name the same program twice.
is_count() {
    case "$1" in
        [1-9] | [1-9][0-9] | [1-9][0-9][0-9] | [1-9][0-9][0-9][0-9]) return 0 ;;
    esac
    return 1
}

# Records the number of result line $1 ("ok N - NAME" or "not ok N - NAME").
# Returns 1 for a line without a valid number or a name, or a repeated number.
record_result() {
    local rest=${1#not ok }
    local num

    rest=${rest#ok }
    num=${rest%% *}
    if ! is_count "$num"; then
        return 1
    fi
    case "${rest#"$num"}" in
        " - "?*) ;;
        *) return 1 ;;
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

# One plan line "1..N" with a count N (at least one program).
plan_ok=0
if [ "$plans" -eq 1 ] && is_count "$plan"; then
    plan_ok=1
fi
# Every result number lies in 1..N.
in_plan=1
if [ "$plan_ok" -eq 1 ]; then
    for num in "${!seen[@]}"; do
        if [ "$num" -gt "$plan" ]; then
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
    [ "$reported" -ne "$plan" ]; then
    t_not_ok "guest GPU tests report each of the $plan programs once" \
        "$reported valid, $malformed malformed or repeated, runner exit $rc, see $tap_log"
elif [ "$rc" -ne 0 ] && [ "$failed" -eq 0 ]; then
    t_not_ok "guest GPU test runner exits cleanly" "exit $rc, see $tap_log"
fi
if [ -f "$ART/gpu-bench.txt" ]; then
    t_info bench "benchmark numbers in $ART/gpu-bench.txt"
fi
t_finish
