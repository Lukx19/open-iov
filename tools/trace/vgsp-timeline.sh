#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# vgsp-timeline.sh - host timeline of the GPU work under vgsp.ko.
#
# Usage: sudo vgsp-timeline.sh [-p PID] [-d DELAY_MS] [-w WINDOW_MS]
#                              [-s SECONDS] [-o FILE]
#   -p PID        QEMU process id (default: the only qemu-system-x86_64)
#   -d DELAY_MS   wait before the timeline window (default 1000)
#   -w WINDOW_MS  length of the timeline window (default 5)
#   -s SECONDS    length of the whole run for the counts (default 4)
#   -o FILE       write the output to FILE instead of stdout
#
# Start the guest workload first (for example vk_lat), then this script. It
# prints every event of the window, then counts and call-time histograms of
# the whole run; see vgsp-timeline.bt for the events. Needs bpftrace, perl and a
# loaded vgsp module; exits 2 when a probe point is missing (renamed or
# inlined function) and names it.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SCRIPT="$HERE/vgsp-timeline.bt"
pid=""
delay=1000
window=5
seconds=4
out=""

usage() {
    sed -n '7,19p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

die() {
    echo "vgsp-timeline.sh: $*" >&2
    exit 2
}

# number OPTION VALUE MIN MAX: check that VALUE is a decimal whole number in
# [MIN, MAX] and set num to it. Leading zeros are read as decimal, not octal.
number() {
    [[ "$2" =~ ^[0-9]{1,9}$ ]] || die "$1 needs a whole number, not '$2'"
    num=$((10#$2))
    if [ "$num" -lt "$3" ] || [ "$num" -gt "$4" ]; then
        die "$1 must be between $3 and $4, not $num"
    fi
}

num=0
while getopts "p:d:w:s:o:h" opt; do
    case "$opt" in
    p) number -p "$OPTARG" 1 4194304; pid="$num" ;;
    d) number -d "$OPTARG" 0 3600000; delay="$num" ;;
    w) number -w "$OPTARG" 1 3600000; window="$num" ;;
    s) number -s "$OPTARG" 1 3600; seconds="$num" ;;
    o) out="$OPTARG" ;;
    h) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 0 ] || { usage >&2; exit 2; }

[ "$(id -u)" -eq 0 ] || die "needs root (bpftrace)"
command -v bpftrace >/dev/null || die "bpftrace not found"
command -v perl >/dev/null || die "perl not found"
[ -d /sys/module/vgsp ] || die "vgsp is not loaded"
if [ -z "$pid" ]; then
    pids=$(pgrep -x qemu-system-x86 || true)
    [ "$(wc -w <<<"$pids")" -eq 1 ] || die "give -p: found QEMU pids '${pids//$'\n'/ }'"
    pid=$pids
fi
[ -d "/proc/$pid" ] || die "no process $pid"
if [ $((seconds * 1000)) -lt $((delay + window)) ]; then
    die "-s $seconds is shorter than -d $delay plus -w $window"
fi

# Every kprobe in the script must exist as a function of the module: an exact
# name must match exactly (a compiler copy such as foo.constprop.0 cannot be
# attached as kprobe:foo), a name ending in '*' may match any suffix.
missing=""
while read -r fn; do
    if [[ "$fn" == *'*' ]]; then
        re="${fn%\*}[a-z0-9_.]*"
    else
        re="$fn"
    fi
    grep -qE "[[:space:]]${re}[[:space:]]+\\[vgsp\\]\$" /proc/kallsyms ||
        missing+=" $fn"
done < <(grep -oE 'kprobe:[a-z0-9_]+\*?' "$SCRIPT" | cut -d: -f2 | sort -u)
[ -z "$missing" ] || die "probe points missing from vgsp:$missing"

if [ -n "$out" ]; then
    exec >"$out"
fi
# bpftrace prints map keys in decimal: RM control commands and KVM exit
# reasons read better in hex.
bpftrace "$SCRIPT" "$pid" "$delay" "$window" "$seconds" |
    perl -pe 's/^(\@(?:rm_cmd|exit_reason)\[)(\d+)\]/sprintf("%s0x%x]", $1, $2)/e'
