# Wait for the nice!nano UF2 bootloader, then flash kharon_probe.
param(
    [int]$TimeoutSec = 300
)

$ErrorActionPreference = "Stop"
$uf2 = Join-Path $PSScriptRoot "..\..\..\..\build\kharon_probe\zephyr\zephyr.uf2"

if (-not (Test-Path -LiteralPath $uf2)) { throw "UF2 not found: $uf2" }
Write-Host "waiting for DXNICEBOOT (double-tap RST), timeout ${TimeoutSec}s"
$deadline = (Get-Date).AddSeconds($TimeoutSec)
$target = $null
while ((Get-Date) -lt $deadline) {
    $v = Get-Volume -FileSystemLabel "DXNICEBOOT" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($v -and $v.DriveLetter) { $target = "$($v.DriveLetter):"; break }
    Start-Sleep -Milliseconds 500
}
if (-not $target) { throw "DXNICEBOOT did not appear" }

Write-Host "found $target; copying UF2"
Copy-Item -LiteralPath $uf2 -Destination "$target\zephyr.uf2" -Force
Write-Host "copied; waiting for CDC"

$deadline = (Get-Date).AddSeconds(40)
while ((Get-Date) -lt $deadline) {
    $dev = Get-PnpDevice -PresentOnly |
        Where-Object { $_.InstanceId -match "VID_2FE3" -and $_.Class -eq "Ports" } |
        Select-Object -First 1
    if ($dev) { Write-Host "CDC back: $($dev.FriendlyName)"; exit 0 }
    Start-Sleep -Milliseconds 500
}
throw "CDC did not come back"
