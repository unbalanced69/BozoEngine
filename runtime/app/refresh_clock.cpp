// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// See bozo/app/refresh_clock.h.
#include "bozo/app/refresh_clock.h"
#include "bozo/app/frame_pacer.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <cwchar>
#endif

namespace bozo::app
{
#if defined(_WIN32)
    namespace
    {
        // gdi32's kernel-mode display calls (d3dkmthk.h, a driver-kit header: the three structures it needs, here).
        struct OpenAdapter
        {
            WCHAR name[32];
            UINT adapter;
            LUID luid;
            UINT source;
        };
        struct WaitBlank
        {
            UINT adapter, device, source;
        };
        struct CloseAdapter
        {
            UINT adapter;
        };
        using OpenFn = LONG(APIENTRY *)(OpenAdapter *);
        using WaitFn = LONG(APIENTRY *)(const WaitBlank *);
        using CloseFn = LONG(APIENTRY *)(const CloseAdapter *);

        template <class F> F entry(const char *name)
        {
            const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
            return gdi ? reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(gdi, name))) : nullptr;
        }
    }

    void RefreshClock::start(void *window)
    {
        stop();
        if (!window)
            return;
        m_stop.store(false);
        m_thread = std::thread([this, window] {
            const auto open = entry<OpenFn>("D3DKMTOpenAdapterFromGdiDisplayName");
            const auto wait = entry<WaitFn>("D3DKMTWaitForVerticalBlankEvent");
            const auto close = entry<CloseFn>("D3DKMTCloseAdapter");
            if (!open || !wait || !close)
                return;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST); // asleep but for a store a refresh
            while (!m_stop.load(std::memory_order_relaxed))
            {
                // The monitor asked again every couple of seconds: the window may move to another, or its mode change.
                MONITORINFOEXW monitor{};
                monitor.cbSize = sizeof monitor;
                OpenAdapter adapter{};
                bool ok = GetMonitorInfoW(MonitorFromWindow(static_cast<HWND>(window), MONITOR_DEFAULTTONEAREST), &monitor) != 0;
                if (ok)
                {
                    std::wmemcpy(adapter.name, monitor.szDevice, 32);
                    ok = open(&adapter) >= 0;
                }
                if (ok)
                {
                    const WaitBlank blank{adapter.adapter, 0, adapter.source};
                    for (int i = 0; ok && i < 240 && !m_stop.load(std::memory_order_relaxed); ++i)
                    {
                        ok = wait(&blank) >= 0;
                        if (ok)
                            FramePacer::refreshAtNs().store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                                std::chrono::steady_clock::now().time_since_epoch())
                                                                .count(),
                                                            std::memory_order_relaxed);
                    }
                    const CloseAdapter done{adapter.adapter};
                    close(&done);
                }
                if (!ok) // no signal (the monitor asleep, a remote session): tried again
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }
#else
    void RefreshClock::start(void *) {}
#endif

    void RefreshClock::stop()
    {
        m_stop.store(true);
        if (m_thread.joinable())
            m_thread.join();
    }
}
