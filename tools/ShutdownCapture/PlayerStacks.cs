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

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern uint K32GetModuleFileNameExW(IntPtr process, IntPtr module, StringBuilder name, uint size);

    // "module+0xOFFSET  (nearest export)" for one code address.
    public static string Describe(ulong address)
    {
        ulong module = SymGetModuleBase64(process, address);
        string where;
        if (module != 0) {
            var name = new StringBuilder(1024);
            uint length = K32GetModuleFileNameExW(process, new IntPtr((long)module), name, 1024);
            string file = length > 0 ? System.IO.Path.GetFileName(name.ToString()) : "module@0x" + module.ToString("X");
            where = file + "+0x" + (address - module).ToString("X");
        } else {
            where = "0x" + address.ToString("X");
        }
        string symbol = Symbol(address);
        return symbol.Length > 0 ? where + "  (" + symbol + ")" : where;
    }

    public static List<string> DescribeStack(uint threadId, int maxFrames)
    {
        var frames = Walk(threadId, maxFrames);
        var lines = new List<string>();
        if (frames == null) return lines;
        foreach (ulong pc in frames) lines.Add(Describe(pc));
        return lines;
    }
}

public sealed class CrashRecord
{
    public double Seconds;
    public uint Code;
    public string Address = "";
    public bool FirstChance;
    public uint ThreadId;
    public string ThreadName = "";
    public List<string> Stack = new List<string>();
    // Every thread's stack, for the event that ends the process.
    public List<string> AllThreads = new List<string>();
}

// Attaches to the player as a debugger without changing what it does: every
// exception is passed back to the player unhandled. Records second-chance
// exceptions (an unhandled crash), selected first-chance faults, renderer
// debug messages and the exit code. Detaches without killing the player.
public static class CrashWatcher
{
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool DebugActiveProcess(uint processId);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool DebugActiveProcessStop(uint processId);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool DebugSetProcessKillOnExit(bool killOnExit);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool WaitForDebugEvent(IntPtr debugEvent, uint milliseconds);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool ContinueDebugEvent(uint processId, uint threadId, uint status);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool ReadProcessMemory(IntPtr process, IntPtr address, byte[] buffer, IntPtr size, out IntPtr read);

    const uint DBG_CONTINUE = 0x00010002, DBG_EXCEPTION_NOT_HANDLED = 0x80010001;

    public static List<CrashRecord> Records = new List<CrashRecord>();
    public static List<string> Messages = new List<string>();
    public static bool Exited;
    public static uint ExitCode;
    public static string Error = "";

    static bool Fatal(uint code)
    {
        switch (code) {
            case 0xC0000005: // access violation
            case 0xC0000409: // fail-fast / stack buffer overrun
            case 0xC00000FD: // stack overflow
            case 0xC0000374: // heap corruption
            case 0xC0000417: // invalid CRT parameter
            case 0xC000001D: // illegal instruction
            case 0xC0000602: // fail-fast exception
                return true;
            default:
                return false;
        }
    }

    static void AllThreads(int processId, CrashRecord record)
    {
        System.Diagnostics.Process target;
        try { target = System.Diagnostics.Process.GetProcessById(processId); } catch { return; }
        foreach (System.Diagnostics.ProcessThread thread in target.Threads) {
            uint id = (uint)thread.Id;
            string name = StackSampler.ThreadName(id);
            record.AllThreads.Add("-- thread " + id + (name.Length > 0 ? " '" + name + "'" : ""));
            foreach (string line in StackSampler.DescribeStack(id, 48)) record.AllThreads.Add("     " + line);
        }
    }

    static string ReadDebugString(IntPtr process, IntPtr address, bool unicode, int length)
    {
        if (address == IntPtr.Zero || length <= 0 || length > 8192) return "";
        int bytes = unicode ? length * 2 : length;
        var buffer = new byte[bytes];
        IntPtr read;
        if (!ReadProcessMemory(process, address, buffer, new IntPtr(bytes), out read)) return "";
        string text = unicode ? Encoding.Unicode.GetString(buffer, 0, (int)read)
                              : Encoding.Default.GetString(buffer, 0, (int)read);
        return text.TrimEnd('\0', '\r', '\n');
    }

    // Returns when the player exits, Q is pressed, or maxSeconds passes.
    public static void Run(int processId, IntPtr process, int maxSeconds, int maxFirstChance)
    {
        if (!DebugActiveProcess((uint)processId)) {
            Error = "Could not attach (Win32 error " + Marshal.GetLastWin32Error()
                + "). Is another debugger attached, or is the player elevated?";
            return;
        }
        DebugSetProcessKillOnExit(false);
        StackSampler.Begin(process);
        var clock = System.Diagnostics.Stopwatch.StartNew();
        IntPtr debugEvent = Marshal.AllocHGlobal(512);
        int firstChanceRecorded = 0;
        bool attached = true;
        try {
            while (clock.Elapsed.TotalSeconds < maxSeconds) {
                try {
                    if (Console.KeyAvailable && char.ToUpperInvariant(Console.ReadKey(true).KeyChar) == 'Q') break;
                } catch (InvalidOperationException) { }
                if (!WaitForDebugEvent(debugEvent, 500)) continue;
                uint kind = (uint)Marshal.ReadInt32(debugEvent, 0);
                uint eventProcess = (uint)Marshal.ReadInt32(debugEvent, 4);
                uint eventThread = (uint)Marshal.ReadInt32(debugEvent, 8);
                uint status = DBG_CONTINUE;
                switch (kind) {
                    case 1: { // EXCEPTION_DEBUG_EVENT
                        uint code = (uint)Marshal.ReadInt32(debugEvent, 16);
                        ulong address = (ulong)Marshal.ReadInt64(debugEvent, 32);
                        bool firstChance = Marshal.ReadInt32(debugEvent, 168) != 0;
                        if (code == 0x80000003 || code == 0x4000001F) break; // attach breakpoint
                        status = DBG_EXCEPTION_NOT_HANDLED;
                        bool record = !firstChance || (Fatal(code) && firstChanceRecorded < maxFirstChance);
                        if (!record) break;
                        if (firstChance) ++firstChanceRecorded;
                        StackSampler.Refresh();
                        var item = new CrashRecord {
                            Seconds = clock.Elapsed.TotalSeconds, Code = code, FirstChance = firstChance,
                            ThreadId = eventThread, ThreadName = StackSampler.ThreadName(eventThread),
                            Address = StackSampler.Describe(address)
                        };
                        item.Stack = StackSampler.DescribeStack(eventThread, 64);
                        if (!firstChance) AllThreads(processId, item);
                        Records.Add(item);
                        break;
                    }
                    case 3: // CREATE_PROCESS_DEBUG_EVENT: close the image file handle.
                    case 6: { // LOAD_DLL_DEBUG_EVENT
                        IntPtr file = Marshal.ReadIntPtr(debugEvent, 16);
                        if (file != IntPtr.Zero) CloseHandle(file);
                        break;
                    }
                    case 8: { // OUTPUT_DEBUG_STRING_EVENT
                        IntPtr text = Marshal.ReadIntPtr(debugEvent, 16);
                        bool unicode = Marshal.ReadInt16(debugEvent, 24) != 0;
                        int length = (ushort)Marshal.ReadInt16(debugEvent, 26);
                        string line = ReadDebugString(process, text, unicode, length);
                        string lower = line.ToLowerInvariant();
                        if (lower.Contains("mpcvr") || lower.Contains("rife") || lower.Contains("maxine")
                                || lower.Contains("tensorrt") || lower.Contains("nvinfer")) {
                            Messages.Add(clock.Elapsed.TotalSeconds.ToString("0.000") + " s  " + line);
                            if (Messages.Count > 60) Messages.RemoveAt(0);
                        }
                        break;
                    }
                    case 5: // EXIT_PROCESS_DEBUG_EVENT
                        Exited = true;
                        ExitCode = (uint)Marshal.ReadInt32(debugEvent, 16);
                        ContinueDebugEvent(eventProcess, eventThread, DBG_CONTINUE);
                        attached = false;
                        return;
                }
                ContinueDebugEvent(eventProcess, eventThread, status);
            }
        } finally {
            Marshal.FreeHGlobal(debugEvent);
            if (attached) DebugActiveProcessStop((uint)processId);
            StackSampler.End();
        }
    }
}
