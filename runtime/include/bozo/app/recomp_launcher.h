// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// RecompLauncher (recomplauncher.com) sets these on every game it starts, with or without a recomplauncher.json:
// RECOMPLAUNCHER=1, RECOMPLAUNCHER_VERSION (its version), RECOMPLAUNCHER_MODE (bigpicture when Play was pressed in Big
// Picture mode, else desktop) and RECOMPLAUNCHER_PAD (the controller plugged in: xbox or playstation).
// - video::loadAtStartup: in Big Picture, a window the player left windowed opens borderless full screen.
// - The settings window: the Controls tab names the gamepad's face buttons as that controller labels them.
// A port's own launcher should start the game at once when present, and never update itself.
#pragma once

#include <cstdlib>
#include <functional>
#include <string>
#include <string_view>

namespace bozo::app
{
    enum class PadStyle
    {
        Unknown,
        Xbox,
        PlayStation,
        Nintendo, // a Switch controller (never sent by RecompLauncher)
    };

    struct RecompLauncher
    {
        bool present = false;
        std::string version;
        bool bigPicture = false;
        PadStyle pad = PadStyle::Unknown;
    };

    inline RecompLauncher parseRecompLauncher(const std::function<const char *(const char *)> &lookup)
    {
        const auto text = [&lookup](const char *name) -> std::string_view
        {
            const char *value = lookup(name);
            return value ? value : "";
        };
        RecompLauncher launcher;
        launcher.present = text("RECOMPLAUNCHER") == "1";
        if (!launcher.present)
            return launcher;
        launcher.version = text("RECOMPLAUNCHER_VERSION");
        launcher.bigPicture = text("RECOMPLAUNCHER_MODE") == "bigpicture";
        const std::string_view pad = text("RECOMPLAUNCHER_PAD");
        launcher.pad = pad == "xbox" ? PadStyle::Xbox : pad == "playstation" ? PadStyle::PlayStation : PadStyle::Unknown;
        return launcher;
    }

    inline const RecompLauncher &recompLauncher()
    {
        static const RecompLauncher launcher = parseRecompLauncher([](const char *name) { return std::getenv(name); });
        return launcher;
    }

    inline const char *padStyleName(PadStyle style)
    {
        return style == PadStyle::Xbox ? "xbox" : style == PadStyle::PlayStation ? "playstation" : "unknown";
    }
}
