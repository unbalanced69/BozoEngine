// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The settings window (F2) and the frame rate counter (F3) (bozo/app/panel.h).
// - The host (ImGui's context and backends, the keys, the tab bar, the counter) is written fresh for BozoEngine: the
//   fork's panel host lived in a file that cannot move (phase4-inventory.md section 2.2).
// - The Settings window's Video and Controls tabs are moved from the team's lines of the fork's ps2_debug_panel.cpp
//   (2230-2519, phase4-inventory.md section 2.1): raylib's key reads replaced by SDL3 events
//   (input::bindingFromEvent), four players instead of two, no GS scale (kept in video.ini, not applied).
#include "bozo/app/panel.h"

#include "bozo/app/app.h"
#include "bozo/app/frame_pacer.h"
#include "bozo/app/input_bindings.h"
#include "bozo/app/settings_tabs.h"
#include "bozo/app/video_settings.h"
#include "bozo/app/window.h"
#include "bozo/render/gl.h"
#include "bozo/render/renderer.h"

#include <SDL3/SDL.h>

#include "imgui.h"
#include "imgui_internal.h" // ShadeVertsLinearColorGradientKeepAlpha
#include "imgui_impl_opengl3.h"
#include "imgui_impl_sdl3.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cfloat>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <numeric>
#include <string>
#include <vector>

namespace bozo::app
{
    namespace
    {
        void drawNotice();

        // While a capture burst runs (showCaptureBurst): at the top right, with the pictures written so far.
        std::atomic<bool> s_burst{false};
        std::atomic<uint64_t> s_burstPictures{0};
        void drawCaptureBurst()
        {
            if (!s_burst.load(std::memory_order_relaxed))
                return;
            const ImGuiViewport *viewport = ImGui::GetMainViewport();
            const float pad = 10.0f * ImGui::GetStyle().FontScaleDpi;
            ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad, viewport->WorkPos.y + pad),
                                    ImGuiCond_Always, ImVec2(1.0f, 0.0f));
            ImGui::SetNextWindowBgAlpha(0.55f);
            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
            if (ImGui::Begin("##capture-burst", nullptr, flags))
                ImGui::Text("Capturing: %llu pictures (F9 stops)",
                            static_cast<unsigned long long>(s_burstPictures.load(std::memory_order_relaxed)));
            ImGui::End();
        }

        // While the game is fast-forwarded (FramePacer::speedPercent, set by the window): its speed at the top left.
        void drawFastForward()
        {
            const uint32_t speed = FramePacer::speedPercent().load(std::memory_order_relaxed);
            if (speed == 100u)
                return;
            const ImGuiViewport *viewport = ImGui::GetMainViewport();
            const float pad = 10.0f * ImGui::GetStyle().FontScaleDpi;
            ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + pad, viewport->WorkPos.y + pad), ImGuiCond_Always);
            ImGui::SetNextWindowBgAlpha(0.45f);
            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
            if (ImGui::Begin("##fast-forward", nullptr, flags))
            {
                if (speed == 0u)
                    ImGui::TextUnformatted(">> unlimited");
                else if (speed % 100u == 0u)
                    ImGui::Text(">> %ux", speed / 100u);
                else
                    ImGui::Text(">> %u%%", speed);
            }
            ImGui::End();
        }
    }

    struct Panel::Impl
    {
        SDL_Window *window = nullptr;
        bool ready = false;
        bool settings = false; // F2
        bool focusSettings = false; // just opened: the settings window takes the focus (gamepad navigation)
        bool overlay = false;  // F3
        bool pages = false;    // a launcher's pages (drawPages): no settings window, no F2 / F3
        std::string openTab;   // PS2X_SETTINGS_OPEN's tab, selected once
        std::string iniPath;   // imgui.ini (ImGui keeps the pointer)
        int controlsPlayer = 0;
        int players = input::kPlayers; // setPlayers: the players the Controls tab offers
        // The rumble test in a launcher's pages, where no DevicePad runs to send it: the gamepad shaken, kept open
        // meanwhile, and what to tell the player when it could not be.
        SDL_Gamepad *rumbled = nullptr;
        std::string rumbleStatus;
        void rumbleNow(int player, int chosen, int percent);
        int bindingAction = -1; // the action an Add waits an input for (-1: none)
        // The input just bound is not also a menu's: Dear ImGui and the host (Escape: back) don't get it until this time
        // (SDL_GetTicks).
        uint64_t bindingQuietUntil = 0;
        ImRect bindingCancel{}; // where Cancel is: a click there is not the input awaited
        bool bindingQuiet() const { return bindingAction >= 0 || SDL_GetTicks() < bindingQuietUntil; }
        // Before each frame: gamepads steer the menus, except while one's button is being bound.
        void quietGamepads()
        {
            ImGuiIO &io = ImGui::GetIO();
            if (bindingQuiet())
                io.ConfigFlags &= ~ImGuiConfigFlags_NavEnableGamepad;
            else
                io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
        }
        // After the SDL backend's part of a frame: its reading of the sticks, which scroll a page at a touch past a quarter of
        // their travel, replaced by one with the players' dead zone, and never less than a menu's own.
        void settleSticks()
        {
            constexpr int kMenuDeadZone = 40;
            ImGuiContext &g = *ImGui::GetCurrentContext();
            for (int i = g.InputEventsQueue.Size - 1; i >= 0; --i)
                if (const ImGuiInputEvent &e = g.InputEventsQueue[i]; e.Type == ImGuiInputEventType_Key &&
                    e.Key.Key >= ImGuiKey_GamepadLStickLeft && e.Key.Key <= ImGuiKey_GamepadRStickDown)
                    g.InputEventsQueue.erase(&g.InputEventsQueue[i]);
            int dead = kMenuDeadZone;
            {
                input::Config &config = input::config();
                std::lock_guard<std::mutex> lock(input::configMutex());
                dead = std::max(dead, config.players[0].deadZone);
            }
            std::array<float, 8> pushed{}; // left, right, up, down of the left stick, then of the right one
            int count = 0;
            SDL_JoystickID *ids = SDL_GetGamepads(&count);
            for (int n = 0; n < count; ++n)
                if (SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[n]))
                    for (int stick = 0; stick < 2; ++stick)
                    {
                        const auto axis = [&](int code) { return static_cast<float>(SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(code))) / 32767.0f; };
                        const int x = stick ? SDL_GAMEPAD_AXIS_RIGHTX : SDL_GAMEPAD_AXIS_LEFTX;
                        const input::Stick s = input::shapeStick({axis(x), axis(x + 1)}, dead, 95);
                        const std::array<float, 4> way{-s.x, s.x, -s.y, s.y};
                        for (size_t k = 0; k < 4; ++k)
                            pushed[static_cast<size_t>(stick) * 4 + k] = std::max(pushed[static_cast<size_t>(stick) * 4 + k], way[k]);
                    }
            SDL_free(ids);
            for (int k = 0; k < 8; ++k)
                ImGui::GetIO().AddKeyAnalogEvent(static_cast<ImGuiKey>(ImGuiKey_GamepadLStickLeft + k), pushed[static_cast<size_t>(k)] > 0.1f,
                                                 pushed[static_cast<size_t>(k)]);
        }
        bool bindingKeys = true; // that input: a key or the mouse (true), or a gamepad's (false), as the device shown
        // The Controls tab's device shown for the player: its gamepad, or player 1's keyboard (and mouse). Automatic:
        // the gamepad when it is connected, else the keyboard.
        enum class Shown { Automatic, Keyboard, Gamepad } shown = Shown::Automatic;
        int selectedAction = input::Cross; // the Controls tab's button being set (one at a time)
        double gameFps = 0.0, presentFps = 0.0, frameMs = 0.0;

        void drawSettings();
        void drawVideoTab();
        void drawControlsTab();
        void drawOverlay();
    };

    Panel::Panel() : impl_(new Impl) {}
    Panel::~Panel()
    {
        shutdown();
        delete impl_;
    }

    bool Panel::init(SDL_Window *window, void *glContext)
    {
        Impl &m = *impl_;
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        const std::filesystem::path &user = userDirectory();
        m.iniPath = (user.empty() ? std::filesystem::path("imgui.ini") : user / "imgui.ini").string();
        io.IniFilename = m.iniPath.c_str();
        ImGui::StyleColorsDark();
        // The monitor's scale (a 4K screen at 150 %: the panel at 150 %).
        const float scale = std::clamp(SDL_GetWindowDisplayScale(window), 1.0f, 4.0f);
        ImGuiStyle &style = ImGui::GetStyle();
        style.ScaleAllSizes(scale);
        style.FontScaleDpi = scale;
        if (!ImGui_ImplSDL3_InitForOpenGL(window, glContext) || !ImGui_ImplOpenGL3_Init("#version 330"))
        {
            std::fprintf(stderr, "[panel] ImGui's SDL3 / OpenGL 3 backends could not start: no settings window\n");
            ImGui::DestroyContext();
            return false;
        }
        // Every gamepad steers the settings window (any player's), not only the first plugged in.
        ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_AutoAll);
        m.window = window;
        m.ready = true;
        if (const char *show = std::getenv("PS2X_SHOW_FPS"); show && *show == '1')
            m.overlay = true;
        if (const char *open = std::getenv("PS2X_SETTINGS_OPEN"); open && *open)
        {
            m.settings = true;
            m.focusSettings = true;
            m.openTab = open;
        }
        return true;
    }

    namespace
    {
        bool isPadBinding(const input::Binding &binding)
        {
            return binding.source == input::Source::GamepadButton || binding.source == input::Source::GamepadAxis;
        }
    }

    void Panel::shutdown()
    {
        Impl &m = *impl_;
        if (!m.ready)
            return;
        if (m.rumbled)
        {
            SDL_RumbleGamepad(m.rumbled, 0, 0, 0);
            SDL_CloseGamepad(m.rumbled);
            m.rumbled = nullptr;
        }
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImGui::DestroyContext();
        m.ready = false;
    }

    void Panel::handleEvent(const SDL_Event &event)
    {
        Impl &m = *impl_;
        if (!m.ready)
            return;
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && !m.pages)
        {
            if (event.key.scancode == SDL_SCANCODE_F2)
            {
                toggleSettings();
                return;
            }
            if (event.key.scancode == SDL_SCANCODE_F3)
            {
                m.overlay = !m.overlay;
                return;
            }
        }
        // A click or the wheel awaited by Add, anywhere but on Cancel, is a binding and not the page's.
        const bool mousePress = event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_WHEEL;
        const bool bindsMouse = mousePress && (m.settings || m.pages) && m.bindingAction >= 0 && m.bindingKeys &&
                                !(event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && m.bindingCancel.Contains(ImVec2(event.button.x, event.button.y)));
        if (!bindsMouse && !(event.type == SDL_EVENT_KEY_DOWN && (m.settings || m.pages) && m.bindingQuiet()))
            ImGui_ImplSDL3_ProcessEvent(&event);
        // Controls: the first input since Add was clicked (the mouse's movement is picked in the Mouse menu instead).
        if ((m.settings || m.pages) && m.bindingAction >= 0)
        {
            input::Binding binding;
            if (input::bindingFromEvent(event, binding) && isPadBinding(binding) != m.bindingKeys)
            {
                if (binding.source != input::Source::MouseMove && (!mousePress || bindsMouse))
                {
                    // config() takes the same (non-recursive) mutex: fetched before the lock, as the other callers do.
                    // Under the lock it threw "resource deadlock would occur" at the first input after Add.
                    input::Config &config = input::config();
                    std::lock_guard<std::mutex> lock(input::configMutex());
                    std::vector<input::Binding> &list = config.players[m.controlsPlayer].actions[m.bindingAction];
                    if (std::find(list.begin(), list.end(), binding) == list.end())
                        list.push_back(binding);
                    m.bindingAction = -1;
                    m.bindingQuietUntil = SDL_GetTicks() + 400;
                }
            }
        }
    }

    void Panel::setRates(double gameFramesPerSecond, double presentsPerSecond, double frameMs)
    {
        impl_->gameFps = gameFramesPerSecond;
        impl_->presentFps = presentsPerSecond;
        impl_->frameMs = frameMs;
    }

    bool Panel::settingsOpen() const { return impl_->ready && impl_->settings; }
    void Panel::toggleSettings()
    {
        Impl &m = *impl_;
        if (!m.ready)
            return;
        m.settings = !m.settings;
        m.focusSettings = m.settings;
        if (!m.settings)
            m.bindingAction = -1;
    }
    bool Panel::holdsGamepads() const { return impl_->ready && impl_->settings; }
    bool Panel::overlayShown() const { return impl_->ready && impl_->overlay; }
    bool Panel::holdsKeyboard() const
    {
        return impl_->ready && (impl_->settings || impl_->pages) && (impl_->bindingQuiet() || ImGui::GetIO().WantTextInput);
    }
    bool Panel::holdsMouse() const { return impl_->ready && impl_->settings; }
    void Panel::setCursorHidden(bool hidden)
    {
        if (!impl_->ready)
            return;
        ImGuiIO &io = ImGui::GetIO();
        if (hidden)
            io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
        else
            io.ConfigFlags &= ~ImGuiConfigFlags_NoMouseCursorChange;
    }

    void Panel::draw()
    {
        Impl &m = *impl_;
        if (!m.ready)
            return;
        ImGui_ImplOpenGL3_NewFrame();
        m.quietGamepads();
        ImGui_ImplSDL3_NewFrame();
        m.settleSticks();
        ImGui::NewFrame();
        if (m.settings)
            m.drawSettings();
        if (m.overlay)
            m.drawOverlay();
        drawNotice();
        drawFastForward();
        drawCaptureBurst();
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }

    void Panel::drawPages(const std::function<void()> &content)
    {
        Impl &m = *impl_;
        if (!m.ready)
            return;
        m.pages = true;
        ImGui_ImplOpenGL3_NewFrame();
        m.quietGamepads();
        ImGui_ImplSDL3_NewFrame();
        m.settleSticks();
        ImGui::NewFrame();
        if (content)
            content();
        ImGui::Render();
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }

    void Panel::setPlayers(int players)
    {
        impl_->players = std::clamp(players, 1, input::kPlayers);
        impl_->controlsPlayer = std::min(impl_->controlsPlayer, impl_->players - 1);
    }

    void Panel::drawControlsTab()
    {
        if (impl_->ready)
            impl_->drawControlsTab();
    }

    void Panel::drawVideoTab()
    {
        if (impl_->ready)
            impl_->drawVideoTab();
    }

    // ---- Notices (notify): a save state's result, bottom left for a few seconds ----

    namespace
    {
        std::mutex s_noticeMutex;
        std::string s_notice;
        std::chrono::steady_clock::time_point s_noticeAt;

        void drawNotice()
        {
            std::string text;
            {
                std::lock_guard lock(s_noticeMutex);
                if (s_notice.empty() || std::chrono::steady_clock::now() - s_noticeAt > std::chrono::seconds(4))
                    return;
                text = s_notice;
            }
            const ImGuiViewport *viewport = ImGui::GetMainViewport();
            const float pad = 10.0f * ImGui::GetStyle().FontScaleDpi;
            ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + pad, viewport->WorkPos.y + viewport->WorkSize.y - pad),
                                    ImGuiCond_Always, ImVec2(0.0f, 1.0f));
            ImGui::SetNextWindowBgAlpha(0.55f);
            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                                           ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
            if (ImGui::Begin("##notice", nullptr, flags))
                ImGui::TextUnformatted(text.c_str());
            ImGui::End();
        }
    }

    void showCaptureBurst(bool on, uint64_t pictures)
    {
        s_burstPictures.store(pictures, std::memory_order_relaxed);
        s_burst.store(on, std::memory_order_relaxed);
    }

    void notify(const std::string &text)
    {
        std::lock_guard lock(s_noticeMutex);
        s_notice = text;
        s_noticeAt = std::chrono::steady_clock::now();
    }

    std::string stateSlotPath(int slot)
    {
        std::filesystem::path dir = userDirectory().empty() ? std::filesystem::path("states") : userDirectory() / "states";
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        return (dir / ("slot" + std::to_string(slot) + ".state")).string();
    }

    std::string stateSlotPicturePath(int slot)
    {
        return std::filesystem::path(stateSlotPath(slot)).replace_extension(".png").string();
    }

    std::string stateSlotSummary(int slot)
    {
        const std::filesystem::path path = stateSlotPath(slot);
        std::error_code ec;
        const auto written = std::filesystem::last_write_time(path, ec);
        if (ec)
            return "Slot " + std::to_string(slot) + ": empty";
        const auto system = std::chrono::clock_cast<std::chrono::system_clock>(written);
        const std::time_t t = std::chrono::system_clock::to_time_t(system);
        char when[32] = "";
        if (const std::tm *local = std::localtime(&t))
            std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", local);
        return "Slot " + std::to_string(slot) + ": saved " + when;
    }

    namespace
    {
        std::atomic<int> s_stateSlot{0};

        // The Save states tab's thumbnails: each slot's picture as a texture, loaded again when its file changes (the
        // window's thread, which owns the GL context; a file still being written fails to load and is tried again).
        struct Thumbnail
        {
            render::gl::GLuint texture = 0;
            std::filesystem::file_time_type loaded{};
            int width = 0, height = 0;
        };
        std::array<Thumbnail, kStateSlots> s_thumbnails;

        const Thumbnail &thumbnail(int slot)
        {
            Thumbnail &t = s_thumbnails[static_cast<size_t>(slot)];
            const std::string path = stateSlotPicturePath(slot);
            std::error_code ec;
            const auto written = std::filesystem::last_write_time(path, ec);
            const render::gl::Api &g = render::gl::api();
            if (ec)
            {
                if (t.texture)
                    g.DeleteTextures(1, &t.texture);
                t = Thumbnail{};
                return t;
            }
            if (t.texture && written == t.loaded)
                return t;
            SDL_Surface *file = SDL_LoadPNG(path.c_str());
            SDL_Surface *rgba = file ? SDL_ConvertSurface(file, SDL_PIXELFORMAT_RGBA32) : nullptr;
            if (rgba)
            {
                if (!t.texture)
                    g.GenTextures(1, &t.texture);
                g.BindTexture(render::gl::kTexture2D, t.texture);
                g.TexParameteri(render::gl::kTexture2D, render::gl::kTextureMinFilter, static_cast<render::gl::GLint>(render::gl::kLinear));
                g.TexParameteri(render::gl::kTexture2D, render::gl::kTextureMagFilter, static_cast<render::gl::GLint>(render::gl::kLinear));
                g.TexParameteri(render::gl::kTexture2D, render::gl::kTextureWrapS, static_cast<render::gl::GLint>(render::gl::kClampToEdge));
                g.TexParameteri(render::gl::kTexture2D, render::gl::kTextureWrapT, static_cast<render::gl::GLint>(render::gl::kClampToEdge));
                g.PixelStorei(render::gl::kUnpackAlignment, 4);
                g.TexImage2D(render::gl::kTexture2D, 0, static_cast<render::gl::GLint>(render::gl::kRgba8), rgba->w, rgba->h, 0,
                             render::gl::kRgba, render::gl::kUnsignedByte, rgba->pixels);
                g.BindTexture(render::gl::kTexture2D, 0);
                t.loaded = written;
                t.width = rgba->w;
                t.height = rgba->h;
                SDL_DestroySurface(rgba);
            }
            if (file)
                SDL_DestroySurface(file);
            return t;
        }
    }
    int stateSlot() { return s_stateSlot.load(std::memory_order_relaxed); }
    void setStateSlot(int slot) { s_stateSlot.store(((slot % kStateSlots) + kStateSlots) % kStateSlots); }

    void registerStateTab(std::function<void(int)> save, std::function<void(int)> load)
    {
        ui::registerTab("Save states", [save, load] {
            ImGui::TextDisabled("F5 saves the selected slot, F7 loads it, F6 / Shift+F6 selects the next / previous.");
            ImGui::Separator();
            const float unit = ImGui::GetStyle().FontScaleDpi;
            const ImVec2 picture(96.0f * unit, 72.0f * unit);
            for (int slot = 0; slot < kStateSlots; ++slot)
            {
                ImGui::PushID(slot);
                const std::string summary = stateSlotSummary(slot);
                const float buttons = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - 120.0f * unit;
                // The picture taken when it was saved (a blank box without one), larger under the pointer.
                const Thumbnail &t = thumbnail(slot);
                const bool hasPicture = t.texture && !summary.ends_with(": empty");
                if (hasPicture)
                {
                    const ImTextureID id = static_cast<ImTextureID>(t.texture);
                    ImGui::Image(id, picture);
                    if (ImGui::BeginItemTooltip())
                    {
                        ImGui::Image(id, ImVec2(static_cast<float>(t.width) * unit, static_cast<float>(t.height) * unit));
                        ImGui::EndTooltip();
                    }
                }
                else
                    ImGui::Dummy(ImVec2(picture.x, ImGui::GetFrameHeight())); // an empty slot's row stays one line
                ImGui::SameLine();
                // The slot's line, centred on its picture (a group: SameLine stays on its line).
                const float groupX = ImGui::GetCursorPosX();
                ImGui::BeginGroup();
                if (hasPicture)
                    ImGui::Dummy(ImVec2(0.0f, (picture.y - ImGui::GetFrameHeight()) * 0.5f - ImGui::GetStyle().ItemSpacing.y));
                if (ImGui::RadioButton(summary.c_str(), stateSlot() == slot))
                    setStateSlot(slot);
                ImGui::SameLine(buttons - groupX);
                if (ImGui::Button("Save"))
                {
                    setStateSlot(slot);
                    save(slot);
                }
                ImGui::SameLine();
                ImGui::BeginDisabled(summary.ends_with(": empty"));
                if (ImGui::Button("Load"))
                {
                    setStateSlot(slot);
                    load(slot);
                }
                ImGui::EndDisabled();
                ImGui::EndGroup();
                ImGui::PopID();
            }
            ImGui::Separator();
            ImGui::TextDisabled("Files: %s", std::filesystem::path(stateSlotPath(0)).parent_path().string().c_str());
        });
    }

    // ---- F3: the frame rate counter ----

    void Panel::Impl::drawOverlay()
    {
        const ImGuiViewport *viewport = ImGui::GetMainViewport();
        const float pad = 10.0f * ImGui::GetStyle().FontScaleDpi;
        ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad, viewport->WorkPos.y + pad), ImGuiCond_Always,
                                ImVec2(1.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.45f);
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
        if (ImGui::Begin("##fps", nullptr, flags))
        {
            // The game's frames a second: what the player gets (the presents can only show those).
            const ImVec4 colour = gameFps >= 59.0 ? ImVec4(0.55f, 1.0f, 0.55f, 1.0f)
                                  : gameFps >= 50.0 ? ImVec4(1.0f, 0.85f, 0.35f, 1.0f)
                                                    : ImVec4(1.0f, 0.45f, 0.4f, 1.0f);
            ImGui::TextColored(colour, "%.1f FPS", gameFps);
            ImGui::TextDisabled("%.1f ms a frame, %.0f presents/s", frameMs, presentFps);
        }
        ImGui::End();
    }

    // ---- F2: the settings window ----

    void Panel::Impl::drawSettings()
    {
        const float unit = ImGui::GetStyle().FontScaleDpi;
        ImGui::SetNextWindowSize(ImVec2(640.0f * unit, 600.0f * unit), ImGuiCond_FirstUseEver);
        if (focusSettings)
        {
            ImGui::SetNextWindowFocus();
            focusSettings = false;
        }
        if (!ImGui::Begin("Settings (F2)", &settings))
        {
            ImGui::End();
            return;
        }
        if (!settings)
            bindingAction = -1;
        if (ImGui::BeginTabBar("settings-tabs"))
        {
            // PS2X_SETTINGS_OPEN's tab, selected once.
            const auto flags = [this](const char *name)
            {
                if (openTab.empty() || openTab != name)
                    return ImGuiTabItemFlags_None;
                openTab.clear();
                return ImGuiTabItemFlags_SetSelected;
            };
            if (ImGui::BeginTabItem("Controls", nullptr, flags("Controls")))
            {
                drawControlsTab();
                ImGui::EndTabItem();
            }
            else
                bindingAction = -1;
            if (ImGui::BeginTabItem("Video", nullptr, flags("Video")))
            {
                drawVideoTab();
                ImGui::EndTabItem();
            }
            // The port's own tabs (bozo::app::ui::registerTab).
            for (const ui::Tab &tab : ui::tabs())
                if (ImGui::BeginTabItem(tab.name.c_str(), nullptr, flags(tab.name.c_str())))
                {
                    if (tab.draw)
                        tab.draw();
                    ImGui::EndTabItem();
                }
            ImGui::EndTabBar();
        }
        ImGui::Separator();
        if (ImGui::Button("Quit game"))
            ImGui::OpenPopup("Quit the game?");
        if (ImGui::BeginPopupModal("Quit the game?", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        {
            ImGui::TextUnformatted("Progress since the last save is lost.");
            if (ImGui::Button("Keep playing"))
                ImGui::CloseCurrentPopup();
            ImGui::SetItemDefaultFocus();
            ImGui::SameLine();
            if (ImGui::Button("Quit"))
            {
                SDL_Event quit{};
                quit.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&quit);
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        ImGui::End();
    }

    void Panel::Impl::drawVideoTab()
    {
        video::Settings &edited = video::edited();
        const video::Settings &current = video::current();
        const float unit = ImGui::GetStyle().FontScaleDpi;
        // What the environment sets wins over video.ini at the next launch too.
        const auto envNote = [](const char *name)
        {
            if (const char *value = std::getenv(name); value && *value)
            {
                ImGui::SameLine();
                ImGui::TextDisabled("(%s=%s at launch)", name, value);
            }
        };

        ImGui::SeparatorText("Display");
        static const char *kModes[] = {"Windowed", "Fullscreen", "Borderless window"};
        int mode = static_cast<int>(edited.mode);
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::Combo("Mode", &mode, kModes, IM_ARRAYSIZE(kModes)))
            edited.mode = static_cast<video::WindowMode>(mode);
        envNote("PS2X_WINDOW_MODE");

        const std::vector<std::pair<int, int>> sizes = video::resolutions();
        const auto [monitorWidth, monitorHeight] = video::monitorSize();
        const auto label = [&](int width, int height)
        {
            const int divisor = std::gcd(width, height);
            int ratioW = divisor ? width / divisor : 0, ratioH = divisor ? height / divisor : 0;
            if (ratioW == 8 && ratioH == 5)
                ratioW = 16, ratioH = 10;
            std::string text = std::to_string(width) + " x " + std::to_string(height);
            if (ratioW != 0 && ratioW <= 21 && ratioH <= 10)
                text += "  (" + std::to_string(ratioW) + ":" + std::to_string(ratioH) + ")";
            else if (std::abs(width * 9 - height * 16) < width / 50)
                text += "  (16:9)";
            if (width == monitorWidth && height == monitorHeight)
                text += "  monitor";
            return text;
        };
        const bool borderless = edited.mode == video::WindowMode::Borderless;
        ImGui::BeginDisabled(borderless);
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::BeginCombo("Resolution", label(edited.width, edited.height).c_str()))
        {
            for (const auto &[width, height] : sizes)
            {
                const bool selected = width == edited.width && height == edited.height;
                if (ImGui::Selectable(label(width, height).c_str(), selected))
                    edited.width = width, edited.height = height;
                if (selected)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        envNote("PS2X_WINDOW_SIZE");
        if (borderless)
            ImGui::TextDisabled("Borderless covers the monitor (%d x %d); the resolution is the window's when it leaves.", monitorWidth,
                                monitorHeight);
        else if (edited.mode == video::WindowMode::Fullscreen)
            ImGui::TextDisabled("Fullscreen sets the monitor to this resolution.");
        else
            ImGui::TextDisabled("The window can also be resized with the mouse.");

        ImGui::SeparatorText("Rendering");
        static const float kScales[] = {0.5f, 0.75f, 1.0f, 1.5f, 2.0f};
        static const char *kScaleNames[] = {"50%", "75%", "100% (the window's)", "150%", "200% (supersampled)"};
        int scaleIndex = 2;
        for (int i = 0; i < IM_ARRAYSIZE(kScales); ++i)
            if (std::fabs(edited.renderScale - kScales[i]) < 0.01f)
                scaleIndex = i;
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::Combo("Render scale", &scaleIndex, kScaleNames, IM_ARRAYSIZE(kScaleNames)))
            edited.renderScale = kScales[scaleIndex];
        envNote("PS2X_RENDER_SCALE");
        ImGui::TextDisabled("The 3D against the window's resolution (applies at once).");

        static const uint8_t kUpscales[] = {1, 2, 4};
        static const char *kUpscaleNames[] = {"Off (the game's textures)", "2x", "4x"};
        int upscaleIndex = 0;
        for (int i = 0; i < IM_ARRAYSIZE(kUpscales); ++i)
            if (edited.textureUpscale.factor == kUpscales[i])
                upscaleIndex = i;
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::Combo("Texture upscaling", &upscaleIndex, kUpscaleNames, IM_ARRAYSIZE(kUpscaleNames)))
            edited.textureUpscale.factor = kUpscales[upscaleIndex];
        envNote("PS2X_TEXTURE_UPSCALE");
        static const char *kFilterNames[] = {"Edge-directed (sharp edges)", "Smooth (bicubic)"};
        int filterIndex = edited.textureUpscale.filter == render::UpscaleFilter::Smooth ? 1 : 0;
        ImGui::BeginDisabled(!edited.textureUpscale.on());
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::Combo("Upscaling filter", &filterIndex, kFilterNames, IM_ARRAYSIZE(kFilterNames)))
            edited.textureUpscale.filter = filterIndex == 1 ? render::UpscaleFilter::Smooth : render::UpscaleFilter::Edge;
        ImGui::EndDisabled();
        envNote("PS2X_TEXTURE_FILTER");
        ImGui::TextDisabled("The game's textures redrawn 2 or 4 times as large (applies at once; made in the background).");

        static const int kSmoothings[] = {0, 1, 2, 4, 8, 16};
        static const char *kSmoothingNames[] = {"Off (as the console)", "Trilinear", "Anisotropic 2x", "Anisotropic 4x",
                                                "Anisotropic 8x", "Anisotropic 16x"};
        int smoothingIndex = 0;
        for (int i = 0; i < IM_ARRAYSIZE(kSmoothings); ++i)
            if (edited.textureSmoothing == kSmoothings[i])
                smoothingIndex = i;
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::Combo("Texture smoothing", &smoothingIndex, kSmoothingNames, IM_ARRAYSIZE(kSmoothingNames)))
            edited.textureSmoothing = kSmoothings[smoothingIndex];
        envNote("PS2X_TEXTURE_SMOOTHING");
        ImGui::TextDisabled("Distant textures without the shimmer: smaller copies made from each (applies at once).");

        static const int kAntiAliasings[] = {0, 2, 4, 8};
        static const char *kAntiAliasingNames[] = {"Off (as the console)", "2x MSAA", "4x MSAA", "8x MSAA"};
        int antiAliasingIndex = 0;
        for (int i = 0; i < IM_ARRAYSIZE(kAntiAliasings); ++i)
            if (edited.antiAliasing == kAntiAliasings[i])
                antiAliasingIndex = i;
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::Combo("Anti-aliasing", &antiAliasingIndex, kAntiAliasingNames, IM_ARRAYSIZE(kAntiAliasingNames)))
            edited.antiAliasing = kAntiAliasings[antiAliasingIndex];
        envNote("PS2X_ANTI_ALIASING");
        ImGui::TextDisabled("The 3D's jagged edges smoothed, several samples a pixel (applies at once).");

        ImGui::Checkbox("Sharp pixels", &edited.sharpPixels);
        envNote("PS2X_SHARP_PIXELS");
        ImGui::TextDisabled("The HUD's and menus' pixels all one size, their edges kept sharp (applies at once).");

        if (video::widescreenOffered())
        {
            ImGui::Checkbox("Widescreen (16:9)", &edited.widescreen);
            envNote("PS2X_WIDESCREEN");
            ImGui::TextDisabled("More of the scene at the sides where the game can show it; the HUD stays in the middle.");
        }

        ImGui::Checkbox("Pause in the background", &edited.pauseInBackground);
        envNote("PS2X_PAUSE_IN_BACKGROUND");
        ImGui::TextDisabled("The game holds while another window has the focus or this one is minimised.");

        static const int kFastForwards[] = {200, 300, 400, 0};
        static const char *kFastForwardNames[] = {"2x", "3x", "4x", "Unlimited (as fast as the PC goes)"};
        int fastIndex = -1;
        for (int i = 0; i < IM_ARRAYSIZE(kFastForwards); ++i)
            if (edited.fastForward == kFastForwards[i])
                fastIndex = i;
        const std::string fastLabel = fastIndex >= 0 ? kFastForwardNames[fastIndex] : video::fastForwardName(edited.fastForward);
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::BeginCombo("Fast forward", fastLabel.c_str()))
        {
            for (int i = 0; i < IM_ARRAYSIZE(kFastForwards); ++i)
                if (ImGui::Selectable(kFastForwardNames[i], i == fastIndex))
                    edited.fastForward = kFastForwards[i];
            ImGui::EndCombo();
        }
        envNote("PS2X_FAST_FORWARD");
        ImGui::TextDisabled("The game's speed while Fast forward is held (` by default, the Controls tab binds it).");

        // The player's texture pack (docs/texture-replace.md), when there is one: on or off (texture_pack = off).
        {
            static std::string s_lastOn; // a set folder (video.ini, PS2X_TEXTURE_PACK) given back when turned on again
            const bool on = edited.texturePack != "off" && edited.texturePack != "0";
            if (on && !edited.texturePack.empty())
                s_lastOn = edited.texturePack;
            const std::string folder = video::texturePackFolder(on ? edited.texturePack : s_lastOn);
            if (!folder.empty())
            {
                bool use = on;
                if (ImGui::Checkbox("Texture pack", &use))
                    edited.texturePack = use ? s_lastOn : "off";
                envNote("PS2X_TEXTURE_PACK");
                ImGui::TextDisabled("Your own replacement textures, in %s (applies at once; over texture upscaling).", folder.c_str());
            }
        }

        // The window's frame rate: the game's (as it publishes: 60, or 30 for a game that waits two fields a frame), or the
        // monitor's with the frames between the game's interpolated (a set rate, from video.ini or PS2X_FRAME_RATE, is
        // offered as it is).
        const int refresh = video::monitorRefresh();
        const double measured = render::Renderer::instance().gameFrameRate();
        const int gameRate = measured > 0.0 ? static_cast<int>(std::lround(measured)) : 0;
        const std::string gameRateText = gameRate > 0 ? std::to_string(gameRate) : std::string("Its own rate");
        std::vector<std::pair<int, std::string>> rates = {{0, gameRateText + " (the game's)"},
                                                          {-1, "Match the monitor (" + std::to_string(refresh) + " Hz), smoothed (experimental)"}};
        for (const int set : {current.frameRate, edited.frameRate})
            if (set > 0 && std::none_of(rates.begin(), rates.end(), [&](const auto &r) { return r.first == set; }))
                rates.emplace_back(set, std::to_string(set) + " a second, smoothed (no vsync, experimental)");
        int rateIndex = 0;
        for (size_t i = 0; i < rates.size(); ++i)
            if (rates[i].first == edited.frameRate)
                rateIndex = static_cast<int>(i);
        ImGui::SetNextItemWidth(240.0f * unit);
        if (ImGui::BeginCombo("Frame rate", rates[static_cast<size_t>(rateIndex)].second.c_str()))
        {
            for (size_t i = 0; i < rates.size(); ++i)
                if (ImGui::Selectable(rates[i].second.c_str(), static_cast<int>(i) == rateIndex))
                    edited.frameRate = rates[i].first;
            ImGui::EndCombo();
        }
        envNote("PS2X_FRAME_RATE");
        if (gameRate > 0)
            ImGui::TextDisabled("The game runs at %d. Above that, each frame is drawn between the game's two latest:", gameRate);
        else
            ImGui::TextDisabled("Above the game's own rate, each frame is drawn between the game's two latest:");
        ImGui::TextDisabled("smoother on a high-refresh monitor, one game frame (%d ms) more input lag. Applies at once.",
                            gameRate > 0 ? static_cast<int>(std::lround(1000.0 / gameRate)) : 17);
        ImGui::TextDisabled("Experimental: what a port does not track between frames still moves at the game's rate.");
        ImGui::TextDisabled("The picture keeps its 4:3, centred with bars, whatever the window's shape.");

        ImGui::Separator();
        const auto [windowWidth, windowHeight] = video::windowSize();
        ImGui::Text("Now: %d x %d, %s, render scale %d%%, frame rate %s, textures %s; window %d x %d", current.width,
                    current.height, video::modeName(current.mode), static_cast<int>(std::lround(current.renderScale * 100.0f)),
                    video::frameRateName(current.frameRate).c_str(), render::upscaleFactorName(current.textureUpscale.factor),
                    windowWidth, windowHeight);
        static std::string s_status;
        if (ImGui::Button("Apply"))
        {
            video::requestApply();
            s_status = "applied (not saved)";
        }
        ImGui::SameLine();
        if (ImGui::Button("Apply and save"))
        {
            video::requestApply();
            s_status = video::save() ? "saved to " + video::configPath() : "could not write " + video::configPath();
        }
        ImGui::SameLine();
        if (ImGui::Button("Revert"))
        {
            edited = current;
            s_status.clear();
        }
        ImGui::TextUnformatted(s_status.c_str());
        ImGui::TextDisabled("F11 or Alt+Enter switches between the window and full screen.");
    }

    namespace
    {
        // The gamepads connected now, in the order they took their places (Profile::gamepad's numbers, as
        // input::padStyle counts them): SDL's name for each and the kind of controller it is.
        struct ConnectedPad
        {
            std::string name, kind;
        };
        std::vector<ConnectedPad> connectedPads()
        {
            std::vector<ConnectedPad> pads;
            int count = 0;
            SDL_JoystickID *ids = SDL_GetGamepads(&count);
            for (int i = 0; ids && i < count && i < 4; ++i)
            {
                ConnectedPad pad;
                const char *name = SDL_GetGamepadNameForID(ids[i]);
                pad.name = name && *name ? name : "Gamepad";
                switch (SDL_GetGamepadTypeForID(ids[i]))
                {
                case SDL_GAMEPAD_TYPE_PS3:
                case SDL_GAMEPAD_TYPE_PS4:
                case SDL_GAMEPAD_TYPE_PS5: pad.kind = "PlayStation"; break;
                case SDL_GAMEPAD_TYPE_XBOX360:
                case SDL_GAMEPAD_TYPE_XBOXONE: pad.kind = "Xbox"; break;
                case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
                case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
                case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
                case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: pad.kind = "Nintendo Switch"; break;
                default: pad.kind = "Gamepad"; break;
                }
                pads.push_back(pad);
            }
            SDL_free(ids);
            return pads;
        }

        // Whether the gamepad a player reads is there.
        bool playerHasPad(int player, int chosen, const std::vector<ConnectedPad> &pads)
        {
            return (chosen >= 0 ? chosen : player) < static_cast<int>(pads.size());
        }

        // A player's choice in words: "Automatic: Nintendo Switch Pro Controller", "2: DualSense Wireless Controller",
        // "3: not connected"; "Automatic: Keyboard & mouse" for player 1, whose keys always work, with no gamepad.
        std::string padChoiceName(int player, int chosen, const std::vector<ConnectedPad> &pads, bool keyboard)
        {
            const std::string pad = playerHasPad(player, chosen, pads) ? pads[static_cast<size_t>(chosen >= 0 ? chosen : player)].name
                                  : player == 0 && keyboard            ? "Keyboard & mouse"
                                                                       : "none connected";
            if (chosen < 0)
                return "Automatic: " + pad;
            return std::to_string(chosen + 1) + ": " + (chosen < static_cast<int>(pads.size()) ? pad : "not connected");
        }
    }

    void Panel::Impl::rumbleNow(int player, int chosen, int percent)
    {
        rumbleStatus.clear();
        int count = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        const int place = chosen >= 0 ? chosen : player;
        SDL_Gamepad *g = ids && place < count ? SDL_OpenGamepad(ids[place]) : nullptr;
        SDL_free(ids);
        if (rumbled)
            SDL_CloseGamepad(rumbled);
        rumbled = g;
        const uint16_t strength = static_cast<uint16_t>(0xFFFFu * static_cast<uint32_t>(std::clamp(percent, 0, 100)) / 100u);
        if (!g)
            rumbleStatus = "no gamepad";
        else if (!strength)
            rumbleStatus = "rumble is off";
        else if (!SDL_RumbleGamepad(g, strength, strength, 500))
        {
            std::fprintf(stderr, "[pad] rumble test: %s\n", SDL_GetError());
            rumbleStatus = "can't rumble";
        }
        else
            std::fprintf(stderr, "[pad] rumble test: sent to %s\n", SDL_GetGamepadName(g));
    }

    void Panel::Impl::drawControlsTab()
    {
        input::Config &config = input::config();
        std::mutex &mutex = input::configMutex();
        const float unit = ImGui::GetStyle().FontScaleDpi;
        const std::vector<ConnectedPad> pads = connectedPads();
        const bool keyboard = SDL_HasKeyboard();
        std::array<int, input::kPlayers> chosen{};
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (int player = 0; player < input::kPlayers; ++player)
                chosen[static_cast<size_t>(player)] = config.players[player].gamepad;
        }
        // The players reading a gamepad: "player 1", "player 1, 2"; empty for none.
        const auto padUsers = [&](int pad)
        {
            std::string users;
            for (int other = 0; other < players; ++other)
                if ((chosen[static_cast<size_t>(other)] < 0 ? other : chosen[static_cast<size_t>(other)]) == pad)
                    users += (users.empty() ? "player " : ", ") + std::to_string(other + 1);
            return users;
        };
        // The device shown below: the keys (player 1's keyboard) or the player's gamepad; neither: nothing connected.
        const auto keysShown = [&]
        {
            return controlsPlayer == 0 && keyboard &&
                   (shown == Shown::Keyboard || !playerHasPad(0, chosen[0], pads));
        };
        // What is connected now: the keyboard (player 1's), then each gamepad and who reads it. A click shows that
        // device's bindings, one device at a time.
        {
            const auto device = [&](int id, const std::string &name, const std::string &users, bool there, int player, bool current)
            {
                ImGui::SameLine(0.0f, 8.0f * unit);
                const float r = 4.5f * unit, padX = 10.0f * unit, h = ImGui::GetFrameHeight();
                const std::string who = "(" + users + ")";
                const float nameW = ImGui::CalcTextSize(name.c_str()).x;
                const ImVec2 size(2.0f * padX + 2.0f * r + 12.0f * unit + nameW + ImGui::CalcTextSize(who.c_str()).x, h);
                if (size.x > ImGui::GetContentRegionAvail().x)
                    ImGui::NewLine();
                const ImVec2 at = ImGui::GetCursorScreenPos();
                ImGui::PushID(id);
                ImGui::BeginDisabled(player < 0);
                const bool clicked = ImGui::InvisibleButton("device", size);
                const bool hovered = ImGui::IsItemHovered();
                ImGui::EndDisabled();
                ImGui::PopID();
                ImDrawList *draw = ImGui::GetWindowDrawList();
                const ImVec2 end(at.x + size.x, at.y + size.y);
                draw->AddRectFilled(at, end, ImGui::GetColorU32(current ? ImGuiCol_ButtonActive : hovered ? ImGuiCol_ButtonHovered : ImGuiCol_FrameBg),
                                    5.0f * unit);
                draw->AddRect(at, end, current ? IM_COL32(255, 255, 255, 200) : ImGui::GetColorU32(ImGuiCol_Border), 5.0f * unit);
                draw->AddCircleFilled(ImVec2(at.x + padX + r, at.y + h * 0.5f), r, there ? IM_COL32(90, 210, 120, 255) : IM_COL32(200, 80, 80, 255), 16);
                const float textY = at.y + (h - ImGui::GetTextLineHeight()) * 0.5f, textX = at.x + padX + 2.0f * r + 6.0f * unit;
                draw->AddText(ImVec2(textX, textY), ImGui::GetColorU32(ImGuiCol_Text), name.c_str());
                draw->AddText(ImVec2(textX + nameW + 6.0f * unit, textY), current ? IM_COL32(220, 228, 245, 255) : ImGui::GetColorU32(ImGuiCol_TextDisabled), who.c_str());
                if (clicked)
                {
                    controlsPlayer = player;
                    shown = id < 0 ? Shown::Keyboard : Shown::Gamepad;
                    bindingAction = -1;
                }
            };
            const auto playerOf = [&](int pad)
            {
                for (int player = 0; player < players; ++player)
                    if ((chosen[static_cast<size_t>(player)] < 0 ? player : chosen[static_cast<size_t>(player)]) == pad)
                        return player;
                return -1;
            };
            const bool keys = keysShown();
            const int shownPlayer = controlsPlayer; // (a click changes it while the row is drawn)
            const int shownPad = chosen[static_cast<size_t>(shownPlayer)] < 0 ? shownPlayer : chosen[static_cast<size_t>(shownPlayer)];
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted("Connected:");
            device(-1, "Keyboard & mouse", keyboard ? "player 1" : "not connected", keyboard, keyboard ? 0 : -1, keys);
            for (int i = 0; i < static_cast<int>(pads.size()); ++i)
            {
                const std::string users = padUsers(i);
                device(i, pads[static_cast<size_t>(i)].name, users.empty() ? "no player" : users, true, playerOf(i), !keys && shownPad == i);
            }
            ImGui::Spacing();
        }
        // The controller list a player button opens: Automatic (the player's place among those plugged in), then the
        // keyboard (player 1's, always on beside a gamepad) and each gamepad connected now, with the players already using it.
        const auto choosePad = [&](int player)
        {
            int pick = chosen[static_cast<size_t>(player)];
            if (ImGui::Selectable("Automatic", pick < 0))
                pick = -1;
            ImGui::SameLine();
            ImGui::TextDisabled("(controller %d plugged in%s)", player + 1,
                                player < static_cast<int>(pads.size()) ? (": " + pads[static_cast<size_t>(player)].name).c_str() : ", none now");
            ImGui::Separator();
            ImGui::TextUnformatted("Keyboard & mouse");
            ImGui::SameLine();
            ImGui::TextDisabled("%s", !keyboard ? "not connected" : player == 0 ? "connected - always on for player 1" : "connected - player 1's only");
            if (pads.empty())
                ImGui::TextDisabled("No gamepad connected: plug one in and it appears here.");
            for (int i = 0; i < static_cast<int>(pads.size()); ++i)
            {
                ImGui::PushID(i);
                char label[160];
                std::snprintf(label, sizeof(label), "%d: %s", i + 1, pads[static_cast<size_t>(i)].name.c_str());
                if (ImGui::Selectable(label, pick == i))
                    pick = i;
                ImGui::SameLine();
                const std::string users = padUsers(i);
                ImGui::TextDisabled("%s%s%s", pads[static_cast<size_t>(i)].kind.c_str(), users.empty() ? "" : " - ", users.c_str());
                ImGui::PopID();
            }
            if (pick != chosen[static_cast<size_t>(player)])
            {
                std::lock_guard<std::mutex> lock(mutex);
                config.players[player].gamepad = pick;
                chosen[static_cast<size_t>(player)] = pick;
            }
        };

        for (int player = 0; player < players; ++player)
        {
            if (player)
                ImGui::SameLine();
            char name[16];
            std::snprintf(name, sizeof(name), "Player %d", player + 1);
            if (ImGui::RadioButton(name, &controlsPlayer, player))
            {
                shown = Shown::Automatic;
                bindingAction = -1;
                ImGui::OpenPopup("controller-picker");
            }
        }
        if (ImGui::BeginPopup("controller-picker"))
        {
            ImGui::Text("Player %d's controller", controlsPlayer + 1);
            ImGui::Spacing();
            choosePad(controlsPlayer);
            ImGui::EndPopup();
        }
        input::Profile &profile = config.players[controlsPlayer];
        PadStyle style = PadStyle::Unknown;
        // Beside the players where the page is wide enough, else under them.
        ImGui::SameLine(0.0f, 24.0f * unit);
        if (ImGui::GetContentRegionAvail().x < 690.0f * unit)
            ImGui::NewLine();
        ImGui::SetNextItemWidth(320.0f * unit);
        if (ImGui::BeginCombo("Controller", padChoiceName(controlsPlayer, chosen[static_cast<size_t>(controlsPlayer)], pads, keyboard).c_str()))
        {
            choosePad(controlsPlayer);
            ImGui::EndCombo();
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            ImGui::SameLine(0.0f, 30.0f * unit);
            ImGui::SetNextItemWidth(120.0f * unit);
            ImGui::SliderInt("Rumble", &profile.rumble, 0, 100, profile.rumble ? "%d%%" : "off", ImGuiSliderFlags_AlwaysClamp);
            style = input::padStyle(controlsPlayer, profile.gamepad);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Test"))
        {
            if (pages)
                rumbleNow(controlsPlayer, chosen[static_cast<size_t>(controlsPlayer)], profile.rumble);
            else
                input::testRumble(controlsPlayer); // DevicePad::update sends it
        }
        if (pages && !rumbleStatus.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", rumbleStatus.c_str());
        }
        // One device's bindings at a time, the one shown above: the keyboard's (with the mouse's) or the gamepad's.
        const bool keys = keysShown();
        if (keys)
        {
            std::lock_guard<std::mutex> lock(mutex);
            bool locked = config.mouse.capture;
            if (ImGui::Checkbox("Lock mouse (right stick)", &locked))
                input::lockMouse(config, locked);
            ImGui::SetItemTooltip("While you play, the cursor is hidden and held in the window and the mouse moves the right stick.\n"
                                  "F2 or Alt+Tab gives the cursor back.");
            ImGui::BeginDisabled(!locked);
            ImGui::SameLine(0.0f, 30.0f * unit);
            ImGui::SetNextItemWidth(180.0f * unit);
            ImGui::SliderFloat("Mouse sensitivity", &config.mouse.sensitivity, 0.1f, 5.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SetItemTooltip("How far the camera turns as the mouse moves: 1 is the usual, 2 twice as far.\nCtrl and a click types a number.");
            ImGui::SameLine(0.0f, 30.0f * unit);
            ImGui::Checkbox("Invert up and down", &config.mouse.invertY);
            ImGui::EndDisabled();
        }
        if (keys && controlsPlayer == 0)
        {
            ImGui::SameLine(0.0f, 30.0f * unit);
            if (ImGui::Button("Default keys"))
                input::resetKeyboard();
            ImGui::SetItemTooltip("The keyboard and mouse as they came; the gamepad's buttons stay yours. Save keeps it.");
        }
        else if (!pads.empty())
        {
            std::lock_guard<std::mutex> lock(mutex);
            ImGui::SetNextItemWidth(180.0f * unit);
            ImGui::SliderInt("Stick dead zone", &profile.deadZone, 0, 50, "%d%%", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SetItemTooltip("How far a stick moves before it counts. More if the character or a menu moves by itself.");
            ImGui::SameLine(0.0f, 30.0f * unit);
            ImGui::SetNextItemWidth(180.0f * unit);
            ImGui::SliderInt("Full push at", &profile.fullPush, 60, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp);
            ImGui::SetItemTooltip("How far counts as all the way. Less if a run drops to a walk by itself.");
        }
        const auto shortBinding = [](std::string text)
        {
            static const std::pair<const char *, const char *> kMouse[] = {
                {"mousemove:X-", "Mouse left"}, {"mousemove:X+", "Mouse right"}, {"mousemove:Y-", "Mouse up"}, {"mousemove:Y+", "Mouse down"},
                {"mouse:LEFT", "Left click"}, {"mouse:RIGHT", "Right click"}, {"mouse:MIDDLE", "Middle click"},
                {"wheel:UP", "Wheel up"}, {"wheel:DOWN", "Wheel down"}};
            for (const auto &[from, to] : kMouse)
                if (text == from)
                    return std::string(to);
            if (text.rfind("mouse:", 0) == 0)
                text = "mouse " + text.substr(6);
            if (const size_t colon = text.find(':'); colon != std::string::npos && colon < 6)
                text.erase(0, colon + 1);
            std::replace(text.begin(), text.end(), '_', ' ');
            static const std::pair<const char *, const char *> kNames[] = {
                {"LEFT FACE ", "D-pad "}, {"MIDDLE LEFT", "Select"}, {"MIDDLE RIGHT", "Start"},
                {"LEFT X-", "LS Left"}, {"LEFT X+", "LS Right"}, {"LEFT Y-", "LS Up"}, {"LEFT Y+", "LS Down"},
                {"RIGHT X-", "RS Left"}, {"RIGHT X+", "RS Right"}, {"RIGHT Y-", "RS Up"}, {"RIGHT Y+", "RS Down"}};
            for (const auto &[from, to] : kNames)
                if (text.rfind(from, 0) == 0)
                {
                    text = to + text.substr(std::strlen(from));
                    break;
                }
            if (text.rfind("D-pad ", 0) == 0 && text.size() > 7)
                for (size_t i = 7; i < text.size(); ++i)
                    text[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
            return text;
        };
        // An unknown gamepad's buttons by their PlayStation names.
        const PadStyle boxStyle = style == PadStyle::Unknown ? PadStyle::PlayStation : style;
        const bool there = keys || playerHasPad(controlsPlayer, chosen[static_cast<size_t>(controlsPlayer)], pads);
        // The mouse's movement only while the mouse is locked: it does nothing otherwise.
        const bool mouseLocked = config.mouse.capture;
        const auto ofDevice = [&](const input::Binding &b)
        { return there && isPadBinding(b) != keys && (mouseLocked || b.source != input::Source::MouseMove); };
        // The selected button in one row above the drawing: its bindings (click one to remove it), Add and Clear.
        ImGui::AlignTextToFramePadding();
        if (const char *use = input::actionUse(selectedAction))
            ImGui::Text("%s (%s):", use, input::actionLabel(selectedAction));
        else
            ImGui::Text("%s:", input::actionLabel(selectedAction));
        {
            std::lock_guard<std::mutex> lock(mutex);
            std::vector<input::Binding> &list = profile.actions[selectedAction];
            bool any = false;
            for (size_t i = 0; i < list.size(); ++i)
            {
                if (!ofDevice(list[i]))
                    continue;
                any = true;
                ImGui::SameLine();
                ImGui::PushID(static_cast<int>(i));
                const bool remove = ImGui::Button((shortBinding(input::bindingLabel(list[i], boxStyle)) + "  x###binding").c_str());
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Click to remove");
                ImGui::PopID();
                if (remove)
                {
                    list.erase(list.begin() + static_cast<long>(i));
                    break;
                }
            }
            if (!any)
            {
                ImGui::SameLine();
                if (there)
                    ImGui::TextDisabled("not set");
                else
                    ImGui::TextDisabled("no controller connected for player %d", controlsPlayer + 1);
            }
        }
        ImGui::SameLine(0.0f, 20.0f * unit);
        bindingCancel = {};
        if (bindingAction == selectedAction)
        {
            if (ImGui::Button("Cancel"))
                bindingAction = -1;
            bindingCancel = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.4f, 1.0f), "%s", bindingKeys ? "Press a key, click a mouse button or turn the wheel."
                                                                                : "Press a button, or push a stick or trigger.");
        }
        else
        {
            ImGui::BeginDisabled(!there);
            if (ImGui::Button("Add"))
            {
                bindingAction = selectedAction; // the device's next input event (Panel::handleEvent)
                bindingKeys = keys;
            }
            ImGui::SameLine();
            if (ImGui::Button("Clear"))
            {
                std::lock_guard<std::mutex> lock(mutex);
                std::vector<input::Binding> &list = profile.actions[selectedAction];
                list.erase(std::remove_if(list.begin(), list.end(), ofDevice), list.end());
            }
            if (keys)
            {
                // The mouse's inputs by name: its movement cannot be pressed.
                ImGui::SameLine();
                if (ImGui::Button("Mouse..."))
                    ImGui::OpenPopup("mouse-inputs");
                if (ImGui::BeginPopup("mouse-inputs"))
                {
                    using input::Source;
                    static const input::Binding kInputs[] = {
                        {Source::MouseMove, 0, -1}, {Source::MouseMove, 0, 1}, {Source::MouseMove, 1, -1}, {Source::MouseMove, 1, 1},
                        {Source::MouseButton, SDL_BUTTON_LEFT, 1}, {Source::MouseButton, SDL_BUTTON_RIGHT, 1},
                        {Source::MouseButton, SDL_BUTTON_MIDDLE, 1}, {Source::MouseWheel, 0, 1}, {Source::MouseWheel, 0, -1}};
                    std::lock_guard<std::mutex> lock(mutex);
                    std::vector<input::Binding> &list = profile.actions[selectedAction];
                    for (const input::Binding &b : kInputs)
                    {
                        const auto have = std::find(list.begin(), list.end(), b);
                        const bool move = b.source == Source::MouseMove;
                        if (ImGui::MenuItem(shortBinding(input::bindingName(b)).c_str(), move && !mouseLocked ? "Lock mouse first" : nullptr,
                                            have != list.end(), !move || mouseLocked))
                        {
                            if (have != list.end())
                                list.erase(have);
                            else
                                list.push_back(b);
                        }
                    }
                    ImGui::EndPopup();
                }
            }
            ImGui::EndDisabled();
            ImGui::SameLine(0.0f, 20.0f * unit);
            ImGui::TextDisabled("Click a box below to choose a button.");
        }
        // A PS2 controller drawn with a box per button (its bindings); the box clicked is the one button set below.
        // Positions are in units of the drawing's width.
        struct Spot
        {
            int action;
            float bx, by; // the box's centre
            float px, py; // the point on the controller it labels
        };
        static const Spot kSpots[] = {
            {input::L2, 0.075f, 0.070f, 0.312f, 0.070f},        {input::L1, 0.075f, 0.155f, 0.303f, 0.110f},
            {input::Up, 0.075f, 0.240f, 0.298f, 0.234f},        {input::Left, 0.075f, 0.325f, 0.262f, 0.271f},
            {input::Right, 0.075f, 0.410f, 0.335f, 0.271f},     {input::Down, 0.075f, 0.495f, 0.298f, 0.308f},
            {input::R2, 0.925f, 0.070f, 0.688f, 0.070f},        {input::R1, 0.925f, 0.155f, 0.697f, 0.110f},
            {input::Triangle, 0.925f, 0.240f, 0.699f, 0.215f},  {input::Circle, 0.925f, 0.325f, 0.755f, 0.271f},
            {input::Square, 0.925f, 0.410f, 0.642f, 0.271f},    {input::Cross, 0.925f, 0.495f, 0.699f, 0.327f},
            {input::Select, 0.430f, 0.035f, 0.434f, 0.269f},    {input::Start, 0.570f, 0.035f, 0.566f, 0.269f},
            {input::LeftStickUp, 0.280f, 0.565f, 0.408f, 0.332f},  {input::LeftStickLeft, 0.135f, 0.655f, 0.361f, 0.379f},
            {input::L3, 0.280f, 0.655f, 0.408f, 0.379f},           {input::LeftStickRight, 0.425f, 0.655f, 0.455f, 0.379f},
            {input::LeftStickDown, 0.280f, 0.745f, 0.408f, 0.426f},
            {input::RightStickUp, 0.720f, 0.565f, 0.592f, 0.332f}, {input::RightStickLeft, 0.575f, 0.655f, 0.545f, 0.379f},
            {input::R3, 0.720f, 0.655f, 0.592f, 0.379f},           {input::RightStickRight, 0.865f, 0.655f, 0.639f, 0.379f},
            {input::RightStickDown, 0.720f, 0.745f, 0.592f, 0.426f},
        };
        const float lineHeight = ImGui::GetTextLineHeight();
        const float avail = ImGui::GetContentRegionAvail().x;
        // The drawing, in the middle, as large as the page lets it be with the window keys' line under it.
        constexpr float kAspect = 0.79f;
        const float lineY = ImGui::GetFrameHeightWithSpacing();
        const float availY = ImGui::GetContentRegionAvail().y;
        const float width = std::min(avail, std::max(460.0f * unit, (availY - 1.5f * lineY) / kAspect));
        const float height = kAspect * width;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float left = origin.x + (avail - width) * 0.5f;
        const auto at = [&](float x, float y) { return ImVec2(left + x * width, origin.y + y * width); };
        ImDrawList *draw = ImGui::GetWindowDrawList();
        // The controller's front: drawn in its own units (its middle at x 0, 355 wide, 236 tall), the left half's points
        // mirrored for the right.
        constexpr float kPad = 0.66f / 355.0f;
        const auto pt = [&](float x, float y) { return at(0.5f + x * kPad, 0.05f + y * kPad); };
        const float px = kPad * width; // one of those units on the screen
        const float ink = std::max(1.0f, 1.6f * px);
        const ImU32 line = IM_COL32(9, 10, 13, 255), seam = IM_COL32(28, 29, 33, 255), keyTop = IM_COL32(158, 160, 165, 255),
                    keyBottom = IM_COL32(118, 120, 126, 255), print = IM_COL32(190, 193, 199, 255), well = IM_COL32(52, 53, 57, 255);
        // A filled, outlined shape shaded from top to bottom.
        const auto shape = [&](std::vector<ImVec2> points, ImU32 top, ImU32 bottom, float outline)
        {
            // Dear ImGui fills a hollow (the gap between the grips) of a shape that does not run clockwise.
            float area = 0.0f;
            for (size_t n = 0; n < points.size(); ++n)
            {
                const ImVec2 &a = points[n], &b = points[(n + 1) % points.size()];
                area += a.x * b.y - b.x * a.y;
            }
            if (area < 0.0f)
                std::reverse(points.begin(), points.end());
            float y0 = points[0].y, y1 = y0;
            for (const ImVec2 &q : points)
                y0 = std::min(y0, q.y), y1 = std::max(y1, q.y);
            const int first = draw->VtxBuffer.Size;
            draw->AddConcavePolyFilled(points.data(), static_cast<int>(points.size()), IM_COL32_WHITE);
            ImGui::ShadeVertsLinearColorGradientKeepAlpha(draw, first, draw->VtxBuffer.Size, ImVec2(0.0f, y0), ImVec2(0.0f, y1), top, bottom);
            draw->AddPolyline(points.data(), static_cast<int>(points.size()), line, ImDrawFlags_Closed, outline);
        };
        const auto disc = [&](ImVec2 c, float r, ImU32 top, ImU32 bottom, float outline)
        {
            const int first = draw->VtxBuffer.Size;
            draw->AddCircleFilled(c, r, IM_COL32_WHITE, 64);
            ImGui::ShadeVertsLinearColorGradientKeepAlpha(draw, first, draw->VtxBuffer.Size, ImVec2(0.0f, c.y - r), ImVec2(0.0f, c.y + r), top, bottom);
            draw->AddCircle(c, r, line, 64, outline);
        };
        // A path of curves: {control, control, end} in the controller's units, from the last point; `side` -1 left, 1 right.
        using Curve = std::array<float, 6>;
        const auto trace = [&](float side, ImVec2 start, std::initializer_list<Curve> curves)
        {
            std::vector<ImVec2> points{start};
            ImVec2 a = start;
            for (const Curve &c : curves)
            {
                for (int step = 1; step <= 12; ++step)
                {
                    const float t = static_cast<float>(step) / 12.0f, u = 1.0f - t;
                    points.emplace_back(u * u * u * a.x + 3 * u * u * t * c[0] + 3 * u * t * t * c[2] + t * t * t * c[4],
                                        u * u * u * a.y + 3 * u * u * t * c[1] + 3 * u * t * t * c[3] + t * t * t * c[5]);
                }
                a = ImVec2(c[4], c[5]);
            }
            for (ImVec2 &q : points)
                q = pt(-side * q.x, q.y);
            return points;
        };
        {
            // The shell's outline, from the middle of its top to the middle of its bottom; the other half mirrored.
            const auto half = [&](float side)
            {
                return trace(side, ImVec2(0.0f, 43.0f), {{-20, 43, -40, 43, -55, 43}, {-63, 43, -64, 38, -67, 29}, {-69, 22, -71, 14, -73, 7},
                                                         {-75, 1, -80, 0, -100, 0}, {-119, 0, -123, 2, -125, 10}, {-128, 20, -132, 22, -135, 32},
                                                         {-138, 48, -149, 58, -154, 72}, {-164, 102, -172, 152, -176, 190},
                                                         {-179, 218, -168, 236, -147, 236}, {-122, 236, -108, 212, -95, 189},
                                                         {-88, 180, -84, 176, -78, 174}, {-50, 174, -20, 174, 0, 174}});
            };
            std::vector<ImVec2> body = half(-1.0f), right = half(1.0f);
            for (size_t n = right.size() - 1; n-- > 1;) // (the two middle points are the left half's)
                body.push_back(right[n]);
            // A thin light rim, so the dark outline stands off the page.
            draw->AddPolyline(body.data(), static_cast<int>(body.size()), IM_COL32(120, 126, 140, 150), ImDrawFlags_Closed, ink * 2.0f + 2.0f * unit);
            shape(body, IM_COL32(104, 106, 111, 255), IM_COL32(66, 67, 72, 255), ink * 1.6f);
        }
        const auto seamLine = [&](const std::vector<ImVec2> &points)
        { draw->AddPolyline(points.data(), static_cast<int>(points.size()), seam, 0, std::max(1.0f, px * 0.9f)); };
        for (float side : {-1.0f, 1.0f})
        {
            // The mould's lines: under the shoulders, down the middle panel, along the grip.
            seamLine(trace(side, ImVec2(-135, 34), {{-115, 48, -90, 50, -66, 38}}));
            seamLine(trace(side, ImVec2(-57, 43), {{-58, 55, -62, 62, -70, 68}}));
            seamLine(trace(side, ImVec2(-62, 73), {{-40, 73, -20, 73, 0, 73}}));
            seamLine(trace(side, ImVec2(-164, 150), {{-160, 180, -140, 205, -112, 212}}));
            // The shoulder buttons: 2 above 1.
            shape(trace(side, ImVec2(-122, 14), {{-121, 5, -118, 4, -112, 3}, {-103, 2, -94, 2, -86, 3}, {-79, 4, -78, 6, -76, 13},
                                                 {-74, 19, -76, 20, -82, 19}, {-93, 17, -104, 17, -116, 20}, {-122, 21, -123, 20, -122, 14}}),
                  keyTop, keyBottom, ink);
            shape(trace(side, ImVec2(-129, 35), {{-128, 27, -125, 25, -118, 24}, {-106, 22, -93, 22, -82, 23}, {-73, 24, -71, 27, -69, 34},
                                                 {-67, 41, -70, 42, -77, 40}, {-91, 37, -106, 37, -121, 41}, {-129, 43, -130, 42, -129, 35}}),
                  keyTop, keyBottom, ink);
            // The round panel of the d-pad or the face buttons.
            disc(pt(side * 107.5f, 119.0f), 56.0f * px, IM_COL32(94, 96, 101, 255), IM_COL32(72, 73, 78, 255), ink);
        }

        // The boxes, with a line to their button.
        const float boxW = 0.135f * width, boxH = 2.0f * lineHeight + 8.0f * unit;
        // In a box: the stick directions' names short, a binding without its "pad:" / "key:" kind and underscores.
        const auto shortName = [](int action) -> std::string
        {
            if (action >= input::LeftStickLeft && action <= input::RightStickDown)
            {
                static const char *kDirs[] = {"Left", "Right", "Up", "Down"};
                return std::string(action < input::RightStickLeft ? "LS " : "RS ") + kDirs[(action - input::LeftStickLeft) & 3];
            }
            return input::actionLabel(action);
        };
        // No gamepad to name the buttons after: the PS2's own names in the boxes.
        const ImU32 accent = ImGui::GetColorU32(ImGuiCol_ButtonActive), hover = ImGui::GetColorU32(ImGuiCol_ButtonHovered);
        const ImU32 box = ImGui::GetColorU32(ImGuiCol_FrameBg), boxEdge = ImGui::GetColorU32(ImGuiCol_Border);
        for (const Spot &spot : kSpots)
        {
            const ImVec2 c = at(spot.bx, spot.by);
            const ImVec2 p = at(spot.px, spot.py);
            // The line leaves the box's side facing the button (its bottom edge for the boxes above the shell).
            ImVec2 from = c;
            if (spot.by < 0.06f)
                from.y += boxH * 0.5f;
            else if (spot.by > 0.55f)
                from.y -= boxH * 0.5f;
            else
                from.x += (p.x > c.x ? 1.0f : -1.0f) * boxW * 0.5f;
            const bool selected = selectedAction == spot.action;
            draw->AddLine(from, p, selected ? IM_COL32(90, 150, 255, 255) : IM_COL32(190, 197, 212, 105), (selected ? 2.5f : 1.0f) * unit);
        }
        // The buttons over the lines; the selected one's key is lit.
        const auto keyColors = [&](std::initializer_list<int> actions) -> std::pair<ImU32, ImU32>
        {
            for (int action : actions)
                if (selectedAction == action)
                    return {IM_COL32(110, 165, 255, 255), IM_COL32(50, 110, 225, 255)};
            return {keyTop, keyBottom};
        };
        const auto printed = [&](const char *text, float x, float y, float size)
        {
            const float h = size * px, scale = h / ImGui::GetFontSize();
            const ImVec2 extent = ImGui::CalcTextSize(text), c = pt(x, y);
            draw->AddText(ImGui::GetFont(), h, ImVec2(c.x - extent.x * scale * 0.5f, c.y - extent.y * scale * 0.5f), print, text);
        };
        {
            // The d-pad: a cross-shaped well, four keys pointing in, an arrow outside each.
            const ImVec2 c = pt(-108.5f, 119.0f);
            const auto turned = [&](std::initializer_list<ImVec2> points, int quarter) // up, right, down, left
            {
                std::vector<ImVec2> out;
                for (ImVec2 q : points)
                {
                    for (int n = 0; n < quarter; ++n)
                        q = ImVec2(-q.y, q.x);
                    out.emplace_back(c.x + q.x * px, c.y + q.y * px);
                }
                return out;
            };
            shape(turned({{-16, -46}, {16, -46}, {16, -16}, {46, -16}, {46, 16}, {16, 16}, {16, 46}, {-16, 46}, {-16, 16}, {-46, 16}, {-46, -16}, {-16, -16}}, 0),
                  well, well, ink);
            const int directions[] = {input::Up, input::Right, input::Down, input::Left};
            for (int q = 0; q < 4; ++q)
            {
                const auto [top, bottom] = keyColors({directions[q]});
                shape(turned({{-9, -32}, {-7, -34}, {7, -34}, {9, -32}, {11, -14}, {0, -3}, {-11, -14}}, q), top, bottom, ink);
                const std::vector<ImVec2> arrow = turned({{0, -43}, {5.5f, -37}, {-5.5f, -37}}, q);
                draw->AddTriangle(arrow[0], arrow[1], arrow[2], line, std::max(1.0f, px));
            }
        }
        {
            // The face buttons, in a well of the same cross.
            const struct { int action; float x, y; } faces[] = {{input::Triangle, 107, 89}, {input::Circle, 137, 119}, {input::Square, 76.5f, 119}, {input::Cross, 107, 149}};
            const ImVec2 c = pt(107.0f, 119.0f);
            std::vector<ImVec2> cross;
            for (const ImVec2 q : {ImVec2(-16, -46), ImVec2(16, -46), ImVec2(16, -16), ImVec2(46, -16), ImVec2(46, 16), ImVec2(16, 16), ImVec2(16, 46),
                                   ImVec2(-16, 46), ImVec2(-16, 16), ImVec2(-46, 16), ImVec2(-46, -16), ImVec2(-16, -16)})
                cross.emplace_back(c.x + q.x * px, c.y + q.y * px);
            shape(cross, well, well, ink);
            const float g = 8.0f * px, w = std::max(1.5f, 2.2f * px);
            for (const auto &f : faces)
            {
                const ImVec2 b = pt(f.x, f.y);
                const auto [top, bottom] = keyColors({f.action});
                disc(b, 13.5f * px, top, bottom, ink);
                const bool lit = selectedAction == f.action; // its symbol white on the blue
                if (f.action == input::Triangle)
                    draw->AddTriangle(ImVec2(b.x, b.y - g), ImVec2(b.x - g, b.y + g * 0.65f), ImVec2(b.x + g, b.y + g * 0.65f), lit ? IM_COL32_WHITE : IM_COL32(70, 225, 185, 255), w);
                else if (f.action == input::Circle)
                    draw->AddCircle(b, g * 1.05f, lit ? IM_COL32_WHITE : IM_COL32(255, 75, 80, 255), 32, w);
                else if (f.action == input::Square)
                    draw->AddRect(ImVec2(b.x - g * 0.85f, b.y - g * 0.85f), ImVec2(b.x + g * 0.85f, b.y + g * 0.85f), lit ? IM_COL32_WHITE : IM_COL32(255, 145, 190, 255), 0.0f, 0, w);
                else
                {
                    draw->AddLine(ImVec2(b.x - g * 0.85f, b.y - g * 0.85f), ImVec2(b.x + g * 0.85f, b.y + g * 0.85f), lit ? IM_COL32_WHITE : IM_COL32(90, 175, 255, 255), w);
                    draw->AddLine(ImVec2(b.x - g * 0.85f, b.y + g * 0.85f), ImVec2(b.x + g * 0.85f, b.y - g * 0.85f), lit ? IM_COL32_WHITE : IM_COL32(90, 175, 255, 255), w);
                }
            }
        }
        {
            // Select, Start, and Analog with its light.
            const auto small = [&](float x, float y, std::pair<ImU32, ImU32> c)
            {
                const ImVec2 b0 = pt(x - 9.0f, y - 5.5f), b1 = pt(x + 9.0f, y + 5.5f);
                draw->AddRectFilled(b0, b1, c.second, 2.5f * px);
                draw->AddRect(b0, b1, line, 2.5f * px, 0, ink);
            };
            small(-35.5f, 118.0f, keyColors({input::Select}));
            shape({pt(26.5f, 111.0f), pt(44.5f, 118.0f), pt(26.5f, 125.0f)}, keyColors({input::Start}).first, keyColors({input::Start}).second, ink);
            small(0.0f, 153.0f, {keyTop, keyBottom});
            draw->AddRectFilled(pt(-5.5f, 163.0f), pt(5.5f, 167.0f), IM_COL32(235, 35, 35, 255), 1.0f * px);
            draw->AddRect(pt(-5.5f, 163.0f), pt(5.5f, 167.0f), line, 1.0f * px, 0, std::max(1.0f, px * 0.7f));
            printed("SELECT", -35.5f, 130.5f, 9.0f);
            printed("START", 34.5f, 131.5f, 9.0f);
            printed("ANALOG", 0.0f, 142.0f, 9.0f);
            printed("L", -108.5f, 53.0f, 10.0f);
            printed("R", 107.5f, 53.0f, 10.0f);
        }
        // The sticks: the rim, then the cap.
        for (float side : {-1.0f, 1.0f})
        {
            const ImVec2 c = pt(side * 49.5f, 177.0f);
            const bool lit = side < 0 ? selectedAction == input::L3 || (selectedAction >= input::LeftStickLeft && selectedAction < input::RightStickLeft)
                                      : selectedAction == input::R3 || (selectedAction >= input::RightStickLeft && selectedAction <= input::RightStickDown);
            disc(c, 33.5f * px, IM_COL32(74, 75, 80, 255), IM_COL32(48, 49, 53, 255), ink * 1.4f);
            disc(c, 26.0f * px, lit ? IM_COL32(110, 165, 255, 255) : keyTop, lit ? IM_COL32(50, 110, 225, 255) : IM_COL32(104, 106, 112, 255), ink);
        }
        // The shoulders' selected key and the sticks' directions: a dot where the line ends.
        for (const Spot &spot : kSpots)
        {
            const bool stick = spot.py > 0.33f, shoulder = spot.py < 0.12f;
            if (stick || shoulder)
            {
                draw->AddCircleFilled(at(spot.px, spot.py), 3.0f * unit, line);
                draw->AddCircleFilled(at(spot.px, spot.py), 2.0f * unit, selectedAction == spot.action ? IM_COL32_WHITE : IM_COL32(205, 210, 222, 255));
            }
        }
        for (const Spot &spot : kSpots)
        {
            const ImVec2 c = at(spot.bx, spot.by);
            const ImVec2 b0(c.x - boxW * 0.5f, c.y - boxH * 0.5f), b1(c.x + boxW * 0.5f, c.y + boxH * 0.5f);
            ImGui::SetCursorScreenPos(b0);
            ImGui::PushID(spot.action);
            if (ImGui::InvisibleButton("button", ImVec2(boxW, boxH)) && selectedAction != spot.action)
            {
                selectedAction = spot.action;
                bindingAction = -1;
            }
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PopID();
            const bool selected = selectedAction == spot.action;
            std::string first;
            size_t count = 0;
            {
                std::lock_guard<std::mutex> lock(mutex);
                const std::vector<input::Binding> &list = profile.actions[spot.action];
                std::string all;
                for (const input::Binding &b : list)
                    if (ofDevice(b))
                    {
                        // The locked mouse's movement before the keys: it is what moves the stick then.
                        if (count++ == 0 || b.source == input::Source::MouseMove)
                            first = shortBinding(input::bindingLabel(b, boxStyle));
                        all += (all.empty() ? "" : "\n") + shortBinding(input::bindingLabel(b, boxStyle));
                    }
                if (hovered && count)
                    ImGui::SetTooltip("%s", all.c_str());
            }
            if (bindingAction == spot.action)
                first = "press...";
            else if (count == 0)
                first = "-";
            draw->AddRectFilled(b0, b1, selected ? accent : hovered ? hover : box, 5.0f * unit);
            draw->AddRect(b0, b1, selected ? IM_COL32(255, 255, 255, 200) : boxEdge, 5.0f * unit, 0, (selected ? 2.0f : 1.0f) * unit);
            draw->PushClipRect(ImVec2(b0.x + 3.0f * unit, b0.y), ImVec2(b1.x - 3.0f * unit, b1.y), true);
            // With the keyboard shown, what the key does in the game where the port says it.
            const char *use = keys ? input::actionUse(spot.action) : nullptr;
            const std::string label = use ? use : shortName(spot.action);
            const char *name = label.c_str();
            const float nameFit = std::clamp((boxW - 8.0f * unit) / std::max(ImGui::CalcTextSize(name).x, 1.0f), 0.6f, 1.0f);
            const float nameW = ImGui::CalcTextSize(name).x * nameFit, fullW = ImGui::CalcTextSize(first.c_str()).x;
            // A long binding (D-pad Right, LEFT SHIFT) is drawn smaller to fit its box.
            const float fit = std::clamp((boxW - 8.0f * unit) / std::max(fullW, 1.0f), 0.6f, 1.0f), firstW = fullW * fit;
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize() * nameFit,
                          ImVec2(std::max(b0.x + 4.0f * unit, c.x - nameW * 0.5f), b0.y + 4.0f * unit + ImGui::GetFontSize() * (1.0f - nameFit) * 0.5f),
                          IM_COL32(255, 255, 255, 255), name);
            draw->AddText(ImGui::GetFont(), ImGui::GetFontSize() * fit,
                          ImVec2(std::max(b0.x + 4.0f * unit, c.x - firstW * 0.5f), b0.y + 4.0f * unit + lineHeight + ImGui::GetFontSize() * (1.0f - fit) * 0.5f),
                          count || bindingAction == spot.action ? IM_COL32(200, 215, 240, 255) : IM_COL32(140, 145, 155, 255),
                          first.c_str());
            draw->PopClipRect();
        }
        ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + height));
        ImGui::Dummy(ImVec2(avail, 0.0f));

        // The window's own keys (not on the controller): the same one-at-a-time choice.
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Window keys:");
        for (int action = input::kFirstWindowAction; action < input::ActionCount; ++action)
        {
            ImGui::SameLine();
            ImGui::PushID(action);
            if (ImGui::Selectable(input::actionLabel(action), selectedAction == action, 0, ImVec2(ImGui::CalcTextSize(input::actionLabel(action)).x, 0.0f)) &&
                selectedAction != action)
            {
                selectedAction = action;
                bindingAction = -1;
            }
            ImGui::PopID();
        }

        ImGui::Separator();
        static std::string s_status;
        if (ImGui::Button("Save"))
            s_status = input::save() ? "saved to " + input::configPath() : "could not write " + input::configPath();
        ImGui::SameLine();
        if (ImGui::Button("Reset to defaults"))
        {
            input::resetToDefaults();
            s_status = "defaults (not saved yet)";
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(s_status.c_str());
    }
}
