/*
 * (C) 2026 see Authors.txt
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <windows.h>
#include <functional>
#include <new>
#include <utility>

// Runs work on a thread that nothing joins, keeping this renderer DLL loaded
// until the thread has exited. A player can release the filter and unload the
// DLL (DllCanUnloadNow sees no objects) while such work, for example a
// TensorRT engine build or a Maxine model load for the previous file, is
// still running; returning into unmapped code then crashes the player without
// a message. FreeLibraryAndExitThread drops the reference only after the last
// instruction from this module has run.
inline DWORD WINAPI ModulePinnedThreadMain(LPVOID parameter)
{
	auto* work = static_cast<std::function<void()>*>(parameter);
	try {
		(*work)();
	} catch (...) {
		// Never let an exception unwind out of a thread entry point.
	}
	delete work;
	HMODULE module = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		reinterpret_cast<LPCWSTR>(&ModulePinnedThreadMain), &module);
	FreeLibraryAndExitThread(module, 0);
}

// Returns false, without running work, when the thread cannot be started.
inline bool StartModulePinnedThread(std::function<void()> work)
{
	HMODULE module = nullptr;
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
			reinterpret_cast<LPCWSTR>(&ModulePinnedThreadMain), &module) || !module) {
		return false;
	}
	auto* parameter = new (std::nothrow) std::function<void()>(std::move(work));
	HANDLE thread = parameter ? CreateThread(nullptr, 0, ModulePinnedThreadMain, parameter, 0, nullptr) : nullptr;
	if (!thread) {
		delete parameter;
		FreeLibrary(module);
		return false;
	}
	CloseHandle(thread);
	return true;
}

// Keeps a loaded runtime DLL in the process until it exits. Later FreeLibrary
// calls on it become no-ops, so every renderer instance reuses it.
inline void PinLoadedModule(HMODULE module) noexcept
{
	HMODULE pinned = nullptr;
	if (module) {
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			reinterpret_cast<LPCWSTR>(module), &pinned);
	}
}
