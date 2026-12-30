# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# run.ps1 - run the Windows guest GPU tests and print TAP.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File run.ps1 [-Only "vk_lat nv_video"]
#       [-Bench FILE] [-Logs DIR] [-TimeoutSec 60]
#
# Runs in the folder that holds the .exe files from build.sh (normally
# started by tools/gpu-tests/run.sh --windows over SSH). Same rules as the
# Linux run.sh: every program runs with its fast defaults under a timeout;
# exit 0 is "ok", 77 is "SKIP", anything else is "not ok"; CHECK and SKIP
# lines are echoed as TAP comments; -Bench collects "TEST KEY value unit"
# lines of the tests that passed (exit 0). Exit status: 0 when no test
# failed, 1 otherwise.

param(
    [string]$Only = "",
    [string]$Bench = "",
    [string]$Logs = "",
    [int]$TimeoutSec = 60
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$here = Split-Path -Parent $MyInvocation.MyCommand.Path

# Name, program and arguments of every test, in run order. Tests marked
# Optional (benchmarks) run only when -Only names them.
$all = @(
    @{ Name = "vk_bigalloc"; Exe = "vk_bigalloc.exe"; Args = "" },
    @{ Name = "vk_lat"; Exe = "vk_lat.exe"; Args = "" },
    @{ Name = "vk_semlat"; Exe = "vk_semlat.exe"; Args = "" },
    @{ Name = "vk_pairs"; Exe = "vk_pairs.exe"; Args = "" },
    @{ Name = "vk_upload"; Exe = "vk_upload.exe"; Args = "" },
    @{ Name = "vk_mapbw"; Exe = "vk_mapbw.exe"; Args = "" },
    @{ Name = "vk_churn"; Exe = "vk_churn.exe"; Args = "" },
    @{ Name = "d3d11_test"; Exe = "d3d11_test.exe"; Args = "" },
    @{ Name = "nv_video"; Exe = "nv_video.exe"; Args = "" },
    @{ Name = "nv_video_d3d11"; Exe = "nv_video.exe"; Args = "-i d3d11" },
    @{ Name = "vk_raster"; Exe = "vk_raster.exe"; Args = ""; Optional = $true },
    @{ Name = "vk_game"; Exe = "vk_game.exe"; Args = ""; Optional = $true },
    @{ Name = "vk_compr"; Exe = "vk_compr.exe"; Args = ""; Optional = $true },
    @{ Name = "vk_alloc"; Exe = "vk_alloc.exe"; Args = ""; Optional = $true },
    @{ Name = "cu_alloc"; Exe = "cu_alloc.exe"; Args = ""; Optional = $true }
)

if ($Only -ne "") {
    $wanted = $Only -split "\s+" | Where-Object { $_ -ne "" }
    foreach ($name in $wanted) {
        if (-not ($all | Where-Object { $_.Name -eq $name })) {
            Write-Error "run.ps1: unknown test: $name"
        }
    }
    $tests = @($all | Where-Object { $wanted -contains $_.Name })
} else {
    $tests = @($all | Where-Object { -not $_.ContainsKey("Optional") })
}
if ($Logs -eq "") {
    $Logs = Join-Path $here "logs"
}
New-Item -ItemType Directory -Force -Path $Logs | Out-Null
if ($Bench -ne "") {
    Set-Content -Path $Bench -Value $null -Encoding Ascii
}

# Starts one program with stdout and stderr in files; returns its exit code,
# or $null on a timeout (the program is stopped then).
function Invoke-Test([hashtable]$Test, [string]$Out, [string]$Err, [string]$TestBench) {
    $argList = @()
    if ($Test.Args -ne "") {
        $argList += $Test.Args -split " "
    }
    if ($TestBench -ne "") {
        $argList += @("-B", "`"$TestBench`"")
    }
    $start = @{
        FilePath = Join-Path $here $Test.Exe
        WorkingDirectory = $Logs
        RedirectStandardOutput = $Out
        RedirectStandardError = $Err
        NoNewWindow = $true
        PassThru = $true
    }
    if ($argList.Count -gt 0) {
        $start.ArgumentList = $argList
    }
    $proc = Start-Process @start
    # Reading the handle keeps the exit code available after the exit.
    $null = $proc.Handle
    if (-not $proc.WaitForExit($TimeoutSec * 1000)) {
        Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
        return $null
    }
    $proc.WaitForExit()
    return $proc.ExitCode
}

Write-Output "1..$($tests.Count)"
$failed = 0
$n = 0
foreach ($test in $tests) {
    $n++
    $name = $test.Name
    $out = Join-Path $Logs "$name.log"
    $err = Join-Path $Logs "$name.err"
    $testBench = ""
    if ($Bench -ne "") {
        $testBench = Join-Path $Logs "$name.bench"
        Set-Content -Path $testBench -Value $null -Encoding Ascii
    }
    if (-not (Test-Path (Join-Path $here $test.Exe))) {
        Write-Output "ok $n - $name # SKIP $($test.Exe) not built"
        continue
    }
    $rc = Invoke-Test $test $out $err $testBench
    $lines = @(Get-Content -Path $out -ErrorAction SilentlyContinue)
    foreach ($line in $lines) {
        if ($line -match "^(CHECK|SKIP) ") {
            Write-Output "# $line"
        }
    }
    if ($null -eq $rc) {
        Write-Output "not ok $n - $name (timeout ${TimeoutSec}s)"
        $failed = 1
    } elseif ($rc -eq 0) {
        Write-Output "ok $n - $name"
        # Only a test that passed publishes its numbers.
        if ($testBench -ne "" -and (Test-Path $testBench)) {
            Get-Content -Path $testBench | ForEach-Object { "$name $_" } |
                Add-Content -Path $Bench -Encoding Ascii
        }
    } elseif ($rc -eq 77) {
        $reason = ($lines | Where-Object { $_ -match "^SKIP " } | Select-Object -First 1)
        if ($null -eq $reason) {
            $reason = "SKIP"
        }
        Write-Output "ok $n - $name # $reason"
    } else {
        Write-Output "not ok $n - $name (exit $rc, see $out)"
        $failed = 1
    }
}
exit $failed
