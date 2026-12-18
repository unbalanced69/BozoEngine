// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// Moved from the team's code in the PS2Recomp fork (frame_pacer.h; phase4-inventory.md section 2.1).
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <thread>
#if defined(_WIN32)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
extern "C" __declspec(dllimport) void *__stdcall GetCurrentThread();
extern "C" __declspec(dllimport) int __stdcall QueryThreadCycleTime(void *thread, unsigned long long *cycles);
#else
#include <time.h>
#endif

#include "bozo/app/determinism.h"
#include "bozo/app/frame_waits.h"
#include "bozo/app/precise_sleep.h"

// Native frame pacing: a game that opts in runs its own loop on real time instead of on the PS2's vblanks. Its frame
// end calls frameEnd(), which holds the frame to the cap (frames per second, 0 = unlimited: only the host's speed
// limits it) and returns the real time the frame took, which the game feeds to its engine as its step. The cap
// starts from PS2X_FRAME_CAP (default 60) and can change while the game runs. PS2X_FRAME_STATS=1: every 2 s, the
// time the game's frames took to make (from one frame end to the next, the wait for the cap left out): average,
// 95th percentile, worst, and how many went over the cap's period (frames a slower PC drops first); then the share of
// that time the game's thread ran on a processor ("on CPU", all frames, then the frames over the period): a slow frame
// mostly off the processor waited (for another thread, a lock, the system giving its core to another program), one on
// it was the game's own work (spin-waits count as on it). Then what the game's thread waited for (FrameWait: files,
// helper threads, the renderer), in all frames and in the frames over, and the PC over the slice: its processors'
// busy share, this process's page faults and the memory free (a slow frame off the processor with no named wait
// waited for the system: another program on its core, or memory paged).
// PS2X_DETERMINISTIC=1: the step returned is exactly one period of the cap (1/60 s with no cap), whatever the frame
// took; the frame is still held to the cap, which changes nothing the game computes.
namespace bozo::app
{
class FramePacer
{
public:
    static constexpr double kMaxStepSeconds = 0.1; // a longer frame (a load, a debugger stop) counts as this much

    FramePacer()
    {
        if (const char *cap = std::getenv("PS2X_FRAME_CAP"); cap && *cap)
            m_cap.store(static_cast<uint32_t>(std::strtoul(cap, nullptr, 10)), std::memory_order_relaxed);
    }

    void setCap(uint32_t framesPerSecond) noexcept { m_cap.store(framesPerSecond, std::memory_order_relaxed); }
    // Held to the cap on the host's clock (a window); off (a headless run) frames go as fast as the host makes them.
    void setPaced(bool paced) noexcept { m_paced.store(paced, std::memory_order_relaxed); }
    [[nodiscard]] uint32_t cap() const noexcept { return m_cap.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t frames() const noexcept { return m_frames.load(std::memory_order_relaxed); }
    [[nodiscard]] double lastStepSeconds() const noexcept { return m_lastStep.load(std::memory_order_relaxed); }

    // Any thread: while set, a paced game holds at its frame end (the window sets it while it is in the background and
    // the player's video settings ask for it: video::Settings::pauseInBackground; cleared before the game is stopped).
    // The sound runs dry meanwhile (the game's thread is what pushes it); the frame after counts one period.
    static std::atomic<bool> &backgroundHold() noexcept
    {
        static std::atomic<bool> hold{false};
        return hold;
    }

    // Any thread: the player's pause (the window's Pause key): while set a paced game holds at its frame end like the
    // background hold, except for the frames pauseSteps() lets through (one each, counted down at the frame end): the
    // window's frame advance, and the frames a save or load requested while paused needs to reach its safe point.
    static std::atomic<bool> &userPause() noexcept
    {
        static std::atomic<bool> pause{false};
        return pause;
    }
    static std::atomic<uint32_t> &pauseSteps() noexcept
    {
        static std::atomic<uint32_t> steps{0};
        return steps;
    }
    // Whether the game holds now: the background hold, or the player's pause with no step left (a step is taken).
    static bool takeHold() noexcept
    {
        if (backgroundHold().load(std::memory_order_acquire))
            return true;
        if (!userPause().load(std::memory_order_acquire))
            return false;
        uint32_t steps = pauseSteps().load(std::memory_order_acquire);
        while (steps != 0u && !pauseSteps().compare_exchange_weak(steps, steps - 1u, std::memory_order_acq_rel))
        {
        }
        return steps == 0u;
    }

    // Any thread: fast forward, the game's speed in percent of the cap (100 normal, 300 three times as fast, 0 as fast
    // as the host makes frames). Set by the window while the player holds its key (video::Settings::fastForward). A
    // paced game's frames are held to the cap times this, and each counts as one period of the cap (the step returned:
    // a game that steps by real time goes as fast as one that counts frames). The sound, on the host's clock, keeps
    // its pace.
    static std::atomic<uint32_t> &speedPercent() noexcept
    {
        static std::atomic<uint32_t> speed{100};
        return speed;
    }

    // The display's refresh, from the window (any thread): each present it made on the monitor's vsync (with the
    // driver's queue drained, so each one is a refresh), and their steady period in microseconds (0: none, the presents
    // not on vsync or not steady). While that period is within 1 % of the cap's, a paced frame ends on the display's
    // next refresh instead of the pacer's own clock: on the pacer's clock the two 60 Hz drifted apart, and every so
    // often a picture stayed two refreshes and the next was never shown (60 frames a second that do not feel smooth).
    // A 59.94 Hz monitor runs the game 0.1 % slow; the sound's rate follows (bozo::app::AudioDevice). PS2X_NO_VSYNC_PACE=1
    // keeps the pacer's clock.
    static std::atomic<uint64_t> &displayPresents() noexcept
    {
        static std::atomic<uint64_t> presents{0};
        return presents;
    }
    static std::atomic<uint32_t> &displayPeriodUs() noexcept
    {
        static std::atomic<uint32_t> period{0};
        return period;
    }
    // The monitor's last refresh (steady_clock, nanoseconds; RefreshClock) and its period (nanoseconds; 0: the presents
    // not on vsync), whatever the game's rate: for a game that keeps its own schedule (no cap) and lines it up with the
    // refreshes, its pictures then each shown for the same number of them.
    static std::atomic<int64_t> &refreshAtNs() noexcept
    {
        static std::atomic<int64_t> at{0};
        return at;
    }
    static std::atomic<int64_t> &refreshPeriodNs() noexcept
    {
        static std::atomic<int64_t> period{0};
        return period;
    }
    // The frames a second the game's frames are held to (any thread; 0: not held, or fast forward), for the window:
    // at the monitor's rate on a monitor at this rate, it shows each frame once on its refresh.
    static std::atomic<uint32_t> &pacedRate() noexcept
    {
        static std::atomic<uint32_t> rate{0};
        return rate;
    }

    // Waits until the cap allows the next frame to start, then returns the time since the previous frame end.
    double frameEnd()
    {
        using Clock = std::chrono::steady_clock;
        const uint32_t baseCap = m_cap.load(std::memory_order_relaxed);
        const uint32_t speed = m_paced.load(std::memory_order_relaxed) ? speedPercent().load(std::memory_order_relaxed) : 100u;
        const bool fast = speed != 100u && baseCap != 0u;
        const uint32_t cap = !fast ? baseCap : speed == 0u ? 0u : std::max<uint32_t>(1u, baseCap * speed / 100u);
        pacedRate().store(m_paced.load(std::memory_order_relaxed) && !fast ? baseCap : 0u, std::memory_order_relaxed);
        if (m_paced.load(std::memory_order_relaxed) && takeHold())
        {
            while (takeHold())
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            // Back on the schedule from now, the pause not counted as the game's time (nor as a frame's work).
            m_previous = Clock::now() - std::chrono::duration_cast<Clock::duration>(
                                            std::chrono::duration<double>(1.0 / std::max<uint32_t>(cap, 1u)));
            m_lastReturn = Clock::now();
        }
        FrameWait::gameThread() = true;
        Clock::time_point now = Clock::now();
        Clock::time_point due{};
        if (statsWanted() && m_frames.load(std::memory_order_relaxed) != 0u)
            recordWork(std::chrono::duration<double>(now - m_lastReturn).count(), cap, now, cpuShare(m_returnMark, cpuMark()));
        if (m_frames.load(std::memory_order_relaxed) == 0u)
            m_previous = now - std::chrono::microseconds(1000000 / std::max<uint32_t>(cap, 60u));
        const uint32_t displayUs = displayPeriodUs().load(std::memory_order_relaxed);
        const bool onDisplay = cap != 0u && !fast && m_paced.load(std::memory_order_relaxed) && displayUs != 0u &&
                               std::fabs(static_cast<double>(displayUs) * cap - 1e6) < 1e4 && !vsyncPaceOff();
        if (onDisplay)
        {
            // The display's next refresh after this frame's start: not before nine tenths of a period (a refresh the
            // frame already passed, a present that came early), not after a period and a quarter (no refresh: a
            // present held up, then the frame goes on the pacer's own clock and keeps its schedule below). Waiting
            // up to two periods, a swap held for four refreshes (the driver, another program on the GPU) cost the
            // game a frame each time: 56 frames a second, and the sound the game makes ran dry (underruns).
            const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / cap));
            const Clock::time_point earliest = m_previous + period * 9 / 10, latest = m_previous + period * 5 / 4;
            // Presents counted past m_displaySeen are refreshes this frame may end on (signed: see below).
            const auto presented = [&] {
                return static_cast<int64_t>(displayPresents().load(std::memory_order_acquire) - m_displaySeen) > 0;
            };
            bool refreshed = false;
            for (;;)
            {
                now = Clock::now();
                refreshed = presented();
                if (now >= latest || (now >= earliest && refreshed))
                    break;
                sleepUntil(now + std::chrono::microseconds(250));
            }
            // Gone without its refresh's present: that present, when it comes, is this frame's, not the next one's (taken
            // as the next refresh, it let the next frame go at once: 64 frames a second under a present a quarter
            // period late).
            m_displaySeen = displayPresents().load(std::memory_order_acquire) + (refreshed ? 0u : 1u);
            // A frame late for its refresh (it ran past it, so the present it waits for has already come) keeps the
            // schedule below, as on the pacer's clock: a game drawing every other frame (24 ms, then 1 ms) otherwise
            // made its light frame wait for one more refresh, a pair in three refreshes. On time, the frame takes the
            // refresh it woke at (the monitor's own rate, 59.94 Hz or 60).
            due = m_previous + period;
        }
        else if (cap != 0u && m_paced.load(std::memory_order_relaxed))
        {
            const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / cap));
            due = m_previous + period;
            // Sleep most of the wait, then spin the last stretch: Windows sleeps overshoot by up to a millisecond.
            if (due - now > std::chrono::milliseconds(2))
                sleepUntil(due - std::chrono::milliseconds(1));
            while ((now = Clock::now()) < due)
                std::this_thread::yield();
        }
        // The next frame is due a period after this one was: frames on time keep the cap's own schedule (taking the
        // time the wait woke at instead loses the spin's overshoot every frame: 59.4 frames a second at a cap of 60).
        // A frame late by less than a period keeps it too, so the next one starts at once and catches up: a game that
        // draws every other frame (a PS2 cutscene at 30 pictures a second: one frame of 24 ms, one of 1 ms) then makes
        // each pair in two periods, as on the console. Restarting from a late frame made each pair 24 + 16.7 ms (48
        // frames a second, the pictures uneven). Later than a period (a load, a pause) starts it again from now.
        const auto lateBy = due != Clock::time_point{} ? now - due : Clock::duration::max();
        const Clock::time_point next =
            due != Clock::time_point{} && lateBy >= Clock::duration::zero() &&
                    lateBy < std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / cap))
                ? due
                : now;
        // The step is the frame's span on that schedule (from the previous frame's place on it to this one's): a frame
        // on time is one period. Measured to `now` instead, each wake-up's overshoot past `due` was counted twice (in
        // this step and, the schedule kept at `due`, again in the next): the steps summed about 1 % more than the real
        // time at a cap of 60, and the EE clock charged from them ran that much fast (TMB_TRACE_CLOCK, phase 4 M4b).
        // Unpaced (no due), next is now: the step as before.
        const double step = fast ? 1.0 / static_cast<double>(baseCap)
                            : bozo::det::enabled() ? 1.0 / static_cast<double>(cap != 0u ? cap : 60u)
                                                   : std::min(std::chrono::duration<double>(next - m_previous).count(), kMaxStepSeconds);
        m_previous = next;
        m_lastReturn = Clock::now();
        if (statsWanted())
            m_returnMark = cpuMark();
        m_lastStep.store(step, std::memory_order_relaxed);
        m_frames.fetch_add(1u, std::memory_order_relaxed);
        return step;
    }

private:
    static bool vsyncPaceOff()
    {
        static const bool off = []
        {
            const char *value = std::getenv("PS2X_NO_VSYNC_PACE");
            return value && *value == '1';
        }();
        return off;
    }

    static bool statsWanted()
    {
        static const bool wanted = []
        {
            const char *value = std::getenv("PS2X_FRAME_STATS");
            return value && *value == '1';
        }();
        return wanted;
    }

    // The calling thread's processor time and the wall clock, in one unit each: on Windows its cycles
    // (QueryThreadCycleTime) and the time-stamp counter's; elsewhere nanoseconds of both. Their ratio over a frame is
    // the share of it the thread ran.
    struct CpuMark
    {
        uint64_t thread = 0, wall = 0;
    };
    static CpuMark cpuMark() noexcept
    {
        CpuMark mark;
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
        unsigned long long cycles = 0;
        QueryThreadCycleTime(GetCurrentThread(), &cycles);
        mark.thread = cycles;
        mark.wall = __rdtsc();
#elif !defined(_WIN32)
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        mark.thread = static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
        clock_gettime(CLOCK_MONOTONIC, &t);
        mark.wall = static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec);
#endif
        return mark;
    }
    // The share of the time between two marks the thread ran (-1: unknown).
    static double cpuShare(const CpuMark &from, const CpuMark &to) noexcept
    {
        if (from.wall == 0u || to.wall <= from.wall || to.thread < from.thread)
            return -1.0;
        return std::min(1.0, static_cast<double>(to.thread - from.thread) / static_cast<double>(to.wall - from.wall));
    }

    void recordWork(double seconds, uint32_t cap, std::chrono::steady_clock::time_point now, double onCpu)
    {
        const bool over = cap != 0u && seconds > 1.0 / cap;
        // Waits of every frame, a load's too (the frames over include those longer than a step).
        const auto &waits = FrameWait::totals();
        for (size_t k = 0; k < FrameWait::kKinds; ++k)
        {
            const double waited = waits[k] - m_waitSeen[k];
            m_waitSeen[k] = waits[k];
            m_waitSum[k] += waited;
            if (over)
                m_overWaitSum[k] += waited;
        }
        if (seconds > kMaxStepSeconds) // a load or a pause: not a frame's work
            return;
        const double ms = seconds * 1000.0;
        m_workSum += ms;
        m_workMax = std::max(m_workMax, ms);
        ++m_workHistogram[std::min<size_t>(static_cast<size_t>(ms * 4.0), kHistogramBins - 1u)];
        ++m_workFrames;
        if (over)
            ++m_workOver;
        if (onCpu >= 0.0)
        {
            m_cpuSum += ms * onCpu;
            m_cpuWall += ms;
            if (over)
            {
                m_overCpuSum += ms * onCpu;
                m_overWall += ms;
            }
        }
        if (m_statsSince == std::chrono::steady_clock::time_point{})
        {
            m_statsSince = now;
            m_system = SystemSample::now();
        }
        if (now - m_statsSince < std::chrono::seconds(2))
            return;
        uint64_t seen = 0u;
        size_t bin = 0u;
        while (bin + 1u < kHistogramBins && (seen += m_workHistogram[bin]) * 100u < m_workFrames * 95u)
            ++bin;
        char share[96] = "";
        if (m_cpuWall > 0.0)
            std::snprintf(share, sizeof share, "; on CPU %.0f%%", 100.0 * m_cpuSum / m_cpuWall);
        if (m_overWall > 0.0)
            std::snprintf(share + std::strlen(share), sizeof share - std::strlen(share), ", %.0f%% in the frames over",
                          100.0 * m_overCpuSum / m_overWall);
        char waited[256] = "";
        for (size_t k = 0; k < FrameWait::kKinds; ++k)
            if (m_waitSum[k] >= 0.05)
            {
                const size_t at = std::strlen(waited);
                std::snprintf(waited + at, sizeof waited - at, "%s %s %.1f ms (%.1f in the frames over)", at ? "," : "; waited:",
                              FrameWait::kNames[k], m_waitSum[k], m_overWaitSum[k]);
            }
        const SystemSample system = SystemSample::now();
        char pc[96] = "";
        SystemSample::describe(m_system, system, pc, sizeof pc);
        m_system = system;
        std::fprintf(stderr, "[frame] %llu frames: work %.2f ms avg, %.2f p95, %.2f max; %llu over %.1f ms%s%s%s\n",
                     static_cast<unsigned long long>(m_workFrames), m_workSum / m_workFrames, (bin + 1u) / 4.0, m_workMax,
                     static_cast<unsigned long long>(m_workOver), cap ? 1000.0 / cap : 0.0, share, waited, pc);
        std::fill(std::begin(m_waitSum), std::end(m_waitSum), 0.0);
        std::fill(std::begin(m_overWaitSum), std::end(m_overWaitSum), 0.0);
        m_cpuSum = m_cpuWall = m_overCpuSum = m_overWall = 0.0;
        m_workSum = m_workMax = 0.0;
        m_workFrames = m_workOver = 0u;
        std::fill(std::begin(m_workHistogram), std::end(m_workHistogram), 0u);
        m_statsSince = now;
    }

    static constexpr size_t kHistogramBins = 400; // quarter milliseconds, to 100 ms
    std::atomic<uint32_t> m_cap{60};
    std::atomic<bool> m_paced{true};
    std::atomic<uint64_t> m_frames{0};
    std::atomic<double> m_lastStep{1.0 / 60.0};
    std::chrono::steady_clock::time_point m_previous{};
    std::chrono::steady_clock::time_point m_lastReturn{};
    uint64_t m_displaySeen = 0;
    // PS2X_FRAME_STATS (the game's thread only)
    std::chrono::steady_clock::time_point m_statsSince{};
    double m_workSum = 0.0, m_workMax = 0.0;
    uint64_t m_workFrames = 0u, m_workOver = 0u;
    uint32_t m_workHistogram[kHistogramBins] = {};
    CpuMark m_returnMark{};
    double m_cpuSum = 0.0, m_cpuWall = 0.0, m_overCpuSum = 0.0, m_overWall = 0.0; // ms on the processor, ms of wall time
    double m_waitSeen[FrameWait::kKinds] = {}, m_waitSum[FrameWait::kKinds] = {}, m_overWaitSum[FrameWait::kKinds] = {}; // ms
    SystemSample m_system{};
};
}

