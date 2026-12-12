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

# 2. Safe teardown: DrainPendingCudaInputs(true) before destroying D3D/external resources or effect
assert "DrainPendingCudaInputs(true);" in maxine
assert maxine.index("DrainPendingCudaInputs(true);", maxine.index("void ReleaseD3DImages()")) < maxine.index("DestroyExternalSurface(extInput);")
assert maxine.index("DrainPendingCudaInputs(true);", maxine.index("void ResetEffect()")) < maxine.index("NvVFX_DestroyEffect(effect);")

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

print("Maxine interop, native 1:1, M19 guard, and SDK Strength source contracts passed")
