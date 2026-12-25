# Player capture tools

Two plain-text diagnostics for 64-bit MPC-HC or MPC-BE. Neither installs,
downloads or sends anything, and both replace your user name and profile
folder in the report. Review a report before sharing it.

## Crash capture

`Capture-PlayerCrash.cmd` records where the player crashes, including crashes
that close it without any message.

1. Double-click `Capture-PlayerCrash.cmd`. It waits for the player to start.
2. Use the player until it crashes, for example by switching quickly through
   files with PgUp/PgDn.
3. After a crash, the script writes `MPCVR-crash-<time>.txt` to your Desktop.
   Normal exits re-arm the capture for the next player instance. Press Q to
   cancel without a report; the player keeps running.

The script attaches as a debugger that only watches: every exception goes back
to the player exactly as if nothing were attached. While it watches, MPC-HC's
own crash dialog does not appear, because the debugger sees the crash first.

The report lists the exit code, any unhandled exception with every thread's
call stack, up to 40 most recent first-chance faults with the faulting thread's
stack (`-MaxFirstChance`), and recent renderer, RIFE, Maxine and TensorRT
debug messages. There is no time limit by default; `-MaxMinutes` optionally
limits each attached session. An unhandled exception or a nonzero exit code
(other than Ctrl+C termination) produces a report. A generic error exit is
reported as abnormal, not as proof of an unhandled exception.

For a nonzero exit code, **Ended by** names the module that asked Windows to end
the player, followed by that thread's stack and what every other thread was doing
at that moment. Some libraries end the whole player on an internal error instead
of raising an exception, and this is the only trace they leave. If no player
thread asked for it, another program most likely ended the player. **Loaded**
lists the renderer, RIFE, Maxine and CUDA modules seen in the player.

## Shutdown capture

Records what the player is doing between the moment its window
closes and the moment the process exits. Use it when the player lingers for a
second or two after closing, keeps the video file locked, or a new instance
reports "The RPC server is unavailable".

## Use

1. Double-click `Capture-PlayerShutdown.cmd` (or run the `.ps1` in 64-bit
   PowerShell). It waits for `mpc-hc64` or `mpc-be64` to start.
2. Open the player, play a file, then close the player the way you usually do.
3. The script samples every thread's call stack every 100 ms until the process
   exits (at most 15 seconds) and writes `MPCVR-shutdown-<time>.txt` to your
   Desktop.

Options: `-ProcessName mpc-hc64`, `-IntervalMs 50`, `-MaxSeconds 30`,
`-OutputPath <file>`.

## Privacy

Nothing is installed, downloaded or sent. Symbol names come only from each
module's export table; no symbol server is contacted. The report contains:

- how long the process took to exit after its window closed,
- file names and versions of the renderer, RIFE, Maxine, CUDA and player modules,
- for each sample, each thread's name, state and stack as `module+offset`
  (with the nearest export name where one exists).

No file contents, window titles or video names are read. Your Windows user
name and profile folder are replaced with `<user>` and `<user-profile>`. It is
a plain text file: open it, check it, and delete anything you would rather
not share before sending it.

Export names are only hints: without debug symbols a function can be labelled
with an unrelated nearby export. The `module+offset` value is what identifies
the code, and can be resolved against the matching renderer build.
