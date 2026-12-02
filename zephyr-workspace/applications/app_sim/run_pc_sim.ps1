param(
    [switch]$Demo,
    [switch]$NoMqtt,
    [ValidateSet("light", "pc", "cloud")]
    [string]$Tab = "light",
    [switch]$SmokeTest,
    [string]$Screenshot
)

$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$py = Join-Path $env:LOCALAPPDATA "Programs\Python\Python312\python.exe"
if (-not (Test-Path -LiteralPath $py)) {
    $py = "python"
}

$params = @((Join-Path $here "kharon_monitor.py"), "--tab", $Tab)
if ($Demo) { $params += "--demo" }
if ($NoMqtt) { $params += "--no-mqtt" }
if ($SmokeTest) { $params += "--smoke-test" }
if ($Screenshot) { $params += @("--screenshot", $Screenshot) }

& $py @params
