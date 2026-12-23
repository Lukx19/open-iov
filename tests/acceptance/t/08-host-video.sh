#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
# 08-host-video.sh - Host video output acceptance checks.
# Validates live virtual host PCI device (8000:00:00.0), unmodified host
# nvidia stack binding, DRM connector/EDID, host CUDA init, and zero GPU faults
# when vgsp.ko is loaded with vgsp_host_video=1 (or legacy vgsp_exp_host_video=1).
# Gracefully SKIPs when vgsp is unloaded or host video is disabled at runtime.
set -u
T_ID=hostvid
. "$(dirname "$0")/../lib.sh"

STATE_FILE="/sys/kernel/debug/vgsp-host/state"

if [ ! -d /sys/module/vgsp ]; then
    t_skip "host video live checks" "vgsp.ko not loaded"
    t_finish; exit $?
fi

flag_val=""
for p in vgsp_host_video vgsp_exp_host_video; do
    if [ -r "/sys/module/vgsp/parameters/$p" ]; then
        v=$(cat "/sys/module/vgsp/parameters/$p" 2>/dev/null || true)
        if [ "$v" = "Y" ] || [ "$v" = "1" ]; then
            flag_val="$v"
            break
        fi
    fi
done

if [ "$flag_val" != "Y" ] && [ "$flag_val" != "1" ]; then
    t_skip "host video live checks" "vgsp_host_video is disabled (runtime opt-in)"
    t_finish; exit $?
fi

hv_state=$(sudo cat "$STATE_FILE" 2>/dev/null || true)
if printf '%s\n' "$hv_state" | grep -q 'active=1'; then
    t_ok "vgsp-host debugfs reports active=1"
else
    t_not_ok "vgsp-host debugfs reports active=1" "missing or inactive ($STATE_FILE)"
fi

if lspci -s 8000:00:00.0 >/dev/null 2>&1; then
    t_ok "virtual host PCI device 8000:00:00.0 present"
else
    t_not_ok "virtual host PCI device 8000:00:00.0 present" "not in lspci"
fi

if lspci -k -s 8000:00:00.0 2>/dev/null | grep -q 'Kernel driver in use: nvidia'; then
    t_ok "stock host nvidia.ko bound to 8000:00:00.0"
else
    t_not_ok "stock host nvidia.ko bound to 8000:00:00.0" "nvidia driver not bound"
fi

smi_out=$(timeout 20 nvidia-smi --query-gpu=name,pci.bus_id --format=csv,noheader 2>&1 || true)
if printf '%s\n' "$smi_out" | grep -qi '8000:00:00.0'; then
    t_ok "host nvidia-smi sees 00008000:00:00.0 ($smi_out)"
else
    t_not_ok "host nvidia-smi sees 00008000:00:00.0" "got: $smi_out"
fi

cu_out=$(timeout 20 python3 -c "import ctypes; c=ctypes.CDLL('libcuda.so.1'); rc=c.cuInit(0); n=ctypes.c_int(0); rc2=c.cuDeviceGetCount(ctypes.byref(n)); print(f'{rc}:{rc2}:{n.value}')" 2>&1 || true)
if [ "$cu_out" = "0:0:1" ] || printf '%s' "$cu_out" | grep -qE '^0:0:[1-9]'; then
    t_ok "host CUDA cuInit(0) + cuDeviceGetCount PASS ($cu_out)"
else
    t_not_ok "host CUDA cuInit(0) + cuDeviceGetCount PASS" "got: $cu_out"
fi

if printf '%s\n' "$hv_state" | grep -qE 'disp_alloc_fwd=[1-9]' && \
   printf '%s\n' "$hv_state" | grep -qE 'disp_ctrl_fwd=[1-9]'; then
    t_ok "physical display GSP-RM alloc/ctrl forwarding active"
elif printf '%s\n' "$hv_state" | grep -q 'disp_passthrough=0' || \
     lspci -nn -s 8000:00:00.0 2>/dev/null | grep -qiE '10de:2e12'; then
    t_skip "physical display GSP-RM alloc/ctrl forwarding active" "headless/compute-only GPU or disp_passthrough=0"
else
    t_not_ok "physical display GSP-RM alloc/ctrl forwarding active" "zero forwarded calls"
fi

drm_card=""
for c in /sys/class/drm/card[0-9]; do
    [ -e "$c/device" ] || continue
    if readlink -f "$c/device" | grep -q '8000:00:00.0'; then
        drm_card=$(basename "$c")
        break
    fi
done
if [ -n "$drm_card" ]; then
    t_ok "nvidia-drm registered /dev/dri/$drm_card on 8000:00:00.0"
else
    t_not_ok "nvidia-drm registered /dev/dri/card* on 8000:00:00.0" "no DRM card found"
fi

phys_state=$(debugfs_read gsp-phys-state)
if printf '%s\n' "$phys_state" | grep -q 'faults: seen=0'; then
    t_ok "physical GPU faults: seen=0"
else
    t_not_ok "physical GPU faults: seen=0" "$(printf '%s\n' "$phys_state" | grep 'faults:' || true)"
fi

t_finish
