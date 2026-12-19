#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# run.sh - build and run the guest GPU tests, print TAP.
#
# Locally (inside a guest, or on a bare-metal reference host):
#   tools/gpu-tests/run.sh [--bench FILE] [--logs DIR] [--only "vk_chain vk_sync"]
# In a guest over SSH (copies the sources, builds and runs there, removes
# its temporary directory afterwards):
#   tools/gpu-tests/run.sh --guest user@host [--port N] [--key FILE] [--bench FILE] ...
#
# Every program runs with its fast defaults under a per-test timeout. A
# program's CHECK lines are echoed as TAP comments; its exit status decides
# the TAP line: 0 ok, 77 SKIP, anything else not ok. Benchmark numbers are
# only collected with --bench (each program gets -B; lines are prefixed with
# the program name). Exit status: 0 when no test failed, 1 otherwise,
# 2 on a usage or build error.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TESTS="vk_chain vk_sync vk_lat vk_semlat vk_pairs vk_upload vk_mapbw vk_cuda vk_churn gl_tri gl_rate vram_scan"
TEST_TIMEOUT="${GPU_TEST_TIMEOUT:-60}"

bench=""
logs=""
only=""
guest=""
port=22
key=""

usage() {
    sed -n '5,18p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
    --bench) bench="${2:?}"; shift 2 ;;
    --logs) logs="${2:?}"; shift 2 ;;
    --only) only="${2:?}"; shift 2 ;;
    --guest) guest="${2:?}"; shift 2 ;;
    --port) port="${2:?}"; shift 2 ;;
    --key) key="${2:?}"; shift 2 ;;
    -h | --help) usage; exit 0 ;;
    *) echo "run.sh: unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [ -n "$only" ]; then
    TESTS="$only"
fi

# The remote commands are built on this side on purpose: the only value
# expanded into them is the guest's own mktemp path, quoted with %q.
# shellcheck disable=SC2029
run_in_guest() {
    local ssh_opts=(-o BatchMode=yes -o ConnectTimeout=10 -p "$port")
    local remote q rc=0

    if [ -n "$key" ]; then
        ssh_opts+=(-i "$key")
    fi
    remote=$(ssh "${ssh_opts[@]}" "$guest" 'mktemp -d /tmp/gpu-tests.XXXXXX') || {
        echo "run.sh: cannot reach $guest" >&2
        exit 2
    }
    q=$(printf '%q' "$remote")
    # Sources only: the guest builds against its own driver and headers.
    tar -C "$HERE" --exclude=./build --exclude=./logs -czf - . |
        ssh "${ssh_opts[@]}" "$guest" "tar -C $q -xzf -"
    local args=(--only "$TESTS")
    if [ -n "$bench" ]; then
        args+=(--bench "$remote/bench.txt")
    fi
    ssh "${ssh_opts[@]}" "$guest" "bash $q/run.sh ${args[*]@Q}" || rc=$?
    if [ -n "$bench" ]; then
        ssh "${ssh_opts[@]}" "$guest" "cat $q/bench.txt 2>/dev/null" >>"$bench" || true
    fi
    if [ -n "$logs" ]; then
        mkdir -p "$logs"
        ssh "${ssh_opts[@]}" "$guest" "tar -C $q/logs -czf - ." | tar -C "$logs" -xzf - ||
            true
    fi
    ssh "${ssh_opts[@]}" "$guest" "rm -rf -- $q" || true
    return "$rc"
}

if [ -n "$guest" ]; then
    run_in_guest
    exit $?
fi

if [ -z "$logs" ]; then
    logs="$HERE/logs"
fi
mkdir -p "$logs"
out="$HERE/build"
if ! make -C "$HERE" OUT="$out" >"$logs/build.log" 2>&1; then
    echo "Bail out! build failed, see $logs/build.log"
    exit 2
fi

count=0
for t in $TESTS; do
    count=$((count + 1))
done
echo "1..$count"

failed=0
n=0
for t in $TESTS; do
    n=$((n + 1))
    exe="$out/$t"
    log="$logs/$t.log"
    if [ ! -x "$exe" ]; then
        echo "ok $n - $t # SKIP not built here (missing headers)"
        continue
    fi
    args=()
    tbench=""
    if [ -n "$bench" ]; then
        tbench="$logs/$t.bench"
        : >"$tbench"
        args+=(-B "$tbench")
    fi
    rc=0
    timeout -k 5 "$TEST_TIMEOUT" "$exe" "${args[@]}" >"$log" 2>"$logs/$t.err" || rc=$?
    sed -n 's/^\(CHECK\|SKIP\) /# \1 /p' "$log"
    if [ -n "$tbench" ] && [ -s "$tbench" ]; then
        sed "s/^/$t /" "$tbench" >>"$bench"
    fi
    case "$rc" in
    0) echo "ok $n - $t" ;;
    77) echo "ok $n - $t # SKIP $(sed -n 's/^SKIP //p' "$log" | head -n 1)" ;;
    124 | 137) echo "not ok $n - $t (timeout ${TEST_TIMEOUT}s)"; failed=1 ;;
    *) echo "not ok $n - $t (exit $rc, see $log)"; failed=1 ;;
    esac
done
exit "$failed"
