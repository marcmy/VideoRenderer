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
| --- | --- | --- |
| 1690606 | `Source/VideoRenderer.cpp` `SetWindowPosition` | `MONITORINFO mi = { mi.cbSize = sizeof(mi) }` read `mi` in its own initializer; now `{ sizeof(mi) }`. |
| 1690547 | `Source/SubPic/XySubPicQueueImpl.h` `m_llSubId` | Written by `Invalidate()` and `LookupSubPic()` on different threads with no lock; a 64-bit store can tear in the 32-bit build and falsely match the provider's subtitle ID (stale subtitle). Now `std::atomic<ULONGLONG>`. |
| (none) | `Source/SubPic/SubPicQueueImpl.cpp` `CSubPicQueueNoThread::LookupSubPic` | Found while reviewing CID 1690616. When `AllocDynamic()` failed, it returned `false` while still holding the subtitle provider's lock taken by `pSubPicProvider->Lock()`, so the next `Lock()` from another thread (e.g. the subtitle source) blocked forever. Now unlocks before returning. |
| 1690617, 1690746, 1690747 (and related) | `Source/RifePlaybackPipeline.cpp`, `Source/NvidiaMaxineVSR.cpp`, `Source/NvidiaFrameInterpolation.cpp` | Found while reviewing the uncaught-exception reports. Nine `std::filesystem::exists` / `is_regular_file` calls used the throwing overloads. Maxine probes every `PATH` entry, so a stale entry (a drive with no media, an offline share, access denied) threw `filesystem_error`; in the RIFE worker thread (`WorkerMain` -> `EnsureRuntimeBuild`, no `try`) that calls `std::terminate` and kills the player. Now the `error_code` overloads; an error counts as "not present". |
| (none) | `Source/Helper.cpp` `CopyFrameYV12` | Found while reviewing the `CopySample` out-of-bounds reports. It copied a whole source row (`src_pitch` bytes) into each destination row. The input surface is created at the frame width (`VR_Extradata::FrameWidth`) while the stride comes from `biWidth`, which decoders pad, so when the driver's surface pitch is narrower than the decoder stride the last chroma row was written past the end of the locked surface. Now clamped to `min(src_pitch, dst_pitch)` like `CopyPlaneAsIs`; reproduced as a heap-buffer-overflow under AddressSanitizer with a 1366-wide frame and a 1376-byte stride, and verified fixed. |
| (none) | `Source/DXVA2VP.cpp` `InitVideoProcessor` | `guids` from `GetVideoProcessorDeviceGuids()` leaked when the test input surface failed. Not reported by Coverity; found while checking CID 1690569. |
| 1690739 | `Source/DX11VideoProcessor.cpp`, `Source/DX9VideoProcessor.cpp` `InitMediaType` | `m_srcRect` comes straight from the decoder's `rcSource`, and only an all-zero rect was replaced by the full frame. A degenerate rect such as `{5,5,5,5}` gave a 0x0 source and `std::gcd(0, 0) == 0` was then used as a divisor. Now any empty rect means the whole frame (the DirectShow convention). |
| 1690591 | `Source/DX9Helper.cpp` `Dump4ByteSurface` | The `GetDevice()` result was ignored, so a failure dereferenced an uninitialized `pDevice`. Debug dump helper only. |
| 1690622, 1690615 | `Source/Utils/StringUtil.cpp` `str_replace`, `Source/RifePlaybackPipeline.cpp` `FormatPressureReasons` | Copies of a local string that was about to be destroyed: now `std::move`d, or returned directly so NRVO applies. Cold paths; free to fix. |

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
| --- | --- | --- |
| 1690569 | `Source/DXVA2VP.cpp` `InitVideoProcessor` | "Copy-paste error" flags the AMD and Nvidia `NominalRange` hacks, which are deliberately different per vendor (see the driver notes in the comments). |
| 1690621, 1690637 | `Source/SettingsDialogTheme.cpp` `InitializeSettingsDialogTheme` | `DialogTheme` is held by `unique_ptr` until the subclass is installed, then `release()`d; `DialogProc` deletes it on `WM_NCDESTROY`, after child windows (which also reference it) are gone. Every early return before that frees it via the `unique_ptr`. |
| 1690597, 1690633 | `Source/RifeVideoRenderer.inl` `FeatureHotkeyProc`, `CallFeatureHotkeyRenderer` | Deliberate unlock/call/relock so renderer locks never nest inside the hotkey lock. `busy` is only modified while the mutex is held; `hook` is copied before unlocking. |
| 1690552 | `Source/NvidiaMaxineVSR.cpp` `GenerateFrame` | `fail(..., -1)` passes `NVCV_ERR_GENERAL` (-1), a valid `NvCV_Status` value. |
| 1690750 | `Source/Helper.cpp` `GetVersionStr` | `strcmp` of two macros that are string literals in some build configurations; correct, just constant-foldable. |

## Data races (reviewed 2026-12-01)

First-party reports only; 28 more are in `external/BaseClasses`.

| CID | Location | Verdict |
| --- | --- | --- |
| 1690547 | `Source/SubPic/XySubPicQueueImpl.cpp` `Invalidate` | Fixed (see above). A lost reset when `Invalidate` races a render remains possible; closing it would mean holding `m_csLock` across `RenderTo`, which risks blocking or re-entrancy through the provider. |
| 1690636 | `Source/VideoRenderer.cpp` `OnWindowMove` | **Real, deferred.** Runs `UpdateDisplayInfo()` (writes `m_DisplayConfig`, `m_bPrimaryDisplay`) on the UI thread without `m_RendererLock`, while `CDX11VideoProcessor::InitSwapChain` can call it from other threads. Proposed fix: take `m_RendererLock` around the `m_hMon` update, `UpdateDisplayInfo()` and `UpdateStatsByDisplay()`. Not applied: that newly takes the renderer lock on the UI thread for every monitor change in DX9 mode, and the `WM_MOVE` handler already works around a DX9 cross-thread freeze. Needs testing on Windows (DX9 and DX11, windowed and exclusive, moving between monitors). `OnDisplayModeChange` has the same shape. |
| 1690536 | `Source/VideoRenderer.cpp` `Flt_GetBin` | Benign. Unlocked `m_State` read only decides whether to call `Redraw()`, which locks. |
| 1690550 | `Source/VideoRenderer.cpp` `Run` | Benign. Unlocked `m_State` early-out; the Filter Graph Manager serializes state changes and `CBaseVideoRenderer2::Run` re-checks under the filter lock. |
| 1690548 | `Source/VideoRenderer.cpp` `ReceiveLegacy` | By design. Same unlocked-check-then-revalidate-under-`m_InterfaceLock` pattern as `CBaseRenderer::Receive` (commented in the code). |
| 1690543 | `Source/RifeVideoRenderer.inl` `Receive` | By design, as above; `m_Stepping` is re-checked under the lock. The unlocked `m_Sets.iRifeMode` read only picks the path for one frame; settings are written under `m_RendererLock` and `SubmitSample` reads them under it. |
| 1690610, 1690612 | `Source/DX9VideoProcessor.cpp` `Render`, `FillBlack` | Benign. Window geometry is only written by `SetWindowRect()` under `m_RendererLock`, and `Redraw()`/`DoRenderSample()` hold it while rendering. The unlocked fields are UI toggles such as `m_bShowStats` (set by `Flt_SetBool`). |
| 1690633 | `Source/RifeVideoRenderer.inl` `CallFeatureHotkeyRenderer` | False positive. `busy` is only modified with `g_featureHotkeyMutex` held. |

## Double unlock (reviewed 2026-12-01)

None is a double unlock. Every case uses `std::unique_lock`, whose `unlock()`
clears ownership so the destructor does not unlock again.

| CID | Location | Lock flow |
| --- | --- | --- |
| 1690599 | `Source/SubPic/SubPicQueueImpl.cpp` `CSubPicQueue::Invalidate` | One `unlock()` of `m_mutexQueue`; the nested `lock_guard` on `m_mutexSubpic` is scoped. |
| 1690616 | `Source/SubPic/SubPicQueueImpl.cpp` `CSubPicQueue::LookupSubPic` | One `unlock()` per `unique_lock` scope. The review found the provider lock leak fixed above (in the no-thread queue). |
| 1690623 | `Source/SubPic/SubPicQueueImpl.cpp` `EnqueueSubPic` | Condition-variable wait, then one `unlock()`. |
| 1690624 | `Source/RifePlaybackPipeline.cpp` `ProcessPairJob` | `nvofLock` is per iteration. The try-lock path either unlocks at once (NVOF not started) or holds it across `GenerateRife` and unlocks in the `nvofStarted` branch; the contended path move-assigns a new lock and unlocks it. Each `unlock()` is on an owned lock. |
| 1690597 | `Source/RifeVideoRenderer.inl` `FeatureHotkeyProc` | Intentional unlock/call/relock in `CallFeatureHotkeyRenderer`, then one final `unlock()` (see above). |

## Uncaught exception (reviewed 2026-12-01)

The RIFE sources never `throw`; the runtime is a C-interface DLL and Maxine
catches its own exceptions. Apart from the filesystem calls fixed above, the
reports are allocation failure (or a theoretical `std::system_error` from
`std::mutex`) reaching a destructor, a `noexcept` function or a thread entry
point. Every `std::thread::join()` is guarded by `joinable()`, and the RIFE
pipeline is only destroyed by the renderer, never from its own threads.
Eleven more reports are in MSVC/ATL headers.

| CID | Location | What can throw |
| --- | --- | --- |
| 1690617, 1690746, 1690747 | `Source/RifePlaybackPipeline.cpp` `WorkerMain` | `std::filesystem::exists` (fixed above); otherwise allocation only. |
| 1690603, 1690733 | `Source/RifePlaybackPipeline.cpp` `InferenceWorkerMain` | Allocation only. |
| 1690593, 1690604 | `Source/RifePlaybackPipeline.cpp` `Reset`, `Suspend` (`noexcept`) | `std::mutex` locks, atomics and dropping a queue. |
| 1690563 | `Source/RifePlaybackPipeline.cpp` `~Impl` | Guarded joins; allocation only. |
| 1690592 | `Source/VideoRenderer.cpp` `~CMpcVideoRenderer` | Hotkey unregistration (mutex), guarded presenter join, releases. |
| 1690740 | `Source/NvidiaMaxineVSR.cpp` `~CNvidiaMaxineVSR` | `UnloadRuntime()`; its model-loader join is guarded. |
| 1690745 | `Source/DX11VideoProcessor.cpp` `~CDX11VideoProcessor` | Display config and HDR restore through Win32 calls; allocation only. |

## Out-of-bounds (reviewed 2026-12-01)

Four first-party reports, all in `CopySample`. Three more are in MSVC/ATL
headers.

| CID | Location | Verdict |
| --- | --- | --- |
| 1690542, 1690575 | `Source/DX9VideoProcessor.cpp` `CopySample` | No out-of-bounds in `CopySample` itself. The Dolby Vision `memcmp` reads `sizeof(ycc_to_rgb_matrix) + sizeof(ycc_to_rgb_offset)` from `ycc_to_rgb_matrix`, deliberately crossing into the adjacent member; the struct is `#pragma pack(1)` and both operands are whole `MediaSideDataDOVIMetadata` objects. The system-memory path requires `GetActualDataLength() >= abs(m_srcPitch) * m_srcLines`, and `m_srcLines = height * PitchCoeff / 2` covers exactly the planes read (including odd heights). The `memcpy` into `m_Dovi.msd` is size-checked. |
| 1690589, 1690629 | `Source/DX11VideoProcessor.cpp` `CopySample` | Same as DX9; `MemCopyToTexSrcVideo` reads the same plane sizes. |

**Real, deferred: the row converters.** The review of where `CopySample`
writes found that `CopyFrameRGB24` (+SSSE3), `CopyFrameRGB48` (+SSSE3),
`CopyFrameBGR48`, `CopyFrameBGRA64`, `CopyFrameB64A`, `CopyFrameV210`,
`CopyFrameY410`, `CopyFrameR210`, `CopyFrameR10k` and `CopyPlane10to16` in
`Source/Helper.cpp` size each row from `src_pitch` only, so they have the same
overrun as `CopyFrameYV12` when a padded `biWidth` meets a narrower surface
pitch. Not fixed here: clamping the pixel count changes the row remainders,
and the scalar and SIMD tail code only handles the remainders a 4-byte-aligned
source stride produces (for example `CopyFrameRGB24` never handles a remainder
of 3), so each needs its tail rewritten and testing on Windows with a decoder
that pads `biWidth`. In practice drivers align surface pitch more than
decoders pad strides, which is why this has not shown up.

## Resource leak (reviewed 2026-12-01)

| CID | Location | Verdict |
| --- | --- | --- |
| 1690621 | `Source/SettingsDialogTheme.cpp` `InitializeSettingsDialogTheme` | False positive (see also 1690637 above). `DialogTheme` and its two brushes are owned by a `unique_ptr` until the subclass is installed, so every early return frees them; afterwards `DialogProc` deletes it on `WM_NCDESTROY`. `GetDC` is paired with `ReleaseDC` with no return in between. |

## Explicit free of COM interface (reviewed 2026-12-05)

**Real, deferred: 1690620** (`Source/VideoProcessor.cpp` `Release`, with
`CMpcVideoRenderer::m_VideoProcessor`). `CVideoProcessor` is reference
counted (`AddRef`/`Release`, `delete this` at zero), and `GetService`
(`MR_VIDEO_MIXER_SERVICE`) hands the host player COM references to it as
`IMFVideoProcessor` / `IMFVideoMixerBitmap`. The renderer itself owns it
through a plain `std::unique_ptr`, so `~CMpcVideoRenderer`'s
`m_VideoProcessor.reset()` deletes it regardless of outstanding references. A
host that still holds one of those interfaces after the renderer is destroyed
would then call into freed memory. (The processor is only created in the
constructor, so this is limited to renderer destruction.)

Not fixed here: switching the owner to call `Release()` instead of `delete`
alone would only move the use-after-free, because the processor's interface
methods (`SetAlphaBitmap`, `UpdateAlphaBitmapParameters`, `ClearAlphaBitmap`,
`GetAlphaBitmapParameters`, `SetProcAmpValues`) and its destructor
(`~CDX11VideoProcessor` releases `m_pFilter->m_pSubPicQueue`) use the
`m_pFilter` back-pointer. A complete fix also has to detach every live
processor from the renderer when it is destroyed and make those methods and
the destructor tolerate that, which changes object lifetimes in upstream
renderer code and needs testing against real hosts. MPC-HC and MPC-BE release
these interfaces before tearing down the graph, which is why this does not
show up in practice.

## Round 3: remaining Medium/High reports (reviewed 2026-12-05)

| CID | Location | Reason |
| --- | --- | --- |
| 1690559, 1690608 | `Source/SubPic/DX11SubPic.cpp` | `1.0f / texDesc.Width` and `/ texDesc.Height`: the texture is created with a non-zero size (D3D11 rejects 0x0), and a float division would give infinity rather than trap. |
| 1690730 | `Source/NvidiaMaxineVSR.cpp` `Process` | Intentional: in `unmapOperation ? unmapOperation : L"NvCVImage_UnmapResource"` the fallback is unreachable, because every path that sets `unmapCode` to a failure also names the operation. Kept as a guard in case an unmap path is added that forgets to. |

## Low-impact reports (reviewed 2026-12-05)

| CID | Location | Verdict |
| --- | --- | --- |
| 1690546, 1690551, 1690553, 1690566, 1690567, 1690573, 1690586, 1690590, 1690594, 1690601, 1690607, 1690619, 1690627 | `Source/DX9VideoProcessor.cpp`, `Source/DX11VideoProcessor.cpp` `Render`, `FillBlack`, `Process`, `CopySample` | Intentional (upstream pattern). "Unused value" is an `HRESULT` stored by one drawing step (stats, alpha bitmap, shader state, unlock) and overwritten by the next. Drawing is best effort; the `Present()` result is what gets checked and returned, and `Process()` logs its own failures. |
| 1690748, 1690631, 1690736 | `Source/RifePlaybackPipeline.cpp` `Diagnostics`, `EnsureRuntimeBuild`, `Source/RifeSettingsDialog.cpp` | Copies on cold paths (on-demand diagnostics text, one-time runtime build, settings dialog). Not worth changing. |

## New in the 2026-12-08 scan

| CID | Location | Verdict |
| --- | --- | --- |
| 1692806 | `Source/RifePlaybackPipeline.cpp` `EnsureRuntimeBuild` | False positive, fixed for consistency. The unlocked `state->status` write runs before the build thread is started, so only the worker thread can see `state`, and other readers wait for the `done` release store that follows it. The write now takes `state->mutex` like the other two so that the field is always written under the lock. |
| 1690739 (still reported) | `Source/DX11VideoProcessor.cpp`, `Source/DX9VideoProcessor.cpp` `InitMediaType` | Second fix. The trace follows the tainted media type into `InitializeD3D11VP`, which calls `InitMediaType` again. The frame size from VideoRenderer's own extradata block (`VR_Extradata::FrameWidth/FrameHeight`) was used without a range check. The block is part of the format, so an upstream filter could supply one with a zero size; the empty-`rcSource` fallback then made a 0x0 rect and divided by `std::gcd(0, 0)`. The extradata size is now only used when it is positive; otherwise the validated `biWidth`/`biHeight` are kept. |

## Not yet reviewed

Nothing outstanding as of the 2026-12-08 scan.
