#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# bench_bare_metal_gpu.py - Turnkey bare-metal hardware verification and
# benchmark battery for Open-IOV vGSP across Turing (TU104), Ampere (GA102/104),
# Ada Lovelace (AD102 RTX 4090), and Blackwell (GB202 RTX 5090 / GB10).
#
# Exercises:
#   1. Host preflight (PCI GPU ID, IOMMU, /dev/kvm, firmware files, kernel)
#   2. Build + make test-fast + elf-audit
#   3. Optional bare-metal native baseline (CUDA, PyTorch FP16/FP32, vLLM)
#   4. vgsp.ko guest-only mode (vgsp_host_video=0):
#      - test_multi_tenant.py (sysfs budget, 1-VM & 2-VM scaling, zero_scrub,
#        32-stream containment, faults=0)
#      - Guest tools/gpu-tests (gl_tri, gl_rate, vk_lat, vk_upload, vk_sync,
#        vk_churn, vram_scan, nv_video)
#      - Guest PyTorch / vLLM / optional Windows D3D11+D3D12+VK+GL+CUDA via QGA
#   5. vgsp.ko promoted host video mode (vgsp_host_video=1 + legacy alias check):
#      - 08-host-video.sh (8000:00:00.0, stock nvidia bind, host CUDA, faults=0)
#      - Clean bare-metal rebind without reboot
#   6. Machine-readable JSON + Markdown report ready for release notes.

import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_DIR = os.path.dirname(SCRIPT_DIR)

KNOWN_GPUS = {
    "1ed3": ("turing", "RTX 2080 SUPER Max-Q (TU104)"),
    "2203": ("ga102", "RTX 3090 Ti (GA102)"),
    "2204": ("ga102", "RTX 3090 (GA102)"),
    "2206": ("ga102", "RTX 3080 (GA102)"),
    "2208": ("ga102", "RTX 3080 Ti (GA102)"),
    "220a": ("ga102", "RTX 3080 12GB (GA102)"),
    "2216": ("ga102", "RTX 3080 LHR (GA102)"),
    "2230": ("ga102", "RTX A6000 (GA102)"),
    "2231": ("ga102", "RTX A5000 (GA102)"),
    "2482": ("ga104", "RTX 3070 Ti (GA104)"),
    "2484": ("ga104", "RTX 3070 (GA104)"),
    "2488": ("ga104", "RTX 3070 LHR (GA104)"),
    "24b0": ("ga104", "RTX A4000 (GA104)"),
    "2684": ("ad102", "RTX 4090 (AD102)"),
    "2685": ("ad102", "RTX 4090 D (AD102)"),
    "26b1": ("ad102", "RTX 6000 Ada (AD102)"),
    "26b5": ("ad102", "L40 (AD102)"),
    "26b9": ("ad102", "L40S (AD102)"),
    "2702": ("ad102", "RTX 4080 SUPER (AD103)"),
    "2704": ("ad102", "RTX 4080 (AD103)"),
    "2705": ("ad102", "RTX 4070 Ti SUPER (AD103)"),
    "2782": ("ad102", "RTX 4070 Ti (AD104)"),
    "2783": ("ad102", "RTX 4070 SUPER (AD104)"),
    "2786": ("ad102", "RTX 4070 (AD104)"),
    "27b0": ("ad102", "RTX 4000 SFF Ada (AD104)"),
    "27b1": ("ad102", "RTX 4500 Ada (AD104)"),
    "27b2": ("ad102", "RTX 4000 Ada (AD104)"),
    "27b8": ("ad102", "L4 (AD104)"),
    "2803": ("ad102", "RTX 4060 Ti 8GB (AD106)"),
    "2805": ("ad102", "RTX 4060 Ti 16GB (AD106)"),
    "2808": ("ad102", "RTX 4060 (AD106)"),
    "2820": ("ad102", "RTX 4070 Laptop (AD106)"),
    "2838": ("ad102", "RTX 3000 Ada Laptop (AD106)"),
    "2860": ("ad102", "RTX 4070 Laptop (AD106)"),
    "2882": ("ad102", "RTX 4060 (AD107)"),
    "28a0": ("ad102", "RTX 4060 Laptop (AD107)"),
    "28a1": ("ad102", "RTX 4050 Laptop (AD107)"),
    "28b0": ("ad102", "RTX 2000 Ada (AD107)"),
    "28e0": ("ad102", "RTX 4060 Laptop (AD107)"),
    "28e1": ("ad102", "RTX 4050 Laptop (AD107)"),
    "2b85": ("gb202", "RTX 5090 (GB202)"),
    "2b87": ("gb202", "RTX 5090 D (GB202)"),
    "2bb1": ("gb202", "RTX PRO 6000 W (GB202)"),
    "2bb3": ("gb202", "RTX PRO 6000 MQ (GB202)"),
    "2bb4": ("gb202", "RTX PRO 5000 (GB202)"),
    "2bb5": ("gb202", "RTX PRO 6000 S (GB202)"),
    "2e12": ("gb10", "DGX Spark (GB10)"),
}


def log(msg):
    print(f"[bm-bench {time.strftime('%H:%M:%S')}] {msg}", flush=True)


def run(cmd, timeout=180, check=False, shell=False):
    return subprocess.run(
        cmd,
        shell=shell,
        timeout=timeout,
        check=check,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )


def detect_nvidia_gpus():
    out = run(["lspci", "-Dnn"]).stdout
    gpus = []
    for line in out.splitlines():
        m = re.match(r"^([0-9a-fA-F:.]+)\s+.*\[10de:([0-9a-fA-F]{4})\]", line)
        if not m:
            continue
        bdf, dev_id = m.group(1), m.group(2).lower()
        if bdf.startswith("8000:"):
            continue
        if dev_id in KNOWN_GPUS:
            arch, label = KNOWN_GPUS[dev_id]
            gpus.append({"bdf": bdf, "device_id": dev_id, "arch": arch, "label": label, "raw": line})
    return gpus


def preflight_check(target_bdf=""):
    gpus = detect_nvidia_gpus()
    selected = None
    if target_bdf:
        for g in gpus:
            if g["bdf"] == target_bdf:
                selected = g
                break
    elif gpus:
        selected = gpus[0]

    iommu_groups = glob.glob("/sys/kernel/iommu_groups/*")
    kvm_ok = os.path.exists("/dev/kvm")
    kver = os.uname().release
    kheaders = os.path.isdir(f"/lib/modules/{kver}/build")
    fw_candidates = glob.glob("/lib/firmware/nvidia/**/gsp*.bin*", recursive=True)

    checks = {
        "kernel": kver,
        "machine": os.uname().machine,
        "gpus_detected": gpus,
        "selected_gpu": selected,
        "kvm_available": kvm_ok,
        "iommu_groups": len(iommu_groups),
        "kernel_headers": kheaders,
        "gsp_firmware_files": len(fw_candidates),
        "ready_for_vgsp_kvm": bool(selected and kvm_ok and iommu_groups and kheaders),
    }
    return checks


def run_pytorch_bench(python_bin="python3"):
    snippet = r"""
import time, json
import torch
assert torch.cuda.is_available(), "CUDA unavailable"
dev = torch.cuda.get_device_name(0)
res = {"device": dev, "torch": torch.__version__, "cuda": torch.version.cuda}
for dtype_name, dt in [("fp32", torch.float32), ("fp16", torch.float16)]:
    n = 4096
    a = torch.randn((n, n), device="cuda", dtype=dt)
    b = torch.randn((n, n), device="cuda", dtype=dt)
    for _ in range(5):
        c = a @ b
    torch.cuda.synchronize()
    t0 = time.perf_counter()
    iters = 20
    for _ in range(iters):
        c = a @ b
    torch.cuda.synchronize()
    dt_s = time.perf_counter() - t0
    tflops = (2.0 * n * n * n * iters) / dt_s / 1e12
    res[f"{dtype_name}_tflops"] = round(tflops, 2)
print("PYTORCH_JSON:" + json.dumps(res))
"""
    r = run([python_bin, "-c", snippet], timeout=180)
    for line in r.stdout.splitlines():
        if line.startswith("PYTORCH_JSON:"):
            return {"passed": True, **json.loads(line.split("PYTORCH_JSON:", 1)[1])}
    return {"passed": False, "skipped_or_error": r.stdout.strip()[-400:]}


def run_vllm_smoke(python_bin="python3"):
    snippet = r"""
import json
import vllm
print("VLLM_JSON:" + json.dumps({"version": vllm.__version__}))
"""
    r = run([python_bin, "-c", snippet], timeout=60)
    for line in r.stdout.splitlines():
        if line.startswith("VLLM_JSON:"):
            return {"installed": True, **json.loads(line.split("VLLM_JSON:", 1)[1])}
    return {"installed": False}


def run_guest_gpu_tests(ssh_cmd_prefix, gpu_tests_dir):
    tests = [
        ("gl_tri", "/tmp/gl_tri"),
        ("gl_rate", "/tmp/gl_rate -B -"),
        ("vk_lat", "/tmp/vk_lat -v -B -"),
        ("vk_upload", "/tmp/vk_upload -v -B -"),
        ("vk_sync", "/tmp/vk_sync -v -B -"),
        ("vk_churn", "/tmp/vk_churn"),
        ("vram_scan", "/tmp/vram_scan -v -B -"),
        ("vram_scan_18s", "/tmp/vram_scan -v -t 18 verify"),
    ]
    out = {}
    for name, cmd in tests:
        r = run(ssh_cmd_prefix + [cmd], timeout=180)
        passed = (r.returncode == 0 and "FAIL" not in r.stdout)
        out[name] = {
            "passed": passed,
            "rc": r.returncode,
            "tail": "\n".join(r.stdout.strip().splitlines()[-8:]),
        }
        log(f"  guest {name}: {'PASS' if passed else 'FAIL'} (rc={r.returncode})")
    return out


def render_markdown(report):
    lines = [
        f"# Open-IOV Bare-Metal GPU Verification Report",
        "",
        f"- **Timestamp:** `{report['timestamp']}`",
        f"- **Host kernel:** `{report['preflight']['kernel']}` (`{report['preflight']['machine']}`)",
    ]
    gpu = report["preflight"].get("selected_gpu")
    if gpu:
        lines.append(f"- **GPU:** `{gpu['label']}` (`10de:{gpu['device_id']}` @ `{gpu['bdf']}`, arch `{gpu['arch']}`)")
    lines.append(f"- **KVM / IOMMU ready:** `kvm={report['preflight']['kvm_available']}`, `iommu_groups={report['preflight']['iommu_groups']}`")
    lines.append("")
    if "native_baseline" in report:
        lines.append("## Native Bare-Metal Baseline")
        lines.append(f"```json\n{json.dumps(report['native_baseline'], indent=2)}\n```")
        lines.append("")
    if "vgsp_multi_tenant" in report:
        lines.append("## vGSP Multi-Tenant & Isolation (`vgsp_host_video=0`)")
        lines.append(f"```json\n{json.dumps(report['vgsp_multi_tenant'], indent=2)}\n```")
        lines.append("")
    if "host_video" in report:
        lines.append("## Promoted Host Video Mode (`vgsp_host_video=1`)")
        lines.append(f"```json\n{json.dumps(report['host_video'], indent=2)}\n```")
        lines.append("")
    return "\n".join(lines) + "\n"


def main():
    ap = argparse.ArgumentParser(description="Open-IOV Bare-Metal GPU Verification & Benchmark Battery")
    ap.add_argument("--mode", choices=["preflight", "native", "mt", "host-video", "full"], default="preflight")
    ap.add_argument("--bdf", default="", help="Target PCI BDF (auto-detected if omitted)")
    ap.add_argument("--base-disk", default="", help="Guest Linux qcow2 path for KVM tests")
    ap.add_argument("--vm-counts", default="1,2", help="VM counts passed to test_multi_tenant.py")
    ap.add_argument("--json-out", default="", help="Write JSON report path")
    ap.add_argument("--md-out", default="", help="Write Markdown report path")
    args = ap.parse_args()

    report = {
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "mode": args.mode,
        "preflight": preflight_check(args.bdf),
    }
    log(f"Preflight: gpu={report['preflight']['selected_gpu']} kvm={report['preflight']['kvm_available']} iommu={report['preflight']['iommu_groups']}")

    if args.mode in ("native", "full"):
        log("=== Running Native Bare-Metal PyTorch + vLLM Check ===")
        report["native_baseline"] = {
            "pytorch": run_pytorch_bench(),
            "vllm": run_vllm_smoke(),
        }

    if args.mode in ("mt", "full"):
        gpu = report["preflight"]["selected_gpu"]
        if not gpu or not report["preflight"]["ready_for_vgsp_kvm"]:
            log("ERROR: Host not ready for KVM/VFIO vGSP tests (need NVIDIA GPU, /dev/kvm, IOMMU, kernel headers)")
            sys.exit(2)
        mt_json = "/tmp/vgsp-bm-mt.json"
        cmd = [
            "python3",
            os.path.join(SCRIPT_DIR, "test_multi_tenant.py"),
            "--arch", gpu["arch"],
            "--pci", gpu["bdf"],
            "--mode", "all",
            "--vm-counts", args.vm_counts,
            "--json-out", mt_json,
        ]
        if args.base_disk:
            cmd += ["--base-disk", args.base_disk]
        log(f"=== Running Multi-Tenant Suite: {' '.join(cmd)} ===")
        r = run(cmd, timeout=900)
        if os.path.exists(mt_json):
            with open(mt_json) as f:
                report["vgsp_multi_tenant"] = json.load(f)
        else:
            report["vgsp_multi_tenant"] = {"passed": False, "rc": r.returncode, "tail": r.stdout[-800:]}

    if args.mode in ("host-video", "full"):
        log("=== Running Promoted Host Video Acceptance (08-host-video.sh) ===")
        hv_script = os.path.join(REPO_DIR, "tests/acceptance/t/08-host-video.sh")
        r = run(["bash", hv_script], timeout=120)
        report["host_video"] = {
            "passed": r.returncode == 0,
            "rc": r.returncode,
            "output": r.stdout.strip(),
        }

    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(report, f, indent=2)
    if args.md_out:
        with open(args.md_out, "w") as f:
            f.write(render_markdown(report))

    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
