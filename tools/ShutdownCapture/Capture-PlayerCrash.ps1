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
- the process exit code and, when it is not zero, which module ended the
  player and what every other thread was doing at that moment.

Monitoring is unlimited by default and resumes after normal player exits.
Press Q to stop without a report; the player keeps running. While attached,
MPC-HC's own crash dialog does not appear, because the debugger sees the
crash first. Nothing is installed, downloaded or sent. The report replaces
your user name and profile path; review it before sharing.

.PARAMETER ProcessName
Process to watch, without .exe. Default: the first running of mpc-hc64,
mpc-be64.

.PARAMETER MaxMinutes
Optional limit per attached player, in minutes. Default 0 (unlimited).

.PARAMETER MaxFirstChance
How many recent first-chance faults to retain. Default 40.

.PARAMETER OutputPath
Report file. Default: MPCVR-crash-<time>.txt on your Desktop.
#>
[CmdletBinding()]
param(
    [string]$ProcessName = '',
    [ValidateRange(0, 600)][int]$MaxMinutes = 0,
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
    1L = 'generic error'
    0xC0000005L = 'access violation'
    0xC0000409L = 'fail-fast / stack buffer overrun'
    0xC00000FDL = 'stack overflow'
    0xC0000374L = 'heap corruption'
    0xC0000417L = 'invalid CRT parameter'
    0xC000001DL = 'illegal instruction'
    0xC0000602L = 'fail-fast exception'
    0xE06D7363L = 'C++ exception'
    0xE0434352L = 'CLR exception'
    0x80131623L = 'CLR fail-fast'
}
function Format-Code([uint32]$code) {
    $name = $codeNames[[long]$code]
    if ($name) { '0x{0:X8} ({1})' -f $code, $name } else { '0x{0:X8}' -f $code }
}

# An unhandled debugger event proves an exception occurred. Applications
# can also terminate themselves with a generic error (MPC-HC has exited
# with 1 during a reported crash), so capture any abnormal nonzero exit.
# Ctrl+C termination is an intentional stop, not a crash.
function Test-CrashExit([uint32]$code) {
    return ($code -ne 0 -and $code -ne 0xC000013AL)
}

function Test-ExceptionExit([uint32]$code) {
    return (($code -band 0xF0000000L) -eq 0xC0000000L -or
        $code -eq 0xE06D7363L -or $code -eq 0xE0434352L -or $code -eq 0x80131623L -or
        $code -eq 0x80000003L -or $code -eq 0x80000004L)
}

$names = if ($ProcessName) { @($ProcessName) } else { @('mpc-hc64', 'mpc-be64') }
while ($true) {
    Write-Host 'Waiting for the player to start... Press Q or Ctrl+C to cancel.'
    $player = $null
    while (-not $player) {
        try {
            if ([Console]::KeyAvailable -and [Console]::ReadKey($true).Key -eq [ConsoleKey]::Q) {
                Write-Host 'Capture cancelled. No crash report created.'
                return
            }
        } catch { }
        foreach ($name in $names) {
            foreach ($candidate in @(Get-Process -Name $name -ErrorAction SilentlyContinue)) {
                try {
                    # Use the actual getters: PowerShell's adapted properties
                    # can silently return null when a process is disappearing.
                    if ($candidate.get_HasExited()) { $candidate.Dispose(); continue }
                    $handle = $candidate.get_Handle()
                    if ($handle -eq [IntPtr]::Zero -or $candidate.get_HasExited()) {
                        $candidate.Dispose()
                        continue
                    }
                    $playerName = $candidate.get_ProcessName()
                    $playerHandle = $handle
                    $player = $candidate
                    break
                } catch {
                    $candidateId = $candidate.Id
                    $gone = $false
                    try { $gone = $candidate.get_HasExited() } catch {
                        $gone = -not (Get-Process -Id $candidateId -ErrorAction SilentlyContinue)
                    }
                    $candidate.Dispose()
                    if (-not $gone) { throw }
                }
            }
            if ($player) { break }
        }
        if (-not $player) { Start-Sleep -Milliseconds 250 }
    }

    try {
        $version = ''
        try {
            $renderer = $player.Modules | Where-Object ModuleName -like 'MpcVideoRenderer*' | Select-Object -First 1
            if ($renderer) { $version = $renderer.FileVersionInfo.ProductVersion }
        } catch { }
        $started = Get-Date
        Write-Host ("Watching {0} (PID {1}). Press Q to cancel." -f $playerName, $player.Id)
        if ($MaxMinutes -eq 0) { Write-Host 'No time limit. Waiting for an actual crash.' }

        [CrashWatcher]::Run($player.Id, $playerHandle, $MaxMinutes * 60, $MaxFirstChance)
        if ([CrashWatcher]::Error) {
            # The player may have exited between discovery and debugger attach.
            if ($player.WaitForExit(250)) { continue }
            throw [CrashWatcher]::Error
        }

        $records = [CrashWatcher]::Records
        $fatal = @($records | Where-Object { -not $_.FirstChance })
        if ($fatal.Count -gt 0 -or ([CrashWatcher]::Exited -and (Test-CrashExit ([CrashWatcher]::ExitCode)))) {
            break
        }
        if (-not [CrashWatcher]::Exited) {
            Write-Host 'Capture stopped. No crash detected; no report created.'
            return
        }
        # EXIT_PROCESS_DEBUG_EVENT can arrive before the process object is
        # signalled. Keep its handle until teardown finishes so discovery
        # cannot immediately pick the same dying PID.
        while (-not $player.WaitForExit(250)) {
            try {
                if ([Console]::KeyAvailable -and [Console]::ReadKey($true).Key -eq [ConsoleKey]::Q) {
                    Write-Host 'Capture cancelled. No crash report created.'
                    return
                }
            } catch { }
        }
        Write-Host ("Player exited with code {0}; no crash detected. Waiting for another instance." -f (Format-Code ([CrashWatcher]::ExitCode)))
    } finally {
        $player.Dispose()
    }
}

if (-not $OutputPath) {
    $desktop = [Environment]::GetFolderPath('Desktop')
    $OutputPath = Join-Path $desktop ("MPCVR-crash-{0}.txt" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
}

# The renderer usually loads after the capture attaches, so prefer the copy
# seen loading over the one present at attach time.
$components = @([CrashWatcher]::Components)
$rendererPath = $components | Where-Object { [IO.Path]::GetFileName($_) -like 'MpcVideoRenderer*' } | Select-Object -Last 1
if ($rendererPath) {
    try { $version = [Diagnostics.FileVersionInfo]::GetVersionInfo($rendererPath).ProductVersion } catch { }
}
$endedBy = [CrashWatcher]::EndedBy
$endedByModule = [CrashWatcher]::EndedByModule
$abnormalExit = [CrashWatcher]::Exited -and (Test-CrashExit ([CrashWatcher]::ExitCode))

$report = New-Object System.Text.StringBuilder
[void]$report.AppendLine('MPC Video Renderer crash capture')
[void]$report.AppendLine('Review and edit this file before sharing. User name and profile path are replaced.')
[void]$report.AppendLine('')
[void]$report.AppendLine(("Process      : {0}.exe" -f $playerName))
if ($version) { [void]$report.AppendLine(("Renderer     : {0}" -f $version)) }
[void]$report.AppendLine(("Started      : {0:yyyy-MM-dd HH:mm:ss}" -f $started))
if ([CrashWatcher]::Exited) {
    [void]$report.AppendLine(("Player exited: code {0}, {1:0.000} s after capture attached" -f `
        (Format-Code ([CrashWatcher]::ExitCode)), [CrashWatcher]::ExitSeconds))
    if ($endedBy) {
        $by = if ($endedByModule) { $endedByModule } else { 'unknown module' }
        [void]$report.AppendLine(("Ended by     : {0}, thread {1}" -f $by, $endedBy.ThreadId))
    } elseif ($abnormalExit -and $fatal.Count -eq 0) {
        [void]$report.AppendLine('Ended by     : no player thread asked to exit; most likely another program ended it')
    }
} else {
    [void]$report.AppendLine('Player exited: no (unhandled exception recorded before capture stopped)')
}
[void]$report.AppendLine(("Unhandled    : {0}" -f $fatal.Count))
if ($fatal.Count -gt 0) {
    [void]$report.AppendLine('Crash basis  : unhandled debugger exception')
} elseif (Test-ExceptionExit ([CrashWatcher]::ExitCode)) {
    [void]$report.AppendLine('Crash basis  : exception-style process exit code (no unhandled event captured)')
} else {
    [void]$report.AppendLine('Crash basis  : abnormal nonzero process exit (no unhandled event captured)')
}
if ($components.Count) {
    $names = $components | ForEach-Object { [IO.Path]::GetFileName($_) } | Sort-Object -Unique
    [void]$report.AppendLine(("Loaded       : {0}" -f ($names -join ', ')))
}
[void]$report.AppendLine(("First-chance : {0} recent faults retained (limit {1})" -f ($records.Count - $fatal.Count), $MaxFirstChance))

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

if ($abnormalExit) {
    # Windows stops the other threads while the process ends, so they carry the
    # process's exit code. Older threads with the same code are unrelated.
    $ending = @([CrashWatcher]::ExitedThreads | Where-Object {
        $_.Code -eq [CrashWatcher]::ExitCode -and ([CrashWatcher]::ExitSeconds - $_.Seconds) -lt 10 })
    if ($endedBy) {
        [void]$report.AppendLine('')
        [void]$report.AppendLine(("==== {0:0.000} s: thread {1} ended the player ====" -f $endedBy.Seconds, $endedBy.ThreadId))
        foreach ($line in $endedBy.Stack) { [void]$report.AppendLine("     $line") }
    }
    $others = @($ending | Where-Object { -not $endedBy -or $_.ThreadId -ne $endedBy.ThreadId })
    if ($others.Count) {
        [void]$report.AppendLine('')
        [void]$report.AppendLine('==== What the other threads were doing when the player ended ====')
        foreach ($thread in $others) {
            $label = if ($thread.ThreadName) { " '$($thread.ThreadName)'" } else { '' }
            [void]$report.AppendLine(("-- thread {0}{1}" -f $thread.ThreadId, $label))
            foreach ($line in $thread.Stack) { [void]$report.AppendLine("     $line") }
        }
    }
}

$text = Hide-Private $report.ToString()
[IO.File]::WriteAllText($OutputPath, $text, (New-Object System.Text.UTF8Encoding($false)))
Write-Host ''
Write-Host "Report: $OutputPath"
Write-Host 'Open it, check it, and remove anything you do not want to share.'
