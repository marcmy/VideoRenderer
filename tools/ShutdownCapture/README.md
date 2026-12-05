# Player shutdown capture

Records what 64-bit MPC-HC or MPC-BE is doing between the moment its window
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
