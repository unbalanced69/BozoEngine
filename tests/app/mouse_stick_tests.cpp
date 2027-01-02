// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The mouse as a stick (bozo/app/mouse_stick.h).
#include "bozo/app/mouse_stick.h"

#include <cmath>
#include <cstdio>

using bozo::app::input::MouseSpin;
using bozo::app::input::MouseStick;
using bozo::app::input::pastStart;

namespace
{
    int g_failures = 0;
    void check(bool ok, const char *what)
    {
        if (!ok)
            ++g_failures, std::printf("FAILED: %s\n", what);
    }
    // `pixels` moved over `during` seconds at `rate` steps a second: how far the pushes turn, in pixels.
    float turned(float pixels, float during, float rate)
    {
        MouseStick stick;
        const int moving = static_cast<int>(std::lround(during * rate));
        float sum = 0.0f;
        for (int i = 0; i < moving + static_cast<int>(rate); ++i)
            sum += stick.step(i < moving ? pixels / static_cast<float>(moving) : 0.0f, 1.0f / rate) * MouseStick::kFullPush / rate;
        return sum;
    }
    // Degrees turned by `turns` circles (negative: counterclockwise) of a radius, in steps of so many pixels.
    float circled(float radius, float turns, float pixels)
    {
        constexpr float kTurn = 6.2831853f;
        MouseSpin spin;
        const int steps = static_cast<int>(std::ceil(std::fabs(turns) * kTurn * radius / pixels));
        float sum = 0.0f;
        for (int i = 0; i < steps; ++i)
        {
            const float a = turns * kTurn * static_cast<float>(i) / static_cast<float>(steps), b = turns * kTurn * static_cast<float>(i + 1) / static_cast<float>(steps);
            sum += spin.step(radius * (std::cos(b) - std::cos(a)), radius * (std::sin(b) - std::sin(a)));
        }
        return sum * 360.0f / kTurn;
    }
}

int main()
{
    for (float radius : {30.0f, 80.0f, 300.0f})
        for (float pixels : {2.0f, 20.0f})
        {
            check(std::fabs(circled(radius, 5.0f, pixels) - 1800.0f) < 100.0f, "five circles clockwise, any size and speed");
            check(std::fabs(circled(radius, -5.0f, pixels) + 1800.0f) < 100.0f, "five circles counterclockwise");
        }
    {
        MouseSpin spin;
        float sum = 0.0f;
        for (int way : {1, -1, 1, -1})
            for (int i = 0; i < 50; ++i)
                sum += spin.step(static_cast<float>(way) * 8.0f, i % 2 ? 0.5f : -0.5f);
        check(std::fabs(sum) < 0.2f, "back and forth turns nothing");
    }
    for (float rate : {30.0f, 60.0f, 144.0f, 240.0f})
    {
        check(std::fabs(turned(100.0f, 0.5f, rate) - 100.0f) < 1.0f, "the way moved is the way turned, any refresh rate");
        check(std::fabs(turned(-6.0f, 0.5f, rate) + 6.0f) < 0.5f, "a slow movement the other way");
        check(std::fabs(turned(80.0f, 0.05f, rate) - 80.0f) < 1.0f, "a flick faster than a full push, whole");
    }
    MouseStick stick;
    check(stick.step(100000.0f, 1.0f / 60.0f) == 1.0f, "never past a full push");
    float late = 0.0f;
    for (; stick.step(0.0f, 1.0f / 60.0f) != 0.0f && late < 2.0f; late += 1.0f / 60.0f)
        ;
    check(late < 0.6f, "a wild flick ends soon");
    stick.step(50.0f, 0.01f);
    stick.reset();
    check(stick.step(0.0f, 0.01f) == 0.0f, "nothing owed after a reset");
    check(pastStart(0.0f, 0.6f) == 0.0f && pastStart(0.01f, 0.6f) > 0.6f && pastStart(1.0f, 0.6f) == 1.0f, "past the part ignored");
    if (!g_failures)
        std::printf("mouse stick: ok\n");
    return g_failures ? 1 : 0;
}
