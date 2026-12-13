"""CPU-only source contract checks for Maxine ExtMem/fence interop, async RIFE handoff,
native 1:1 enhancement, M19 Turing oversampling guard, and native SDK Strength wiring.
"""
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
maxine = (repo / "Source" / "NvidiaMaxineVSR.cpp").read_text(encoding="utf-8")
dx11 = (repo / "Source" / "DX11VideoProcessor.cpp").read_text(encoding="utf-8")
helper_h = (repo / "Source" / "DX11Helper.h").read_text(encoding="utf-8")

# 1. Exact 64-bit CUDA Driver API exports (never v1 32-bit cuMemcpy2DAsync / cuDeviceTotalMem)
assert '"cuMemcpy2DAsync_v2"' in maxine, "Must load 64-bit cuMemcpy2DAsync_v2"
assert '"cuMemcpy2DAsync"' not in maxine, "Must not load 32-bit v1 cuMemcpy2DAsync"
assert '"cuDeviceTotalMem_v2"' in maxine, "Must load 64-bit cuDeviceTotalMem_v2"
assert '"cuImportExternalMemory"' in maxine
assert '"cuImportExternalSemaphore"' in maxine
assert '"cuWaitExternalSemaphoresAsync"' in maxine
assert '"cuSignalExternalSemaphoresAsync"' in maxine

# 2. Safe teardown: DrainPendingCudaInputs(true) before destroying D3D/external resources or effect,
#    and COM-owned texture pointers released strictly after external memory destruction.
assert "DrainPendingCudaInputs(true);" in maxine
rel_idx = maxine.index("void ReleaseD3DImages()")
assert maxine.index("DrainPendingCudaInputs(true);", rel_idx) < maxine.index("DestroyExternalSurface(extInput);", rel_idx)
assert maxine.index("DestroyExternalSurface(extOutput);", rel_idx) < maxine.index("inputTexture.Release();", rel_idx)
assert maxine.index("DestroyExternalSurface(extOutput);", rel_idx) < maxine.index("outputTexture.Release();", rel_idx)
assert maxine.index("DrainPendingCudaInputs(true);", maxine.index("void ResetEffect()")) < maxine.index("NvVFX_DestroyEffect(effect);")
assert "CComPtr<ID3D11Texture2D> inputTexture;" in maxine
assert "CComPtr<ID3D11Texture2D> outputTexture;" in maxine

# 2b. Fixed-slot async CUDA input ring (no single shared borrowedInput or unconditional cudaInputBound stall)
assert "std::array<PendingCudaInput, MaxPendingCudaInputs> pendingCudaInputs" in maxine
assert "AcquireCudaInputSlot()" in maxine
assert "WaitForOldestPendingCudaInput()" in maxine
assert "|| m_impl->cudaInputBound" not in maxine

# 2c. Paired ExtMem input/output synchronization invariant
assert "const bool useExtIn = !cudaInput && useExtOut && m_impl->extInput.IsValid();" in maxine

# 2d. CUDA reads the wrong tiles of a short shared texture, so those are mapped instead of imported
import_idx = maxine.index("bool TryImportSharedTexture(")
assert import_idx < maxine.index("!IsCudaImportHeightSafe(desc.Height)", import_idx) < maxine.index("CuImportExternalMemory(", import_idx), (
    "Maxine must reject unsafe texture heights before importing them"
)

# 3. Shared textures + fallback + native strength skip of redundant passes
assert "Tex2D_DefaultShaderRTargetShared" in helper_h
assert "CheckCreateSharedOrDefault(" in dx11
assert "ShouldGuardMaxineM19Oversample(" in dx11
assert "MaxineModeSupportsSameSize(" in dx11 and "MaxineModeSupportsSameSize(" in maxine
assert "MaxineModeSupportsNativeStrength(" in maxine
assert "CanUseNativeMaxineStrength(" in dx11
assert "!useNativeStrength" in dx11, "RIFE CUDA export must be skipped when native SDK Strength handles AI amount"
assert "!CanUseNativeMaxineStrength(maxineUpscaleNeeded)" in dx11, "VP baseline resize must be skipped when native SDK Strength is active"
assert "IsNativeStrengthActive()" in dx11
assert "singlePassNativeStrengthEligible = activePassCount == 1 && amountApplies\n\t\t&& m_iMaxineBlend == MAXINE_BLEND_Maxine;" in dx11, (
    "The renderer blend needs Maxine's full-strength result, or AI amount is applied twice"
)
settings_source = (repo / "Source" / "VideoRenderer.cpp").read_text(encoding="utf-8")
assert settings_source.count("OPT_MaxineBlend") == 3, "The blend method must be defined, loaded and saved"
pin_source = (repo / "Source" / "VideoRendererInputPin.cpp").read_text(encoding="utf-8")
connect = pin_source.index("m_pBaseRenderer->m_dwUpstreamBitRate = FindUpstreamBitRate(pConnector);")
assert connect < pin_source.index("return __super::ReceiveConnection(pConnector, pmt);"), (
    "The bitrate must be known before the first media type is applied"
)
assert "const DWORD sourceBitRate = GetSourceBitRate();" in dx11, "Automatic must see the upstream bitrate"
page = (repo / "Source" / "PropPage.cpp").read_text(encoding="utf-8")
for use in ("dst.iMaxineBlend = src.iMaxineBlend;", "a.iMaxineBlend == b.iMaxineBlend",
            "settings.iMaxineBlend = ReadCombo(IDC_MAXINE_BLEND);"):
    assert use in page, f"The settings dialog must handle the blend method: {use}"

print("Maxine interop, native 1:1, M19 guard, and SDK Strength source contracts passed")
