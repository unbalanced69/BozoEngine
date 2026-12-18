// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The monitor's refreshes as the system signals them (Windows: the vertical blank of the monitor the window is on), in
// FramePacer::refreshAtNs, from a thread of its own. A present's end does not tell them: in a window the compositor
// shows the picture, and the present ends when the GPU is done with it, anywhere in the refresh.
#pragma once

#include <atomic>
#include <thread>

namespace bozo::app
{
    class RefreshClock
    {
    public:
        RefreshClock() = default;
        ~RefreshClock() { stop(); }
        RefreshClock(const RefreshClock &) = delete;
        RefreshClock &operator=(const RefreshClock &) = delete;

        // `window`: the system's window (HWND). Nothing happens where the system has no such signal.
        void start(void *window);
        void stop();

    private:
        std::atomic<bool> m_stop{false};
        std::thread m_thread;
    };
}
