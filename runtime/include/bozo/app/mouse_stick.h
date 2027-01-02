// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The mouse's movement as a stick's push. A stick says how fast to turn, a mouse how far it went: the movement is owed
// and paid off as speed over the next moments, so that the same way moved turns the same way whatever the window's
// refresh rate, and a flick faster than a full push goes on for an instant instead of being lost.
#pragma once

#include <algorithm>
#include <cmath>

namespace bozo::app::input
{
    class MouseStick
    {
    public:
        static constexpr float kFullPush = 600.0f; // pixels a second at a full push (sensitivity 1)
        static constexpr float kSettle = 0.030f;   // seconds the movement is spread over
        static constexpr float kCarry = 0.250f;    // seconds of full push owed at most: more would feel late

        // `moved`: pixels since the last step, times the sensitivity; `seconds`: since then. The push, -1..1.
        float step(float moved, float seconds)
        {
            seconds = std::clamp(seconds, 0.0005f, 0.1f);
            owed_ = std::clamp(owed_ + moved, -kFullPush * kCarry, kFullPush * kCarry);
            const float speed = std::clamp(owed_ / std::max(kSettle, seconds), -kFullPush, kFullPush);
            owed_ -= speed * seconds;
            if (moved == 0.0f && std::fabs(owed_) < 0.05f)
                owed_ = 0.0f;
            return speed / kFullPush;
        }
        void reset() { owed_ = 0.0f; }

    private:
        float owed_ = 0.0f;
    };

    // The mouse going round in circles, as the angle gone round: a point towed by the mouse on a short rope, and the way the
    // rope points. Circles of any size from the rope's up turn it as far as they go; a straight movement, once it has pulled
    // the rope its way, does not, nor does one back over the point.
    class MouseSpin
    {
    public:
        static constexpr float kRope = 24.0f; // pixels

        // `dx`, `dy`: pixels moved (x right, y down). The angle gone round, in radians, clockwise positive.
        float step(float dx, float dy)
        {
            const float moved = dx * dx + dy * dy;
            if (moved == 0.0f)
                return 0.0f;
            const float x = x_ + dx, y = y_ + dy;
            // How near the point the movement passes: too near, and the rope flips over rather than goes round.
            const float along = std::clamp(-(x_ * dx + y_ * dy) / moved, 0.0f, 1.0f);
            const float near = std::hypot(x_ + along * dx, y_ + along * dy);
            const float turn = near < kRope * 0.35f ? 0.0f : std::atan2(x_ * y - y_ * x, x_ * x + y_ * y);
            const float length = std::hypot(x, y);
            const float keep = length > kRope ? kRope / length : 1.0f;
            x_ = x * keep;
            y_ = y * keep;
            return turn;
        }
        void reset() { x_ = y_ = 0.0f; }

    private:
        float x_ = 0.0f, y_ = 0.0f; // from the point to the mouse
    };

    // A push past the part of the stick the game ignores (`start`, 0..1 of its travel): a slow movement counts too.
    inline float pastStart(float push, float start)
    {
        return push <= 0.0f ? 0.0f : std::min(start + (1.0f - start) * push, 1.0f);
    }
}
