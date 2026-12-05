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

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class StackSampler
{
    const uint THREAD_GET_CONTEXT = 0x0008, THREAD_SUSPEND_RESUME = 0x0002, THREAD_QUERY_INFORMATION = 0x0040;
    const uint CONTEXT_FULL_AMD64 = 0x10000B;
    const uint IMAGE_FILE_MACHINE_AMD64 = 0x8664;
    const uint SYMOPT_UNDNAME = 0x2, SYMOPT_DEFERRED_LOADS = 0x4, SYMOPT_NO_PROMPTS = 0x80000;

    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenThread(uint access, bool inherit, uint threadId);
    [DllImport("kernel32.dll", SetLastError = true)] static extern uint SuspendThread(IntPtr thread);
    [DllImport("kernel32.dll", SetLastError = true)] static extern uint ResumeThread(IntPtr thread);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool GetThreadContext(IntPtr thread, IntPtr context);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr LoadLibraryW([MarshalAs(UnmanagedType.LPWStr)] string name);
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr GetProcAddress(IntPtr module, [MarshalAs(UnmanagedType.LPStr)] string name);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern int GetThreadDescription(IntPtr thread, out IntPtr description);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr memory);

    [DllImport("dbghelp.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SymInitializeW(IntPtr process, string searchPath, bool invadeProcess);
    [DllImport("dbghelp.dll", SetLastError = true)] static extern bool SymCleanup(IntPtr process);
    [DllImport("dbghelp.dll")] static extern uint SymSetOptions(uint options);
    [DllImport("dbghelp.dll", SetLastError = true)] static extern bool SymRefreshModuleList(IntPtr process);
    [DllImport("dbghelp.dll", SetLastError = true)] static extern ulong SymGetModuleBase64(IntPtr process, ulong address);
    [DllImport("dbghelp.dll", SetLastError = true)]
    static extern bool SymFromAddrW(IntPtr process, ulong address, out ulong displacement, IntPtr symbol);
    [DllImport("dbghelp.dll", SetLastError = true)]
    static extern bool StackWalk64(uint machine, IntPtr process, IntPtr thread, IntPtr stackFrame, IntPtr context,
        IntPtr readMemory, IntPtr functionTableAccess, IntPtr getModuleBase, IntPtr translateAddress);

    static IntPtr process;
    static IntPtr functionTableAccess, getModuleBase;

    public static bool Begin(IntPtr processHandle)
    {
        process = processHandle;
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_NO_PROMPTS);
        // An empty search path: exports only, never a symbol server.
        if (!SymInitializeW(process, "", true)) return false;
        IntPtr dbghelp = LoadLibraryW("dbghelp.dll");
        functionTableAccess = GetProcAddress(dbghelp, "SymFunctionTableAccess64");
        getModuleBase = GetProcAddress(dbghelp, "SymGetModuleBase64");
        return functionTableAccess != IntPtr.Zero && getModuleBase != IntPtr.Zero;
    }

    public static void Refresh() { SymRefreshModuleList(process); }
    public static void End() { SymCleanup(process); }

    public static string ThreadName(uint threadId)
    {
        IntPtr thread = OpenThread(THREAD_QUERY_INFORMATION, false, threadId);
        if (thread == IntPtr.Zero) return "";
        try {
            IntPtr text;
            if (GetThreadDescription(thread, out text) < 0 || text == IntPtr.Zero) return "";
            string name = Marshal.PtrToStringUni(text);
            LocalFree(text);
            return name ?? "";
        } finally { CloseHandle(thread); }
    }

    // Returns frame addresses, innermost first, or null if the thread is gone.
    public static List<ulong> Walk(uint threadId, int maxFrames)
    {
        IntPtr thread = OpenThread(THREAD_GET_CONTEXT | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION, false, threadId);
        if (thread == IntPtr.Zero) return null;
        IntPtr contextBuffer = Marshal.AllocHGlobal(1232 + 16);
        IntPtr frame = Marshal.AllocHGlobal(512);
        var frames = new List<ulong>();
        bool suspended = false;
        try {
            IntPtr context = new IntPtr((contextBuffer.ToInt64() + 15) & ~15L);
            for (int i = 0; i < 1232; i += 8) Marshal.WriteInt64(context, i, 0);
            for (int i = 0; i < 512; i += 8) Marshal.WriteInt64(frame, i, 0);
            Marshal.WriteInt32(context, 0x30, unchecked((int)CONTEXT_FULL_AMD64));
            suspended = SuspendThread(thread) != 0xFFFFFFFF;
            if (!suspended || !GetThreadContext(thread, context)) return frames;
            ulong rip = (ulong)Marshal.ReadInt64(context, 0xF8);
            ulong rsp = (ulong)Marshal.ReadInt64(context, 0x98);
            ulong rbp = (ulong)Marshal.ReadInt64(context, 0xA0);
            // STACKFRAME64: AddrPC @0, AddrReturn @16, AddrFrame @32, AddrStack @48;
            // each ADDRESS64 has Offset @0 and Mode @12 (3 = flat).
            Marshal.WriteInt64(frame, 0, (long)rip); Marshal.WriteInt32(frame, 12, 3);
            Marshal.WriteInt64(frame, 32, (long)rbp); Marshal.WriteInt32(frame, 44, 3);
            Marshal.WriteInt64(frame, 48, (long)rsp); Marshal.WriteInt32(frame, 60, 3);
            for (int i = 0; i < maxFrames; ++i) {
                if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, frame, context,
                        IntPtr.Zero, functionTableAccess, getModuleBase, IntPtr.Zero)) break;
                ulong pc = (ulong)Marshal.ReadInt64(frame, 0);
                if (pc == 0) break;
                frames.Add(pc);
            }
            return frames;
        } finally {
            if (suspended) ResumeThread(thread);
            Marshal.FreeHGlobal(frame);
            Marshal.FreeHGlobal(contextBuffer);
            CloseHandle(thread);
        }
    }

    // Nearest exported symbol, or "" when none is known. Without a PDB this
    // can name an unrelated export; the module offset is what identifies code.
    public static string Symbol(ulong address)
    {
        IntPtr buffer = Marshal.AllocHGlobal(88 + 512 * 2);
        try {
            for (int i = 0; i < 88; i += 4) Marshal.WriteInt32(buffer, i, 0);
            Marshal.WriteInt32(buffer, 0, 88);    // SizeOfStruct
            Marshal.WriteInt32(buffer, 80, 511);  // MaxNameLen
            ulong displacement;
            if (!SymFromAddrW(process, address, out displacement, buffer)) return "";
            string name = Marshal.PtrToStringUni(new IntPtr(buffer.ToInt64() + 84));
            return string.IsNullOrEmpty(name) ? "" : name + "+0x" + displacement.ToString("X");
        } finally { Marshal.FreeHGlobal(buffer); }
    }
}
'@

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
