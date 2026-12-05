<#
.SYNOPSIS
Records where a 64-bit MPC-HC or MPC-BE process crashes, including crashes
that close the player without a message.

.DESCRIPTION
Start this script, then use the player until it crashes (for example by
switching quickly through files with PgUp/PgDn). The script attaches to the
player as a debugger that only watches: every exception goes straight back to
the player as if nothing were attached. It records:

- an unhandled (second-chance) exception, with every thread's call stack,
- up to -MaxFirstChance first-chance faults such as access violations, with
  the faulting thread's stack (some are handled harmlessly by the player or a
  driver; the last ones before a crash are what matter),
- renderer, RIFE, Maxine and TensorRT debug messages,
- the process exit code.

Press Q to stop watching early; the player keeps running. While attached,
MPC-HC's own crash dialog does not appear, because the debugger sees the
crash first. Nothing is installed, downloaded or sent. The report replaces
your user name and profile path; review it before sharing.

.PARAMETER ProcessName
Process to watch, without .exe. Default: the first running of mpc-hc64,
mpc-be64.

.PARAMETER MaxMinutes
Stop watching after this many minutes. Default 30.

.PARAMETER MaxFirstChance
How many first-chance faults to record. Default 40.

.PARAMETER OutputPath
Report file. Default: MPCVR-crash-<time>.txt on your Desktop.
#>
[CmdletBinding()]
param(
    [string]$ProcessName = '',
    [ValidateRange(1, 600)][int]$MaxMinutes = 30,
    [ValidateRange(0, 500)][int]$MaxFirstChance = 40,
    [string]$OutputPath = ''
)

$ErrorActionPreference = 'Stop'
if (-not [Environment]::Is64BitProcess) { throw 'Run this script in 64-bit PowerShell.' }

Add-Type -Path (Join-Path $PSScriptRoot 'PlayerStacks.cs')

$profilePath = [Environment]::GetFolderPath('UserProfile')
$userName = [Environment]::UserName
function Hide-Private([string]$text) {
    if (-not $text) { return $text }
    $text = $text.Replace($profilePath, '<user-profile>')
    if ($userName.Length -ge 2) {
        $text = [regex]::Replace($text, [regex]::Escape($userName), '<user>', 'IgnoreCase')
    }
    return $text
}

$codeNames = @{
    0xC0000005 = 'access violation'
    0xC0000409 = 'fail-fast / stack buffer overrun'
    0xC00000FD = 'stack overflow'
    0xC0000374 = 'heap corruption'
    0xC0000417 = 'invalid CRT parameter'
    0xC000001D = 'illegal instruction'
    0xC0000602 = 'fail-fast exception'
    0xE06D7363 = 'C++ exception'
}
function Format-Code([uint32]$code) {
    $name = $codeNames[[long]$code]
    if ($name) { '0x{0:X8} ({1})' -f $code, $name } else { '0x{0:X8}' -f $code }
}

if (-not $OutputPath) {
    $desktop = [Environment]::GetFolderPath('Desktop')
    $OutputPath = Join-Path $desktop ("MPCVR-crash-{0}.txt" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
}

Write-Host 'Waiting for the player to start (mpc-hc64 or mpc-be64)... Press Ctrl+C to cancel.'
$player = $null
while (-not $player) {
    $names = if ($ProcessName) { @($ProcessName) } else { @('mpc-hc64', 'mpc-be64') }
    foreach ($name in $names) {
        $player = Get-Process -Name $name -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($player) { break }
    }
    if (-not $player) { Start-Sleep -Milliseconds 250 }
}
$version = ''
try {
    $renderer = $player.Modules | Where-Object ModuleName -like 'MpcVideoRenderer*' | Select-Object -First 1
    if ($renderer) { $version = $renderer.FileVersionInfo.ProductVersion }
} catch { }
$started = Get-Date
Write-Host ("Watching {0} (PID {1}). Reproduce the crash; press Q here to stop early." -f $player.ProcessName, $player.Id)

[CrashWatcher]::Run($player.Id, $player.Handle, $MaxMinutes * 60, $MaxFirstChance)
if ([CrashWatcher]::Error) { throw [CrashWatcher]::Error }

$report = New-Object System.Text.StringBuilder
[void]$report.AppendLine('MPC Video Renderer crash capture')
[void]$report.AppendLine('Review and edit this file before sharing. User name and profile path are replaced.')
[void]$report.AppendLine('')
[void]$report.AppendLine(("Process      : {0}.exe" -f $player.ProcessName))
if ($version) { [void]$report.AppendLine(("Renderer     : {0}" -f $version)) }
[void]$report.AppendLine(("Started      : {0:yyyy-MM-dd HH:mm:ss}" -f $started))
if ([CrashWatcher]::Exited) {
    [void]$report.AppendLine(("Player exited: code {0}" -f (Format-Code ([CrashWatcher]::ExitCode))))
} else {
    [void]$report.AppendLine('Player exited: no (watching stopped; the player kept running)')
}
$records = [CrashWatcher]::Records
$fatal = @($records | Where-Object { -not $_.FirstChance })
[void]$report.AppendLine(("Unhandled    : {0}" -f $fatal.Count))
[void]$report.AppendLine(("First-chance : {0} recorded (limit {1})" -f ($records.Count - $fatal.Count), $MaxFirstChance))

if ([CrashWatcher]::Messages.Count) {
    [void]$report.AppendLine('')
    [void]$report.AppendLine('Renderer/RIFE/Maxine debug messages (most recent last):')
    foreach ($line in [CrashWatcher]::Messages) { [void]$report.AppendLine("  $line") }
}

foreach ($record in $records) {
    [void]$report.AppendLine('')
    $kind = if ($record.FirstChance) { 'first-chance' } else { 'UNHANDLED (second-chance)' }
    $label = if ($record.ThreadName) { " '$($record.ThreadName)'" } else { '' }
    [void]$report.AppendLine(("==== {0:0.000} s: {1} {2} at {3}, thread {4}{5} ====" -f `
        $record.Seconds, $kind, (Format-Code $record.Code), $record.Address, $record.ThreadId, $label))
    foreach ($line in $record.Stack) { [void]$report.AppendLine("     $line") }
    if ($record.AllThreads.Count) {
        [void]$report.AppendLine('')
        [void]$report.AppendLine('  All threads at that moment:')
        foreach ($line in $record.AllThreads) { [void]$report.AppendLine("  $line") }
    }
}

$text = Hide-Private $report.ToString()
[IO.File]::WriteAllText($OutputPath, $text, (New-Object System.Text.UTF8Encoding($false)))
Write-Host ''
Write-Host "Report: $OutputPath"
Write-Host 'Open it, check it, and remove anything you do not want to share.'
