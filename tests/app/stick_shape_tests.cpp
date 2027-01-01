// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The sticks' dead zone and full push (bozo/app/stick_shape.h).
#include "bozo/app/stick_shape.h"

#include <cmath>
#include <cstdio>

using bozo::app::input::shapeStick;
using bozo::app::input::Stick;

namespace
{
    int g_failures = 0;
    void check(bool ok, const char *what)
    {
        if (!ok)
            ++g_failures, std::printf("FAILED: %s\n", what);
    }
    // As the game reads it: a byte an axis (DevicePad), then -1..1.
    float length(Stick s)
    {
        const auto axis = [](float v) { return static_cast<float>(std::lround(127.5f + v * 127.5f)) / 127.5f - 1.0f; };
        return std::hypot(axis(s.x), axis(s.y));
    }
}

int main()
{
    bool still = true, whole = true, walking = true, direction = true;
    for (int degree = 0; degree < 360; ++degree)
    {
        const float a = static_cast<float>(degree) * 3.14159265f / 180.0f, c = std::cos(a), s = std::sin(a);
        const auto at = [&](float r) { return shapeStick({c * r, s * r}, 15, 85); };
        still = still && at(0.14f).x == 0.0f && at(0.14f).y == 0.0f;
        for (float r : {0.86f, 0.93f, 1.0f, 1.2f})
            whole = whole && length(at(r)) >= 1.0f;
        walking = walking && std::fabs(length(at(0.5f)) - 0.5f) < 0.01f;
        const Stick half = at(0.5f);
        direction = direction && std::fabs(half.x * s - half.y * c) < 0.001f;
    }
    check(still, "nothing inside the dead zone, any direction");
    check(whole, "a full push past the edge, any direction, after rounding");
    check(walking, "evenly between");
    check(direction, "the direction kept");
    check(shapeStick({0.0f, 0.0f}, 0, 100).x == 0.0f, "the middle");
    check(std::isfinite(shapeStick({0.9f, 0.0f}, 90, 10).x), "crossed settings");
    using bozo::app::input::furtherStick;
    const Stick key{0.0f, -1.0f}, drift = shapeStick({0.02f, 0.05f}, 2, 85);
    check(length(furtherStick(key, drift)) >= 1.0f && length(furtherStick(drift, key)) >= 1.0f, "a held key whole beside a drifting gamepad");
    check(furtherStick({}, {0.5f, 0.0f}).x == 0.5f && furtherStick({0.5f, 0.0f}, {}).x == 0.5f, "either device alone");
    if (!g_failures)
        std::printf("stick shape: ok\n");
    return g_failures ? 1 : 0;
}
