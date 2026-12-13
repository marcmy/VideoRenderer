#include <cassert>
#include <iostream>

#include "../../Source/CudaImportPolicy.h"
#include "../../Source/MaxineInteropPolicy.h"
#include "../../Source/MaxineSpatialPolicy.h"
#include "../../Source/MaxineRunFailure.h"
#include "../../Source/RifeVideoProcessorPolicy.h"

int main()
{
	// Exact failing anamorphic case: 720 stored pixels must not be sent
	// directly to a 626-wide AI target while enlarging the height to 1080.
	assert((ResolveMaxineUpscaleEnvelope({720, 480}, {626, 1080}) == MaxineSpatialSize{720, 1243}));
	assert((ResolveMaxineUpscaleEnvelope({480, 720}, {1080, 626}) == MaxineSpatialSize{1243, 720}));
	assert((ResolveMaxineUpscaleEnvelope({1280, 720}, {1920, 1080}) == MaxineSpatialSize{1920, 1080}));
	assert((ResolveMaxineUpscaleEnvelope({278, 480}, {1080, 1865}) == MaxineSpatialSize{1080, 1865}));
	assert((ResolveMaxineUpscaleEnvelope({1920, 1080}, {1280, 720}) == MaxineSpatialSize{1280, 720}));
	assert((ResolveMaxineUpscaleEnvelope({720, 480}, {90, 1080}) == MaxineSpatialSize{}));
	assert((ResolveMaxineUpscaleEnvelope({}, {1920, 1080}) == MaxineSpatialSize{}));
	// Native RTX VSR is a presentation pass on unpadded content, with Maxine
	// exclusion and a precision-preserving fallback for unsupported RGB/HDR.
	assert(CanUseRifeVideoProcessorUpscale(true, false, true, {1280, 720}, {1920, 1080}));
	assert(CanUseRifeVideoProcessorUpscale(true, false, true, {278, 480}, {626, 1080}));
	assert(!CanUseRifeVideoProcessorUpscale(true, true, true, {1280, 720}, {1920, 1080}));
	assert(!CanUseRifeVideoProcessorUpscale(false, false, true, {1280, 720}, {1920, 1080}));
	assert(!CanUseRifeVideoProcessorUpscale(true, false, false, {1280, 720}, {1920, 1080}));
	assert(!CanUseRifeVideoProcessorUpscale(true, false, true, {1920, 1080}, {1280, 720}));
	assert(!CanUseRifeVideoProcessorUpscale(true, false, true, {1280, 720}, {1920, 720}));
	MaxineRunFailure failure;
	const MaxineRunBinding rejected{{720, 480}, {626, 1080}, 3, -1, 7};
	const MaxineRunBinding rife{{278, 480}, {1080, 1865}, 3, -1, 7};
	assert(!failure.HasDifferentBinding(rife));
	failure.Record(rejected);
	for (int frame = 0; frame < 10000; ++frame) assert(!failure.HasDifferentBinding(rejected));
	assert(failure.HasDifferentBinding(rife));
	auto different = rejected;
	different.mode = 18;
	assert(failure.HasDifferentBinding(different));
	different = rejected;
	different.adapter = 8;
	assert(failure.HasDifferentBinding(different));
	failure.Clear();
	assert(!failure.HasDifferentBinding(rife));

	// RIFE presentation textures can otherwise satisfy every direct-input
	// condition while still being owned by RIFE's persistent CUDA registration.
	assert(CanUseDirectMaxineInput(true, false));
	assert(!CanUseDirectMaxineInput(true, true));
	assert(!CanUseDirectMaxineInput(false, false));

	// Measured per height, comparing every pixel of an imported texture with the D3D11 one.
	// 240, 352, 360 and 480 scrambled the picture; 272, 320, 416 and 448 also made CUDA fail
	// for the rest of the process (CUDA error 700).
	for (const uint32_t height : {0u, 144u, 240u, 272u, 320u, 352u, 360u, 416u, 448u, 480u}) {
		assert(!IsCudaImportHeightSafe(height));
	}
	for (const uint32_t height : {128u, 256u, 384u, 512u, 536u, 544u, 576u, 720u, 804u, 1080u, 1440u, 1934u, 2160u, 4320u}) {
		assert(IsCudaImportHeightSafe(height));
	}

	// Ordinary landscape playback keeps the exact aspect-fitted output size.
	assert((ResolveMaxineMatchOutputBaseSize(
		{1280, 720}, {1440, 1080}, {1920, 1080}, false) == MaxineSpatialSize{1440, 1080}));

	// Portrait 720p is the rotated equivalent of 1280x720. On a 1080p player
	// surface it should therefore resolve to the 1080p class, not be rejected
	// because the aspect-fitted rectangle is only 608x1080.
	assert((ResolveMaxineMatchOutputBaseSize(
		{720, 1280}, {608, 1080}, {1920, 1080}, true) == MaxineSpatialSize{1080, 1920}));

	// An auto-sized portrait player window on a landscape 1080p display still
	// uses the display's vertical resolution axis for the portrait source class.
	// It should match the same 944-line class reached after widening the window,
	// rather than suppressing VSR because the fitted width is only 531 pixels.
	assert((ResolveMaxineMatchOutputBaseSize(
		{720, 1280}, {531, 944}, {1920, 1080}, true) == MaxineSpatialSize{944, 1678}));
	assert((ResolveMaxineMatchOutputBaseSize(
		{720, 1280}, {1216, 2160}, {1920, 1080}, true) == MaxineSpatialSize{1216, 2162}));

	// A raw landscape texture rotated 90 degrees for presentation gets the same
	// class target, returned in the raw texture's orientation for Maxine.
	assert((ResolveMaxineMatchOutputBaseSize(
		{1280, 720}, {608, 1080}, {1920, 1080}, true) == MaxineSpatialSize{1920, 1080}));

	// A portrait source already at the 1080p class does not get enlarged merely
	// because it is pillarboxed on a landscape player surface.
	assert((ResolveMaxineMatchOutputBaseSize(
		{1080, 1920}, {608, 1080}, {1920, 1080}, true) == MaxineSpatialSize{1080, 1920}));

	// Same-orientation 4:3 and ultrawide sources retain the old fitted-output
	// behavior, avoiding an implicit oversample for unusual aspect ratios.
	assert((ResolveMaxineMatchOutputBaseSize(
		{640, 480}, {1440, 1080}, {1920, 1080}, false) == MaxineSpatialSize{1440, 1080}));
	assert((ResolveMaxineMatchOutputBaseSize(
		{1280, 540}, {1920, 810}, {1920, 1080}, false) == MaxineSpatialSize{1920, 810}));

	// Portrait player surfaces work symmetrically for landscape content.
	assert((ResolveMaxineMatchOutputBaseSize(
		{1280, 720}, {1080, 608}, {1080, 1920}, false) == MaxineSpatialSize{1920, 1080}));

	// If the player surface is temporarily unavailable, preserve the historical
	// fitted-output behavior rather than inventing a target.
	assert((ResolveMaxineMatchOutputBaseSize(
		{720, 1280}, {608, 1080}, {}, true) == MaxineSpatialSize{608, 1080}));

	// Native 1:1 enhancement support: Standard (1-4) and High-Bitrate (16-19) only.
	assert(!MaxineModeSupportsSameSize(0));
	assert(MaxineModeSupportsSameSize(1));
	assert(MaxineModeSupportsSameSize(3));
	assert(MaxineModeSupportsSameSize(4));
	assert(!MaxineModeSupportsSameSize(14));
	assert(!MaxineModeSupportsSameSize(15));
	assert(MaxineModeSupportsSameSize(16));
	assert(MaxineModeSupportsSameSize(17));
	assert(MaxineModeSupportsSameSize(18));
	assert(MaxineModeSupportsSameSize(19));
	assert(!MaxineModeSupportsSameSize(21));
	assert(!MaxineModeSupportsSameSize(23));

	// Native SDK Strength support: Standard (1-4), Deblur (12-15), High-Bitrate (16-19), Streaming (21/23).
	assert(!MaxineModeSupportsNativeStrength(0));
	assert(MaxineModeSupportsNativeStrength(3));
	assert(MaxineModeSupportsNativeStrength(4));
	assert(!MaxineModeSupportsNativeStrength(8));
	assert(!MaxineModeSupportsNativeStrength(11));
	assert(MaxineModeSupportsNativeStrength(12));
	assert(MaxineModeSupportsNativeStrength(14));
	assert(MaxineModeSupportsNativeStrength(15));
	assert(MaxineModeSupportsNativeStrength(17));
	assert(MaxineModeSupportsNativeStrength(18));
	assert(MaxineModeSupportsNativeStrength(19));
	assert(MaxineModeSupportsNativeStrength(21));
	assert(MaxineModeSupportsNativeStrength(23));

	// Mode 19 (High-Bitrate Ultra) oversampling guard on 8 GB Turing GPUs.
	constexpr uint64_t GiB = 1024ull * 1024ull * 1024ull;
	assert(ShouldGuardMaxineM19Oversample(19, 150, {1920, 1080}, 75, 8ull * GiB));
	assert(ShouldGuardMaxineM19Oversample(19, 133, {1920, 1080}, 75, 8ull * GiB));
	assert(!ShouldGuardMaxineM19Oversample(19, 100, {1920, 1080}, 75, 8ull * GiB));
	assert(!ShouldGuardMaxineM19Oversample(18, 150, {1920, 1080}, 75, 8ull * GiB));
	assert(!ShouldGuardMaxineM19Oversample(4, 150, {1920, 1080}, 75, 8ull * GiB));
	assert(!ShouldGuardMaxineM19Oversample(19, 150, {1280, 720}, 75, 8ull * GiB)); // 720p * 1.5x = 1080p <= FullHD
	assert(!ShouldGuardMaxineM19Oversample(19, 150, {1920, 1080}, 86, 8ull * GiB)); // Ampere not guarded
	assert(!ShouldGuardMaxineM19Oversample(19, 150, {1920, 1080}, 75, 11ull * GiB)); // 2080 Ti (11 GB) not guarded

	std::cout << "All Maxine spatial policy tests passed\n";
	return 0;
}
