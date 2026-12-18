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
        int bindingAction = -1; // the action an Add waits an input for (-1: none)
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

    void Panel::shutdown()
    {
        Impl &m = *impl_;
        if (!m.ready)
            return;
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
        ImGui_ImplSDL3_ProcessEvent(&event);
        // Controls: the first input since Add was clicked (mouse input only over the game, not over the panel).
        if ((m.settings || m.pages) && m.bindingAction >= 0)
        {
            input::Binding binding;
            if (input::bindingFromEvent(event, binding))
            {
                const bool mouse = binding.source == input::Source::MouseButton || binding.source == input::Source::MouseWheel ||
                                   binding.source == input::Source::MouseMove;
                if (!(mouse && ImGui::GetIO().WantCaptureMouse))
                {
                    // config() takes the same (non-recursive) mutex: fetched before the lock, as the other callers do.
                    // Under the lock it threw "resource deadlock would occur" at the first input after Add.
                    input::Config &config = input::config();
                    std::lock_guard<std::mutex> lock(input::configMutex());
                    std::vector<input::Binding> &list = config.players[m.controlsPlayer].actions[m.bindingAction];
                    if (std::find(list.begin(), list.end(), binding) == list.end())
                        list.push_back(binding);
                    m.bindingAction = -1;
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
        return impl_->ready && (impl_->settings || impl_->pages) && (impl_->bindingAction >= 0 || ImGui::GetIO().WantTextInput);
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
        ImGui_ImplSDL3_NewFrame();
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
        ImGui_ImplSDL3_NewFrame();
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

        // A player's choice in words: "Automatic: Nintendo Switch Pro Controller", "2: DualSense Wireless Controller",
        // "3: not connected".
        std::string padChoiceName(int player, int chosen, const std::vector<ConnectedPad> &pads)
        {
            const int place = chosen >= 0 ? chosen : player;
            const std::string pad = place < static_cast<int>(pads.size()) ? pads[static_cast<size_t>(place)].name : "none connected";
            if (chosen < 0)
                return "Automatic: " + pad;
            return std::to_string(chosen + 1) + ": " + (chosen < static_cast<int>(pads.size()) ? pad : "not connected");
        }
    }

    void Panel::Impl::drawControlsTab()
    {
        input::Config &config = input::config();
        std::mutex &mutex = input::configMutex();
        const float unit = ImGui::GetStyle().FontScaleDpi;
        const std::vector<ConnectedPad> pads = connectedPads();
        std::array<int, input::kPlayers> chosen{};
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (int player = 0; player < input::kPlayers; ++player)
                chosen[static_cast<size_t>(player)] = config.players[player].gamepad;
        }
        // The controller list a player button opens: Automatic (the player's place among those plugged in), then each
        // gamepad connected now, with the players already using it.
        const auto choosePad = [&](int player)
        {
            int pick = chosen[static_cast<size_t>(player)];
            if (ImGui::Selectable("Automatic", pick < 0))
                pick = -1;
            ImGui::SameLine();
            ImGui::TextDisabled("(controller %d plugged in%s)", player + 1,
                                player < static_cast<int>(pads.size()) ? (": " + pads[static_cast<size_t>(player)].name).c_str() : ", none now");
            ImGui::Separator();
            if (pads.empty())
                ImGui::TextDisabled("No controller connected: plug one in and it appears here.");
            for (int i = 0; i < static_cast<int>(pads.size()); ++i)
            {
                ImGui::PushID(i);
                char label[160];
                std::snprintf(label, sizeof(label), "%d: %s", i + 1, pads[static_cast<size_t>(i)].name.c_str());
                if (ImGui::Selectable(label, pick == i))
                    pick = i;
                ImGui::SameLine();
                std::string users;
                for (int other = 0; other < players; ++other)
                    if ((chosen[static_cast<size_t>(other)] < 0 ? other : chosen[static_cast<size_t>(other)]) == i)
                        users += (users.empty() ? "player " : ", ") + std::to_string(other + 1);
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
        ImGui::SetNextItemWidth(320.0f * unit);
        if (ImGui::BeginCombo("Controller", padChoiceName(controlsPlayer, chosen[static_cast<size_t>(controlsPlayer)], pads).c_str()))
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
            input::testRumble(controlsPlayer);
        // A PS2 controller drawn with a box per button (its bindings); the box clicked is the one button set below.
        // Positions are in units of the drawing's width.
        struct Spot
        {
            int action;
            float bx, by; // the box's centre
            float px, py; // the point on the controller it labels
        };
        static const Spot kSpots[] = {
            {input::L2, 0.075f, 0.070f, 0.290f, 0.094f},        {input::L1, 0.075f, 0.155f, 0.290f, 0.120f},
            {input::Up, 0.075f, 0.240f, 0.290f, 0.215f},        {input::Left, 0.075f, 0.325f, 0.245f, 0.260f},
            {input::Right, 0.075f, 0.410f, 0.335f, 0.260f},     {input::Down, 0.075f, 0.495f, 0.290f, 0.305f},
            {input::R2, 0.925f, 0.070f, 0.710f, 0.094f},        {input::R1, 0.925f, 0.155f, 0.710f, 0.120f},
            {input::Triangle, 0.925f, 0.240f, 0.710f, 0.205f},  {input::Circle, 0.925f, 0.325f, 0.765f, 0.260f},
            {input::Square, 0.925f, 0.410f, 0.655f, 0.260f},    {input::Cross, 0.925f, 0.495f, 0.710f, 0.315f},
            {input::Select, 0.410f, 0.035f, 0.455f, 0.262f},    {input::Start, 0.590f, 0.035f, 0.545f, 0.262f},
            {input::LeftStickUp, 0.280f, 0.565f, 0.400f, 0.330f},  {input::LeftStickLeft, 0.135f, 0.655f, 0.355f, 0.375f},
            {input::L3, 0.280f, 0.655f, 0.400f, 0.375f},           {input::LeftStickRight, 0.425f, 0.655f, 0.445f, 0.375f},
            {input::LeftStickDown, 0.280f, 0.745f, 0.400f, 0.420f},
            {input::RightStickUp, 0.720f, 0.565f, 0.600f, 0.330f}, {input::RightStickLeft, 0.575f, 0.655f, 0.555f, 0.375f},
            {input::R3, 0.720f, 0.655f, 0.600f, 0.375f},           {input::RightStickRight, 0.865f, 0.655f, 0.645f, 0.375f},
            {input::RightStickDown, 0.720f, 0.745f, 0.600f, 0.420f},
        };
        const float lineHeight = ImGui::GetTextLineHeight();
        const float avail = ImGui::GetContentRegionAvail().x;
        // The drawing as large as the page lets it be with the selected button's settings beside it (a page wide enough)
        // or under it (~4 lines), and the window keys' line under it.
        constexpr float kAspect = 0.79f;
        const float lineY = ImGui::GetFrameHeightWithSpacing();
        const float availY = ImGui::GetContentRegionAvail().y;
        float width = std::min(avail * 0.68f, std::max(460.0f * unit, (availY - 1.5f * lineY) / kAspect));
        const bool beside = avail - width >= 300.0f * unit;
        if (!beside)
            width = std::min(avail, std::max(460.0f * unit, (availY - 5.5f * lineY) / kAspect));
        const float height = kAspect * width;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float left = beside ? origin.x : origin.x + (avail - width) * 0.5f;
        const auto at = [&](float x, float y) { return ImVec2(left + x * width, origin.y + y * width); };
        ImDrawList *draw = ImGui::GetWindowDrawList();
        const ImU32 shell = IM_COL32(52, 56, 66, 255), edge = IM_COL32(110, 118, 135, 255), part = IM_COL32(30, 32, 38, 255);
        const ImU32 mark = IM_COL32(170, 178, 195, 255);
        // The shell: the body, its grips and the shoulder buttons.
        for (float side : {0.0f, 1.0f})
        {
            const float x0 = side ? 0.640f : 0.220f;
            draw->AddRectFilled(at(x0, 0.080f), at(x0 + 0.140f, 0.106f), part, 4.0f * unit);
            draw->AddRectFilled(at(x0, 0.108f), at(x0 + 0.140f, 0.134f), part, 4.0f * unit);
            draw->AddRect(at(x0, 0.080f), at(x0 + 0.140f, 0.106f), edge, 4.0f * unit);
            draw->AddRect(at(x0, 0.108f), at(x0 + 0.140f, 0.134f), edge, 4.0f * unit);
            draw->AddCircleFilled(at(side ? 0.715f : 0.285f, 0.455f), 0.105f * width, shell, 48);
            draw->AddCircle(at(side ? 0.715f : 0.285f, 0.455f), 0.105f * width, edge, 48, 1.5f * unit);
        }
        draw->AddRectFilled(at(0.195f, 0.135f), at(0.805f, 0.445f), shell, 0.08f * width);
        draw->AddRect(at(0.195f, 0.135f), at(0.805f, 0.445f), edge, 0.08f * width, 0, 1.5f * unit);
        for (float side : {0.0f, 1.0f})
            draw->AddCircleFilled(at(side ? 0.715f : 0.285f, 0.455f), 0.105f * width - 1.5f * unit, shell, 48);
        draw->AddRectFilled(at(0.200f, 0.300f), at(0.800f, 0.440f), shell);
        // The d-pad, the face buttons, Select / Start and the sticks.
        const float arm = 0.022f * width;
        for (const ImVec2 c : {at(0.290f, 0.215f), at(0.290f, 0.305f), at(0.245f, 0.260f), at(0.335f, 0.260f)})
            draw->AddRectFilled(ImVec2(c.x - arm, c.y - arm), ImVec2(c.x + arm, c.y + arm), part, 3.0f * unit);
        const float face = 0.024f * width;
        const ImVec2 tri = at(0.710f, 0.205f), cir = at(0.765f, 0.260f), sq = at(0.655f, 0.260f), cr = at(0.710f, 0.315f);
        for (const ImVec2 c : {tri, cir, sq, cr})
            draw->AddCircleFilled(c, face, part, 24);
        const float g = face * 0.55f;
        draw->AddTriangle(ImVec2(tri.x, tri.y - g), ImVec2(tri.x - g, tri.y + g * 0.7f), ImVec2(tri.x + g, tri.y + g * 0.7f),
                          IM_COL32(80, 200, 170, 255), 2.0f * unit);
        draw->AddCircle(cir, g, IM_COL32(235, 95, 105, 255), 20, 2.0f * unit);
        draw->AddRect(ImVec2(sq.x - g * 0.8f, sq.y - g * 0.8f), ImVec2(sq.x + g * 0.8f, sq.y + g * 0.8f),
                      IM_COL32(225, 140, 200, 255), 0.0f, 0, 2.0f * unit);
        draw->AddLine(ImVec2(cr.x - g * 0.8f, cr.y - g * 0.8f), ImVec2(cr.x + g * 0.8f, cr.y + g * 0.8f), IM_COL32(120, 160, 240, 255), 2.0f * unit);
        draw->AddLine(ImVec2(cr.x - g * 0.8f, cr.y + g * 0.8f), ImVec2(cr.x + g * 0.8f, cr.y - g * 0.8f), IM_COL32(120, 160, 240, 255), 2.0f * unit);
        for (float x : {0.455f, 0.545f})
            draw->AddRectFilled(at(x - 0.020f, 0.255f), at(x + 0.020f, 0.269f), part, 6.0f * unit);
        for (float x : {0.400f, 0.600f})
        {
            draw->AddCircleFilled(at(x, 0.375f), 0.050f * width, part, 32);
            draw->AddCircle(at(x, 0.375f), 0.034f * width, edge, 32, 1.5f * unit);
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
        const auto shortBinding = [](std::string text)
        {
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
        // No gamepad to name the buttons after: the PS2's own names in the boxes.
        const PadStyle boxStyle = style == PadStyle::Unknown ? PadStyle::PlayStation : style;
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
            draw->AddLine(from, p, selected ? accent : IM_COL32(150, 158, 175, 110), (selected ? 2.0f : 1.0f) * unit);
            draw->AddCircleFilled(p, 2.5f * unit, selected ? accent : mark);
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
                count = list.size();
                if (!list.empty())
                    first = shortBinding(input::bindingLabel(list.front(), boxStyle));
                if (hovered && !list.empty())
                {
                    std::string all;
                    for (const input::Binding &b : list)
                        all += (all.empty() ? "" : "\n") + input::bindingLabel(b, style);
                    ImGui::SetTooltip("%s", all.c_str());
                }
            }
            if (bindingAction == spot.action)
                first = "press...";
            else if (count == 0)
                first = "-";
            else if (count > 1)
                first += " +" + std::to_string(count - 1);
            draw->AddRectFilled(b0, b1, selected ? accent : hovered ? hover : box, 5.0f * unit);
            draw->AddRect(b0, b1, selected ? IM_COL32(255, 255, 255, 200) : boxEdge, 5.0f * unit, 0, (selected ? 2.0f : 1.0f) * unit);
            draw->PushClipRect(ImVec2(b0.x + 3.0f * unit, b0.y), ImVec2(b1.x - 3.0f * unit, b1.y), true);
            const std::string label = shortName(spot.action);
            const char *name = label.c_str();
            const float nameW = ImGui::CalcTextSize(name).x, firstW = ImGui::CalcTextSize(first.c_str()).x;
            draw->AddText(ImVec2(std::max(b0.x + 4.0f * unit, c.x - nameW * 0.5f), b0.y + 4.0f * unit), IM_COL32(255, 255, 255, 255), name);
            draw->AddText(ImVec2(std::max(b0.x + 4.0f * unit, c.x - firstW * 0.5f), b0.y + 4.0f * unit + lineHeight),
                          count || bindingAction == spot.action ? IM_COL32(200, 215, 240, 255) : IM_COL32(140, 145, 155, 255),
                          first.c_str());
            draw->PopClipRect();
        }
        // The selected button alone: its bindings (click one to remove it), Add and Clear.
        const auto drawSelected = [&](bool column)
        {
            ImGui::SeparatorText(input::actionLabel(selectedAction));
            {
                std::lock_guard<std::mutex> lock(mutex);
                std::vector<input::Binding> &list = profile.actions[selectedAction];
                if (list.empty())
                    ImGui::TextDisabled("Not set.");
                for (size_t i = 0; i < list.size(); ++i)
                {
                    ImGui::PushID(static_cast<int>(i));
                    if (i && !column)
                        ImGui::SameLine();
                    if (ImGui::Button(input::bindingLabel(list[i], boxStyle).c_str(), ImVec2(column ? -FLT_MIN : 0.0f, 0.0f)))
                    {
                        list.erase(list.begin() + static_cast<long>(i));
                        ImGui::PopID();
                        break;
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Click to remove");
                    ImGui::PopID();
                }
            }
            if (column)
                ImGui::Spacing();
            else
                ImGui::SameLine(0.0f, 20.0f * unit);
            if (bindingAction == selectedAction)
            {
                if (ImGui::Button("Cancel"))
                    bindingAction = -1;
                if (!column)
                    ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.4f, 1.0f));
                ImGui::TextWrapped("Press a key or gamepad button, push a stick or trigger, or use the mouse over the game.");
                ImGui::PopStyleColor();
            }
            else
            {
                if (ImGui::Button("Add"))
                    bindingAction = selectedAction; // the next input event (Panel::handleEvent)
                ImGui::SameLine();
                if (ImGui::Button("Clear"))
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    profile.actions[selectedAction].clear();
                }
            }
            if (column)
            {
                ImGui::Spacing();
                ImGui::TextDisabled("Click a box on the controller to set that button. Hover a box to see all its bindings.");
            }
        };
        if (beside)
        {
            ImGui::SetCursorScreenPos(ImVec2(origin.x + width + 24.0f * unit, origin.y));
            ImGui::BeginChild("selected", ImVec2(0.0f, height), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
            ImGui::PushTextWrapPos(0.0f);
            drawSelected(true);
            ImGui::PopTextWrapPos();
            ImGui::EndChild();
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

        if (!beside)
            drawSelected(false);

        ImGui::SeparatorText("Mouse");
        {
            std::lock_guard<std::mutex> lock(mutex);
            ImGui::SetNextItemWidth(200.0f * unit);
            ImGui::SliderFloat("Sensitivity", &config.mouse.sensitivity, 0.1f, 5.0f, "%.2f");
            ImGui::SameLine();
            ImGui::Checkbox("Invert Y", &config.mouse.invertY);
            ImGui::SameLine();
            ImGui::Checkbox("Capture the cursor while playing", &config.mouse.capture);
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
