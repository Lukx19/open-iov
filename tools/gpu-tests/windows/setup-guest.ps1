# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# setup-guest.ps1 - prepare a Windows 10/11 guest for the GPU tests.
#
# Run once in the guest from an elevated PowerShell (as Administrator):
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File setup-guest.ps1 -PublicKeyFile C:\id.pub
#   powershell -NoProfile -ExecutionPolicy Bypass -File setup-guest.ps1 -CheckOnly
#
# Without -CheckOnly it:
#   - installs and starts the OpenSSH server (Windows optional feature; this
#     needs Windows Update, see README.md for an offline installer), opens
#     TCP port 22 and makes PowerShell the SSH shell;
#   - authorises the public key in -PublicKeyFile for administrators
#     (C:\ProgramData\ssh\administrators_authorized_keys);
#   - sets EnableGpuFirmware=1 in the driver key of every NVIDIA adapter
#     instance: the Windows driver starts the vGPU only with GSP firmware,
#     which it does not use by default on a WDDM adapter (without it the
#     adapter stops with Code 43). Windows creates a new instance, without
#     the value, whenever the vGPU appears at another PCI location, so run
#     this again after changing the VM's PCI layout. Takes effect after a
#     clean restart (shut down from inside the guest: a killed VM loses it);
#   - turns off sleep, monitor timeout and hibernation, so a long run is not
#     cut off;
#   - on a guest with 8 logical processors and unless -KeepInterruptAffinity,
#     sends the interrupts of every NVIDIA adapter instance to processors 1-7
#     (interrupt affinity policy IrqPolicySpecifiedProcessors, mask 0xfe). By
#     default Windows sends the MSI to all processors, which with 8 vCPUs is
#     logical destination 0xff: KVM treats that as a broadcast and delivers it
#     from a work item, a few microseconds later. Other processor counts are
#     not measured and are left alone. Takes effect after a restart.
# Then, and with -CheckOnly alone, it checks what the tests need: an NVIDIA
# adapter without errors and with EnableGpuFirmware=1, an emulated display
# adapter next to it (the vGPU has no display; when it is the only adapter
# Windows resets its driver every ~30 s), the driver's nvcuda.dll,
# nvEncodeAPI64.dll, nvcuvid.dll and vulkan-1.dll, d3dcompiler_47.dll, and a
# running sshd.
# Exit status: 0 when every check passed, 1 otherwise.

param(
    [string]$PublicKeyFile = "",
    [switch]$CheckOnly,
    [switch]$KeepInterruptAffinity
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

function Test-Administrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Install-SshServer {
    $capability = Get-WindowsCapability -Online -Name "OpenSSH.Server*" | Select-Object -First 1
    if ($null -eq $capability) {
        throw "the OpenSSH.Server capability is not offered by this Windows"
    }
    if ($capability.State -ne "Installed") {
        Write-Output "installing $($capability.Name)"
        Add-WindowsCapability -Online -Name $capability.Name | Out-Null
    }
    Set-Service -Name sshd -StartupType Automatic
    Start-Service -Name sshd
    if (-not (Get-NetFirewallRule -Name "open-iov-sshd" -ErrorAction SilentlyContinue)) {
        New-NetFirewallRule -Name "open-iov-sshd" -DisplayName "OpenSSH (Open-IOV tests)" `
            -Enabled True -Direction Inbound -Protocol TCP -Action Allow -LocalPort 22 | Out-Null
    }
    $shell = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    New-ItemProperty -Path "HKLM:\SOFTWARE\OpenSSH" -Name DefaultShell -Value $shell `
        -PropertyType String -Force | Out-Null
}

function Add-AuthorizedKey([string]$KeyFile) {
    $key = (Get-Content -Path $KeyFile -Raw).Trim()
    if ($key -notmatch "^(ssh-|ecdsa-)") {
        throw "$KeyFile does not hold an OpenSSH public key"
    }
    $target = Join-Path $env:ProgramData "ssh\administrators_authorized_keys"
    $present = (Test-Path $target) -and
        ((Get-Content -Path $target -ErrorAction SilentlyContinue) -contains $key)
    if (-not $present) {
        Add-Content -Path $target -Value $key -Encoding Ascii
    }
    # sshd ignores the file unless only Administrators and SYSTEM can write it.
    & icacls.exe $target /inheritance:r /grant "*S-1-5-32-544:F" /grant "*S-1-5-18:F" | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "icacls failed on $target"
    }
    # A restart ends running SSH sessions, so only after a change.
    if (-not $present) {
        Restart-Service -Name sshd
    }
}

# Driver keys of all NVIDIA display adapters Windows knows, present or not.
function Get-NvidiaDriverKeys {
    $class = "HKLM:\SYSTEM\CurrentControlSet\Control\Class\"
    $devices = @(Get-PnpDevice -Class Display |
            Where-Object { $_.InstanceId -like "PCI\VEN_10DE*" })
    foreach ($dev in $devices) {
        $driver = (Get-PnpDeviceProperty -InstanceId $dev.InstanceId `
                -KeyName DEVPKEY_Device_Driver).Data
        if ($driver) {
            [PSCustomObject]@{ Device = $dev; Key = $class + $driver }
        }
    }
}

function Enable-GpuFirmware {
    foreach ($entry in @(Get-NvidiaDriverKeys)) {
        New-ItemProperty -Path $entry.Key -Name EnableGpuFirmware -PropertyType DWord -Value 1 `
            -Force | Out-Null
        Write-Output "EnableGpuFirmware=1 for $($entry.Device.InstanceId)"
    }
}

# Interrupt affinity policy key of an adapter instance.
function Get-AffinityPolicyKey([string]$InstanceId) {
    return "HKLM:\SYSTEM\CurrentControlSet\Enum\$InstanceId\Device Parameters\" +
        "Interrupt Management\Affinity Policy"
}

# Processors 1-7 with 8 logical processors, the measured case; 0 otherwise.
function Get-InterruptAffinityMask {
    if ([Environment]::ProcessorCount -ne 8) {
        return [UInt64]0
    }
    return [UInt64]0xfe
}

# The policy's processor mask as "0x..."; $null when no specified-processors
# policy is set, "not 8-byte binary" for a mask this script did not write.
function Get-AffinityPolicyMask([string]$InstanceId) {
    $policy = Get-ItemProperty -Path (Get-AffinityPolicyKey $InstanceId) `
        -ErrorAction SilentlyContinue
    if ($null -eq $policy -or $null -eq $policy.PSObject.Properties["DevicePolicy"] -or
            $policy.DevicePolicy -ne 4 -or
            $null -eq $policy.PSObject.Properties["AssignmentSetOverride"]) {
        return $null
    }
    $value = $policy.AssignmentSetOverride
    if ($value -isnot [byte[]] -or $value.Length -ne 8) {
        return "not 8-byte binary"
    }
    return "0x{0:x}" -f [BitConverter]::ToUInt64($value, 0)
}

function Set-GpuInterruptAffinity {
    $mask = Get-InterruptAffinityMask
    if ($mask -eq 0) {
        Write-Output ("{0} logical processors (not 8): interrupt affinity left alone" -f `
                [Environment]::ProcessorCount)
        return
    }
    $devices = @(Get-PnpDevice -Class Display |
            Where-Object { $_.InstanceId -like "PCI\VEN_10DE*" })
    foreach ($dev in $devices) {
        $key = Get-AffinityPolicyKey $dev.InstanceId
        # Keep other values of an existing key.
        if (-not (Test-Path $key)) {
            New-Item -Path $key -Force | Out-Null
        }
        # IrqPolicySpecifiedProcessors
        New-ItemProperty -Path $key -Name DevicePolicy -PropertyType DWord -Value 4 `
            -Force | Out-Null
        New-ItemProperty -Path $key -Name AssignmentSetOverride -PropertyType Binary `
            -Value ([BitConverter]::GetBytes([UInt64]$mask)) -Force | Out-Null
        Write-Output ("interrupt affinity 0x{0:x} for {1}" -f $mask, $dev.InstanceId)
    }
}

function Disable-Sleep {
    & powercfg.exe /change standby-timeout-ac 0
    & powercfg.exe /change monitor-timeout-ac 0
    & powercfg.exe /hibernate off
}

$script:failures = 0

function Write-Check([string]$Name, [bool]$Ok, [string]$Detail) {
    if ($Ok) {
        Write-Output "CHECK $Name PASS $Detail"
    } else {
        Write-Output "CHECK $Name FAIL $Detail"
        $script:failures++
    }
}

function Test-Prerequisites {
    $os = Get-CimInstance Win32_OperatingSystem
    Write-Check "windows-version" ([Version]$os.Version -ge [Version]"10.0.19041") `
        "$($os.Caption) $($os.Version)"

    $gpus = @(Get-CimInstance Win32_VideoController | Where-Object { $_.Name -like "*NVIDIA*" })
    if ($gpus.Count -eq 0) {
        Write-Check "nvidia-adapter" $false "no NVIDIA display adapter"
    } else {
        $gpu = $gpus[0]
        $status = $gpu.ConfigManagerErrorCode
        Write-Check "nvidia-adapter" ($status -eq 0) `
            "$($gpu.Name), driver $($gpu.DriverVersion), device status $status"
    }
    # The vGPU has no display. With no other adapter (QEMU -vga std) for the
    # console, Windows was seen resetting the vGPU driver every ~30 s.
    $others = @(Get-PnpDevice -Class Display -PresentOnly |
            Where-Object { $_.InstanceId -like "PCI\*" } |
            Where-Object { $_.InstanceId -notlike "PCI\VEN_10DE*" })
    if ($others.Count -eq 0) {
        Write-Check "emulated-display" $false "no other PCI display adapter (add QEMU -vga std)"
    } else {
        Write-Check "emulated-display" $true "$($others[0].FriendlyName)"
    }
    foreach ($entry in @(Get-NvidiaDriverKeys | Where-Object { $_.Device.Present })) {
        $value = (Get-ItemProperty -Path $entry.Key -Name EnableGpuFirmware `
                -ErrorAction SilentlyContinue).EnableGpuFirmware
        Write-Check "gpu-firmware" ($value -eq 1) `
            "$($entry.Device.InstanceId) EnableGpuFirmware=$value"
        # Only slower without it: a note, not a check.
        $want = "0x{0:x}" -f (Get-InterruptAffinityMask)
        $have = Get-AffinityPolicyMask $entry.Device.InstanceId
        if ($null -eq $have) {
            $state = "default"
        } elseif ($have -eq $want) {
            $state = "set ($have)"
        } else {
            $state = "other ($have)"
        }
        Write-Output "NOTE gpu-interrupt-affinity $state $($entry.Device.InstanceId)"
    }

    $system32 = Join-Path $env:SystemRoot "System32"
    foreach ($dll in @("nvcuda.dll", "nvEncodeAPI64.dll", "nvcuvid.dll", "vulkan-1.dll",
            "d3dcompiler_47.dll")) {
        Write-Check "dll-$dll" (Test-Path (Join-Path $system32 $dll)) $system32
    }

    $sshd = Get-Service -Name sshd -ErrorAction SilentlyContinue
    if ($null -eq $sshd) {
        Write-Check "sshd" $false "not installed"
    } else {
        Write-Check "sshd" ($sshd.Status -eq "Running") "$($sshd.Status), $($sshd.StartType)"
    }
}

if (-not $CheckOnly) {
    if (-not (Test-Administrator)) {
        Write-Error "setup-guest.ps1: run from an elevated PowerShell (as Administrator)"
    }
    Install-SshServer
    if ($PublicKeyFile -ne "") {
        Add-AuthorizedKey $PublicKeyFile
    }
    Enable-GpuFirmware
    if (-not $KeepInterruptAffinity) {
        Set-GpuInterruptAffinity
    }
    Disable-Sleep
}
Test-Prerequisites
if ($script:failures -ne 0) {
    exit 1
}
exit 0
