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
# without exactly one valid TAP plan (1..N), with a result missing, repeated,
# outside the plan or not of the form "ok N - NAME" / "not ok N - NAME", with
# an unterminated last line, or whose runner fails without a failed program,
# is a failure of its own, as is a missing or unreadable TAP log. N is 1 to
# 9999 without leading zeros; NAME starts with a character other than
# whitespace or "#" and names one program; it may be followed by
# " # SKIP [reason]" or, for a failure, " (reason)", and nothing else ends it.
# A line is read as a result when its first word is "ok", or it is "not"
# alone or followed by the word "ok"; other output (SSH banners,
# diagnostics) is ignored. A failure's reason is its last balanced "(...)". The nightly lane also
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
declare -A names=()
res_kind=""
res_name=""
res_reason=""
split_name=""

# Returns 0 when $1 is a count from 1 to 9999 without leading zeros, so it
# cannot overflow and "1" and "01" cannot name the same program twice.
is_count() {
    case "$1" in
        [1-9] | [1-9][0-9] | [1-9][0-9][0-9] | [1-9][0-9][0-9][0-9]) return 0 ;;
    esac
    return 1
}

# Returns 0 when line $1 looks like a result: its first word is "ok", or it
# is "not" alone or followed by the word "ok". Other lines (SSH banners,
# runner diagnostics, indented program output) are not results.
is_status_line() {
    local w1=""
    local w2=""

    case "$1" in
        [[:space:]]*) return 1 ;;
    esac
    read -r w1 w2 _ <<<"$1" || true
    case "$w1" in
        ok) return 0 ;;
        not)
            case "$w2" in
                "" | ok) return 0 ;;
            esac
            ;;
    esac
    return 1
}

# Splits failure text $1 that ends with ")" at the " (" that opens that
# last parenthesis, so parentheses inside the reason (a path) or inside the
# name stay where they belong. Sets split_name and res_reason. When the
# parentheses do not balance, the first " (" starts the reason.
split_reason() {
    local text=$1
    local depth=0
    local i
    local c

    split_name=$text
    for ((i = ${#text} - 1; i > 0; i--)); do
        c=${text:i:1}
        if [ "$c" = ")" ]; then
            depth=$((depth + 1))
        elif [ "$c" = "(" ]; then
            depth=$((depth - 1))
            if [ "$depth" -eq 0 ]; then
                if [ "${text:i-1:1}" = " " ]; then
                    split_name=${text:0:i-1}
                    res_reason=${text:i+1}
                    res_reason=${res_reason%)}
                fi
                return 0
            fi
        fi
    done
    split_name=${text%% (*}
    res_reason=${text#* (}
    res_reason=${res_reason%)}
}

# Parses result line $1 ("ok N - NAME", "ok N - NAME # SKIP reason" or
# "not ok N - NAME (reason)") into res_kind (ok, skip or fail), res_name and
# res_reason. Returns 1 for a line without a valid number or name, or a
# repeated number or name.
record_result() {
    local rest
    local num
    local name

    res_reason=""
    case "$1" in
        "not ok "*)
            rest=${1#not ok }
            res_kind=fail
            ;;
        "ok "*)
            rest=${1#ok }
            res_kind=ok
            ;;
        *) return 1 ;;
    esac
    num=${rest%% *}
    if ! is_count "$num"; then
        return 1
    fi
    rest=${rest#"$num"}
    case "$rest" in
        " - "[![:space:]#]*) ;;
        *) return 1 ;;
    esac
    name=${rest#" - "}
    # Only the documented suffixes end the name.
    case "$res_kind:$name" in
        "ok:"*" # SKIP "*)
            res_kind=skip
            res_reason=${name#* # SKIP }
            name=${name%% # SKIP *}
            ;;
        "ok:"*" # SKIP")
            res_kind=skip
            name=${name% # SKIP}
            ;;
        "fail:"*" ("*")")
            split_reason "$name"
            name=$split_name
            ;;
    esac
    name=${name%"${name##*[![:space:]]}"}
    if [ -z "$name" ] || [ -n "${seen[$num]:-}" ] ||
        [ -n "${names[$name]:-}" ]; then
        return 1
    fi
    seen[$num]=1
    names[$name]=1
    res_name=$name
}

if [ ! -f "$tap_log" ] || [ ! -r "$tap_log" ]; then
    t_not_ok "guest GPU tests write a TAP log" "runner exit $rc, no readable $tap_log"
    t_finish
    exit $?
fi

while :; do
    line=""
    if ! IFS= read -r line; then
        if [ -z "$line" ]; then
            break
        fi
        # An unterminated last line is cut-off output, not a result.
        malformed=$((malformed + 1))
        break
    fi
    line=${line%$'\r'}
    case "$line" in
        "1.."*)
            plans=$((plans + 1))
            plan=${line#1..}
            continue
            ;;
        *)
            if ! is_status_line "$line"; then
                continue
            fi
            if ! record_result "$line"; then
                malformed=$((malformed + 1))
                continue
            fi
            ;;
    esac
    reported=$((reported + 1))
    case "$res_kind" in
        skip)
            t_skip "guest $res_name" "$res_reason"
            ;;
        ok)
            t_ok "guest $res_name"
            ;;
        fail)
            failed=$((failed + 1))
            t_not_ok "guest $res_name" "$res_reason"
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
