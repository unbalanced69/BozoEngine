// The free host (phase 4, milestone M0): the game on BozoEngine with no call log. Every out-call is answered by
// BozoEngine itself: the kernel calls by the dispatcher, the library calls by the native libraries (bound by the
// ELF's symbol names), the port's overrides natively (bozo/port.h), the VU0 microprograms and the hardware registers by
// their native models. Time is BozoEngine's own (free mode, kernel.md section 4): the vblank's events happen when the
// EE clock reaches them. Headless, the renderer records what it is given (bozo/render/renderer.h); in real time (a
// window: bozo/app/window.h), the port's frames are held to their rate on the host's clock and presented.
#pragma once

#include "bozo/ee/dispatcher.h"
#include "bozo/host/host_clock.h"
#include "bozo/libs/libraries.h"
#include "bozo/port.h"
#include "bozo/reference.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace bozo::host
{
    struct FreeOptions
    {
        std::string elf;     // the game's executable (its symbols bind the libraries)
        std::string symbolMap; // names for an executable without symbols (docs/specs/symbol-map.md), empty: none
        std::string iso;     // the disc image (the CD library reads it; 989SND's banks)
        uint32_t frames = 0; // stop after this many game frames (0: never)
        std::string padScript; // a frame-keyed pad script for player 1 (libraries.md section 6), empty: no input
        std::array<std::string, 3> playerScripts; // players 2-4's scripts (with a multitap: 3 and 4), empty: none
        std::string cardDir;   // the memory cards' folder (empty: fresh formatted cards in memory)
        std::string out;       // a PS2XREF1 record of the run (empty: none)
        bool quiet = false;
        bool printGameOutput = false; // the game's printf
        bool profileIo = false; // count remaining device reads/writes by guest function and address
        uint32_t stallFields = 600;   // end the run when no game frame ended for this many fields of EE time (0: never)
        // The game on the host's clock (a window): port::Host::realTime() true, deterministic() false (the port holds
        // its frames to their rate: FramePacer). Off: as fast as the host makes frames, nothing host-timed.
        bool realTime = false;
        // With realTime: the game shown and heard at its rate, but nothing in it following the host's clock (no host-timed
        // timers, no charge for lag: hostTimeClock is off, no sound made at a stall the host noticed), so two machines given
        // the same input run the same game (a port's online play). A host slower than the game slows the game.
        bool lockstep = false;
        // The sound: 989SND's engine and its mixer brought up to each frame's end on the EE clock (libraries.md 15.13c,
        // free mode), the frame's samples to onAudio and to the record's sound field. Off: the mixer runs only as the
        // driver's commands bring it up (nothing is output).
        bool sound = true;
        // While no game frame ends (a game busy-waiting for its sound library before its first frame: The Third Age
        // waits for EA's driver to answer a command), the watchdog brings the libraries' engine up to the EE clock, a
        // few times a field. Off: only at frame ends (and, in real time with an output, at the sound watcher's stalls).
        bool advanceLibrariesWhileStalled = false;
        // Within a frame too: the watchdog brings the libraries' engine up to the EE clock every 1/N field (0: off, only
        // at frame ends). With CompiledLibraries::setAwaitEeAnswers, an IOP that stopped for the EE's answer goes on
        // within the frame rather than at its end (Kung Fu Fighting: eight a field).
        uint32_t advanceLibrariesPerField = 0;
        // Real time only: when the EE clock lags the host's time over the frames (host_clock.h), a frame end charges
        // the lag. The libraries' engine runs on the EE clock, so a game running below
        // its rate (a heavy scene at 54 frames a second) otherwise made sound for only that share of real time: the
        // output queue drained and crackled. With it, the sound keeps real time whatever the frame rate, as a console's
        // sound processor does. Off: the EE clock advances only by the game's own work and waits.
        bool hostTimeClock = false;
        // The lag is charged also at a frame end inside a nested call: for a game whose frames end in its vblank handler
        // (Bully). Never charged there, a scene at 30 frames a second made half its sound. Off: only at a thread's own
        // level, as a movie player that ends frames from a callback expects its clock left alone.
        bool hostTimeClockNested = false;
        // Optional native game-frame duration. Ports with host-paced frames can charge their logical
        // clock here instead of running a console timer/device loop. Zero keeps explicit port accounting.
        uint64_t framePeriodCycles = 0;
        // Save states (bozo/state.h): load one before the first frame; save one when `saveStateFrame` frames have
        // ended. `gameTag` names the game in the files (a state loads only into the game that wrote it).
        std::string loadState;
        uint32_t loadStateFrame = 0; // load it when this many frames have ended instead (0: before the first frame)
        std::string saveState;
        uint32_t saveStateFrame = 0;
        std::string gameTag = "game";
    };

    inline constexpr uint32_t kCop0ConditionSite = 0xFFFFFFFFu;

    struct FreeStats
    {
        uint64_t libraryCalls = 0, kernelCalls = 0, overrideCalls = 0, vu0Calls = 0, ioAccesses = 0, ioUnknown = 0;
        uint64_t frames = 0;
        std::map<std::string, uint64_t> unanswered; // calls with no native answer (by name), which end the run
        // The native library calls by function (its libs::Function name, a static string), as libraryCalls counts them.
        std::unordered_map<const char *, uint64_t> libraryByName;
        // (guest PC, device address) -> {reads, writes}; populated only when profileIo is enabled. BC0F and BC0T count as
        // reads of kCop0ConditionSite.
        std::map<std::pair<uint32_t, uint32_t>, std::array<uint64_t, 2>> ioSites;
    };

    class FreeHost final : public ee::Host, public ee::KernelObserver, public port::Host
    {
    public:
        explicit FreeHost(const FreeOptions &options);
        ~FreeHost();

        // Loads the ELF into guest memory and binds every external of the generated code (`externals`) by the ELF's
        // symbol at its address: a kernel call, a port override (`registry`), a native library function. False with
        // `error` when the ELF cannot be read.
        bool setUp(ee::Dispatcher &d, const BozoExternalEntry *externals, size_t count, const port::Registry *registry,
                   std::string &error);
        // Runs until the frame limit, a fault or the end of every thread. Returns the frames ended.
        uint64_t run();

        const FreeStats &stats() const { return stats_; }
        // Called at each game frame's end (after the frame's record), with the frame's number from 0 and the context
        // the frame ended in (its ra: who waited for the frame's end).
        std::function<void(uint64_t frame, const R5900Context *ctx)> onFrame;
        // Any thread: the game's speed on the host's clock (1: its own), from a port that holds its frames to a monitor's
        // refreshes a hair off it: hostTimeClock counts the host's time at that speed, or took the difference for a lag.
        void setHostTimeScale(double scale) { hostTimeScale_.store(scale, std::memory_order_relaxed); }
        // Called at each game frame's end (before onFrame) with the stereo 16-bit 48 kHz samples the mixer made since the
        // last one (FreeOptions::sound), on the game's thread.
        std::function<void(uint64_t frame, const int16_t *samples, size_t count)> onAudio;
        // The ELF function holding `pc` (its symbol, "?" if none), and a symbol's address (0 if none).
        std::string functionAt(uint32_t pc) const;
        uint32_t symbol(const std::string &name) const;
        // Out-calls per port override address.
        const std::map<uint32_t, uint64_t> &overrideCalls() const { return perOverride_; }
        std::string endReason() const { return endReason_; }
        // Any thread: the run ends at the next game frame's end (or the watchdog's next look).
        void requestStop() { stopRequested_.store(true, std::memory_order_relaxed); }
        // Any thread: the game frames ended so far.
        uint64_t framesEnded() const { return framesEnded_.load(std::memory_order_relaxed); }
        libs::Libraries &libraries() override { return libs_; }

        // ---- Save states (bozo/state.h) ----
        // Asked from any thread (a hotkey); done at the dispatcher's next safe point. A save waits there until the
        // state can be saved (a movie, IOP code running); a load that fails puts the state back as it was.
        void requestSave(const std::string &path);
        void requestLoad(const std::string &path);
        state::Sections *stateSections() override { return &sections_; }
        // What became of each request (default: printed to stderr).
        std::function<void(bool ok, const std::string &message)> onStateMessage;

        // ee::Host
        void libraryCall(ee::Dispatcher &, R5900Context *ctx, uint32_t target) override;
        // A SIF command handler being stacked gets its packet (libs::placeEeCommand).
        void invoked(ee::Dispatcher &, const ee::Thread &, const ee::Frame &frame, bool) override;
        void vu0Microprogram(ee::Dispatcher &, R5900Context *ctx, uint32_t address) override;
        void ioRead(ee::Dispatcher &, R5900Context *ctx, uint32_t address, uint32_t size, uint64_t value[2]) override;
        void ioWrite(ee::Dispatcher &, R5900Context *ctx, uint32_t address, uint32_t size, const uint64_t value[2]) override;
        bool cop0Condition(ee::Dispatcher &, R5900Context *) override;
        void waitCompleted(ee::Dispatcher &, ee::Thread &t) override;
        void handlerCompleted(ee::Dispatcher &, ee::Thread &t, const ee::Frame &f) override;
        void fault(ee::Dispatcher &, R5900Context *, const std::string &what) override;
        void idle(ee::Dispatcher &, uint64_t from, uint64_t to) override;
        void resuming(ee::Dispatcher &, ee::Thread &, ee::Frame &f, uint32_t) override { watchdog(&f.ctx); }
        void kernelCallBegin(ee::Dispatcher &, R5900Context *ctx, uint32_t target, uint32_t kind) override;
        void kernelCallEnd(ee::Dispatcher &, R5900Context *, uint32_t target, bool) override;
        bool librarySyscall(ee::Dispatcher &, R5900Context *ctx, const char *name) override;

        // ee::KernelObserver
        bool dmacStatusSet(uint32_t cause) override;

        // port::Host
        void frameEnd(Runtime *rt, R5900Context *ctx) override;
        bool callLibrary(Runtime *rt, R5900Context *ctx, uint32_t address) override;
        bool deterministic() const override { return !opt_.realTime || opt_.lockstep; }
        bool realTime() const override { return opt_.realTime; }
        bool nativeGraphics() const override { return instructionHandler_ != nullptr; }
        bool nativeInstruction(uint8_t *ram, R5900Context *ctx, Runtime *rt, uint32_t pc) override
        {
            return instructionHandler_ && instructionHandler_(ram, ctx, rt, pc);
        }

    private:
        port::InstructionHandler instructionHandler_ = nullptr;
        bool transfersAlwaysDone_ = false;
        std::vector<BozoFunctionEntry> vu0Programs_;
        // The port's VU0 programs by pair (VCALLMS targets in the 16 KB a micro memory can hold), found without a search:
        // a game can call thousands a frame.
        static constexpr uint32_t kVu0TableBytes = 0x4000u;
        std::vector<RecompiledFunction> vu0ByPair_;
        uint8_t *vu0Code_ = nullptr; // port::Registry::vu0CodeMemory
        void runOverride(R5900Context *ctx, uint32_t target, port::Function fn);
        // Ends the run when no frame ended for opt_.stallFields fields (a wait that never ends), saying where.
        void watchdog(R5900Context *ctx);
        std::atomic<double> hostTimeScale_{1.0};
        uint64_t lastFrameCycle_ = 0;
        int64_t lastHostClockNs_ = 0; // hostTimeClock: the previous frame end, host time
        HostClockLag hostClockLag_;   // hostTimeClock: the EE clock's lag behind it
        uint64_t lastStallAdvance_ = 0; // advanceLibrariesWhileStalled: the EE cycle of the last advance
        void endFrame(R5900Context *ctx);
        void frameSound(uint64_t &hash, uint32_t &count);
        // Real time: the n samples in audio_ held to the host's time since the last output (the budget below), the
        // newest kept; returns how many are given.
        size_t holdToHostTime(size_t n);
        std::vector<int16_t> audio_;
        std::vector<int16_t> squeezed_; // holdToHostTime's resampled frame
        // A field's sound at the mixer's 48 kHz (60 fields a second), and the samples skipped after EE clock leaps in
        // real time (frameSound).
        static constexpr size_t kFieldFrames = 800;
        uint64_t leapFrames_ = 0;
        int64_t lastSoundNs_ = 0;
        double soundBudget_ = 0.0;
        // Real time with sound (libraries.md 15.13e): when no frame has ended for a while (a load, a stall), the sound
        // is still made, on the game's thread between two out-calls (never inside a command): a watcher thread only
        // raises soundDue_, the watchdog's next look brings the engine up to the host's clock and hands the samples to
        // onAudio. The next frame's end takes them as made (the engine's clock only moves forward).
        void stallSound(const R5900Context *ctx);
        void startSoundWatcher();
        void stopSoundWatcher();
        std::atomic<bool> soundDue_{false};
        std::atomic<int64_t> frameEndNs_{0};
        std::atomic<bool> watcherStop_{false};
        std::thread watcher_;

        FreeOptions opt_;
        ee::Dispatcher *d_ = nullptr;
        libs::Libraries libs_;
        // Looked up at every out-call (a few thousand a frame in a match): hashed.
        std::unordered_map<uint32_t, port::Function> portAt_;
        std::unordered_map<uint32_t, const libs::Function *> nativeAt_;
        std::unordered_set<uint32_t> flushCacheAt_; // the kernel's FlushCache entries (kernelCallEnd)
        bool flushCacheSyscall_ = false;            // the syscall being answered is FlushCache's
        std::map<uint32_t, std::string> names_;
        std::map<uint32_t, uint64_t> perOverride_;
        uint32_t insideDepth_ = 0;
        FreeStats stats_;
        reference::Writer writer_;
        bool writing_ = false;
        std::string endReason_;
        libs::ScriptInput padScript_;
        state::Sections sections_;
        std::mutex stateMutex_;
        std::string saveTo_, loadFrom_;
        std::string saveWaiting_; // why the pending save waits (reported once)
        void atSafePoint();
        std::string unsaveable();
        void serializeAll(state::Archive &a);
        std::atomic<bool> stopRequested_{false};
        std::atomic<uint64_t> framesEnded_{0};
    };
}
