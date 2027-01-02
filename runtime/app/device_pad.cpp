// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The keyboard, mouse and gamepads as the players' DualShock 2s (bozo/app/device_pad.h). Written for BozoEngine on
// SDL3; the gamepad order, the players' gamepads and the mouse's handling follow the team's fork (ps2_pad.cpp's
// gamepad discovery, ps2_input_bindings.cpp's frameUpdate).
#include "bozo/app/device_pad.h"

#include "bozo/app/app.h"
#include "bozo/app/input_bindings.h"
#include "bozo/app/mouse_stick.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace bozo::app
{
    namespace
    {
        bool envOn(const char *name)
        {
            const char *v = std::getenv(name);
            return v && v[0] == '1';
        }

        // PS2X_MOUSE_MOVE=<x>,<y>@<from>-<to>[;...]: the mouse moved at that many pixels a second between those seconds from
        // the start, as if locked (scripted checks; the PC's own mouse is left alone).
        struct MouseSpan
        {
            float x = 0.0f, y = 0.0f, from = 0.0f, to = 0.0f;
        };
        const std::vector<MouseSpan> &mouseSpans()
        {
            static const std::vector<MouseSpan> s_spans = []
            {
                std::vector<MouseSpan> spans;
                const char *text = std::getenv("PS2X_MOUSE_MOVE");
                for (std::string rest = text ? text : ""; !rest.empty();)
                {
                    const size_t end = std::min(rest.find(';'), rest.size());
                    MouseSpan span;
                    if (std::sscanf(rest.substr(0, end).c_str(), "%f,%f@%f-%f", &span.x, &span.y, &span.from, &span.to) == 4)
                        spans.push_back(span);
                    rest.erase(0, end + 1);
                }
                return spans;
            }();
            return s_spans;
        }
    }

    struct DevicePad::Impl
    {
        static constexpr int kPlaces = 4;
        // The gamepads in the order they took their places (a pulled-out one leaves its place empty).
        std::array<SDL_Gamepad *, kPlaces> gamepads{};
        std::array<SDL_JoystickID, kPlaces> ids{};
        bool mappingsLoaded = false;
        uint32_t windowActions = 0; // the window's actions held at the last update (the window's thread)
        bool listChanged = true;
        bool enumerated = false; // the gamepads connected before the first update opened

        // The mouse: motion since the last update, as sticks; the wheel's last notch.
        float dx = 0.0f, dy = 0.0f;
        input::MouseStick stickX, stickY;
        input::MouseSpin spin;
        float spinning = 0.0f; // radians since the last update
        uint64_t movedAt = 0; // SDL_GetTicksNS at the last update
        uint64_t wheelUpUntil = 0, wheelDownUntil = 0; // SDL_GetTicks
        SDL_WindowID captured = 0; // the window the mouse is locked in

        // The last update's devices and gamepads (window thread), for the polls until the next.
        input::Devices polledDevices;
        std::array<SDL_Gamepad *, input::kPlayers> polledPads{};

        // What the game reads (game thread), written each update and poll (window thread).
        std::mutex mutex;
        float lookX = 0.0f, lookY = 0.0f; // the locked mouse's movement not yet taken (takeMouseLook)
        std::atomic<bool> looks{false};  // the host turns the camera by it (setMouseLooks)
        float spun = 0.0f; // how far round the locked mouse went, not yet taken (takeMouseSpin)
        std::array<libs::PadInputState, input::kPlayers> states{};

        // The rumble the game asks for, per player: small << 8 | large; what was sent, and when.
        std::array<std::atomic<uint32_t>, input::kPlayers> wanted{};
        std::array<uint32_t, input::kPlayers> sent{};
        std::array<uint64_t, input::kPlayers> sentAt{};
        std::array<SDL_Gamepad *, input::kPlayers> rumbling{};
        // The device used last (lastWasGamepad, lastPadStyle).
        std::atomic<bool> lastGamepad{false};
        std::atomic<PadStyle> lastStyle{PadStyle::Unknown};
        SDL_JoystickID lastUsed = 0; // window thread
        void used(SDL_JoystickID gamepad)
        {
            // Player 1's only: another player's, or one no player has, does not change what player 1 is shown.
            const input::Config &config = input::config(); // loads it at first, under the lock
            int chosen;
            {
                std::lock_guard<std::mutex> lock(input::configMutex());
                chosen = config.players[0].gamepad;
            }
            SDL_Gamepad *g = gamepadOf(0, chosen);
            if (!g || SDL_GetGamepadID(g) != gamepad)
                return;
            lastUsed = gamepad;
            lastStyle.store(input::padStyleOf(gamepad), std::memory_order_relaxed);
            lastGamepad.store(true, std::memory_order_relaxed);
        }

        bool rumbleOn = true;
        bool background = false;
        // The settings window's hold (DevicePad::setHeld): the keyboard / the mouse kept from the game.
        bool heldKeys = false, heldMouse = false, heldPads = false;
        // The host's hold of the mouse (DevicePad::holdMouse), set from any thread.
        std::atomic<bool> hostMouse{false};

        // The gamepad of a player: the one input.ini names, else the player's among the connected ones (player n the
        // nth, as the fork gave port n the nth raylib gamepad).
        SDL_Gamepad *gamepadOf(int player, int chosen) const
        {
            if (chosen >= 0 && chosen < kPlaces)
                return gamepads[static_cast<size_t>(chosen)];
            int n = 0;
            for (SDL_Gamepad *g : gamepads)
                if (g && n++ == player)
                    return g;
            return nullptr;
        }

        void loadMappings()
        {
            mappingsLoaded = true;
            std::vector<std::filesystem::path> candidates;
            if (const char *path = std::getenv("PS2X_GAMEPAD_DB"); path && *path)
                candidates.emplace_back(path);
            else
            {
                candidates.push_back(executableDirectory() / "gamecontrollerdb.txt");
                if (!userDirectory().empty())
                    candidates.push_back(userDirectory() / "gamecontrollerdb.txt");
            }
            std::error_code ec;
            for (const std::filesystem::path &path : candidates)
                if (std::filesystem::is_regular_file(path, ec))
                {
                    const int added = SDL_AddGamepadMappingsFromFile(path.string().c_str());
                    std::fprintf(stderr, "[pad] %d gamepad mappings loaded from %s\n", added, path.string().c_str());
                    return;
                }
        }

        void logList()
        {
            listChanged = false;
            int n = 0;
            for (int place = 0; place < kPlaces; ++place)
                if (SDL_Gamepad *g = gamepads[static_cast<size_t>(place)])
                {
                    const char *name = SDL_GetGamepadName(g);
                    std::fprintf(stderr, "[pad] gamepad %d: %s (player %d unless input.ini chooses)\n", place, name ? name : "?", ++n);
                }
            if (n == 0)
                std::fprintf(stderr, "[pad] no gamepad: the keyboard is player 1\n");
        }
    };

    DevicePad::DevicePad() : impl_(new Impl)
    {
        const char *rumble = std::getenv("PS2X_RUMBLE");
        impl_->rumbleOn = !(rumble && rumble[0] == '0');
        impl_->background = envOn("PS2X_INPUT_BACKGROUND");
        if (impl_->background)
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    }

    DevicePad::~DevicePad()
    {
        for (SDL_Gamepad *g : impl_->gamepads)
            if (g)
            {
                SDL_RumbleGamepad(g, 0, 0, 0);
                SDL_CloseGamepad(g);
            }
        delete impl_;
    }

    void DevicePad::handle(const SDL_Event &event)
    {
        Impl &m = *impl_;
        switch (event.type)
        {
        case SDL_EVENT_GAMEPAD_ADDED:
        {
            for (int place = 0; place < Impl::kPlaces; ++place)
                if (m.gamepads[static_cast<size_t>(place)] && m.ids[static_cast<size_t>(place)] == event.gdevice.which)
                    return; // already open
            for (int place = 0; place < Impl::kPlaces; ++place)
                if (!m.gamepads[static_cast<size_t>(place)])
                {
                    if (SDL_Gamepad *g = SDL_OpenGamepad(event.gdevice.which))
                    {
                        m.gamepads[static_cast<size_t>(place)] = g;
                        m.ids[static_cast<size_t>(place)] = event.gdevice.which;
                        m.listChanged = true;
                        m.used(event.gdevice.which);
                    }
                    else
                        std::fprintf(stderr, "[pad] a gamepad could not be opened: %s\n", SDL_GetError());
                    return;
                }
            std::fprintf(stderr, "[pad] a fifth gamepad is not used (four players at most)\n");
            break;
        }
        case SDL_EVENT_GAMEPAD_REMOVED:
            for (int place = 0; place < Impl::kPlaces; ++place)
                if (m.gamepads[static_cast<size_t>(place)] && m.ids[static_cast<size_t>(place)] == event.gdevice.which)
                {
                    for (SDL_Gamepad *&r : m.rumbling)
                        if (r == m.gamepads[static_cast<size_t>(place)])
                            r = nullptr;
                    SDL_CloseGamepad(m.gamepads[static_cast<size_t>(place)]);
                    m.gamepads[static_cast<size_t>(place)] = nullptr;
                    m.listChanged = true;
                    if (m.lastUsed == event.gdevice.which)
                        m.lastGamepad.store(false, std::memory_order_relaxed);
                }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            m.used(event.gbutton.which);
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (std::abs(static_cast<int>(event.gaxis.value)) > 16000) // pushed, not drifting
                m.used(event.gaxis.which);
            break;
        case SDL_EVENT_KEY_DOWN:
            if (input::keyBound(event.key.scancode)) // not the window's own (F2, Alt+Enter)
                m.lastGamepad.store(false, std::memory_order_relaxed);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            m.lastGamepad.store(false, std::memory_order_relaxed);
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (m.captured && std::abs(event.motion.xrel) + std::abs(event.motion.yrel) > 8.0f) // moved, not knocked
                m.lastGamepad.store(false, std::memory_order_relaxed);
            if (m.captured)
                m.spinning += m.spin.step(event.motion.xrel, event.motion.yrel);
            m.dx += event.motion.xrel;
            m.dy += event.motion.yrel;
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            m.lastGamepad.store(false, std::memory_order_relaxed);
            // A wheel notch holds its binding pressed for a moment (the game polls the pad at its own pace).
            if (event.wheel.y > 0.0f)
                m.wheelUpUntil = SDL_GetTicks() + 120;
            else if (event.wheel.y < 0.0f)
                m.wheelDownUntil = SDL_GetTicks() + 120;
            break;
        default:
            break;
        }
    }

    void DevicePad::setHeld(bool keyboard, bool mouse, bool gamepads)
    {
        impl_->heldPads = gamepads;
        impl_->heldKeys = keyboard;
        impl_->heldMouse = mouse;
    }

    void DevicePad::holdMouse(bool held) { impl_->hostMouse.store(held, std::memory_order_relaxed); }

    bool DevicePad::settingsHoldMouse() const { return impl_->heldMouse; }

    bool DevicePad::lastWasGamepad() const { return impl_->lastGamepad.load(std::memory_order_relaxed); }

    PadStyle DevicePad::lastPadStyle() const { return impl_->lastStyle.load(std::memory_order_relaxed); }

    void DevicePad::takeMouseLook(float &right, float &down)
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        right = std::exchange(impl_->lookX, 0.0f);
        down = std::exchange(impl_->lookY, 0.0f);
    }

    void DevicePad::setMouseLooks(bool looks) { impl_->looks.store(looks, std::memory_order_relaxed); }

    float DevicePad::takeMouseSpin()
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        return std::exchange(impl_->spun, 0.0f);
    }

    uint32_t DevicePad::windowActions() const { return impl_->windowActions; }

    void DevicePad::update(bool focused)
    {
        Impl &m = *impl_;
        if (!m.mappingsLoaded)
            m.loadMappings();
        // The gamepads already connected: SDL announces each once (SDL_EVENT_GAMEPAD_ADDED) when its gamepad subsystem
        // starts, and a launcher that ran first in the same process (SDL kept initialised) took those events, so the
        // game's window would never hear of them. Opened here as if announced (handle skips one already open).
        if (!m.enumerated)
        {
            m.enumerated = true;
            int count = 0;
            if (SDL_JoystickID *ids = SDL_GetGamepads(&count))
            {
                for (int i = 0; i < count; ++i)
                {
                    SDL_Event added{};
                    added.type = SDL_EVENT_GAMEPAD_ADDED;
                    added.gdevice.which = ids[i];
                    handle(added);
                }
                SDL_free(ids);
            }
        }
        if (m.listChanged)
            m.logList();
        const bool allowed = focused || m.background;

        input::Config &config = input::config(); // input.ini, loaded at the first update
        input::MouseSettings mouse;
        std::array<int, input::kPlayers> chosen{}, strength{};
        {
            std::lock_guard<std::mutex> lock(input::configMutex());
            mouse = config.mouse;
            for (int player = 0; player < input::kPlayers; ++player)
            {
                chosen[static_cast<size_t>(player)] = config.players[player].gamepad;
                strength[static_cast<size_t>(player)] = std::clamp(config.players[player].rumble, 0, 100);
            }
        }

        // The mouse locked while playing: the motion is then unbounded (no screen edge), and the cursor hidden. The window
        // it was locked in is the one released, focused or not: else it took the mouse again behind the settings.
        const bool heldMouse = m.heldMouse || m.hostMouse.load(std::memory_order_relaxed);
        const bool capture = mouse.capture && focused && !heldMouse;
        if (capture != (m.captured != 0))
        {
            SDL_Window *w = capture ? SDL_GetKeyboardFocus() : SDL_GetWindowFromID(m.captured);
            if (w && !SDL_SetWindowRelativeMouseMode(w, capture))
                std::fprintf(stderr, "[pad] the mouse could not be %s: %s\n", capture ? "locked" : "released", SDL_GetError());
            else if (w)
                std::fprintf(stderr, "[pad] mouse %s\n", capture ? "locked" : "released");
            m.captured = capture && w ? SDL_GetWindowID(w) : 0;
            m.dx = m.dy = 0.0f;
            m.stickX.reset();
            m.stickY.reset();
        }
        const uint64_t movedNow = SDL_GetTicksNS();
        const float elapsed = static_cast<float>(movedNow - (m.movedAt ? m.movedAt : movedNow)) * 1e-9f;
        m.movedAt = movedNow;
        bool scripted = false;
        for (const MouseSpan &span : mouseSpans())
        {
            scripted = true;
            if (const float at = static_cast<float>(movedNow) * 1e-9f; at >= span.from && at < span.to)
            {
                m.dx += span.x * elapsed, m.dy += span.y * elapsed;
                m.spinning += m.spin.step(span.x * elapsed, span.y * elapsed);
            }
        }
        const bool locked = m.captured != 0 || scripted;
        const float pushX = m.stickX.step(locked ? m.dx * mouse.sensitivity : 0.0f, elapsed);
        const float pushY = m.stickY.step(locked ? m.dy * mouse.sensitivity * (mouse.invertY ? -1.0f : 1.0f) : 0.0f, elapsed);
        if (locked && allowed && !heldMouse)
        {
            float lookX = 0.0f, lookY = 0.0f;
            input::mouseLook(m.dx * mouse.sensitivity, m.dy * mouse.sensitivity * (mouse.invertY ? -1.0f : 1.0f), lookX, lookY);
            std::lock_guard<std::mutex> lock(m.mutex);
            m.spun += m.spinning;
            m.lookX += lookX;
            m.lookY += lookY;
        }
        m.spinning = 0.0f;
        m.dx = m.dy = 0.0f;

        input::Devices devices;
        int keyCount = 0;
        const bool *keys = SDL_GetKeyboardState(&keyCount);
        const uint64_t now = SDL_GetTicks();
        if (allowed && !m.heldKeys)
        {
            devices.keys = keys;
            devices.keyCount = keyCount;
        }
        if (allowed && !heldMouse)
        {
            devices.mouseButtons = SDL_GetMouseState(nullptr, nullptr);
            devices.mouseX = locked ? pushX : 0.0f;
            devices.mouseY = locked ? pushY : 0.0f;
            devices.wheelUp = now < m.wheelUpUntil;
            devices.wheelDown = now < m.wheelDownUntil;
        }
        devices.mouseLooks = m.looks.load(std::memory_order_relaxed);

        std::array<libs::PadInputState, input::kPlayers> states{};
        std::array<SDL_Gamepad *, input::kPlayers> pads{};
        uint32_t windowActions = 0;
        for (int player = 0; player < input::kPlayers; ++player)
        {
            SDL_Gamepad *g = m.gamepadOf(player, chosen[static_cast<size_t>(player)]);
            pads[static_cast<size_t>(player)] = g;
            // Players 2-4 only with a gamepad of their own, never the keyboard (as the fork).
            if (allowed && (player == 0 || g))
            {
                states[static_cast<size_t>(player)] = input::padState(player, devices, m.heldPads ? nullptr : g);
                windowActions |= input::windowActions(player, devices, g);
            }
            states[static_cast<size_t>(player)].connected = player == 0 || g != nullptr;
        }
        {
            std::lock_guard<std::mutex> lock(m.mutex);
            m.states = states;
        }
        m.windowActions = windowActions;
        m.polledDevices = devices;
        m.polledPads = pads;

        // Rumble: what the game asks, sent when it changes and again before the last one runs out; nothing while the
        // window is in the background.
        for (int player = 0; player < input::kPlayers; ++player)
        {
            SDL_Gamepad *g = pads[static_cast<size_t>(player)];
            const int percent = strength[static_cast<size_t>(player)];
            uint32_t want = m.rumbleOn && allowed && percent > 0 ? m.wanted[static_cast<size_t>(player)].load(std::memory_order_relaxed) : 0;
            if (m.rumbleOn && percent > 0 && now < input::rumbleTestUntil(player))
                want = 0x1FF; // the Controls tab's test: both motors
            if (want)
                want |= static_cast<uint32_t>(percent) << 16; // a strength change is sent at once too
            SDL_Gamepad *&was = m.rumbling[static_cast<size_t>(player)];
            if (was && was != g)
            {
                SDL_RumbleGamepad(was, 0, 0, 0);
                was = nullptr;
                m.sent[static_cast<size_t>(player)] = 0;
            }
            if (!g)
                continue;
            const bool again = want && now - m.sentAt[static_cast<size_t>(player)] > 1000;
            if (want == m.sent[static_cast<size_t>(player)] && !again)
                continue;
            const uint16_t low = static_cast<uint16_t>((want & 0xFF) * 257u * static_cast<uint32_t>(percent) / 100u);
            const uint16_t high = (want & 0x100) ? static_cast<uint16_t>(0xFFFFu * static_cast<uint32_t>(percent) / 100u) : 0;
            SDL_RumbleGamepad(g, low, high, want ? 2000 : 0);
            m.sent[static_cast<size_t>(player)] = want;
            m.sentAt[static_cast<size_t>(player)] = now;
            was = want ? g : nullptr;
        }
    }

    void DevicePad::poll(bool focused)
    {
        Impl &m = *impl_;
        if (!m.enumerated || !(focused || m.background))
            return;
        SDL_PumpEvents(); // SDL's keyboard and gamepad states follow; the events wait for the window's loop
        input::Devices devices = m.polledDevices; // the mouse's stick stays: its movement is counted a loop
        if (devices.keys)
            devices.keys = SDL_GetKeyboardState(&devices.keyCount);
        std::array<libs::PadInputState, input::kPlayers> states{};
        for (int player = 0; player < input::kPlayers; ++player)
        {
            SDL_Gamepad *g = m.polledPads[static_cast<size_t>(player)];
            if (player == 0 || g)
                states[static_cast<size_t>(player)] = input::padState(player, devices, m.heldPads ? nullptr : g);
            states[static_cast<size_t>(player)].connected = player == 0 || g != nullptr;
        }
        std::lock_guard<std::mutex> lock(m.mutex);
        m.states = states;
    }

    void DevicePad::read(uint32_t, int player, libs::PadInputState &out)
    {
        if (player < 0 || player >= input::kPlayers)
        {
            out = libs::PadInputState{};
            return;
        }
        std::lock_guard<std::mutex> lock(impl_->mutex);
        out = impl_->states[static_cast<size_t>(player)];
    }

    void DevicePad::rumble(int player, bool small, uint8_t large)
    {
        if (player >= 0 && player < input::kPlayers)
            impl_->wanted[static_cast<size_t>(player)].store((small ? 0x100u : 0u) | large, std::memory_order_relaxed);
    }
}
