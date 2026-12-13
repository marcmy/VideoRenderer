// CPU-only: real hidden windows stand in for the player and the video window.
#undef NDEBUG
#include <windows.h>
#include <cassert>
#include <cstdio>
#include "../../Source/VideoWindowState.h"

int main() {
    const HWND player = CreateWindowExW(0, L"STATIC", nullptr, WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, nullptr, nullptr);
    assert(player);
    VideoWindowState state;
    HWND video = nullptr;
    const auto recreate = [&](const bool exclusive) {
        if (video) {
            state.BeforeDestroy(video);
            DestroyWindow(video);
        }
        video = CreateWindowExW(0, L"STATIC", nullptr, WS_CHILD | state.CreateStyle(exclusive),
            0, 0, 100, 100, player, nullptr, nullptr, nullptr);
        assert(video);
    };

    recreate(false);
    assert(IsWindowEnabled(video)); // The player decides, so a first window starts enabled.
    recreate(false);
    assert(IsWindowEnabled(video)); // A player that leaves it enabled keeps that.

    EnableWindow(video, FALSE); // MPC-HC does this once, when a video opens.
    recreate(false); // Changing the swap effect.
    assert(!IsWindowEnabled(video));
    recreate(false);
    assert(!IsWindowEnabled(video));

    recreate(true); // Exclusive fullscreen keeps its existing enabled window...
    assert(IsWindowEnabled(video));
    recreate(false); // ...and leaving it restores the player's choice.
    assert(!IsWindowEnabled(video));

    EnableWindow(video, TRUE);
    recreate(false);
    assert(IsWindowEnabled(video));

    DestroyWindow(player);
    std::puts("Video window: the player's enabled state survives recreation");
}
