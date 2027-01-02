// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The real-time window (bozo/app/window.h). Written for BozoEngine on SDL3 (the fork's window and present loop lived in
// a file that cannot move: phase4-inventory.md section 2.2).
#include "bozo/app/window.h"

#include "bozo/app/app.h"
#include "bozo/app/device_pad.h"
#include "bozo/app/frame_pacer.h"
#include "bozo/app/input_bindings.h"
#include "bozo/app/panel.h"
#include "reshade_bridge.h"
#include "bozo/app/png.h"
#include "bozo/app/profiler.h"
#include "bozo/app/refresh_clock.h"
#include "bozo/app/video_settings.h"
#include "bozo/render/gl.h"
#include "bozo/render/renderer.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace bozo::app
{
    // The settings window's Profiler tab (profiler_tab.cpp) and its reports' folder.
    void registerProfilerTab();
    std::string profilesFolder();

    namespace
    {
        struct GameThread
        {
            const Game *game = nullptr;
            int result = 0;
            std::atomic<bool> done{false};
        };

        bool normalPriority()
        {
            static const bool normal = [] { const char *v = std::getenv("PS2X_NORMAL_PRIORITY"); return v && *v == '1'; }();
            return normal;
        }

        int SDLCALL gameThreadMain(void *data)
        {
            auto *t = static_cast<GameThread *>(data);
            profiler::registerThread("game"); // (the Profiler tab's and PS2X_PROFILE's)
            // Above the PC's other programs (a browser's busy threads took the game's core: frames over their 16.7 ms
            // with Firefox at half the CPU, VP2S user 2026-12-03). The thread sleeps between frames, so the others keep
            // the rest. PS2X_NORMAL_PRIORITY=1: as before.
            if (!normalPriority())
                SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
            t->result = t->game->run();
            profiler::unregisterThread();
            t->done.store(true, std::memory_order_release);
            return t->result;
        }

        void *procAddress(const char *name) { return reinterpret_cast<void *>(SDL_GL_GetProcAddress(name)); }

        double seconds(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b)
        {
            return std::chrono::duration<double>(b - a).count();
        }

        // The PNGs written on a thread of their own: the window's thread only reads the pixels back (a burst of ten a
        // second, a sequence of consecutive presents, would otherwise hitch the presents).
        class CaptureWriter
        {
        public:
            CaptureWriter() : m_thread([this] { run(); }) {}
            void readOffscreen(bool offscreen) { m_offscreen = offscreen; }
            ~CaptureWriter()
            {
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_stop = true;
                }
                m_wake.notify_all();
                m_thread.join();
            }

            // The back buffer (pixels w x h) now, saved as path; `compressed`: through SDL_SavePNG (a player's
            // screenshot, F12; a save state's picture, scaled down to `maxWidth` when it is set), else the quick
            // uncompressed writer (captures, many a second).
            void capture(const std::string &path, int w, int h, bool compressed = false, int maxWidth = 0)
            {
                const render::gl::Api &g = render::gl::api();
                Job job;
                job.path = path;
                job.width = w;
                job.height = h;
                job.compressed = compressed;
                job.maxWidth = maxWidth;
                job.pixels.resize(static_cast<size_t>(w) * h * 4u);
                // From the back buffer, or from the offscreen picture the window presents into when nothing may depend
                // on the window being visible (WindowOptions::captureScene / hidden, PS2X_CAPTURE_SCENE=1).
                g.ReadBuffer(m_offscreen ? render::gl::GLenum(0x8CE0) /* GL_COLOR_ATTACHMENT0 */ : render::gl::kBack);
                g.PixelStorei(render::gl::kPackAlignment, 4);
                g.ReadPixels(0, 0, w, h, render::gl::kRgba, render::gl::kUnsignedByte, job.pixels.data());
                // The read complete before the writer thread gets (and frees) the pixels: with NVIDIA's threaded driver
                // (595.97) about half the runs of a Steambot capture failed in nvoglv64.dll a few frames after it
                // (0xC0000409, once 0xC0000005), as if the copy into the pixels were still going. With this Finish (or
                // a synchronous debug context) none of 22 did.
                g.Finish();
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_jobs.push_back(std::move(job));
                }
                m_wake.notify_one();
            }

        private:
            struct Job
            {
                std::string path;
                int width = 0, height = 0;
                bool compressed = false;
                int maxWidth = 0;
                std::vector<uint8_t> pixels; // bottom-up, as GL reads them
            };

            void run()
            {
                for (;;)
                {
                    Job job;
                    {
                        std::unique_lock<std::mutex> lock(m_mutex);
                        m_wake.wait(lock, [this] { return m_stop || !m_jobs.empty(); });
                        if (m_jobs.empty())
                            return; // stopping, everything written
                        job = std::move(m_jobs.front());
                        m_jobs.pop_front();
                    }
                    const size_t stride = static_cast<size_t>(job.width) * 4u;
                    std::vector<uint8_t> rows(job.pixels.size());
                    for (int y = 0; y < job.height; ++y) // bottom-up to top-down
                        std::copy_n(job.pixels.data() + static_cast<size_t>(job.height - 1 - y) * stride, stride,
                                    rows.data() + static_cast<size_t>(y) * stride);
                    bool ok = false;
                    if (job.compressed)
                    {
                        for (size_t i = 3; i < rows.size(); i += 4)
                            rows[i] = 0xFF; // the picture's alpha is the renderer's, not the player's
                        if (SDL_Surface *surface = SDL_CreateSurfaceFrom(job.width, job.height, SDL_PIXELFORMAT_RGBA32,
                                                                         rows.data(), static_cast<int>(stride)))
                        {
                            SDL_Surface *saved = surface;
                            if (job.maxWidth > 0 && job.width > job.maxWidth)
                                if (SDL_Surface *small = SDL_ScaleSurface(surface, job.maxWidth,
                                                                          std::max(1, job.height * job.maxWidth / job.width),
                                                                          SDL_SCALEMODE_LINEAR))
                                    saved = small;
                            ok = SDL_SavePNG(saved, job.path.c_str());
                            if (saved != surface)
                                SDL_DestroySurface(saved);
                            SDL_DestroySurface(surface);
                        }
                    }
                    else
                        ok = writePng(job.path, rows.data(), static_cast<uint32_t>(job.width), static_cast<uint32_t>(job.height));
                    std::fprintf(stderr, "[window] %s %s\n", ok ? "saved" : "could not save", job.path.c_str());
                }
            }

            std::mutex m_mutex;
            std::condition_variable m_wake;
            std::deque<Job> m_jobs;
            bool m_stop = false;
            bool m_offscreen = false; // captures read the offscreen picture (WindowOptions::captureScene)
            std::thread m_thread;
        };

        // A save state's picture is taken at the next present after its save was asked (F5, the Save states tab or
        // captureStatePicture).
        std::atomic<int> g_pictureSlot{-1};

        std::atomic<float> g_pictureCrop{0.0f}; // setPictureCrop
        std::atomic<float> g_pictureAspect{0.0f}; // setPictureAspect

        // F12's file: <user folder>/screenshots/screenshot_<date>_<time>.png (PS2X_SCREENSHOT_DIR another folder), a
        // number added when two fall in the same second.
        std::string screenshotPath()
        {
            std::filesystem::path dir;
            if (const char *env = std::getenv("PS2X_SCREENSHOT_DIR"); env && *env)
                dir = env;
            else
                dir = userDirectory().empty() ? std::filesystem::path("screenshots") : userDirectory() / "screenshots";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            const std::time_t now = std::time(nullptr);
            std::tm local{};
#if defined(_WIN32)
            localtime_s(&local, &now);
#else
            localtime_r(&now, &local);
#endif
            char stamp[32];
            std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &local);
            // The last name given counts as taken too: its file may not be written yet (the writer's thread).
            static std::filesystem::path s_last;
            std::filesystem::path path = dir / ("screenshot_" + std::string(stamp) + ".png");
            for (int n = 2; (path == s_last || std::filesystem::exists(path, ec)) && n < 100; ++n)
                path = dir / ("screenshot_" + std::string(stamp) + "_" + std::to_string(n) + ".png");
            s_last = path;
            return path.string();
        }

        std::vector<double> parseSeconds(const char *text)
        {
            std::vector<double> list;
            std::stringstream in(text ? text : "");
            for (std::string item; std::getline(in, item, ',');)
                if (!item.empty())
                    list.push_back(std::atof(item.c_str()));
            std::sort(list.begin(), list.end());
            return list;
        }

        std::string envString(const char *name)
        {
            const char *v = std::getenv(name);
            return v && *v ? std::string(v) : std::string();
        }
    }

    void setPictureCrop(float aspect) { g_pictureCrop.store(aspect > 0.0f ? aspect : 0.0f, std::memory_order_relaxed); }
    float pictureCrop() { return g_pictureCrop.load(std::memory_order_relaxed); }
    void setPictureAspect(float aspect) { g_pictureAspect.store(aspect > 0.0f ? aspect : 0.0f, std::memory_order_relaxed); }
    float pictureAspect() { return g_pictureAspect.load(std::memory_order_relaxed); }
    void captureStatePicture(int slot)
    {
        if (slot >= 0 && slot < kStateSlots)
            g_pictureSlot.store(slot, std::memory_order_relaxed);
    }

    int runWindow(const WindowOptions &options, const Game &game, DevicePad *pad)
    {
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
        {
            std::fprintf(stderr, "[window] SDL_Init: %s\n", SDL_GetError());
            return 3;
        }
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
        // With the video settings (video.ini) the window opens as a window at their size, then takes their mode.
        const bool videoSettings = options.videoSettings;
        const int openWidth = videoSettings ? video::edited().width : options.width;
        const int openHeight = videoSettings ? video::edited().height : options.height;
        SDL_Window *window = SDL_CreateWindow(options.title.c_str(), openWidth, openHeight,
                                              SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                                                  (options.hidden ? SDL_WINDOW_HIDDEN : 0) |
                                                  (!videoSettings && !options.hidden && options.fullscreen ? SDL_WINDOW_FULLSCREEN : 0));
        if (!window)
        {
            std::fprintf(stderr, "[window] SDL_CreateWindow: %s\n", SDL_GetError());
            SDL_Quit();
            return 3;
        }
        // ReShade's opengl32.dll, when installed, is loaded with the window; it makes its effect runtime with the context.
        attachReshade();
        SDL_GLContext context = SDL_GL_CreateContext(window);
        const char *missing = nullptr;
        if (!context || !SDL_GL_MakeCurrent(window, context) || !render::gl::load(&procAddress, &missing))
        {
            std::fprintf(stderr, "[window] OpenGL 3.3: %s\n", missing ? missing : SDL_GetError());
            detachReshade();
            if (context)
                SDL_GL_DestroyContext(context);
            SDL_DestroyWindow(window);
            SDL_Quit();
            return 3;
        }
        SDL_GL_SetSwapInterval(options.vsync ? 1 : 0);
        const render::gl::Api &g = render::gl::api();
        std::fprintf(stderr, "[window] OpenGL %s, %s (%s)\n", reinterpret_cast<const char *>(g.GetString(render::gl::kVersion)),
                     reinterpret_cast<const char *>(g.GetString(render::gl::kRenderer)),
                     reinterpret_cast<const char *>(g.GetString(render::gl::kVendor)));
        render::Renderer &renderer = render::Renderer::instance();
        if (videoSettings)
            video::applyAtStartup(window);
        else
        {
            renderer.setRenderScale(options.renderScale);
            // Without the player's video settings (a scripted run): PS2X_ANTI_ALIASING alone, off by default.
            int samples = 0;
            if (const char *aa = std::getenv("PS2X_ANTI_ALIASING"); aa && *aa)
                video::parseAntiAliasing(aa, samples);
            renderer.setAntiAliasing(samples);
        }
        if (options.onOpened)
            options.onOpened(window);
        Panel panel;
        if (options.panel)
            panel.init(window, context);
        // Paused (the Pause key), a save or load waits for the game's next safe point: the game runs two frames for it
        // and holds again (the state is the paused picture's next frame).
        const auto letStateThrough = []
        {
            if (FramePacer::userPause().load(std::memory_order_acquire))
                FramePacer::pauseSteps().fetch_add(2u, std::memory_order_acq_rel);
        };
        const auto saveState = [save = game.saveState, letStateThrough](int slot)
        {
            save(slot);
            g_pictureSlot.store(slot, std::memory_order_relaxed);
            letStateThrough();
        };
        const auto loadState = [load = game.loadState, letStateThrough](int slot)
        {
            load(slot);
            letStateThrough();
        };
        // The player's pause: the game holds at its frame end (FramePacer::userPause), the window keeps presenting its
        // last picture (F12 takes it as it is); F10 then advances one frame.
        const auto togglePause = []
        {
            const bool paused = !FramePacer::userPause().load(std::memory_order_acquire);
            FramePacer::pauseSteps().store(0u, std::memory_order_release);
            FramePacer::userPause().store(paused, std::memory_order_release);
            std::fprintf(stderr, "[window] %s\n", paused ? "paused" : "resumed");
            notify(paused ? "Paused (Pause: resume, F10: next frame)" : "Resumed");
        };
        const auto frameAdvance = []
        {
            if (FramePacer::userPause().load(std::memory_order_acquire))
                FramePacer::pauseSteps().fetch_add(1u, std::memory_order_acq_rel);
        };
        if (game.saveState && game.loadState)
            registerStateTab(saveState, loadState);
        registerProfilerTab();
        profiler::registerThread("window"); // (this thread: the draw lists, the present)
        if (!normalPriority())
            SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH); // the present on time too (gameThreadMain)

        GameThread thread;
        thread.game = &game;
        const SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_ENTRY_FUNCTION_POINTER, reinterpret_cast<void *>(&gameThreadMain));
        SDL_SetStringProperty(props, SDL_PROP_THREAD_CREATE_NAME_STRING, "game");
        SDL_SetNumberProperty(props, SDL_PROP_THREAD_CREATE_STACKSIZE_NUMBER, 256ll << 20);
        SDL_SetPointerProperty(props, SDL_PROP_THREAD_CREATE_USERDATA_POINTER, &thread);
        SDL_Thread *gameThread = SDL_CreateThreadWithProperties(props);
        SDL_DestroyProperties(props);
        if (!gameThread)
        {
            std::fprintf(stderr, "[window] the game's thread: %s\n", SDL_GetError());
            panel.shutdown();
            video::detach();
            renderer.releaseGpu();
            detachReshade();
            SDL_GL_DestroyContext(context);
            SDL_DestroyWindow(window);
            SDL_Quit();
            return 3;
        }

        // Captures. Where: --capture-dir, else PS2X_CAPTURE_WINDOW_DIR, else <user folder>/captures (the current folder
        // without one).
        // - --capture-frames: the game's picture at the first present after each of those game frames (frame_<n>.png),
        //   without the panel.
        // - F8 (and PS2X_CAPTURE_SEQUENCE_AT=<s>[,<s>...]): PS2X_CAPTURE_SEQUENCE consecutive presents (1 by default) as
        //   seq<k>_<i>.png in PS2X_CAPTURE_SEQUENCE_DIR (else the capture folder), with seq<k>.txt (each one's time and
        //   the game frame it shows); the window as it is shown, panel included.
        // - F9 (and PS2X_CAPTURE_BURST_AT=<s>[,<s>...]): a burst on / off, ten captures a second (burst_<ms>.png, ms
        //   since the window opened), panel included.
        // - PS2X_CAPTURE_DIR + PS2X_CAPTURE_INTERVAL=<s>: the game's picture every s seconds (interval_<ms>.png).
        std::string captureDir = options.captureDir.empty() ? envString("PS2X_CAPTURE_WINDOW_DIR") : options.captureDir;
        if (captureDir.empty())
            captureDir = userDirectory().empty() ? std::string(".") : (userDirectory() / "captures").string();
        std::string sequenceDir = envString("PS2X_CAPTURE_SEQUENCE_DIR");
        if (sequenceDir.empty())
            sequenceDir = captureDir;
        const std::string intervalDir = envString("PS2X_CAPTURE_DIR");
        const double interval = intervalDir.empty() ? 0.0 : std::max(0.1, std::atof(envString("PS2X_CAPTURE_INTERVAL").c_str()));
        const int sequenceLength = std::max(1, std::atoi(envString("PS2X_CAPTURE_SEQUENCE").c_str()));
        std::vector<double> sequenceAt = parseSeconds(std::getenv("PS2X_CAPTURE_SEQUENCE_AT"));
        size_t nextSequenceAt = 0;
        // PS2X_CAPTURE_BURST_AT=<s>[,<s>...]: F9 pressed at those seconds (unattended checks of the bursts).
        std::vector<double> burstAt = parseSeconds(std::getenv("PS2X_CAPTURE_BURST_AT"));
        size_t nextBurstAt = 0;
        // PS2X_SCREENSHOT_AT=<s>[,<s>...]: F12 pressed at those seconds.
        std::vector<double> screenshotAt = parseSeconds(std::getenv("PS2X_SCREENSHOT_AT"));
        size_t nextScreenshotAt = 0;
        // PS2X_STATE_SAVE_AT=<s>[,<s>...]: F5 pressed at those seconds (the selected slot, its picture).
        std::vector<double> stateSaveAt = parseSeconds(std::getenv("PS2X_STATE_SAVE_AT"));
        size_t nextStateSaveAt = 0;
        const auto ensureDir = [](const std::string &dir)
        {
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
        };
        if (!options.captureFrames.empty())
            ensureDir(captureDir);
        std::vector<uint64_t> captureFrames = options.captureFrames;
        std::sort(captureFrames.begin(), captureFrames.end());
        size_t nextCapture = 0;
        int sequences = 0, sequenceLeft = 0, sequenceIndex = 0;
        std::ofstream sequenceLog;
        bool burst = false;
        uint64_t burstPictures = 0; // this burst's
        // F9 and PS2X_CAPTURE_BURST_AT: the burst on / off, said in the log and over the game (a notice, and a line at the
        // top right while it runs: showCaptureBurst).
        const auto toggleBurst = [&]
        {
            burst = !burst;
            std::fprintf(stderr, "[window] capture burst %s (%s)\n", burst ? "on" : "off", captureDir.c_str());
            if (burst)
            {
                ensureDir(captureDir);
                burstPictures = 0;
                notify("Capture burst on: 10 pictures a second to " + captureDir + " (F9 stops)");
            }
            else
                notify("Capture burst off: " + std::to_string(burstPictures) + " pictures in " + captureDir);
            showCaptureBurst(burst, burstPictures);
        };
        bool screenshot = false; // F12: the next present's game picture
        CaptureWriter writer;
        // The window presents into an offscreen picture (then copied to the window when it is shown) when captures must
        // not depend on the window being visible: a hidden or covered window's back buffer reads back black.
        static const bool sceneByEnv = [] { const char *v = std::getenv("PS2X_CAPTURE_SCENE"); return v && *v == '1'; }();
        const bool offscreen = options.captureScene || options.hidden || sceneByEnv;
        writer.readOffscreen(offscreen);
        render::gl::GLuint offFbo = 0, offColour = 0, offDepth = 0;
        int offWidth = 0, offHeight = 0;
        bool quit = false;

        using Clock = std::chrono::steady_clock;
        const Clock::time_point start = Clock::now();
        Clock::time_point statsSince = start, lastFresh{}, lastBurst{}, lastInterval = start, ratesSince = start;
        uint64_t statsFrames = game.framesEnded(), presents = 0, fresh = 0, over = 0, intervals = 0;
        uint64_t ratesFrames = statsFrames, ratesPresents = 0, ratesFresh = 0;
        double intervalSum = 0.0, intervalMax = 0.0, ratesIntervalSum = 0.0;
        // The same intervals timed at the present (after the swap, and its glFinish when it waits for the refresh): when
        // each new picture went to the screen, not when the game finished it (the line's first figures).
        Clock::time_point lastShown{};
        uint64_t shownIntervals = 0, shownOver = 0;
        double shownSum = 0.0, shownMax = 0.0;
        // The whole run, from the first published frame: game frames over seconds.
        uint64_t runFirstFrames = 0;
        Clock::time_point runFirst{};
        uint64_t seen = 0;
        uint64_t lockstepFrames = 0; // lockstep: the frames ended at the last present
        int swapRate = 0; // the frame rate the swap interval was set for
        Clock::time_point nextPresent{};
        RefreshClock refreshes;
        if (options.vsync && !options.lockstep && !options.hidden)
            refreshes.start(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        // The cursor over the game hides after a second without moving (shown again by any motion or button, and while
        // the settings window is open). PS2X_KEEP_CURSOR=1 leaves it shown.
        static const bool keepCursor = [] { const char *v = std::getenv("PS2X_KEEP_CURSOR"); return v && *v == '1'; }();
        Clock::time_point cursorMoved = start;
        bool cursorHidden = false;
        Clock::time_point escapeAt{}; // the last Escape (Identity::escapeQuits: the second one closes)
        uint32_t windowActions = 0; // the window's actions held at the last pad update (input::windowActions)
        while (!quit)
        {
            SDL_Event event;
            while (SDL_PollEvent(&event))
            {
                if (event.type == SDL_EVENT_MOUSE_MOTION || event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                    event.type == SDL_EVENT_MOUSE_WHEEL)
                    cursorMoved = Clock::now();
                panel.handleEvent(event);
                if (videoSettings)
                    video::handleEvent(event);
                if (pad)
                    pad->handle(event);
                if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                    quit = true;
                else if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat)
                {
                    if (event.key.scancode == SDL_SCANCODE_F5 && game.saveState)
                        saveState(stateSlot());
                    else if (event.key.scancode == SDL_SCANCODE_F7 && game.loadState)
                        loadState(stateSlot());
                    else if (event.key.scancode == SDL_SCANCODE_PAUSE)
                        togglePause();
                    else if (event.key.scancode == SDL_SCANCODE_ESCAPE && identity().escapeQuits)
                    {
                        if (panel.settingsOpen())
                        {
                            if (!panel.holdsKeyboard()) // else a binding being chosen, or a field's
                                panel.toggleSettings();
                        }
                        else if (input::keyBound(SDL_SCANCODE_ESCAPE))
                            escapeAt = {}; // the game's (a pause menu opened and closed again is not a quit)
                        else if (escapeAt != Clock::time_point{} && Clock::now() - escapeAt < std::chrono::seconds(3))
                            quit = true;
                        else
                        {
                            escapeAt = Clock::now();
                            notify("Press Esc again to quit");
                        }
                    }
                    else if (event.key.scancode == SDL_SCANCODE_F10)
                        frameAdvance();
                    else if (event.key.scancode == SDL_SCANCODE_F6 && game.saveState)
                    {
                        setStateSlot(stateSlot() + ((event.key.mod & SDL_KMOD_SHIFT) ? -1 : 1));
                        notify(stateSlotSummary(stateSlot()));
                    }
                    else if (event.key.scancode == SDL_SCANCODE_F12)
                        screenshot = true;
                    else if (event.key.scancode == SDL_SCANCODE_F8 && sequenceLeft == 0)
                        sequenceLeft = -1; // starts at this present
                    else if (event.key.scancode == SDL_SCANCODE_F9)
                        toggleBurst();
                    else if (!videoSettings && (event.key.scancode == SDL_SCANCODE_F11 ||
                                                (event.key.scancode == SDL_SCANCODE_RETURN && (event.key.mod & SDL_KMOD_ALT))))
                        SDL_SetWindowFullscreen(window, !(SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN));
                }
            }
            if (videoSettings)
                video::frameUpdate();
            // PS2X_VIRTUAL_PAD=<s>:<button>[,...] (scripted checks of what a gamepad does to the window: its bindings, the
            // settings window's gamepad navigation): a virtual SDL gamepad, attached at the start, presses each button
            // (SDL's names: guide, a, b, dpdown, touchpad, ...; or input.ini's: MIDDLE, RIGHT_FACE_LEFT, ...) for 0.15 s
            // at that second from the start. A hidden window has no focus: with PS2X_INPUT_BACKGROUND=1 the devices are
            // read anyway. "key C" for a button: that key of the keyboard (SDL's name) instead, as an event.
            {
                struct Press
                {
                    double at;
                    SDL_GamepadButton button;
                    int stage; // 0 waiting, 1 down, 2 done
                    SDL_Scancode key = SDL_SCANCODE_UNKNOWN;
                };
                static std::vector<Press> s_presses;
                static SDL_Joystick *s_virtual = nullptr;
                static const bool s_wanted = [&]
                {
                    const char *text = std::getenv("PS2X_VIRTUAL_PAD");
                    for (std::string rest = text ? text : ""; !rest.empty();)
                    {
                        const size_t comma = rest.find(',');
                        const std::string step = rest.substr(0, comma);
                        rest = comma == std::string::npos ? std::string() : rest.substr(comma + 1);
                        const size_t colon = step.find(':');
                        const std::string name = colon == std::string::npos ? std::string() : step.substr(colon + 1);
                        SDL_GamepadButton button = name.empty() ? SDL_GAMEPAD_BUTTON_INVALID : SDL_GetGamepadButtonFromString(name.c_str());
                        if (name.rfind("key ", 0) == 0)
                        {
                            s_presses.push_back({std::atof(step.c_str()), button, 0, SDL_GetScancodeFromName(name.c_str() + 4)});
                            continue;
                        }
                        input::Binding binding; // or input.ini's name (RIGHT_FACE_LEFT, MIDDLE, ...)
                        if (button == SDL_GAMEPAD_BUTTON_INVALID && !name.empty() && input::parseBinding("pad:" + name, binding) &&
                            binding.source == input::Source::GamepadButton && binding.code < SDL_GAMEPAD_BUTTON_COUNT)
                            button = static_cast<SDL_GamepadButton>(binding.code);
                        if (button != SDL_GAMEPAD_BUTTON_INVALID)
                            s_presses.push_back({std::atof(step.c_str()), button, 0});
                        else
                            std::fprintf(stderr, "[window] PS2X_VIRTUAL_PAD: no button in '%s'\n", step.c_str());
                    }
                    if (s_presses.empty())
                        return false;
                    SDL_VirtualJoystickDesc desc;
                    SDL_INIT_INTERFACE(&desc);
                    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
                    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
                    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
                    desc.name = "Virtual gamepad (PS2X_VIRTUAL_PAD)";
                    // PS2X_VIRTUAL_PAD_TYPE=xbox, ps5 or switch: known as one of those.
                    if (const char *type = std::getenv("PS2X_VIRTUAL_PAD_TYPE"); type && *type)
                    {
                        const std::string kind = type;
                        desc.vendor_id = kind == "switch" ? 0x057E : kind == "ps5" ? 0x054C : 0x045E;
                        desc.product_id = kind == "switch" ? 0x2009 : kind == "ps5" ? 0x0CE6 : 0x02EA;
                    }
                    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
                    s_virtual = id ? SDL_OpenJoystick(id) : nullptr;
                    std::fprintf(stderr, "[window] virtual gamepad %s\n", s_virtual ? "attached" : SDL_GetError());
                    return s_virtual != nullptr;
                }();
                if (s_wanted)
                {
                    const double at = seconds(start, Clock::now());
                    for (Press &p : s_presses)
                        if (p.key != SDL_SCANCODE_UNKNOWN)
                        {
                            if (p.stage == 2 || at < p.at + (p.stage ? 0.15 : 0.0))
                                continue;
                            SDL_Event e{};
                            e.type = p.stage ? SDL_EVENT_KEY_UP : SDL_EVENT_KEY_DOWN;
                            e.key.windowID = SDL_GetWindowID(window);
                            e.key.scancode = p.key;
                            e.key.key = SDL_GetKeyFromScancode(p.key, SDL_KMOD_NONE, false);
                            e.key.down = p.stage == 0;
                            SDL_PushEvent(&e);
                            if (++p.stage == 1)
                                std::fprintf(stderr, "[window] virtual key: %s\n", SDL_GetScancodeName(p.key));
                        }
                        else if (p.stage == 0 && at >= p.at)
                        {
                            SDL_SetJoystickVirtualButton(s_virtual, p.button, true);
                            p.stage = 1;
                            std::fprintf(stderr, "[window] virtual gamepad: %s\n", SDL_GetGamepadStringForButton(p.button));
                        }
                        else if (p.stage == 1 && at >= p.at + 0.15)
                        {
                            SDL_SetJoystickVirtualButton(s_virtual, p.button, false);
                            p.stage = 2;
                        }
                }
            }
            if (!keepCursor && !options.hidden)
            {
                const bool hide = !panel.settingsOpen() && Clock::now() - cursorMoved > std::chrono::seconds(1) &&
                                  (SDL_GetWindowFlags(window) & SDL_WINDOW_MOUSE_FOCUS);
                if (hide != cursorHidden)
                {
                    // Dear ImGui's backend left alone with the cursor while it is hidden: it showed it again every frame,
                    // so that it never hid (on Windows as under Wine).
                    panel.setCursorHidden(hide);
                    hide ? SDL_HideCursor() : SDL_ShowCursor();
                    cursorHidden = hide;
                }
            }
            // The player's "Pause in the background": the game holds at its frame end while the window has no focus
            // (or is minimised); the window keeps presenting the last picture.
            {
                const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
                const bool away = !(flags & SDL_WINDOW_INPUT_FOCUS) || (flags & SDL_WINDOW_MINIMIZED);
                const bool hold = videoSettings && video::current().pauseInBackground && away && !quit;
                if (FramePacer::backgroundHold().exchange(hold, std::memory_order_acq_rel) != hold)
                    std::fprintf(stderr, "[window] %s\n", hold ? "in the background: the game holds" : "the game goes on");
            }
            // Fast forward: while a player's FastForward binding is held (input.ini fast_forward, the Controls tab; player
            // 1's ` key, left of 1, by default; the pad's last update: focused, not while the panel takes the keyboard),
            // the game runs at the player's speed (video::Settings::fastForward; FramePacer::speedPercent).
            // PS2X_FAST_FORWARD_AT=<from>-<to>[,...]: held between those seconds from the start (scripted checks).
            {
                static const std::vector<std::pair<double, double>> s_spans = []
                {
                    std::vector<std::pair<double, double>> spans;
                    const char *text = std::getenv("PS2X_FAST_FORWARD_AT");
                    for (std::string rest = text ? text : ""; !rest.empty();)
                    {
                        const size_t comma = rest.find(',');
                        double from = 0.0, to = 0.0;
                        if (std::sscanf(rest.substr(0, comma).c_str(), "%lf-%lf", &from, &to) == 2 && to > from)
                            spans.emplace_back(from, to);
                        rest = comma == std::string::npos ? std::string() : rest.substr(comma + 1);
                    }
                    return spans;
                }();
                bool held = (windowActions & (1u << (input::FastForward - input::kFirstWindowAction))) != 0;
                const double at = seconds(start, Clock::now());
                for (const auto &[from, to] : s_spans)
                    held = held || (at >= from && at < to);
                // Without the player's video settings (a scripted run): PS2X_FAST_FORWARD alone, 3x by default.
                static const int s_fallback = []
                {
                    int percent = 300;
                    if (const char *fast = std::getenv("PS2X_FAST_FORWARD"); fast && *fast)
                        video::parseFastForward(fast, percent);
                    return percent;
                }();
                const uint32_t speed = held ? static_cast<uint32_t>(videoSettings ? video::current().fastForward : s_fallback) : 100u;
                if (FramePacer::speedPercent().exchange(speed, std::memory_order_relaxed) != speed)
                    std::fprintf(stderr, "[window] fast forward %s\n", held ? video::fastForwardName(static_cast<int>(speed)).c_str() : "off");
            }
            if (pad)
            {
                pad->setHeld(panel.holdsKeyboard(), panel.holdsMouse(), panel.holdsGamepads());
                pad->update((SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0);
                // The window's actions bound like the pad's buttons (input.ini, the Controls tab): the settings window,
                // save and load a state at their press (F2, F5, F7's); fast forward while held (above, the next loop).
                const uint32_t now = pad->windowActions();
                const uint32_t pressed = now & ~windowActions;
                windowActions = now;
                const auto bit = [](int action) { return 1u << (action - input::kFirstWindowAction); };
                if (pressed & bit(input::SettingsWindow))
                    panel.toggleSettings();
                if ((pressed & bit(input::SaveState)) && game.saveState)
                    saveState(stateSlot());
                if ((pressed & bit(input::LoadState)) && game.loadState)
                    loadState(stateSlot());
                if (pressed & bit(input::Pause))
                    togglePause();
                if (pressed & bit(input::FrameAdvance))
                    frameAdvance();
            }
            if (thread.done.load(std::memory_order_acquire))
                break;

            // The frame rate (Renderer::setFrameRate, the Video settings): the game's, each frame the game publishes
            // shown once as it comes (waiting a 20th of a second at most: the window stays responsive,
            // and a movie's next picture, due in a 30th, is not held up behind the last one presented again); the monitor's,
            // presented at each vsync; n a second, presented on that schedule without vsync. Above the game's, the
            // renderer draws the frames between the game's (interpolation).
            // At the monitor's rate on a monitor at the game's own (within 1 %: 60 or 59.94 Hz for 60), each game frame
            // once on its refresh, as at the game's rate (Renderer::setMonitorAtGameRate). The refresh asked again now
            // and then: the window may move to another monitor.
            {
                static float refresh = 0.0f;
                static uint32_t asked = 0;
                if (asked++ % 120u == 0u)
                {
                    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
                    refresh = mode ? mode->refresh_rate : 0.0f;
                }
                const auto game = static_cast<float>(FramePacer::pacedRate().load(std::memory_order_relaxed));
                const bool atGame = renderer.frameRate() < 0 && game > 0.0f && refresh > 0.0f && std::fabs(refresh - game) < 0.01f * game;
                if (renderer.monitorAtGameRate() != atGame)
                {
                    renderer.setMonitorAtGameRate(atGame);
                    std::fprintf(stderr, "[window] frame rate monitor at %.2f Hz: %s\n", refresh,
                                 atGame ? "the game's own rate, each frame on its refresh" : "frames between the game's drawn");
                }
            }
            const int rate = renderer.interpolating() ? renderer.frameRate() : 0;
            if (rate != swapRate)
            {
                SDL_GL_SetSwapInterval(rate > 0 ? 0 : rate < 0 ? 1 : (options.vsync ? 1 : 0));
                swapRate = rate;
                nextPresent = Clock::now();
            }
            bool isFresh;
            if (rate == 0)
            {
                // The wait in short steps, the pad read again at each: read once a loop, its buttons were as old as the
                // wait (most of a frame) when the game took them.
                if (pad && !options.lockstep)
                {
                    const Clock::time_point until = Clock::now() + std::chrono::milliseconds(50);
                    while (!(isFresh = renderer.waitForFrame(seen, 0.001)) && Clock::now() < until &&
                           !thread.done.load(std::memory_order_acquire))
                        pad->poll((SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) != 0);
                }
                else
                    isFresh = renderer.waitForFrame(seen, 1.0 / 20.0);
                if (options.lockstep)
                {
                    if (!isFresh)
                        continue; // lockstep: no frame presented twice
                    // A frame publishes its picture before it counts as ended: the present waits for that end (a second
                    // at most), so its frame count (the captures' names) is the picture's own frame.
                    const auto limit = Clock::now() + std::chrono::seconds(1);
                    while (game.framesEnded() == lockstepFrames && Clock::now() < limit && !thread.done.load(std::memory_order_acquire))
                        std::this_thread::yield();
                    lockstepFrames = game.framesEnded();
                }
            }
            else
            {
                if (rate > 0)
                {
                    // Sleep most of the wait, then spin the last stretch (as the frame pacer); a late present starts the
                    // schedule again from now.
                    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / rate));
                    nextPresent += period;
                    Clock::time_point t = Clock::now();
                    if (t > nextPresent + period)
                        nextPresent = t;
                    if (nextPresent - t > std::chrono::milliseconds(2))
                        sleepUntil(nextPresent - std::chrono::milliseconds(1));
                    while (Clock::now() < nextPresent)
                        std::this_thread::yield();
                }
                const uint64_t publishes = renderer.publishes();
                isFresh = publishes != seen;
                seen = publishes;
            }
            const Clock::time_point now = Clock::now();
            if (isFresh)
            {
                ++fresh;
                ++ratesFresh;
                if (lastFresh != Clock::time_point{})
                {
                    const double between = seconds(lastFresh, now);
                    intervalSum += between;
                    ratesIntervalSum += between;
                    intervalMax = std::max(intervalMax, between);
                    over += between > 0.020 ? 1u : 0u;
                    ++intervals;
                }
                lastFresh = now;
                if (runFirst == Clock::time_point{})
                {
                    runFirst = now;
                    runFirstFrames = game.framesEnded();
                }
            }
            // The frames ended before this present: its picture is at least the last of them (a frame publishes its
            // picture before it counts as ended). The captures by frame use this count, read before the present.
            const uint64_t framesBefore = game.framesEnded();
            int pw = 0, ph = 0;
            SDL_GetWindowSizeInPixels(window, &pw, &ph);
            pw = std::max(pw, 1);
            ph = std::max(ph, 1);
            if (offscreen && (offFbo == 0 || offWidth != pw || offHeight != ph))
            {
                if (offFbo == 0)
                {
                    g.GenFramebuffers(1, &offFbo);
                    g.GenTextures(1, &offColour);
                    g.GenRenderbuffers(1, &offDepth);
                }
                g.BindTexture(render::gl::kTexture2D, offColour);
                g.TexImage2D(render::gl::kTexture2D, 0, static_cast<render::gl::GLint>(render::gl::kRgba8), pw, ph, 0, render::gl::kRgba,
                             render::gl::kUnsignedByte, nullptr);
                g.BindRenderbuffer(render::gl::kRenderbuffer, offDepth);
                g.RenderbufferStorage(render::gl::kRenderbuffer, render::gl::kDepth24Stencil8, pw, ph);
                g.BindFramebuffer(render::gl::kFramebuffer, offFbo);
                g.FramebufferTexture2D(render::gl::kFramebuffer, render::gl::kColorAttachment0, render::gl::kTexture2D, offColour, 0);
                g.FramebufferRenderbuffer(render::gl::kFramebuffer, render::gl::kDepthStencilAttachment, render::gl::kRenderbuffer, offDepth);
                offWidth = pw;
                offHeight = ph;
            }
            g.BindFramebuffer(render::gl::kFramebuffer, offscreen ? offFbo : 0);
            g.Viewport(0, 0, pw, ph);
            g.Disable(render::gl::kScissorTest);
            g.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            g.Clear(render::gl::kColorBufferBit | render::gl::kDepthBufferBit);
            // The picture letterboxed to its shape, at the exact (fractional) place and size, as the fork's window put it:
            // in a 640x448 window its 4:3 picture covers columns 21-618 (x 21.33, width 597.33), not 22-618 as a rounded
            // one did (milestone M5's pixel comparison).
            float rw = static_cast<float>(pw), rh = static_cast<float>(ph);
            const float crop = g_pictureCrop.load(std::memory_order_relaxed);
            const float wide = g_pictureAspect.load(std::memory_order_relaxed);
            const float aspect = wide > 0.0f ? wide : options.aspect; // the picture's shape now
            if (crop > 0.0f)
            {
                // The shape shown fitted into the window; the picture filling it in one direction, cut in the other,
                // the cut parts outside (black bars where the window is not that shape: a scissored clear after).
                float vw = rw, vh = rh;
                if (vw > vh * crop)
                    vw = vh * crop;
                else
                    vh = vw / crop;
                if (crop > aspect)
                    rw = vw, rh = vw / aspect;
                else
                    rh = vh, rw = vh * aspect;
                renderer.present((static_cast<float>(pw) - rw) * 0.5f, (static_cast<float>(ph) - rh) * 0.5f, rw, rh);
                const int x0 = static_cast<int>(std::lround((static_cast<float>(pw) - vw) * 0.5f));
                const int y0 = static_cast<int>(std::lround((static_cast<float>(ph) - vh) * 0.5f));
                const int x1 = static_cast<int>(std::lround((static_cast<float>(pw) + vw) * 0.5f));
                const int y1 = static_cast<int>(std::lround((static_cast<float>(ph) + vh) * 0.5f));
                g.BindFramebuffer(render::gl::kFramebuffer, offscreen ? offFbo : 0);
                g.Viewport(0, 0, pw, ph);
                g.Enable(render::gl::kScissorTest);
                g.ClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                const int bars[4][4] = {{0, 0, pw, y0}, {0, y1, pw, ph - y1}, {0, 0, x0, ph}, {x1, 0, pw - x1, ph}};
                for (const auto &b : bars)
                    if (b[2] > 0 && b[3] > 0)
                    {
                        g.Scissor(b[0], b[1], b[2], b[3]);
                        g.Clear(render::gl::kColorBufferBit);
                    }
                g.Disable(render::gl::kScissorTest);
            }
            else
            {
                if (rw > rh * aspect)
                    rw = rh * aspect;
                else
                    rh = rw / aspect;
                renderer.present((static_cast<float>(pw) - rw) * 0.5f, (static_cast<float>(ph) - rh) * 0.5f, rw, rh);
            }
            ++presents;
            ++ratesPresents;
            if (options.lockstep && options.onPresented) // (interpolating: reported too, so a holding host never stalls)
                options.onPresented(seen);

            const uint64_t frames = game.framesEnded();
            profiler::frames(frames, profilesFolder()); // PS2X_PROFILE=<from>:<to>[:<file>]
            const double elapsed = seconds(start, now);
            const unsigned long long ms = static_cast<unsigned long long>(elapsed * 1000.0);
            // The game's picture alone (before the panel).
            bool captureFrame = false;
            while (nextCapture < captureFrames.size() && framesBefore >= captureFrames[nextCapture])
            {
                captureFrame = true;
                ++nextCapture;
            }
            if (captureFrame)
            {
                char name[64];
                std::snprintf(name, sizeof(name), "frame_%06llu.png", static_cast<unsigned long long>(framesBefore));
                writer.capture(captureDir + "/" + name, pw, ph);
                if (options.onCaptured)
                    options.onCaptured(framesBefore);
            }
            while (nextScreenshotAt < screenshotAt.size() && elapsed >= screenshotAt[nextScreenshotAt])
            {
                ++nextScreenshotAt;
                screenshot = true;
            }
            while (nextStateSaveAt < stateSaveAt.size() && elapsed >= stateSaveAt[nextStateSaveAt])
            {
                ++nextStateSaveAt;
                if (game.saveState)
                    saveState(stateSlot());
            }
            if (const int slot = g_pictureSlot.exchange(-1, std::memory_order_relaxed); slot >= 0)
                writer.capture(stateSlotPicturePath(slot), pw, ph, true, 320);
            if (screenshot)
            {
                screenshot = false;
                const std::string path = screenshotPath();
                writer.capture(path, pw, ph, true);
                notify("Screenshot: " + std::filesystem::path(path).filename().string());
            }
            if (interval > 0.0 && seconds(lastInterval, now) >= interval)
            {
                lastInterval = now;
                ensureDir(intervalDir);
                char name[64];
                std::snprintf(name, sizeof(name), "interval_%08llu.png", ms);
                writer.capture(intervalDir + "/" + name, pw, ph);
            }

            // The overlay's rates, every half second.
            if (seconds(ratesSince, now) >= 0.5)
            {
                const double span = seconds(ratesSince, now);
                const uint64_t betweenCount = ratesFresh > 1 ? ratesFresh - 1 : 0;
                panel.setRates(static_cast<double>(frames - ratesFrames) / span, static_cast<double>(ratesPresents) / span,
                               betweenCount ? 1000.0 * ratesIntervalSum / static_cast<double>(ratesFresh) : 0.0);
                ratesSince = now;
                ratesFrames = frames;
                ratesPresents = ratesFresh = 0;
                ratesIntervalSum = 0.0;
            }
            panel.draw();

            // The window as shown (the panel included).
            while (nextSequenceAt < sequenceAt.size() && elapsed >= sequenceAt[nextSequenceAt])
            {
                ++nextSequenceAt;
                if (sequenceLeft == 0)
                    sequenceLeft = -1;
            }
            if (sequenceLeft != 0)
            {
                if (sequenceLeft < 0)
                {
                    sequenceLeft = sequenceLength;
                    sequenceIndex = 0;
                    ++sequences;
                    ensureDir(sequenceDir);
                    sequenceLog.close();
                    sequenceLog.open(sequenceDir + "/seq" + std::to_string(sequences) + ".txt", std::ios::trunc);
                }
                char name[64];
                std::snprintf(name, sizeof(name), "seq%d_%03d.png", sequences, sequenceIndex);
                writer.capture(sequenceDir + "/" + name, pw, ph);
                if (sequenceLog)
                {
                    sequenceLog << name << " t=" << elapsed << " s, game frame " << frames << (isFresh ? "" : " (held)");
                    // Interpolating: the two published frames drawn between and how far (1: the newer as it is).
                    if (renderer.interpolating())
                    {
                        const render::Renderer::PresentInfo info = renderer.lastPresent();
                        sequenceLog << ", drawn between frames " << info.from << " and " << info.to << " at " << info.alpha << " ("
                                    << info.interpolatedBatches << " of " << info.keyedBatches << " keyed batches, "
                                    << info.trackedInterpolated << " of " << info.trackedTriangles << " tracked triangles moved)";
                    }
                    sequenceLog << "\n";
                }
                ++sequenceIndex;
                if (--sequenceLeft == 0)
                    sequenceLog.close();
            }
            while (nextBurstAt < burstAt.size() && elapsed >= burstAt[nextBurstAt])
            {
                ++nextBurstAt;
                toggleBurst();
            }
            if (burst && seconds(lastBurst, now) >= 0.1)
            {
                // Ten a second on the burst's own schedule (a late present does not push the next one back).
                lastBurst = seconds(lastBurst, now) < 0.2 ? lastBurst + std::chrono::milliseconds(100) : now;
                char name[64];
                std::snprintf(name, sizeof(name), "burst_%08llu.png", ms);
                writer.capture(captureDir + "/" + name, pw, ph);
                showCaptureBurst(true, ++burstPictures);
            }
            if (offscreen)
            {
                // The offscreen picture to the window (shown or not), then the panel goes on top as usual.
                g.BindFramebuffer(render::gl::kReadFramebuffer, offFbo);
                g.BindFramebuffer(render::gl::kDrawFramebuffer, 0);
                g.BlitFramebuffer(0, 0, pw, ph, 0, 0, pw, ph, render::gl::kColorBufferBit, render::gl::GLenum(0x2600) /* GL_NEAREST */);
                g.BindFramebuffer(render::gl::kFramebuffer, 0);
            }
            // The frame's last commands to the GPU on their own, not with the swap (a GPU hang with NVIDIA's driver:
            // Renderer::present's flushes).
            if (render::presentFlushes())
                g.Flush();
            SDL_GL_SwapWindow(window);
            // On the monitor's vsync at the game's rate (no frames between, not lockstep, a shown window): the present
            // waited out (glFinish after the swap returns at the refresh it lands on), so the driver queues no frames
            // ahead of the display (each one a refresh's delay to the player's input: up to three with vsync), and its
            // time is the refresh's. Each counts for the frame pacer (FramePacer::displayPresents), with their period
            // once steady: the game's frames then end on the refreshes. PS2X_NO_SWAP_FINISH=1: the swap alone.
            {
                static const bool noFinish = [] { const char *v = std::getenv("PS2X_NO_SWAP_FINISH"); return v && *v == '1'; }();
                static Clock::time_point lastSwap{};
                static double periodUs = 0.0;
                static uint32_t steady = 0;
                static bool locked = false;
                if (rate == 0 && options.vsync && !options.lockstep && !options.hidden && !noFinish)
                {
                    g.Finish();
                    const Clock::time_point swapped = Clock::now();
                    const double us = lastSwap == Clock::time_point{} ? 0.0
                                      : std::chrono::duration<double, std::micro>(swapped - lastSwap).count();
                    lastSwap = swapped;
                    // The monitor's own refresh (asked again now and then: the window may move to another monitor).
                    static double monitorUs = 0.0;
                    static uint32_t asked = 0;
                    if (asked++ % 120u == 0u)
                    {
                        const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
                        monitorUs = mode && mode->refresh_rate >= 30.0f && mode->refresh_rate <= 360.0f ? 1e6 / mode->refresh_rate : 0.0;
                        if (monitorUs > 0.0 && (periodUs <= 0.0 || std::fabs(periodUs - monitorUs) > 0.02 * monitorUs))
                            periodUs = monitorUs;
                    }
                    FramePacer::refreshPeriodNs().store(static_cast<int64_t>(monitorUs * 1000.0), std::memory_order_relaxed);
                    if (monitorUs > 0.0)
                    {
                        // Steady: presents within a quarter refresh of a whole number of refreshes. A timer's jitter (a
                        // PC with a hypervisor running: its presents were rarely within 1.5 ms of the last period) or a
                        // late picture no longer starts the count again: the lock was lost and, on the pacer's own clock,
                        // the two 60 Hz drifted (a player saw 51-55 pictures a second at 60 game frames).
                        // The period is the monitor's own (refined from the presents, late ones pulled it up: 16.85 ms
                        // on a 60 Hz monitor, past the pacer's 1 % and so unused).
                        periodUs = monitorUs;
                        // A present one refresh after the last counts one; one held two to four refreshes takes four, so
                        // a game showing a picture every other refresh (a cutscene at 30 a second) loses the lock within
                        // a dozen presents: its presents are not the refreshes the pacer could end frames on (it waited
                        // up to two of them for the light frame). Anything else (a timestamp off by more than a quarter
                        // refresh: the thread woke late under load; a load's stall) leaves the count: it reset it once,
                        // and a field walk with a browser open lost the lock a third of the time, each loss a few
                        // seconds of pictures held twice (VP2S user, 2026-12-03). Locked from 30, kept down to 10.
                        const double k = std::round(us / periodUs);
                        if (k >= 1.0 && k <= 4.0 && std::fabs(us - k * periodUs) < 0.25 * periodUs)
                            steady = k == 1.0 ? std::min(steady + 1u, 60u) : steady > 4u ? steady - 4u : 0u;
                        locked = locked ? steady >= 10u : steady >= 30u;
                    }
                    // Without the monitor's rate: thirty refreshes in a row within 1.5 ms of the period so far (a
                    // skipped refresh, a load's wait, a stale picture's present start it again; the pacer goes back to
                    // its clock meanwhile).
                    else if (periodUs > 0.0 && std::fabs(us - periodUs) < 1500.0)
                    {
                        periodUs += (us - periodUs) * 0.05;
                        ++steady;
                    }
                    else
                    {
                        periodUs = us > 4000.0 && us < 50000.0 ? us : 0.0;
                        steady = 0;
                    }
                    if (monitorUs <= 0.0)
                        locked = steady >= 30u;
                    FramePacer::displayPeriodUs().store(locked ? static_cast<uint32_t>(periodUs + 0.5) : 0u,
                                                        std::memory_order_relaxed);
                    FramePacer::displayPresents().fetch_add(1u, std::memory_order_release);
                }
                else if (lastSwap != Clock::time_point{})
                {
                    lastSwap = {};
                    periodUs = 0.0;
                    steady = 0;
                    locked = false;
                    FramePacer::displayPeriodUs().store(0u, std::memory_order_relaxed);
                    FramePacer::refreshPeriodNs().store(0, std::memory_order_relaxed);
                }
            }
            // At most two presents in flight, whatever waited above: a fence after each swap, the one from the present
            // before last waited for (already passed after the glFinish above). Presents nothing waited for (a hidden
            // window: the tests; frames between, lockstep, no vsync) let the CPU run ahead of the GPU unbounded, and
            // with NVIDIA's threaded driver (595.97) a heavy scene then failed in nvoglv64.dll (0xC0000409, the display
            // driver reset with it): Steambot's Millimotive fight with the machine under the train, 1,700 to 2,100
            // draws a frame, 5 of 6 hidden runs from that state; with this wait none of 10 (the game's RAM unchanged).
            {
                static render::gl::GLsync inFlight[2] = {nullptr, nullptr};
                static unsigned next = 0;
                if (render::gl::GLsync &oldest = inFlight[next])
                {
                    g.ClientWaitSync(oldest, 0x00000001u /* GL_SYNC_FLUSH_COMMANDS_BIT */, 1000000000ull);
                    g.DeleteSync(oldest);
                    oldest = nullptr;
                }
                inFlight[next] = g.FenceSync(render::gl::kSyncGpuCommandsComplete, 0);
                next = (next + 1u) % 2u;
            }

            // A new picture's present: timed after the swap (and the glFinish above when it ran), so on the monitor's
            // vsync it is the refresh it went out on. The time between those is what the player saw; the line's first
            // figures time a picture when the game published it, so they move with each frame's work on the game
            // thread (a frame of 3 ms after one of 11: 8 ms "late" there, both shown on their refresh).
            if (isFresh)
            {
                const Clock::time_point shown = Clock::now();
                if (lastShown != Clock::time_point{})
                {
                    const double between = seconds(lastShown, shown);
                    shownSum += between;
                    shownMax = std::max(shownMax, between);
                    shownOver += between > 0.020 ? 1u : 0u;
                    ++shownIntervals;
                }
                lastShown = shown;
            }
            if (options.stats && seconds(statsSince, now) >= 2.0)
            {
                const double span = seconds(statsSince, now);
                std::fprintf(stderr,
                             "[window] t=%.1f s, game frame %llu: %.2f game frames/s, %.1f presents/s, %llu new pictures; time between "
                             "pictures %.2f ms avg, %.2f ms max, %llu over 20 ms as finished; %.2f ms avg, %.2f ms max, %llu over "
                             "20 ms as shown; display %.3f ms\n",
                             elapsed, static_cast<unsigned long long>(frames), (frames - statsFrames) / span, presents / span,
                             static_cast<unsigned long long>(fresh), intervals ? 1000.0 * intervalSum / intervals : 0.0,
                             1000.0 * intervalMax, static_cast<unsigned long long>(over),
                             shownIntervals ? 1000.0 * shownSum / shownIntervals : 0.0, 1000.0 * shownMax,
                             static_cast<unsigned long long>(shownOver),
                             FramePacer::displayPeriodUs().load(std::memory_order_relaxed) / 1000.0);
                statsSince = now;
                statsFrames = frames;
                presents = fresh = over = intervals = 0;
                intervalSum = intervalMax = 0.0;
                shownIntervals = shownOver = 0;
                shownSum = shownMax = 0.0;
            }
            if (options.quitAfterFrames && frames >= options.quitAfterFrames)
                quit = true;
        }
        if (runFirst != Clock::time_point{})
        {
            const double span = seconds(runFirst, Clock::now());
            const uint64_t frames = game.framesEnded() - runFirstFrames;
            std::fprintf(stderr, "[window] %llu game frames in %.2f s since the first picture: %.2f frames/s\n",
                         static_cast<unsigned long long>(frames), span, span > 0.0 ? frames / span : 0.0);
        }
        FramePacer::backgroundHold().store(false, std::memory_order_release); // a held game must reach its stop
        FramePacer::userPause().store(false, std::memory_order_release);
        FramePacer::speedPercent().store(100u, std::memory_order_relaxed);
        game.stop();
        int result = 0;
        SDL_WaitThread(gameThread, &result);
        profiler::stop();
        profiler::unregisterThread();
        panel.shutdown();
        video::detach();
        renderer.releaseGpu();
        detachReshade();
        SDL_GL_DestroyContext(context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return thread.result;
    }
}
