# 上板前的主机侧自检：C 单元测试 + Python 对拍（不需要板子）
# 用法：pwsh -NoProfile -File .\run_host_test.ps1

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$app  = Split-Path -Parent $here
$gcc  = if (Test-Path 'C:\MinGW\bin\gcc.exe') { 'C:\MinGW\bin\gcc.exe' } else { 'gcc' }

Write-Host "== 1/3 编译 C 单元测试 =="
& $gcc -std=c11 -Wall -Wextra -I "$app\src" "$here\proto_test.c" "$app\src\sysmon_proto.c" -o "$here\proto_dump.exe"
if ($LASTEXITCODE -ne 0) { throw "gcc 编译失败" }

Write-Host "== 2/3 运行 C 单元测试 =="
& "$here\proto_dump.exe" | Tee-Object -FilePath "$here\dump.txt"
if ($LASTEXITCODE -ne 0) { throw "C 单元测试失败" }

Write-Host "== 3/3 Python 自检 + 与 C 逐字节对拍 =="
Push-Location (Split-Path -Parent $app)
try {
	& python "$app\host\selftest.py" --dump "$here\dump.txt"
	if ($LASTEXITCODE -ne 0) { throw "Python 自检失败" }
} finally {
	Pop-Location
}

Write-Host "`n全部通过：协议层上板前已验证。" -ForegroundColor Green
