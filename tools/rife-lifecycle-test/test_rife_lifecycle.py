import re
from pathlib import Path


repo = Path(__file__).resolve().parents[2]

renderer = (repo / "Source" / "RifeVideoRenderer.inl").read_text(encoding="utf-8")
legacy_renderer = (repo / "Source" / "VideoRenderer.cpp").read_text(encoding="utf-8")
dx11_header = (repo / "Source" / "DX11VideoProcessor.h").read_text(encoding="utf-8")
dx11_processor = (repo / "Source" / "DX11VideoProcessor.cpp").read_text(encoding="utf-8")
rife_pipeline = (repo / "Source" / "RifePlaybackPipeline.cpp").read_text(encoding="utf-8")
rife_bridge = (repo / "Source" / "RifeDX11Bridge.cpp").read_text(encoding="utf-8")
rife_loader = (repo / "Source" / "RifeFrameInterpolation.cpp").read_text(encoding="utf-8")
rife_runtime = (repo / "tools" / "RifeTensorRTRuntime" / "RifeTensorRTRuntime.cpp").read_text(encoding="utf-8")
rife_runtime += (repo / "tools" / "RifeTensorRTRuntime" / "RuntimeCreation.h").read_text(encoding="utf-8")


def function_body(source: str, marker: str) -> str:
    start = source.find(marker)
    assert start != -1, f"{marker} implementation was not found"
    brace = source.find("{", start)
    assert brace != -1, f"{marker} implementation body was not found"
    depth = 0
    for index in range(brace, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[brace:index + 1]
    raise AssertionError(f"{marker} implementation end was not found")


assert "RifeAlignedDimension" in dx11_header, (
    "RIFE source surfaces must be aligned to the model's 32-pixel spatial requirement"
)

prepared_start = dx11_processor.find("if (m_pFrameInterpolationTexture && m_pFrameInterpolationView)")
assert prepared_start != -1, "prepared-frame presentation branch was not found"
prepared_end = dx11_processor.find("\n\tHRESULT hr = S_OK;", prepared_start)
assert prepared_end != -1, "prepared-frame presentation branch end was not found"
prepared_branch = dx11_processor[prepared_start:prepared_end]
assert "GetRifePresentationContentSize(m_RifeRenderingSurface)" in prepared_branch and "ResizeRifePresentation" in prepared_branch, (
    "aligned RIFE surfaces must crop padding and scale the content into the presentation rectangle"
)

assert "static bool RifeFramesCompatible" in rife_pipeline and "RifeFramesCompatible(*previous, *currentFrame)" in rife_pipeline, (
    "the worker must never pair RIFE source textures from different device/size generations"
)

gap = function_body(rife_pipeline, "if (currentFrame->settings.bRifeHoldLongGaps")
assert "scheduler.ResetForLongGap(previous->time, currentFrame->time)" in rife_pipeline
assert "EnsureRuntimeBuild" not in gap and "DispatchPairJob" not in gap
assert gap.index("drainPending(true)") < gap.index("if (IsCurrent(*currentFrame))")
assert gap.index("if (!previous->sourcePresentationQueued)") < gap.index("QueueSourceFrame(*previous, previous->time)")
assert gap.index("QueueSourceFrame(*previous, previous->time)") < gap.index("QueueSourceFrame(*currentFrame, currentFrame->time)")
assert "adaptiveGapEnd = currentFrame->time" in gap and "continue;" in gap

# An engine build can outlive the renderer instance when the player switches
# files, so its thread must keep the renderer DLL loaded until it exits, and a
# loaded runtime stays pinned so its TensorRT plugin registration never races
# another instance's builder.
pinned_header = (repo / "Source" / "ModulePinnedThread.h").read_text(encoding="utf-8")
maxine = (repo / "Source" / "NvidiaMaxineVSR.cpp").read_text(encoding="utf-8")
for source in (rife_pipeline, maxine):
    assert ".detach()" not in source, "unjoined renderer threads must pin the renderer DLL"
pinned_main = function_body(pinned_header, "inline DWORD WINAPI ModulePinnedThreadMain(")
assert pinned_main.rstrip("}").rstrip().endswith("FreeLibraryAndExitThread(module, 0);")
assert "GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS," in function_body(pinned_header, "inline bool StartModulePinnedThread(")
assert "GET_MODULE_HANDLE_EX_FLAG_PIN" in function_body(pinned_header, "inline void PinLoadedModule(")
build = function_body(rife_pipeline, "void EnsureRuntimeBuild(")
assert "StartModulePinnedThread([state, device" in build and "std::thread(" not in build
init = function_body(rife_loader, "bool CRifeFrameInterpolation::LoadAndCreate(")
assert init.index("PinLoadedModule(module)") < init.index("exports.create(&params, &handle)")
# Runtime creation (CUDA graph capture), destruction, and Maxine model
# load/destroy share one process-wide CUDA lifecycle lock so they never
# overlap across renderer instances.
cuda_lock_header = (repo / "Source" / "CudaLifecycleLock.h").read_text(encoding="utf-8")
# CudaLifecycleLockTest.cpp covers how shared frames and exclusive transitions behave.
assert "inline CudaLifecycleMutex& SharedCudaLifecycleMutex()" in cuda_lock_header
create = init[init.index("SharedCudaLifecycleMutex()") - 60:init.index("exports.create(&params, &handle)")]
assert "std::lock_guard lock(SharedCudaLifecycleMutex());" in create
assert "cancel && cancel->load(std::memory_order_acquire)" in create
reset = function_body(rife_loader, "void CRifeFrameInterpolation::Reset()")
assert reset.index("std::lock_guard lock(SharedCudaLifecycleMutex());") < reset.index("m_destroy(m_handle)")

pipeline_dtor = function_body(rife_pipeline, "~Impl()")
assert "runtimeBuild->cancelled.store(true" in pipeline_dtor
assert "entry.second->cancelled.store(true" in pipeline_dtor
assert "&state->cancelled" in build

# Maxine: runtime DLLs stay loaded across files, model loads/destroys serialize
# against RIFE via SharedCudaLifecycleMutex(), and closing a file never waits
# for a background load or contended CUDA lifecycle lock.
load = function_body(maxine, "bool LoadRuntime(")
assert load.index("PinLoadedModule(") < load.index("break;")
ensure_effect = function_body(maxine, "bool EnsureEffect(")
assert ensure_effect.index("SharedCudaLifecycleMutex()") < ensure_effect.index("NvVFX_Load(effect)")
assert "cancelModelLoad.load(std::memory_order_acquire)" in ensure_effect
assert ensure_effect.count("SharedCudaLifecycleMutex()") >= 2
generate_frame = function_body(maxine, "bool CNvidiaMaxineVSR::GenerateFrame(")
assert generate_frame.index("SharedCudaLifecycleMutex()") < generate_frame.index("vfg.NvVFX_Load(vfg.effect)")
reset_effect = function_body(maxine, "void ResetEffect()")
assert reset_effect.index("cancelModelLoad.store(true") < reset_effect.index("modelLoadThread.join()")
assert reset_effect.index("SharedCudaLifecycleMutex()") < reset_effect.index("NvVFX_DestroyEffect(effect)")
destructor = function_body(maxine, "CNvidiaMaxineVSR::~CNvidiaMaxineVSR()")
assert "cancelModelLoad.store(true" in destructor
assert "StartModulePinnedThread(" in destructor and "m_impl.release()" in destructor
assert destructor.index("modelLoadDone") < destructor.index("StartModulePinnedThread(")
assert destructor.index("ReleaseD3DImages()") < destructor.index("std::try_to_lock")
assert "SharedCudaLifecycleMutex(), std::try_to_lock" in destructor

# Per-frame Maxine work must not overlap RIFE graph capture either, because
# nvngx_vsr.dll exits the process on any CUDA error. It only tries the lock: the
# caller holds the renderer lock, so a frame is skipped instead of waiting.
frame_try_lock = "std::shared_lock cudaFrameLock(SharedCudaLifecycleMutex(), std::try_to_lock)"
process = function_body(maxine, "bool CNvidiaMaxineVSR::Process(")
assert frame_try_lock in process, "Maxine frames must try the shared CUDA lifecycle lock"
assert process.index(frame_try_lock) < process.index("EnsureEffect(")
assert process.index(frame_try_lock) < process.index("NvVFX_Run(")
assert "std::lock_guard cudaLifecycleLock" not in process, "a Maxine frame must never wait for the lock"
assert frame_try_lock in generate_frame, "Maxine generated frames must try the shared CUDA lifecycle lock"
for cuda_call in ("CreateEffectStream(", "NvVFX_CreateEffect(", "NvVFX_Run("):
    assert generate_frame.index(frame_try_lock) < generate_frame.index(cuda_call)
effect_run = re.compile(r"NvVFX_Run\([\w.>-]*effect\b")
guarded_runs = len(effect_run.findall(process)) + len(effect_run.findall(generate_frame))
assert guarded_runs >= 2 and len(effect_run.findall(maxine)) == guarded_runs, (
    "every NvVFX_Run call must be inside a function that holds the shared CUDA lifecycle lock"
)
assert "pEffect->IsModelLoading() || pEffect->WasDeferred()" in dx11_processor, (
    "a deferred Maxine frame must be reported like a loading model, not as a failure"
)

# Fast-motion hold: decided from SVPflow1 motion before inference, and always a
# repeat of the earlier source frame, never a scene blend.
process_pair = function_body(rife_pipeline, "void ProcessPairJob(")
fast = process_pair.index("second.settings.bRifeHoldFastMotion")
assert process_pair.index("DetectSvpSceneCut(workerState, first, second, svpMotion)") < fast
assert "RifeFastMotionExceeds(svpMotion->fastMotion" in process_pair
assert process_pair.index("result.fastMotionHold = true") < process_pair.index("GenerateRife(")
present = function_body(rife_pipeline, "bool PresentPairJob(")
held = function_body(present, "if (result.fastMotionHold)")
assert "QueueTexture(second, first.texture.p, target.presentationTime, true)" in held
assert "sceneBlender" not in held
assert present.index("if (result.fastMotionHold)") < present.index("if (result.sceneCut)")

assert "AcquireRifePresentationSurface" in dx11_header and "AcquireRifePresentationSurface" in rife_bridge, (
    "generated RIFE frames need a presentation surface whose retirement query owns texture reuse"
)
generate_rife = function_body(rife_pipeline, "bool GenerateRife(")
assert "InterpolateRifeOutput(*runtime, contextIndex, first, second," in generate_rife
assert "outputTexture" not in generate_rife, (
    "parallel RIFE inference must write into a context-owned texture instead of the shared scene-blend texture"
)
submit = function_body(rife_pipeline, "bool Submit(")
assert "CopyResource(inferenceAsFirst, texture)" in submit and "CopyResource(inferenceAsSecond, texture)" in submit, (
    "parallel source frames must stage role-specific CUDA input copies immediately after source preparation"
)
assert "frame.inferenceAsFirst = inferenceAsFirst" in submit and "frame.inferenceAsSecond = inferenceAsSecond" in submit, (
    "the role-specific CUDA inputs must follow the source frame through adjacent pair jobs"
)
assert "std::optional<InputResourceClaim> inputResourceClaim" in rife_runtime, (
    "the runtime must protect only genuinely shared CUDA graphics resources"
)
assert "inputResourceClaim->Release()" in rife_runtime and "inputReleasedEvent" in rife_runtime, (
    "shared A/B inputs must be released after map/pack/unmap instead of serializing full TensorRT requests"
)
assert "MPCVR_RIFE_CREATE_DEFER_INPUT_RELEASE" in rife_runtime and "state.inputReleasePending" in rife_runtime, (
    "the renderer runtime must carry a deferred input ownership release into the next invocation of that context"
)
output_release = rife_runtime.index("const cudaError_t releaseResult = batchDeferred ? releaseBatch() : releaseOutput();")
deferred_release = rife_runtime.index("if (m_deferInputRelease && !reusePackedInput) {", output_release)
assert deferred_release > output_release and "releaseInputs(state.stream)" in rife_runtime[deferred_release:deferred_release + 1400], (
    "renderer deferred input ownership must be queued after output handoff instead of contending with TensorRT/output work"
)
assert "cudaEventQuery(state.startEvent)" in rife_runtime and "cudaEventSynchronize(state.startEvent)" in rife_runtime, (
    "handoff diagnostics must split pre-start queue delay from post-start completion wait"
)
assert "stats.handoffStartWaitMs" in rife_runtime and "stats.handoffEndWaitMs" in rife_runtime, (
    "the runtime must publish the split handoff timing"
)
assert "offsetof(MpcvrRifeCreateParams, flags)" in rife_runtime, (
    "ABI-2 runtimes must continue accepting the original create-params size before the optional flags tail"
)
assert "params.size >= sizeof(MpcvrRifeCreateParams)" in rife_runtime, (
    "the deferred-release flag must only be read when the caller supplied the optional ABI-2 tail"
)
assert "MpcvrRifeDrainContext" in rife_runtime and "DrainContext(i)" in rife_runtime, (
    "deferred input releases must be drainable before runtime registration teardown"
)
assert "exports.drainContext ? MPCVR_RIFE_CREATE_DEFER_INPUT_RELEASE : 0u" in rife_loader, (
    "the renderer must only enable deferred release when the runtime exposes the optional drain operation"
)
assert "m_inputPackMutex" not in rife_runtime, (
    "pre-staged input copies must not be serialized by a process-wide input-pack mutex"
)
assert "cudaStreamBeginCapture" in rife_runtime and "cudaGraphLaunch" in rife_runtime, (
    "TensorRT submission should use a per-context CUDA graph when capture is supported"
)
assert "state->context->setTensorAddress" in rife_runtime and "PrepareContexts()" in rife_runtime, (
    "fixed per-context tensor buffers should be bound during runtime preparation"
)
acquire_output = function_body(rife_pipeline, "ID3D11Texture2D* AcquireInferenceOutput(")
assert "workerState.inferenceOutputs" in acquire_output and "CreateInferenceSurface" in acquire_output, (
    "CUDA outputs must come from a stable per-context pool instead of creating a registered texture every frame"
)
process_pair = function_body(rife_pipeline, "void ProcessPairJob(")
assert "iRifeModel                      = RIFE_MODEL_425_LITE;" in (repo / "Source" / "IVideoRenderer.h").read_text(encoding="utf-8"), (
    "4.25 Lite is the default model, as the fastest and the one every speedup applies to"
)
# Imported surfaces have no map to order them: D3D11 copies are ordered by a fence, and a worker
# must wait for the last copy before reading. Without this, CUDA reads half-copied frames.
assert "WaitRifeCopyFence(second.processor->LastRifeCopyFence())" in process_pair, (
    "a worker must wait for staged D3D11 copies before CUDA reads imported surfaces"
)
assert "SignalRifeCopyFence" in rife_pipeline and "FlushRifeCopies" in rife_pipeline, (
    "staged input copies must signal and flush the copy fence"
)
assert "SignalRifeCopyFence" in rife_bridge, (
    "presentation copies out of an imported output must signal the copy fence"
)
assert "D3D11_RESOURCE_MISC_SHARED" in rife_pipeline and "CreateBgraTexture(device, width, height, texture, format);" in rife_pipeline, (
    "inference surfaces are shared to import them, falling back to a plain texture when they can't be"
)
assert "if (shared && IsCudaImportHeightSafe(height) &&" in rife_pipeline, (
    "the runtime imports every shared surface, so a height CUDA reads wrongly must stay unshared"
)
assert "class PersistentSurfaces" in rife_runtime and "cudaImportExternalMemory" in rife_runtime, (
    "shared surfaces are imported once, with no map, unmap or device lock per request"
)
assert "first.inferenceAsFirst" in process_pair and "second.inferenceAsSecond" in process_pair
assert "second.inferenceAsFirst" in process_pair, (
    "single-context mode must fall back to the one staged input copy"
)
assert "AcquireInferenceOutput" in generate_rife and "result.generated" in process_pair, (
    "parallel pair workers must use pre-staged CUDA inputs and retain results until ordered presentation"
)
assert "workerState.retainedInputFirst = job.first" in process_pair and "workerState.retainedInputSecond = job.second" in process_pair, (
    "deferred CUDA input release must keep source-pool slots alive until the same context advances again"
)
assert "workerState.retainedInputRuntime = job.runtime" in process_pair and "DrainRetainedInputs(workerState)" in process_pair, (
    "switching runtime instances must drain the old context before releasing its retained source slots"
)
assert "if (runtimeInvoked) retainDeferredInputs();" in process_pair, (
    "an output allocation failure before runtime invocation must preserve the previous pair's deferred CUDA inputs"
)
assert "DrainAllRetainedInputs();" in rife_pipeline, (
    "pipeline reset/runtime changes must drain deferred input ownership before reusing the source pool"
)
present_pair = function_body(rife_pipeline, "bool PresentPairJob(")
assert "QueueTexture(" in present_pair and "result.generated" in present_pair, (
    "completed pair jobs must enter presentation through the ordered source-copy path"
)
worker_main = function_body(rife_pipeline, "void WorkerMain(")
assert "pendingPairs.front()" in worker_main and "PresentPairJob(*job)" in worker_main, (
    "parallel pair completion must be drained in source-pair order"
)
adopt_frame = function_body(rife_pipeline, "SourceFramePtr AdoptFrame(")
assert "ReleaseFrame(*owned)" in adopt_frame, (
    "shared source frames must retain their source-pool slot until every adjacent pair job releases them"
)

assert "ForgetRifeSettings(this)" in legacy_renderer, (
    "destroying a renderer must remove its address from the RIFE settings-load tracker"
)
assert "g_rifeSettingsLoaded.erase(renderer)" in renderer, (
    "RIFE settings tracker cleanup must actually erase the dead renderer address"
)

destructor = function_body(legacy_renderer, "CMpcVideoRenderer::~CMpcVideoRenderer(")
assert "m_RifePipeline.reset()" in destructor, (
    "renderer teardown must join/destroy the RIFE worker before destroying the video processor"
)
assert destructor.find("m_RifePipeline.reset()") < destructor.find("m_VideoProcessor.reset()"), (
    "the RIFE worker must not retain raw processor references after the processor is destroyed"
)

for transition in ("NewSegment", "BeginFlush"):
    marker = f"CMpcVideoRenderer::{transition}("
    body = function_body(legacy_renderer, marker)
    assert "m_RifePipeline->Suspend()" in body, (
        f"{transition} must invalidate queued/in-flight RIFE work while preserving the learned cap"
    )

receive = function_body(renderer, "CMpcVideoRenderer::Receive(")
legacy_receive = function_body(legacy_renderer, "CMpcVideoRenderer::ReceiveLegacy(")
for name, body in (("RIFE", receive), ("ordinary", legacy_receive)):
    paused_block = function_body(body, "if (m_State == State_Paused)")
    paused_draw = paused_block.index("DoRenderSample(m_pMediaSample)")
    paused_ready = paused_block.index("Ready();")
    assert paused_ready < paused_draw, (
        f"{name} paused readiness must not wait for drawing or enhancement initialization"
    )
    assert "m_State == State_Paused && !m_bFlushing && m_pMediaSample" in paused_block[:paused_ready], (
        f"{name} preroll must not draw or signal readiness for a sample invalidated by Run/Stop/flush"
    )
    post_draw = paused_block[paused_draw:]
    revalidate_pos = post_draw.index("m_State == State_Stopped || m_bFlushing || m_pMediaSample != pSample")
    restore_pos = post_draw.index("m_bInReceive = TRUE;", revalidate_pos)
    assert restore_pos > revalidate_pos, (
        f"{name} paused preroll must revalidate sample ownership and restore m_bInReceive before WaitForRenderTime"
    )
    assert body.index("if (m_State == State_Paused)") < body.index("hr = WaitForRenderTime();")
assert "DoRenderSample(m_pMediaSample)" in receive and "m_RifePipeline->Suspend()" in receive, (
    "paused seek preroll/source fallback must preserve the learned cap when invalidating RIFE work"
)
assert "m_RifePipeline->Reset()" not in receive, (
    "Receive must not turn a seek/flush suspension into a hard controller reset"
)

stop = function_body(legacy_renderer, "CMpcVideoRenderer::Stop(")
assert "m_RifePipeline->Reset()" in stop, (
    "Stop must discard the learned cap for the next playback session"
)

reset_nonblocking = function_body(rife_pipeline, "void ResetNonBlocking(")
hard_reset_mark = reset_nonblocking.find("hardResetPending.store(true")
reset_serial_increment = reset_nonblocking.find("resetSerial.fetch_add(")
assert 0 <= hard_reset_mark < reset_serial_increment, (
    "a hard reset must be recorded before publishing its reset serial"
)
assert "hardResetPending.exchange(false" in worker_main, (
    "a Stop reset must survive a subsequent seek/flush before the worker processes either reset"
)

set_settings = function_body(renderer, "CMpcVideoRenderer::SetSettings(")
assert "RifeSettingsChanged(adjusted, m_Sets)" in set_settings and "m_RifePipeline->Reset()" in set_settings, (
    "a RIFE settings change must still discard the learned cap"
)

# MPC-HC frame-steps one sample after every seek while paused. Only
# DoRenderSample() completes the step, so RIFE must not take that sample.
rife_receive = function_body(renderer, "HRESULT CMpcVideoRenderer::Receive(IMediaSample* pSample)")
submit_index = rife_receive.find("m_RifePipeline->SubmitSample(")
assert submit_index != -1, "RIFE Receive no longer submits samples"
assert "m_State == State_Running && m_VideoProcessor->Type() == VP_DX11 && !m_Stepping" in rife_receive, (
    "RIFE must leave a frame-stepped sample to the synchronous renderer"
)
assert "if (!m_Stepping) {" in rife_receive[:submit_index], (
    "a frame step requested while Receive waits for its locks must also bypass RIFE"
)
synchronous = rife_receive.find("Render(m_pMediaSample);", submit_index)
assert synchronous != -1, "stepped samples have no synchronous render path"
do_render = function_body(legacy_renderer, "HRESULT CMpcVideoRenderer::DoRenderSample(IMediaSample* pSample)")
assert "m_Stepping && !(--m_Stepping)" in do_render and "EC_STEP_COMPLETE" in do_render, (
    "DoRenderSample must still complete frame steps"
)

print("RIFE lifecycle/source-contract test passed")
