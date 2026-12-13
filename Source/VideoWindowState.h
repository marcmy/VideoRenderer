#pragma once

#include <windows.h>

// MPC-HC disables the video window once, when a video opens, so that mouse
// messages reach its own window. Recreating the window (for a new swap effect,
// for example) must not enable it again: the player then loses track of the
// mouse and stops hiding and showing the cursor correctly.
class VideoWindowState
{
	bool m_disabled = false;
	bool m_exclusive = false;

public:
	void BeforeDestroy(const HWND window) noexcept
	{
		// The exclusive window is always enabled, so it says nothing about the player's choice.
		if (!m_exclusive) {
			m_disabled = !IsWindowEnabled(window);
		}
	}

	DWORD CreateStyle(const bool exclusiveScreen) noexcept
	{
		m_exclusive = exclusiveScreen;
		return m_disabled && !exclusiveScreen ? WS_DISABLED : 0;
	}
};
