<#
.SYNOPSIS
Records what a 64-bit MPC-HC or MPC-BE process is doing while it closes.

.DESCRIPTION
Start this script, then play a file and close the player normally. The script
waits for the player's main window to disappear, then samples every thread's
call stack every -IntervalMs until the process exits (or -MaxSeconds passes).
It writes one plain-text report you can read and edit before sharing.

Nothing is installed, downloaded or sent anywhere. Symbols come only from the
modules' own export tables (no symbol server). The report contains module file
names, versions and stack addresses; your Windows user name and profile path
are replaced with <user>. Review it before sharing.

.PARAMETER ProcessName
Process to watch, without .exe. Default: the first running of mpc-hc64,
mpc-be64.

.PARAMETER IntervalMs
Time between stack samples while the player closes. Default 100.

.PARAMETER MaxSeconds
Stop sampling after this many seconds even if the player is still running.
Default 15.

.PARAMETER OutputPath
Report file. Default: MPCVR-shutdown-<time>.txt on your Desktop.

.PARAMETER StartNow
Sample immediately instead of waiting for the window to close (for testing).
#>
[CmdletBinding()]
param(
    [string]$ProcessName = '',
    [ValidateRange(20, 5000)][int]$IntervalMs = 100,
    [ValidateRange(1, 120)][int]$MaxSeconds = 15,
    [string]$OutputPath = '',
    [switch]$StartNow
)

$ErrorActionPreference = 'Stop'

if (-not [Environment]::Is64BitProcess) {
    throw 'Run this script in 64-bit PowerShell.'
}

Add-Type -Path (Join-Path $PSScriptRoot 'PlayerStacks.cs')

function Find-Player {
    $names = if ($ProcessName) { @($ProcessName) } else { @('mpc-hc64', 'mpc-be64') }
    foreach ($name in $names) {
        $found = Get-Process -Name $name -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($found) { return $found }
    }
    return $null
}

# Replace the user name and profile folder anywhere they appear.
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

if (-not $OutputPath) {
    $desktop = [Environment]::GetFolderPath('Desktop')
    $OutputPath = Join-Path $desktop ("MPCVR-shutdown-{0}.txt" -f (Get-Date -Format 'yyyyMMdd-HHmmss'))
}

Write-Host 'Waiting for the player to start (mpc-hc64 or mpc-be64)... Press Ctrl+C to cancel.'
$player = $null
while (-not $player) { $player = Find-Player; if (-not $player) { Start-Sleep -Milliseconds 250 } }
Write-Host ("Watching {0} (PID {1})." -f $player.ProcessName, $player.Id)

if (-not $StartNow) {
    Write-Host 'Play a file, then close the player the way you normally do.'
    $hadWindow = $false
    while (-not $player.HasExited) {
        $player.Refresh()
        if ($player.MainWindowHandle -ne [IntPtr]::Zero) { $hadWindow = $true }
        elseif ($hadWindow) { break }
        Start-Sleep -Milliseconds 20
    }
    if ($player.HasExited) {
        Write-Host 'The player exited before its window closed was seen; nothing to capture.'
        exit 1
    }
}

$closedAt = Get-Date
$clock = [Diagnostics.Stopwatch]::StartNew()
Write-Host 'Window closed. Sampling until the process exits...'

if (-not [StackSampler]::Begin($player.Handle)) {
    throw 'Could not attach the symbol handler to the player process (try running as the same user, not elevated differently).'
}

$samples = New-Object System.Collections.Generic.List[object]
$moduleNotes = @{}
try {
    while (-not $player.HasExited -and $clock.Elapsed.TotalSeconds -lt $MaxSeconds) {
        [StackSampler]::Refresh()
        $player.Refresh()
        $modules = @()
        try { $modules = @($player.Modules) } catch { }
        foreach ($m in $modules) {
            if (-not $moduleNotes.ContainsKey($m.ModuleName)) {
                $version = ''
                try { $version = $m.FileVersionInfo.ProductVersion } catch { }
                $moduleNotes[$m.ModuleName] = $version
            }
        }
        $sorted = $modules | Sort-Object { $_.BaseAddress.ToInt64() }
        $threads = @()
        try { $threads = @($player.Threads) } catch { }
        $entry = [ordered]@{ Ms = [int]$clock.Elapsed.TotalMilliseconds; Threads = @() }
        foreach ($t in $threads) {
            $frames = [StackSampler]::Walk([uint32]$t.Id, 48)
            if ($null -eq $frames) { continue }
            $lines = foreach ($pc in $frames) {
                $owner = $null
                foreach ($m in $sorted) {
                    $base = [uint64]$m.BaseAddress.ToInt64()
                    if ($pc -ge $base -and $pc -lt $base + [uint64]$m.ModuleMemorySize) { $owner = $m }
                }
                $where = if ($owner) {
                    '{0}+0x{1:X}' -f $owner.ModuleName, ($pc - [uint64]$owner.BaseAddress.ToInt64())
                } else { '0x{0:X}' -f $pc }
                $symbol = [StackSampler]::Symbol($pc)
                if ($symbol) { "$where  ($symbol)" } else { $where }
            }
            $state = "$($t.ThreadState)"
            if ($t.ThreadState -eq 'Wait') { $state += " ($($t.WaitReason))" }
            $entry.Threads += [ordered]@{
                Id = $t.Id
                Name = [StackSampler]::ThreadName([uint32]$t.Id)
                State = $state
                Frames = @($lines)
            }
        }
        $samples.Add($entry)
        Start-Sleep -Milliseconds $IntervalMs
    }
} finally {
    [StackSampler]::End()
}

$exited = $player.HasExited
$exitMs = if ($exited) { [int]$clock.Elapsed.TotalMilliseconds } else { $null }

$report = New-Object System.Text.StringBuilder
[void]$report.AppendLine('MPC Video Renderer shutdown capture')
[void]$report.AppendLine('Review and edit this file before sharing. User name and profile path are replaced.')
[void]$report.AppendLine('')
[void]$report.AppendLine(("Process      : {0}.exe" -f $player.ProcessName))
[void]$report.AppendLine(("Window closed: {0:yyyy-MM-dd HH:mm:ss.fff}" -f $closedAt))
if ($exited) {
    [void]$report.AppendLine(("Exited after : about {0} ms (sampling every {1} ms)" -f $exitMs, $IntervalMs))
} else {
    [void]$report.AppendLine(("Still running after {0} s; sampling stopped" -f $MaxSeconds))
}
[void]$report.AppendLine(("Samples      : {0}" -f $samples.Count))
[void]$report.AppendLine('')
[void]$report.AppendLine('Modules of interest (file name and version):')
foreach ($name in ($moduleNotes.Keys | Sort-Object)) {
    if ($name -match '^(MpcVideoRenderer|MPCVRRife|nvinfer|nvVFX|NVVideoEffects|NVCVImage|nvngx|nvcuda|cudart|mpc-)') {
        [void]$report.AppendLine(("  {0}  {1}" -f $name, $moduleNotes[$name]))
    }
}
foreach ($sample in $samples) {
    [void]$report.AppendLine('')
    [void]$report.AppendLine(("==== {0} ms after the window closed: {1} threads ====" -f $sample.Ms, $sample.Threads.Count))
    foreach ($thread in $sample.Threads) {
        $label = if ($thread.Name) { " '$($thread.Name)'" } else { '' }
        [void]$report.AppendLine(("-- thread {0}{1}: {2}" -f $thread.Id, $label, $thread.State))
        foreach ($line in $thread.Frames) { [void]$report.AppendLine("     $line") }
    }
}

$text = Hide-Private $report.ToString()
[IO.File]::WriteAllText($OutputPath, $text, (New-Object System.Text.UTF8Encoding($false)))
Write-Host ''
if ($exited) { Write-Host ("The player exited about {0} ms after its window closed." -f $exitMs) }
Write-Host "Report: $OutputPath"
Write-Host 'Open it, check it, and remove anything you do not want to share.'
