# MPC Video Renderer

MPC Video Renderer is a free and open-source DirectShow video renderer for Windows. It supports modern hardware decoding paths, high-quality scaling, HDR playback, subtitle and OSD composition, and several NVIDIA-specific video-processing features.

This fork adds a dedicated **NVIDIA Maxine** control panel, a tested five-DLL Maxine Video Super Resolution runtime, output oversampling, and a one-click setup package for **MPC-HC**, **MPC-BE** and **MPC-HC installed through K-Lite Codec Pack**.

## Recommended download

Go to the [latest release](https://github.com/marcmy/VideoRenderer/releases/latest) and download:

- **`MPCVR-Setup.zip`** for the normal one-click installation
- **`MPCVR-Portable.zip`** only for manual or portable installation
- **`SHA256SUMS.txt`** to verify the two public ZIP files

For most people, `MPCVR-Setup.zip` is the only ZIP they need.

## Requirements

### General MPC Video Renderer

- Windows 10 or Windows 11 is recommended
- A DirectX 10/11-capable GPU
- MPC-HC, MPC-BE, or another compatible DirectShow player

### NVIDIA Maxine processing

- 64-bit MPC-HC is recommended
- A compatible NVIDIA GPU and current NVIDIA display driver
- The one-click setup package from this repository

Maxine processing is implemented in the 64-bit renderer. The setup still updates any 32-bit renderer a detected player has, so the installation stays consistent.

## One-click setup

1. Install a supported player: [MPC-HC](https://github.com/clsid2/mpc-hc/releases/latest), [MPC-BE](https://github.com/Aleksoid1978/MPC-BE/releases/latest), or [K-Lite Codec Pack](https://codecguide.com/download_kl.htm) with **MPC-HC** selected. More than one is fine: setup detects them and installs for each.
2. Download **`MPCVR-Setup.zip`** from the [latest release](https://github.com/marcmy/VideoRenderer/releases/latest).
3. Extract the ZIP completely. Do not run the installer from inside the compressed archive.
4. Close every open MPC-HC and MPC-BE window.
5. Run **`Install-MPCVR-Maxine-RIFE.cmd`**.
6. Approve the administrator prompt when Windows asks for permission to replace the renderer files.
7. Reopen the player, and select MPC Video Renderer as described below.

The setup package:

- verifies the embedded renderer and Maxine runtime before installing them
- installs the custom MPC Video Renderer for each detected player, and registers MPC-BE's copy if it would otherwise load a different renderer ([details](../tools/MPCVRUpdater/README.md))
- installs the tested Maxine runtime under `%LOCALAPPDATA%\MPCVR Maxine Runtime\nvvfx\libs`
- creates the current-user `NV_VIDEO_EFFECTS_PATH` environment variable
- creates a **Restore MPC-VR Maxine** shortcut on the desktop

The lightweight setup downloads pinned, checksum-verified dependencies when needed. Current, verified Maxine and RIFE installations are reused; unchanged dependencies are not reinstalled. See [current setup details](https://github.com/marcmy/VideoRenderer/blob/master/tools/MaxineSetup/README.md).

## Select MPC Video Renderer in the player

In MPC-BE, choose **MPC Video Renderer** under **Options > Video**. In MPC-HC:

1. Open MPC-HC.
2. Go to **View > Options**.
3. Open **Playback > Output**.
4. Select **MPC Video Renderer** as the video renderer.
5. Click **Apply**, then **OK**.
6. Close and reopen the video if the renderer does not change immediately.

For best performance on Windows 10/11, use **D3D11** hardware decoding in LAV Video Decoder when MPC Video Renderer is using Direct3D 11.

## Open the MPC Video Renderer settings

Start playing a video, then use either route:

- **View > Renderer Settings**
- right-click the video, then open **Filters > MPC Video Renderer**

The main property page contains the normal MPC Video Renderer controls. Click **AI upscaling...** in the **DXVA2 and D3D11 video processor** section to open the dedicated Maxine panel.

## Recommended starting configuration

These settings are a safe starting point for normal SDR video:

| Setting | Recommended value |
|---|---|
| Operation | Upscale, with optional cleanup passes |
| Source type | Automatic from reported source bitrate |
| Quality | High |
| Output size | Match player output |
| Oversampling | Off |
| Max source | 1080p or lower |
| Denoise | Off |
| Deblur | Off |
| Pipeline | Upscale -> Denoise -> Deblur |
| CUDA GPU | Auto |
| Auto high-bitrate threshold | 20 Mbps |

After applying the settings, play a video and press **Ctrl+J**. The renderer statistics should show the Maxine operation, selected mode, processing size, and loaded runtime path.

## AI upscaling settings explained

### Operation

Controls the main processing mode.

- **Disabled**: turns Maxine processing off.
- **Upscale, with optional cleanup passes**: enlarges the frame and can additionally apply denoise and deblur.
- **Denoise only, keep source resolution**: removes compression noise without changing resolution. A denoise strength must be selected.
- **Deblur only, keep source resolution**: attempts to reduce blur without changing resolution. A deblur strength must be selected.

### Source type

Selects which Maxine Video Super Resolution model is used for upscaling.

- **Automatic from reported source bitrate**: uses Standard below the configured bitrate threshold and High Bitrate at or above it. If the bitrate can't be determined, Standard is used.
- **Standard, compressed video**: intended for typical streamed, downloaded, or visibly compressed material.
- **High bitrate / clean source**: intended for cleaner sources with fewer compression artifacts.
- **Bicubic baseline, no AI enhancement**: uses the baseline scaler without AI enhancement. This is useful for comparison and troubleshooting.

### Quality

Selects the Maxine quality level: **Low**, **Medium**, **High**, or **Ultra**.

Higher levels generally use more GPU resources and may produce stronger processing. **High** is the recommended starting point. Ultra is best treated as an optional quality/performance tradeoff rather than an automatic improvement for every source.

### AI amount

How much of Maxine's result to use, from 0 to 100%. Below 100%, the rest of the picture comes from the **mixed with** choice:

- **Maxine's scaler (faster)**: Maxine mixes in its own plain upscale. This is the default.
- **Normal resize**: the renderer mixes in its own resize, using your scaling settings. This costs an extra pass.

Adding **Denoise** or **Deblur** to an upscale always uses the normal resize. With AI amount below 100%, Ctrl+J shows `(SDK)` for Maxine's scaler and `(shader)` for the normal resize.

### Output size

Controls the resolution produced by the Maxine upscale pass.

- **Match player output**: targets the current video output size inside the player window or fullscreen display.
- **1.33x, 1.5x, 2x, 3x, 4x**: scale directly from the source resolution by the selected factor.

`Match player output` is usually the most practical setting because it avoids generating a much larger frame than the player currently needs.

A video whose orientation differs from the display's keeps its resolution class: on a landscape 1920x1080 display, a 720x1280 portrait video upscales to 1080x1920 and is then reduced to fit, even though it appears at 608x1080. Paused and playing frames use the same target, including through RIFE at Source resolution. A reduced RIFE processing size targets the displayed video size instead.

### Oversampling

Oversampling is available only when **Output size** is set to **Match player output**.

- **Off**: Maxine targets the player output size directly.
- **1.33x, 1.5x, 2x**: Maxine renders above the player output size, after which MPC Video Renderer downsamples the result to the actual display size.

Oversampling can improve fine detail and reduce aliasing, but it increases GPU and VRAM usage substantially. It is also limited to a maximum of 4x the source dimensions. A Ctrl+J message such as **`2x (clamped to 4x source limit)`** means the requested oversampled size was reduced to that maximum. It is informational, not an error.

### Max source

Limits which source resolutions are eligible for Maxine processing.

- **Disabled**: disables Maxine processing through the source-limit control.
- **SD or lower**
- **720p or lower**
- **1080p or lower**
- **1440p or lower**

A source above the selected limit bypasses Maxine. This prevents expensive processing on material that is already high resolution.

### Denoise

Adds a noise and compression-artifact cleanup pass.

- **Off** disables the pass.
- **Low, Medium, High, Ultra** increase its strength.

When **Operation** is set to Denoise only, this setting is required. When upscaling, it is optional. Strong denoise can remove real texture along with noise, so begin with Low or Medium when a source actually needs cleanup.

### Deblur

Adds a blur-reduction pass.

- **Off** disables the pass.
- **Low, Medium, High, Ultra** increase its strength.

When **Operation** is set to Deblur only, this setting is required. Strong deblur may exaggerate edges or halos, so conservative settings are usually better.

### Pipeline

Controls the order in which upscale, denoise, and deblur are applied when more than one pass is enabled.

Available orders are:

- Upscale -> Denoise -> Deblur
- Upscale -> Deblur -> Denoise
- Denoise -> Deblur -> Upscale
- Deblur -> Denoise -> Upscale
- Denoise -> Upscale -> Deblur
- Deblur -> Upscale -> Denoise

Order can change the look of the result. Cleaning before upscaling may prevent artifacts from being enlarged, while cleaning after upscaling may give the filters more pixels to analyze. Leave the default order unless a particular source looks better with another sequence.

### CUDA GPU

Selects the NVIDIA GPU used for Maxine processing.

- **Auto** is recommended for normal single-GPU systems.
- **GPU 0** through **GPU 7** allow manual selection on multi-GPU systems.

The CUDA device number may not always match the number shown in Windows Task Manager or the physical display connection.

### Auto high-bitrate threshold

Used only when **Source type** is Automatic.

- valid range: **1 to 1000 Mbps**
- default: **20 Mbps**

Sources at or above the threshold use the High Bitrate model. Lower-bitrate sources use Standard.

The bitrate comes from the file's video track when it is listed there. Many MKV and TS files don't list one, so the average of the whole file, including audio, is used instead. Web streams and live sources may have no known bitrate and then use Standard. Detailed Ctrl+J statistics show the detected value.

## Main MPC Video Renderer settings relevant to Maxine

### Use Direct3D 11

Recommended on Windows 10/11, especially when LAV Video Decoder is also using D3D11 hardware decoding. Maxine requires the Direct3D 11 processing path in this fork.

### Use for resizing

Lets the DXVA2/D3D11 video processor handle resizing. Maxine has its own output-size controls, but this setting still affects the renderer's normal fallback behavior when Maxine is not active.

### Request Super Resolution

This is the normal driver-level video-processor Super Resolution control. It is separate from NVIDIA Maxine. When Maxine is enabled, the custom Maxine path takes priority for eligible content.

### RTX Video HDR

Converts SDR video to HDR through NVIDIA's driver-level processing. It cannot be used at the same time as Maxine in this build. Disable RTX Video HDR when using Maxine.

### Show statistics

Displays the renderer debug overlay. MPC-HC also toggles this overlay with **Ctrl+J**. The overlay is the fastest way to confirm which processing path is actually active.

## RIFE processing size

RIFE has two independent options. **Preserve 10-bit**, off by default, uses RGBA16F working
and output surfaces when the source and video-conversion path retain more than
8 bits. Explicit 8-bit conversion stays 8-bit. Models still use their existing
mixed FP16/FP32 arithmetic; this option avoids the BGRA8 input/output bottleneck.
Normal rendering retains precision until its existing output conversion/dither.
Maxine's current BGRA8 input remains an 8-bit boundary and the BGRA CUDA handoff
is bypassed for this precision path. Larger surfaces can cost memory/bandwidth.

**Feature reuse**, on by default, runs the image encoder once per immutable source pair and
execution context for the pinned 4.15 Lite and 4.25 Lite exports. 4.4 and
4.6 lack that encoder. Only the image encoder is shared: each target time still
runs the full flow/synthesis network, so the output matches the original engine
to within FP16 rounding. On an RTX 2070 SUPER at 1080p, TensorRT time per
frame without and with reuse (first / later targets of a pair) measured 17.9 and
18.8 / 14.8 ms for 4.25 Lite, and 17.5 and
18.3 / 14.3 ms for 4.15 Lite. The fixed-size stages also needed about 1.2 GB
instead of 4.1 GB of runtime VRAM with two GPU threads. Hash-qualified
encoder/synthesis sidecars are included in the
model package; they leave original models and old plans intact. The first use
builds separate fixed-resolution stage plans. A new pair, seek, drain or failed
request invalidates reuse. Missing/incompatible sidecars fall back to the
original engine; detailed Ctrl+J reports whether features are actually active.

**Flow reuse** goes further, on 4.25 Lite with Feature reuse on, and is on by default in its
Coarse mode. Like the fused warp, it runs on every supported card; only the RTX 2070 SUPER below has been measured. It estimates
motion once per source pair, halfway between the two frames, and moves that estimate to
each target time. *Coarse* still runs the finest network block per target; *Retime* runs
none and only warps and blends. Motion within a pair then becomes a straight line, so
this is an approximation, not a rounding difference. Settings saved before it became the default keep their choice.
On an RTX 2070 SUPER at 1080p and 8x, mean GPU time per generated frame measured 3.79 ms
with it off, 2.75 ms with Coarse and 0.95 ms with Retime. Against true in-between frames
of synthetic clips, positions were more accurate than the model's own off-centre output,
but moving edges looked more translucent. Judge it on your own footage. Each mode builds
its own plans on first use. Detailed Ctrl+J reports which mode is actually active.
This is experimental: compare delivered FPS and picture quality at identical
settings. Encoder reuse does not guarantee a throughput improvement.

The **AI model** dropdown selects one interpolation backend. **Maxine Frame Generation** appears when the GPU selection supports it (NVIDIA Ada or Blackwell). On mixed GPU systems, choose a supported GPU explicitly. Maxine needs to run on the renderer's Direct3D 11 adapter. It uses one GPU context and 8-bit SDR surfaces. RIFE-specific engine and reuse settings apply when a RIFE model is selected.

Frame interpolation settings includes an optional processing-size control:

- **Source resolution** (default) keeps the original oriented picture size.
- **Match displayed size** reduces it to fit the displayed video rectangle, without upscaling.
- **Custom limit** caps the short edge, preserving aspect ratio and never upscaling. For example, 720 gives 1280x720 for a 1920x1080 source, or 720x1280 for a portrait 1080x1920 source.

Lower resolution trades picture detail for less inference work. All frames in the active RIFE path use this working size, including source endpoints. Normal resizing and optional Maxine enhancement then produce the displayed image. Maxine's extra work can offset the inference saving, so compare first with Maxine disabled. Source-size playback rules still match the original video.

**Light output sharpening** adds one pixel-shader pass after the final SDR shader resize of RIFE frames. It is off by default. Ctrl+J shows **RIFE sharpen** when the pass ran.

**Hold gaps of 100 ms or more** leaves the earlier source frame on screen during long gaps and resumes interpolation on the next eligible pair. This is off by default. Ctrl+J shows the number of gaps held under **RIFE gaps**.

**Hold motion faster than N% of width** targets the smear RIFE can produce when it cannot track motion, most often on low-frame-rate or heavily compressed video: instead of a still double image, the earlier source frame stays on screen for that pair, so fast moments stutter rather than blur. Before inference, SVPflow1 motion analysis measures how far the fastest-moving 2% of the picture travels between the two source frames, as a percent of picture width. Blocks the search cannot match, such as a small object moving too far, count as faster than any limit. Held pairs skip RIFE entirely. It runs whichever scene detection is selected, is off by default, and defaults to 10% when enabled. Ctrl+J's **RIFE motion** line shows the latest and recent-peak measurement and how many pairs were held; set the limit just below the values you see during smeared scenes.

Ctrl+J's existing **RIFE input** line shows original, working and model-padded dimensions. Match displayed size can reinitialize RIFE when the displayed rectangle changes; a custom limit stays independent of window size. Changed working dimensions invalidate queued frames and the learned capacity. Seeking and pause/resume otherwise retain their existing behavior, and Stop still clears it. Performance Boost may build a new engine for the new working dimensions; existing caches are retained.

**SVPflow1 motion vectors** is the first scene-detector choice and the default for new or reset settings. Existing saved detector selections remain selected.

## When Maxine will not activate

The Ctrl+J overlay normally explains why Maxine was bypassed. Common reasons include:

- Operation is Disabled
- Max source is Disabled
- the video exceeds the selected Max source limit
- the current input is HDR
- RTX Video HDR is enabled
- the Maxine runtime could not be loaded
- RIFE or another Maxine effect is starting up or shutting down; Maxine resumes by itself once it finishes
- Match player output does not require enlargement and no cleanup pass is enabled
- the requested frame would exceed a Direct3D 11 texture-size limit

HDR input is not supported by the current Maxine path. Normal MPC Video Renderer HDR passthrough or HDR-to-SDR processing continues to work when Maxine is bypassed.

## Verify the installation

Play an SDR video and press **Ctrl+J**. Check for:

- an NVIDIA Maxine status line showing the active operation
- the selected Standard, High Bitrate, or Bicubic mode
- the source and Maxine processing resolutions
- the runtime path under `%LOCALAPPDATA%\MPCVR Maxine Runtime\nvvfx\libs`

The overlay is also the most useful information to capture when reporting a problem.

## Player updates and the restore shortcut

Updates of K-Lite or MPC-BE may replace the custom renderer with the normal bundled MPC Video Renderer. Installing another player afterwards needs the same step.

When that happens:

1. Close the player.
2. Double-click **Restore MPC-VR Maxine** on the desktop.
3. Approve the administrator prompt.
4. Reopen the player.

The shortcut downloads the latest custom renderer, verifies its SHA-256 hash, and installs it for each detected player. The Maxine runtime normally remains installed and does not need to be reinstalled.

## Manual or portable installation

`MPCVR-Portable.zip` contains the renderer files only. It is intended for advanced users who already know where their player loads MPC Video Renderer from.

The manual ZIP does not perform the complete setup and does not install the Maxine runtime or environment variable. Most users should use `MPCVR-Setup.zip` instead. For a portable player, MPC-HC loads `MPCVR\MpcVideoRenderer64.ax` from its own folder; MPC-BE loads the registered filter, so put the file in `Filters` beside it and register it with `regsvr32` as administrator.

## Key renderer features

- Direct3D 11 and DXVA2 video-processing paths
- support for D3D11 and DXVA2 hardware decoders
- hardware deinterlacing for NV12, P010/P016, YUY2, and other supported formats
- shader-based chroma upsampling, upscaling, and downscaling
- NVIDIA Maxine upscaling, denoise, deblur, selectable pass ordering, multi-GPU selection, and output oversampling
- NVIDIA driver-level Super Resolution and RTX Video HDR support where available
- HDR10 and HLG playback
- partial Dolby Vision processing
- HDR passthrough and HDR-to-SDR tone mapping
- subtitle and OSD rendering
- frame rotation and flipping
- dithering when reducing 10/16-bit output to 8-bit
- exclusive fullscreen, VBlank, and presentation-timing controls

## Troubleshooting

### The AI upscaling button is missing

Confirm that the player is actually loading this fork's renderer. Open **View > Renderer Settings**, then check the Information tab or Ctrl+J overlay. A normal upstream renderer will not contain this fork's Maxine panel.

### Maxine runtime could not be loaded

Run `MPCVR-Setup.zip` again, close and reopen the player, and verify that Ctrl+J reports a runtime path under:

`%LOCALAPPDATA%\MPCVR Maxine Runtime\nvvfx\libs`

The required runtime files are:

- `NVCVImage.dll`
- `NVVideoEffects.dll`
- `nvngxruntime.dll`
- `nvngx_vsr.dll`
- `nvVFXVideoSuperRes.dll`

### A player update replaced the custom renderer

Use the **Restore MPC-VR Maxine** desktop shortcut.

### Playback becomes slow or frames are dropped

Reduce Quality, turn Oversampling off, lower the fixed Output size, disable Denoise or Deblur, or lower the Max source limit. Ultra quality plus 2x oversampling can be extremely expensive.

### The image looks overprocessed

Reduce Denoise or Deblur strength first. High and Ultra cleanup levels can remove natural texture or exaggerate edges depending on the source.

## Building from source

Use `./dev.ps1 build` for a quick local x64 build and `./dev.ps1 build -Architecture both` for x86/x64 validation. `build_mpcvr.cmd` remains available for upstream compatibility. Builds require Visual Studio C++ tools and the pinned repository submodules; the helper caches checksum-verified NASM.

Release automation produces an immutable Maxine release containing:

- `MPCVR-Setup.zip`
- `MPCVR-Portable.zip`
- `SHA256SUMS.txt`

The installer embeds exact immutable dependency pins from [VideoRenderer-Dependencies](https://github.com/marcmy/VideoRenderer-Dependencies/releases). Normal releases do not rebuild or republish those large components. Run the new setup once to migrate updater shortcuts installed by older releases.

Public versions identify both merged upstream and fork revisions, for example `0.10.9.2605 + Maxine/RIFE r2850`. Numeric Windows FileVersion remains `0.10.9.2850` for updater compatibility. Local/test builds also identify their exact source tree. See [the development workflow](https://github.com/marcmy/VideoRenderer/blob/master/docs/development/workflow.md) for sync, build, test, bundle, publication and verification commands.

## Upstream project

This repository is based on [Aleksoid1978/VideoRenderer](https://github.com/Aleksoid1978/VideoRenderer).

Upstream information and bug reports unrelated to this fork's Maxine changes should be checked against the upstream project first.

## License

MPC Video Renderer's code is licensed under the [GNU General Public License v3](https://www.gnu.org/licenses/gpl-3.0.html).

The optional SVPflow1 scene detector includes GPL-2.0-or-later motion-search
code from SVP/MVTools and x264 pixel kernels. Attribution, source provenance,
classifier differences and NASM build instructions are in
[external/SVPflow1/README.md](https://github.com/marcmy/VideoRenderer/blob/master/external/SVPflow1/README.md).
