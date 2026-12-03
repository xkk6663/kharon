# kharon_probe single-board acceptance test (no external peripherals).
# Requires the probe CDC port VID_2FE3:PID_0002 MI_00.
# Exit code 0 = all checks passed.

$ErrorActionPreference = 'Stop'

function Get-AppPort {
    $dev = Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_2FE3&PID_0002&MI_00' } |
        Select-Object -First 1
    if ($null -eq $dev) { return $null }
    $m = [regex]::Match($dev.FriendlyName, '(COM\d+)')
    if ($m.Success) { return $m.Groups[1].Value }
    return $null
}

function Read-UntilQuiet([System.IO.Ports.SerialPort]$sp, [int]$maxSec, [int]$quietMs = 600) {
    $sb = New-Object System.Text.StringBuilder
    $start = Get-Date
    $lastData = Get-Date
    while (((Get-Date) - $start).TotalSeconds -lt $maxSec) {
        $chunk = $sp.ReadExisting()
        if ($chunk.Length -gt 0) {
            [void]$sb.Append($chunk)
            $lastData = Get-Date
        }
        if (((Get-Date) - $lastData).TotalMilliseconds -ge $quietMs -and $sb.Length -gt 0) {
            break
        }
        Start-Sleep -Milliseconds 100
    }
    return $sb.ToString()
}

function Send-Cmd([System.IO.Ports.SerialPort]$sp, [string]$cmd, [int]$maxSec = 4) {
    $sp.DiscardInBuffer()
    $sp.Write("$cmd`n")
    try { $sp.BaseStream.Flush() } catch {}
    return Read-UntilQuiet $sp $maxSec
}

$com = Get-AppPort
if ($null -eq $com) {
    Write-Host 'FAIL: kharon_probe CDC not found (VID_2FE3:PID_0002 MI_00)'
    exit 2
}

$sp = New-Object System.IO.Ports.SerialPort $com,115200
$sp.DtrEnable = $true
$sp.RtsEnable = $true
$sp.ReadTimeout = 500
$sp.Open()
Start-Sleep -Milliseconds 300

$results = @()
function Add-Result([string]$name, [bool]$ok, [string]$detail) {
    $script:results += [pscustomobject]@{ Name = $name; Ok = $ok; Detail = $detail }
    $tag = if ($ok) { 'PASS' } else { 'FAIL' }
    Write-Host ("{0,-12} {1,-4} {2}" -f $name, $tag, $detail)
}

$out = Send-Cmd $sp 'STATUS' 2
Add-Result 'STATUS' ($out -match 'kbd=ready' -and $out -match 'mouse=ready' -and $out -match 'ble=advertising') ($out.Trim() -replace "`r?`n", ' | ')

$out = Send-Cmd $sp 'INFO' 2
Add-Result 'INFO' ($out -match 'nRF52840' -and $out -match '256KB RAM') ($out.Trim() -replace "`r?`n", ' | ')

$out = Send-Cmd $sp 'BAT' 2
Add-Result 'BAT' ($out -match 'ADC=\d+ mV') ($out.Trim())

$out = Send-Cmd $sp 'GPIO' 3
Add-Result 'GPIO' ($out -match 'readback -> OK') ($out.Trim())

$out = Send-Cmd $sp 'I2C' 3
Add-Result 'I2C' ($out -match 'scan done') ($out.Trim())

$out = Send-Cmd $sp 'SPI' 3
Add-Result 'SPI' ($out -match 'tx=55 AA') ($out.Trim())

$out = Send-Cmd $sp 'FS' 4
Add-Result 'FS' ($out -match 'probe.txt') ($out.Trim())

$out = Send-Cmd $sp 'SELFTEST' 5
$selfOk = ($out -match '\[selftest\] done') -and ($out -notmatch 'FAIL') -and ($out -notmatch 'failed')
Add-Result 'SELFTEST' $selfOk ($out.Trim() -replace "`r?`n", ' | ')

$out = Send-Cmd $sp 'SCAN' 9
Add-Result 'SCAN' ($out -match '\[scan\].*R:' -and $out -match 'stopped') (($out -split "`r?`n" | Select-String 'stopped').Line -join '')

$sp.Close()
$sp.Dispose()

$failed = @($results | Where-Object { -not $_.Ok })
$summary = if ($failed.Count -eq 0) { 'ALL PASS' } else { "FAILED: $($failed.Name -join ', ')" }
Write-Host ''
Write-Host "COM=$com  $summary"
$lines = $results | ForEach-Object { "{0}={1} {2}" -f $_.Name, ($(if ($_.Ok) {'PASS'} else {'FAIL'})), $_.Detail }
$lines + "SUMMARY=$summary" | Out-File (Join-Path $PSScriptRoot 'verify_board.txt') -Encoding utf8
if ($failed.Count -ne 0) { exit 1 }
