/*
 * (C) 2026 see Authors.txt
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <mutex>

// Process-wide lock for CUDA runtime/effect lifecycle transitions that are not
// safe to overlap across threads sharing the primary CUDA context.
//
// RIFE's MpcvrRifeCreate captures CUDA graphs during PrepareContexts(). While
// capture is active, NVIDIA Maxine's NvVFX_Load (nvngx_vsr.dll) calls
// cuCtxSynchronize() on the same primary context and terminates the process
// via ExitProcess(1) when CUDA returns CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED
// (900), while simultaneously invalidating RIFE's capture (cudaError 901).
// Serializing RIFE create/destroy and Maxine load/destroy prevents overlap
// across rapid file switches without blocking steady-state frame inference.
//
// Lock ordering: m_InterfaceLock -> m_RendererLock -> SharedCudaLifecycleMutex()
// -> (runtime-internal locks | ID3D11Multithread).
inline std::mutex& SharedCudaLifecycleMutex()
{
	static std::mutex mutex;
	return mutex;
}
