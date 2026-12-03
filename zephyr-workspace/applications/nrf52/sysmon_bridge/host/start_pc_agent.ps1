param(
    [string]$Python = (Join-Path $env:LOCALAPPDATA 'Programs\Python\Python312\python.exe'),
    [string]$SerialPort = '',
    [switch]$NoSerial
)

$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$agent = Join-Path $here 'sysmon_agent.py'
$config = Join-Path $here 'sysmon_mqtt_pc.json'

if (-not (Test-Path $agent)) { throw "sysmon_agent.py not found: $agent" }
if (-not (Test-Path $config)) { throw "config not found: $config" }

$agentArgs = @($agent, '--mqtt', '--config', $config, '--quiet')
if ($NoSerial) {
    $agentArgs += '--no-serial'
    $mode = 'mqtt only'
} elseif ($SerialPort) {
    $agentArgs += @('--port', $SerialPort)
    $mode = "mqtt + serial $SerialPort"
} else {
    $mode = 'mqtt + auto serial'
}

Start-Process -FilePath $Python -ArgumentList $agentArgs -WindowStyle Hidden

Write-Output "kharon PC sysmon agent started ($mode)"
