$ErrorActionPreference = 'Stop'
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..\..\..\..'))
$src = Join-Path $repoRoot 'firmware\update-nice_nano_bootloader-0.9.2_nosd.uf2'
$log = Join-Path $PSScriptRoot 'flash_standard_bootloader.log'
"=== start $(Get-Date -Format o) ===" | Out-File $log -Encoding utf8

function Log($m) {
    "$(Get-Date -Format HH:mm:ss.fff) $m" | Out-File $log -Encoding utf8 -Append
}

$deadline = (Get-Date).AddSeconds(300)
$copied = $false
while ((Get-Date) -lt $deadline) {
    $vol = Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystemLabel -eq 'DXNICEBOOT' } | Select-Object -First 1
    if ($null -ne $vol) {
        $dl = "$($vol.DriveLetter):"
        Log "found DXNICEBOOT at $dl"
        if (-not $copied) {
            $infoPath = Join-Path $dl 'INFO_UF2.TXT'
            if (Test-Path -LiteralPath $infoPath) {
                $info = Get-Content -LiteralPath $infoPath -Raw -ErrorAction SilentlyContinue
                Log "INFO: $($info -replace "`r?`n", ' | ')"
                $dst = Join-Path $dl 'update-nice_nano_bootloader-0.9.2_nosd.uf2'
                try {
                    [System.IO.File]::Copy($src, $dst, $true)
                    $len = (Get-Item -LiteralPath $dst).Length
                    Log "copied $len bytes to $dst"
                    $copied = $true
                } catch {
                    Log "copy error: $($_.Exception.Message)"
                }
            }
        }
    } else {
        if ($copied) {
            Log "volume disappeared after copy"
            Start-Sleep -Seconds 3
            $newVols = Get-Volume -ErrorAction SilentlyContinue | Where-Object { $_.FileSystemLabel -match 'NICENANO|NICE|BOOT' } | Select-Object -First 1
            if ($null -ne $newVols) {
                Log "new volume: $($newVols.DriveLetter): $($newVols.FileSystemLabel)"
                $newInfo = Join-Path "$($newVols.DriveLetter):" 'INFO_UF2.TXT'
                if (Test-Path -LiteralPath $newInfo) {
                    Log "NEW INFO: $((Get-Content -LiteralPath $newInfo -Raw) -replace "`r?`n", ' | ')"
                }
            } else {
                Log "no new bootloader volume yet"
            }
            break
        }
    }
    Start-Sleep -Milliseconds 150
}
if (-not $copied) { Log 'timeout or never saw DXNICEBOOT' }
Log '=== done ==='
