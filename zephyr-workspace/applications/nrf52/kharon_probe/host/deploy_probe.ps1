param(
    [string]$Uf2 = (Join-Path $PSScriptRoot "..\..\..\..\build\kharon_probe\zephyr\zephyr.uf2")
)

$ErrorActionPreference = 'Stop'
$log = Join-Path $PSScriptRoot 'deploy_probe.log'

function Log($m) {
    $line = "$(Get-Date -Format HH:mm:ss.fff) $m"
    Write-Host $line
    $line | Out-File $log -Encoding utf8 -Append
}

if (-not (Test-Path -LiteralPath $Uf2)) {
    throw "UF2 not found: $Uf2"
}

function Get-BootVolume {
    Get-Volume -ErrorAction SilentlyContinue |
        Where-Object { $_.FileSystemLabel -eq 'NICENANO' } |
        Select-Object -First 1
}

function Get-AppPort {
    $dev = Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_2FE3&PID_0002&MI_00' } |
        Select-Object -First 1
    if ($null -eq $dev) {
        return $null
    }
    $m = [regex]::Match($dev.FriendlyName, '(COM\d+)')
    if ($m.Success) { return $m.Groups[1].Value }
    return $null
}

function Enter-BootloaderFromApp([string]$Com) {
    Log "sending BOOT over $Com"
    $sp = New-Object System.IO.Ports.SerialPort $Com,115200
    try {
        $sp.DtrEnable = $true
        $sp.RtsEnable = $true
        $sp.Open()
        Start-Sleep -Milliseconds 300
        $sp.Write("BOOT`n")
        try { $sp.BaseStream.Flush() } catch {}
        Start-Sleep -Milliseconds 200
    } catch {
        Log "BOOT write ended with: $($_.Exception.Message)"
    } finally {
        try { $sp.Close() } catch {}
        $sp.Dispose()
    }
}

"=== deploy $(Get-Date -Format o) ===" | Out-File $log -Encoding utf8
Log "UF2: $Uf2 ($((Get-Item -LiteralPath $Uf2).Length) bytes)"

$vol = Get-BootVolume
if ($null -eq $vol) {
    $com = Get-AppPort
    if ($null -eq $com) {
        throw 'Neither NICENANO bootloader volume nor VID_2FE3:0002 CDC port is present. Double-tap RST to enter the bootloader.'
    }
    Enter-BootloaderFromApp $com
}

$deadline = (Get-Date).AddSeconds(30)
while ($null -eq $vol -and (Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 250
    $vol = Get-BootVolume
}

if ($null -eq $vol) {
    throw 'NICENANO volume did not appear after BOOT.'
}

$drive = "$($vol.DriveLetter):"
$info = Join-Path $drive 'INFO_UF2.TXT'
if (Test-Path -LiteralPath $info) {
    Log "bootloader: $((Get-Content -LiteralPath $info -Raw) -replace "`r?`n", ' | ')"
}

$dst = Join-Path $drive (Split-Path -Leaf $Uf2)
for ($attempt = 1; $attempt -le 3; $attempt++) {
    try {
        Log "writing $dst (attempt $attempt)"
        [System.IO.File]::Copy($Uf2, $dst, $true)
        Log 'copy accepted'
        break
    } catch {
        Log "copy error: $($_.Exception.Message)"
        Start-Sleep -Seconds 1
        $vol = Get-BootVolume
        if ($null -eq $vol) { break }
        $drive = "$($vol.DriveLetter):"
        $dst = Join-Path $drive (Split-Path -Leaf $Uf2)
    }
}

$wait = (Get-Date).AddSeconds(20)
while ((Get-Date) -lt $wait) {
    Start-Sleep -Milliseconds 250
    if ($null -eq (Get-BootVolume)) { break }
}

Start-Sleep -Seconds 2
$comAfter = Get-AppPort
if ($null -ne $comAfter) {
    Log "application USB is up on $comAfter"
} else {
    Log 'application USB is not present yet; board may still be booting'
}
