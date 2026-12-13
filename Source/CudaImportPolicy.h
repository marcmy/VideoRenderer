#pragma once

#include <cstdint>

// CUDA reads an imported D3D11 texture as tiles in blocks of 128 rows. For a short texture the
// driver picks smaller blocks to save memory, and CUDA is not told: the picture is read and
// written in the wrong places, or the access faults and CUDA fails until the process restarts.
// Measured for render target textures: only the height matters, not the width or format, and
// multiples of 128 and everything above 512 are safe. Map any other texture instead.
constexpr bool IsCudaImportHeightSafe(const uint32_t height) noexcept
{
	return height && (height % 128u == 0 || height > 512u);
}
