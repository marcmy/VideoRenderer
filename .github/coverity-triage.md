# Coverity triage notes

Triage of the Coverity Scan export of 2026-11-30 (134 outstanding defects).
Use this file to mark defects in the Coverity UI and to avoid re-reviewing
them. Update it when a scan adds new first-party findings.

Status values:

- **False positive**: read and confirmed not to be a bug.
- **Intentional**: flagged code is correct and deliberate.
- **Third-party**: outside this repository's code; exclude from analysis.
- **Fixed**: fixed in this repository.

## Fixed

| CID | Location | Fix |
|-----|----------|-----|
| 1690606 | `Source/VideoRenderer.cpp` `SetWindowPosition` | `MONITORINFO mi = { mi.cbSize = sizeof(mi) }` read `mi` in its own initializer; now `{ sizeof(mi) }`. |
| (none) | `Source/DXVA2VP.cpp` `InitVideoProcessor` | `guids` from `GetVideoProcessorDeviceGuids()` leaked when the test input surface failed. Not reported by Coverity; found while checking CID 1690569. |

## Third-party (exclude, do not patch)

74 of 134 defects are not in this repository's own code:

- `external/BaseClasses`: 42 (DirectShow base classes)
- MSVC / ATL / Windows SDK headers: 28
- `external/SVPflow1`: 3
- `external/minhook`: 1

Recommendation: exclude `external/` and toolchain headers in the Coverity
project settings.

## False positives / intentional (read and confirmed)

| CID | Location | Reason |
|-----|----------|--------|
| 1690569 | `Source/DXVA2VP.cpp` `InitVideoProcessor` | "Copy-paste error" flags the AMD and Nvidia `NominalRange` hacks, which are deliberately different per vendor (see the driver notes in the comments). |
| 1690621, 1690637 | `Source/SettingsDialogTheme.cpp` `InitializeSettingsDialogTheme` | `DialogTheme` is held by `unique_ptr` until the subclass is installed, then `release()`d; `DialogProc` deletes it on `WM_NCDESTROY`, after child windows (which also reference it) are gone. Every early return before that frees it via the `unique_ptr`. |
| 1690597, 1690633 | `Source/RifeVideoRenderer.inl` `FeatureHotkeyProc`, `CallFeatureHotkeyRenderer` | Deliberate unlock/call/relock so renderer locks never nest inside the hotkey lock. `busy` is only modified while the mutex is held; `hook` is copied before unlocking. |
| 1690552 | `Source/NvidiaMaxineVSR.cpp` `GenerateFrame` | `fail(..., -1)` passes `NVCV_ERR_GENERAL` (-1), a valid `NvCV_Status` value. |
| 1690750 | `Source/Helper.cpp` `GetVersionStr` | `strcmp` of two macros that are string literals in some build configurations; correct, just constant-foldable. |

## Not yet reviewed

- Data race reports in `Source/VideoRenderer.cpp` (1690536, 1690548, 1690550,
  1690636), `Source/DX9VideoProcessor.cpp` (1690610, 1690612),
  `Source/RifeVideoRenderer.inl` `Receive` (1690543) and
  `Source/SubPic/XySubPicQueueImpl.cpp` (1690547). Need threading review and
  testing on Windows.
- Double unlock reports in `Source/SubPic/SubPicQueueImpl.cpp` (1690599,
  1690616, 1690623) and `Source/RifePlaybackPipeline.cpp` (1690624).
- Out-of-bounds reports in `CopySample` (1690542, 1690575, 1690589, 1690629),
  division by zero in `Source/SubPic/DX11SubPic.cpp` (1690559, 1690608),
  untrusted divisor in `DX11VideoProcessor::InitMediaType` (1690739),
  `Source/VideoProcessor.cpp` `Release` (1690620), and
  `NvidiaMaxineVSR::Process` dead code (1690730).
- Uncaught exceptions in `RifePlaybackPipeline.cpp` thread entry points and
  destructors (1690563, 1690593, 1690603, 1690604, 1690617, 1690733, 1690746,
  1690747) and other destructors (1690592, 1690740, 1690745). These only
  throw on allocation or thread-creation failure.
- Low-impact "Unused value" and copy/move performance reports.
