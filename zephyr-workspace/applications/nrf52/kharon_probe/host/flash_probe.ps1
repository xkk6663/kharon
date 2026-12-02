param(
    [string]$Uf2 = "",
    [string]$Port = ""
)

$ErrorActionPreference = "Stop"
$appRoot = Split-Path $PSScriptRoot -Parent
$workspace = Split-Path (Split-Path (Split-Path $appRoot -Parent) -Parent) -Parent
if (-not $Uf2) {
    $Uf2 = Join-Path $workspace "build\kharon_probe\zephyr\zephyr.uf2"
}
if (-not (Test-Path -LiteralPath $Uf2)) {
    throw "UF2 not found: $Uf2"
}

$python = Join-Path (Split-Path $workspace -Parent) "kharon-ide\.deps\venv\Scripts\python.exe"
$touch = Join-Path $workspace "applications\nrf52\sysmon_bridge\host\uf2_touch.py"

Write-Host "UF2 : $Uf2"
Write-Host "size: $((Get-Item -LiteralPath $Uf2).Length) bytes"
if ($Port) {
    & $python $touch --port $Port
} else {
    & $python $touch
}

$deadline = (Get-Date).AddSeconds(120)
$target = $null
while ((Get-Date) -lt $deadline) {
    $disk = Get-CimInstance Win32_LogicalDisk -Filter "VolumeName='DXNICEBOOT'" -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($disk) {
        $target = $disk.DeviceID
        break
    }
    Start-Sleep -Milliseconds 250
}
if (-not $target) {
    throw "DXNICEBOOT did not appear; pass -Port COMx for the current kharon CDC port"
}

$deadline = (Get-Date).AddSeconds(15)
while ((Get-Date) -lt $deadline -and -not (Test-Path -LiteralPath "$target\INFO_UF2.TXT")) {
    Start-Sleep -Milliseconds 250
}
if (-not (Test-Path -LiteralPath "$target\INFO_UF2.TXT")) {
    throw "$target is DXNICEBOOT but INFO_UF2.TXT is not readable yet"
}

Copy-Item -LiteralPath $Uf2 -Destination "$target\zephyr.uf2" -Force
Write-Host "copied to $target; waiting for kharon_probe (VID_2FE3 PID_0002)"

$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline) {
    $dev = Get-PnpDevice -PresentOnly |
        Where-Object { $_.InstanceId -match "VID_2FE3" -and $_.Class -eq "Ports" } |
        Select-Object -First 1
    if ($dev) {
        Write-Host "application is back: $($dev.FriendlyName) [$($dev.InstanceId)]"
        exit 0
    }
    Start-Sleep -Milliseconds 500
}

throw "kharon_probe did not enumerate a VID_2FE3 CDC port within 30 s"
