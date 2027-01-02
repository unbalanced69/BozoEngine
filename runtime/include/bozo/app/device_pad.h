// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The PC's keyboard, mouse and gamepads as the game's DualShock 2 controllers (libpad's input source,
// bozo/libs/pad.h), through SDL3, for up to four players (milestone M2):
// - the bindings: input.ini (bozo/app/input_bindings.h); player 1 the keyboard and mouse and its gamepad, players
//   2-4 a gamepad each;
// - gamepads hot-plugged: one plugged in takes the first free place of four (the order players get them in: player
//   n the nth, unless input.ini's `gamepad =` names one), one pulled out leaves its place empty; a player with no
//   gamepad has no controller in a multitap slot (players 2-4), and an idle one in port 2;
// - SDL's controller database, plus gamecontrollerdb.txt (PS2X_GAMEPAD_DB, else beside the executable, else in the
//   user folder) for controllers it lacks;
// - rumble: the motors the game sets (scePadSetActDirect) on the player's gamepad, the large motor as its low
//   frequency rumble, the small one as its high frequency, scaled by the player's strength (input.ini rumble, 0-100,
//   the Controls tab; PS2X_RUMBLE=0: none);
// - pressure: each pressure button reports how far its binding is pressed (an analog trigger's travel, full for keys
//   and digital buttons).
// The host's devices reach the game only while the window has the focus (PS2X_INPUT_BACKGROUND=1: always).
#pragma once

#include "bozo/app/recomp_launcher.h"
#include "bozo/libs/pad.h"

#include <cstdint>

union SDL_Event;

namespace bozo::app
{
    class DevicePad final : public libs::PadInput
    {
    public:
        DevicePad();
        ~DevicePad() override;
        // Window thread: each event (gamepads added and removed, the mouse's wheel and motion), then once a loop the
        // devices read through the bindings and the rumble applied.
        void handle(const SDL_Event &event);
        void update(bool focused);
        // Window thread, between updates (while it waits for the game's next picture): the keyboard and gamepads read
        // again, so a game frame that starts late in the wait has the buttons as they are, not as the loop began.
        void poll(bool focused);
        // Window thread: while the settings window (F2) holds them, the keyboard, the mouse or the gamepads do not reach
        // the game (the gamepads then steer the settings window), and the cursor is not captured.
        void setHeld(bool keyboard, bool mouse, bool gamepads = false);
        // Any thread: the host's own hold of the mouse, for a menu it steers with the cursor (the host reads the cursor
        // and its clicks itself, from SDL's events). Held, as while the settings window holds it: the cursor free and
        // shown (not captured), and the mouse's buttons, motion and wheel kept from the game's bindings. Off at first.
        void holdMouse(bool held);
        // Window thread (an SDL event watch): whether the settings window holds the mouse now (its clicks are the
        // settings window's, not the host's menu's).
        bool settingsHoldMouse() const;
        // Window thread, after update: the window's actions the players' bindings hold (input::windowActions, every
        // player's together; the gamepads' even while they are held from the game).
        uint32_t windowActions() const;
        // Any thread: whether player 1's gamepad was the last device used (a button, a stick or a trigger pushed), not the keyboard or the
        // mouse (a bound key, a click, the wheel, the locked mouse moved); and that gamepad's make. At first the gamepad when
        // one is connected.
        bool lastWasGamepad() const;
        PadStyle lastPadStyle() const;
        // Any thread: how far round the locked mouse went in circles since the last call, in radians, clockwise positive
        // (input::MouseSpin), for a host's scene that turns something. The movement reaches the bindings all the same.
        float takeMouseSpin();
        // Any thread: the locked mouse's movement since the last call as the right stick's bindings have it (input::mouseLook),
        // in pixels times the sensitivity, and whether the host turns the camera by it now (`looks`): the mouse then does not
        // push the stick, whose fastest would hold it back.
        void takeMouseLook(float &right, float &down);
        void setMouseLooks(bool looks);
        // Game thread.
        void read(uint32_t frame, int player, libs::PadInputState &out) override;
        void rumble(int player, bool small, uint8_t large) override;

    private:
        struct Impl;
        Impl *impl_;
    };
}
