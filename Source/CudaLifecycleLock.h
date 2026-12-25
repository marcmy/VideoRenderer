/*
 * (C) 2026 see Authors.txt
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <thread>

// Process-wide lock for CUDA work that is not safe to overlap across threads
// sharing the primary CUDA context.
//
// RIFE's MpcvrRifeCreate captures CUDA graphs during PrepareContexts(). While
// capture is active, NVIDIA Maxine's NvVFX_Load (nvngx_vsr.dll) calls
// cuCtxSynchronize() on the same primary context and terminates the process
// via ExitProcess(1) when CUDA returns CUDA_ERROR_STREAM_CAPTURE_UNSUPPORTED
// (900), while simultaneously invalidating RIFE's capture (cudaError 901).
// NvVFX_Run has ended the process the same way, so frames are covered too.
//
// Transitions (RIFE create/destroy, Maxine load/destroy) wait for exclusive
// access. Per-frame Maxine work only tries for shared access: frames may overlap
// each other, and a frame is skipped instead of waiting for a transition.
//
// A frame can end in ResetEffect(), which needs exclusive access. Unlike
// std::shared_mutex, lock() therefore gives up the calling thread's own share
// while it waits and holds the lock, and unlock() restores it. Two frames that
// both need exclusive access take turns instead of deadlocking.
//
// Lock ordering: m_InterfaceLock -> m_RendererLock -> SharedCudaLifecycleMutex()
// -> (runtime-internal locks | ID3D11Multithread).
class CudaLifecycleMutex
{
public:
	CudaLifecycleMutex() = default;
	CudaLifecycleMutex(const CudaLifecycleMutex&) = delete;
	CudaLifecycleMutex& operator=(const CudaLifecycleMutex&) = delete;

	void lock()
	{
		std::unique_lock guard(m_mutex);
		if (m_depth && m_owner == std::this_thread::get_id()) {
			++m_depth;
			return;
		}
		m_frames -= t_frames;
		++m_waiting;
		m_changed.notify_all();
		m_changed.wait(guard, [this] { return !m_depth && !m_frames; });
		--m_waiting;
		m_owner = std::this_thread::get_id();
		m_depth = 1;
	}

	bool try_lock()
	{
		std::lock_guard guard(m_mutex);
		if (m_depth) {
			if (m_owner != std::this_thread::get_id()) return false;
			++m_depth;
			return true;
		}
		if (m_frames != t_frames) return false;
		m_frames = 0;
		m_owner = std::this_thread::get_id();
		m_depth = 1;
		return true;
	}

	void unlock()
	{
		std::lock_guard guard(m_mutex);
		if (--m_depth) return;
		m_owner = {};
		m_frames += t_frames;
		m_changed.notify_all();
	}

	// Refused while a transition runs or waits, so frames cannot starve one.
	bool try_lock_shared()
	{
		std::lock_guard guard(m_mutex);
		if (m_depth || m_waiting) return false;
		++m_frames;
		++t_frames;
		return true;
	}

	void unlock_shared()
	{
		std::lock_guard guard(m_mutex);
		--t_frames;
		if (!--m_frames) m_changed.notify_all();
	}

private:
	std::mutex m_mutex;
	std::condition_variable m_changed;
	std::thread::id m_owner;
	unsigned m_depth = 0;   // exclusive holds by m_owner
	unsigned m_waiting = 0; // threads waiting for exclusive access
	unsigned m_frames = 0;  // shared holds, except those given up in lock()
	// Shares held by this thread. There is one process-wide instance.
	inline static thread_local unsigned t_frames = 0;
};

inline CudaLifecycleMutex& SharedCudaLifecycleMutex()
{
	static CudaLifecycleMutex mutex;
	return mutex;
}
