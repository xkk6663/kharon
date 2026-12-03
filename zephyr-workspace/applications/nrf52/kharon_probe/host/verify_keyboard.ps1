Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing

$ErrorActionPreference = 'Stop'

Add-Type @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public class Win32Fg {
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, uint dx, uint dy, uint data, UIntPtr extra);
    public const uint LEFTDOWN = 0x0002;
    public const uint LEFTUP = 0x0004;
}
'@

function Get-FgTitle {
    $h = [Win32Fg]::GetForegroundWindow()
    $sb = New-Object System.Text.StringBuilder 256
    [void][Win32Fg]::GetWindowText($h, $sb, 256)
    return "$($h.ToInt64()):$($sb.ToString())"
}

function Get-AppPort {
    $dev = Get-PnpDevice -PresentOnly -Class Ports -ErrorAction SilentlyContinue |
        Where-Object { $_.InstanceId -match 'VID_2FE3&PID_0002&MI_00' } |
        Select-Object -First 1
    if ($null -eq $dev) { return $null }
    $m = [regex]::Match($dev.FriendlyName, '(COM\d+)')
    if ($m.Success) { return $m.Groups[1].Value }
    return $null
}

function Send-Probe([string]$Com, [string]$Command) {
    $sp = New-Object System.IO.Ports.SerialPort $Com,115200
    $sp.DtrEnable = $true
    $sp.RtsEnable = $true
    $sp.Open()
    $sp.Write("$Command`n")
    try { $sp.BaseStream.Flush() } catch {}
    Start-Sleep -Milliseconds 150
    $sp.Close()
    $sp.Dispose()
}

$com = Get-AppPort
if ($null -eq $com) { throw 'kharon_probe CDC not found' }

$script:phase = 0
$script:typed = ''
$script:keys = @()
$script:focused_during = $false
$script:fg_before = ''
$script:fg_after = ''

$form = New-Object System.Windows.Forms.Form
$form.Text = 'kharon_probe keyboard check'
$form.Width = 560
$form.Height = 220
$form.TopMost = $true
$form.StartPosition = 'CenterScreen'

$tb = New-Object System.Windows.Forms.TextBox
$tb.Multiline = $true
$tb.Dock = 'Fill'
$tb.Font = New-Object System.Drawing.Font('Consolas', 22)
$tb.ImeMode = [System.Windows.Forms.ImeMode]::Disable
$form.Controls.Add($tb)
$tb.Add_KeyDown({ $script:keys += [int]$_.KeyCode })
$form.Add_KeyDown({ $script:keys += [int]$_.KeyCode })

$timer = New-Object System.Windows.Forms.Timer
$timer.Interval = 1000
$timer.Add_Tick({
    if ($script:phase -eq 0) {
        $script:phase = 1
        $timer.Interval = 2500
        $script:fg_before = Get-FgTitle
        Send-Probe $com 'HID TEXT kharon'
        $script:fg_after = Get-FgTitle
    } else {
        $script:typed = $tb.Text.Trim()
        $script:focused_during = $tb.Focused
        $timer.Stop()
        $form.Close()
    }
})

$form.Add_Shown({
    $form.Activate()
    [void][Win32Fg]::SetForegroundWindow($form.Handle)
    $script:origCursor = [System.Windows.Forms.Cursor]::Position
    $pt = $form.PointToScreen((New-Object System.Drawing.Point([int]($form.Width / 2), [int]($form.Height / 2))))
    [void][Win32Fg]::SetCursorPos($pt.X, $pt.Y)
    [Win32Fg]::mouse_event([Win32Fg]::LEFTDOWN, 0, 0, 0, [UIntPtr]::Zero)
    [Win32Fg]::mouse_event([Win32Fg]::LEFTUP, 0, 0, 0, [UIntPtr]::Zero)
    Start-Sleep -Milliseconds 250
    $form.Activate()
    $tb.Focus()
    $timer.Start()
})

$form.ShowDialog() | Out-Null

$result = if ($script:typed -eq 'kharon') { 'PASS' } else { 'FAIL' }
@(
    "COM=$com",
    "typed=$($script:typed)",
    "keys=$($script:keys -join ',')",
    "focused_during=$script:focused_during",
    "fg_before=$script:fg_before",
    "fg_after=$script:fg_after",
    "keyboard=$result"
) | Out-File (Join-Path $PSScriptRoot 'keyboard_verify.txt') -Encoding utf8
if ($null -ne $script:origCursor) {
    [System.Windows.Forms.Cursor]::Position = $script:origCursor
}
Write-Host "COM=$com typed='$($script:typed)' keys=$($script:keys -join ',') focused=$($tb.Focused) KEYBOARD_HID=$result"
