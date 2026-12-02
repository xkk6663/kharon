param(
    [ValidateSet('probe', 'backup', 'bootloader', 'app')]
    [string]$Action = 'probe',
    [string]$BackupFile = ''
)

$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$ocd = 'C:\xpack-openocd-0.12.0-7\bin\openocd.exe'
$scripts = 'C:\xpack-openocd-0.12.0-7\openocd\scripts'
$bootloaderHex = Join-Path $root 'firmware\update-nice_nano_bootloader-0.9.2_nosd.hex'
$appElf = Join-Path $root 'zephyr-workspace\build\sysmon\zephyr\zephyr.elf'
$backupDir = Join-Path $root 'firmware\backup'

function Invoke-OpenOcd([string]$Command) {
    Write-Host "openocd -c `"$Command`""
    & $ocd -s $scripts -f interface/stlink.cfg -f target/nordic/nrf52.cfg -c $Command
    if ($LASTEXITCODE -ne 0) { throw "OpenOCD failed: $LASTEXITCODE" }
}

if (-not (Test-Path $ocd)) { throw "openocd not found: $ocd" }
if (-not (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_0483' })) {
    throw 'ST-Link not enumerated (VID_0483 missing)'
}

switch ($Action) {
    'probe' {
        Invoke-OpenOcd 'init; halt; dap info; flash probe 0; mdw 0xF4000 4; exit'
        Write-Host 'Target left halted; unplug/replug USB to resume app.'
    }
    'backup' {
        New-Item -ItemType Directory -Force -Path $backupDir | Out-Null
        $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
        $file = Join-Path $backupDir "nrf52840-full-$stamp.bin"
        Invoke-OpenOcd "init; halt; dump_image `"$file`" 0x0 0x100000; exit"
        Get-Item $file | Select-Object FullName, Length
        Write-Host "BACKUP=$file"
    }
    'bootloader' {
        if (-not (Test-Path $bootloaderHex)) { throw "bootloader hex not found: $bootloaderHex" }
        if (-not $BackupFile -or -not (Test-Path $BackupFile)) {
            throw 'Pass -BackupFile <full 1MB dump> after running -Action backup'
        }
        $backupLen = (Get-Item $BackupFile).Length
        if ($backupLen -ne 1048576) { throw "Backup is $backupLen B, expected 1048576 B (full 1MB)" }
        Write-Warning 'This writes MBR + bootloader + bootloader settings + UICR; app at 0x26000 is preserved.'
        Invoke-OpenOcd "init; halt; program `"$bootloaderHex`" verify reset exit"
        Write-Host 'Bootloader flashed. Replug USB and check for NICENANO / DXNICEBOOT drive.'
    }
    'app' {
        if (-not (Test-Path $appElf)) { throw "app elf not found: $appElf" }
        Invoke-OpenOcd "init; halt; program `"$appElf`" verify reset exit"
        Write-Host 'App flashed; check COM15 / BLE advertising.'
    }
}
