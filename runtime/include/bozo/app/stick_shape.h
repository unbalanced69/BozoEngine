// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// A PC gamepad's stick as the PS2 pad's: nothing in a round dead zone in the middle (a worn stick's drift), all of it
// before the stick's edge. A PS2 stick read its end well before it touched its rim; a PC one often stops at 95 % or so,
// more or less by direction, and a game that runs only at the end (Bully: 98 % is a walk) then drops to a walk now and
// again.
#pragma once

#include <algorithm>
#include <cmath>

namespace bozo::app::input
{
    struct Stick
    {
        float x = 0.0f, y = 0.0f; // -1..1
    };

    // `dead` and `full` in percent of the stick's travel from the middle: nothing up to `dead`, everything from `full`,
    // evenly between, in the direction it is pushed. A full push is made a hair longer than 1, so that it still is one
    // once each axis is rounded to a byte.
    inline Stick shapeStick(Stick raw, int dead, int full)
    {
        const float from = static_cast<float>(std::clamp(dead, 0, 90)) / 100.0f;
        const float to = std::max(static_cast<float>(std::clamp(full, 10, 100)) / 100.0f, from + 0.05f);
        const float length = std::sqrt(raw.x * raw.x + raw.y * raw.y);
        if (length <= from || length <= 0.0f)
            return {};
        const float wanted = length >= to ? 1.01f : (length - from) / (to - from);
        return {std::clamp(raw.x / length * wanted, -1.0f, 1.0f), std::clamp(raw.y / length * wanted, -1.0f, 1.0f)};
    }

    // Two devices on one stick (the keys or the mouse, and the gamepad's stick): the one pushed further alone, not their sum.
    // A gamepad lying there with its stick a hair off the middle would else take that hair from a held key's full push.
    inline Stick furtherStick(Stick a, Stick b)
    {
        return b.x * b.x + b.y * b.y > a.x * a.x + a.y * a.y ? b : a;
    }
}
