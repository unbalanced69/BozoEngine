// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// What the player sees over the game besides the picture (phase 4, milestone M4), drawn with Dear ImGui through its own
// SDL3 and OpenGL 3 backends on the window's thread:
// - F2: the settings window. Controls (every PS2 button and stick direction per player, rebound to keys, gamepad
//   buttons, sticks, triggers, mouse buttons, the wheel or mouse movement; input.ini), Video (window mode, resolution,
//   render scale; video.ini) and the port's own tabs (bozo/app/settings_tabs.h). PS2X_SETTINGS_OPEN=<tab> opens it on
//   that tab at launch.
// - F3: the frame rate counter at the top right (PS2X_SHOW_FPS=1 starts with it).
// Only player-facing parts: no debugger, no emulation views. ImGui's settings (window places) go to imgui.ini in the
// user folder.
#pragma once

#include <functional>

#include <cstdint>

struct SDL_Window;
union SDL_Event;

namespace bozo::app
{
    // Save states in the panel: the slot F5 / F7 use (F6 picks it) and the settings' "Save states" tab (each slot: the
    // picture taken at its save, stateSlotPicturePath, larger under the pointer; when it was saved; Save, Load),
    // registered by the window when the game has save states.
    int stateSlot();
    void setStateSlot(int slot);
    void registerStateTab(std::function<void(int)> save, std::function<void(int)> load);

    class Panel
    {
    public:
        Panel();
        ~Panel();
        Panel(const Panel &) = delete;
        Panel &operator=(const Panel &) = delete;

        // The window and its OpenGL context current on this thread. False: no panel (the game still runs).
        bool init(SDL_Window *window, void *glContext);
        void shutdown();

        // Each event, first: F2 / F3, ImGui's input, a binding being captured.
        void handleEvent(const SDL_Event &event);
        // The overlay's numbers, once a present.
        void setRates(double gameFramesPerSecond, double presentsPerSecond, double frameMs);
        // Once a present, after the game's picture: the panel drawn over it (the current framebuffer, the window's).
        void draw();

        bool settingsOpen() const;
        // The settings window opened or closed, as F2 does (the window's SettingsWindow binding: a gamepad's middle
        // button by default). Opened, it takes the focus: a gamepad steers it (ImGui's gamepad navigation).
        void toggleSettings();
        bool overlayShown() const;
        // What the game's devices should not get now: the keyboard (a binding being captured, a text field typed in),
        // the mouse (the settings window is open: the cursor is the panel's).
        bool holdsKeyboard() const;
        bool holdsMouse() const;
        // The window hides the cursor over the game: Dear ImGui's backend shows it again every frame (SDL_ShowCursor in
        // its NewFrame) unless told the cursor is not its own.
        void setCursorHidden(bool hidden);
        // The gamepads: while the settings window is open they steer it (D-pad / left stick move, Cross activates,
        // Circle cancels), not the game.
        bool holdsGamepads() const;
        // A launcher's own pages, before the game (no game behind them): its frame drawn by `content` (ImGui windows of
        // its own) between ImGui's NewFrame and Render, instead of the settings window and the overlay; F2 and F3 do
        // nothing then. Inside `content`, drawControlsTab and drawVideoTab draw the settings window's Controls and Video
        // tabs (input.ini, video.ini: what the game's window then opens with when it loads video::loadAtStartup), and
        // an Add on the Controls tab takes the next input passed to handleEvent.
        void drawPages(const std::function<void()> &content);
        void drawControlsTab();
        void drawVideoTab();
        // How many players the Controls tab offers (1 to input::kPlayers; default all): a launcher sets the game's
        // most players, so a two-player game shows Player 1 and Player 2 only.
        void setPlayers(int players);

        struct Impl;

    private:
        Impl *impl_;
    };
}
