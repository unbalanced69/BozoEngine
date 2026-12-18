// SPDX-License-Identifier: MIT
#pragma once
#include "bozo/audio/libsd.h"
#include "bozo/libs/libraries.h"
#include "bozo/native/compiled_irx.h"
#include <memory>
#include <functional>
#include <span>
#include <string>
#include <vector>
namespace bozo::native::irx
{
    struct Import
    {
        uint32_t address;
        std::string library;
        uint32_t ordinal;
    };
    struct Image
    {
        std::string name;
        uint64_t hash;
        uint32_t base, entry, gp;
        std::vector<uint8_t> bytes;
        std::vector<Import> imports, exports;
        bool nativeLibsd = false;
    };
    // Native host services for statically compiled sound libraries. Buffers and register values are ordinary
    // C++ state. Every executable target must have a linked function or a native SDK binding. There is no
    // instruction fetch/decode, CPU/device backend, firmware, interpreter or run-time code generation.
    class CompiledLibraries
    {
      public:
        explicit CompiledLibraries(libs::Libraries &libraries, uint32_t heapStart);
        ~CompiledLibraries();
        void addImage(Image image);
        // Replace a linked game routine with a per-host native algorithm.
        // Only entries belonging to an admitted image may be bound, before it starts.
        // Captured application state is owned by the caller and must outlive this host.
        void bindNative(uint32_t address, std::function<void(Env &)> function);
        // Deliver already completed native audio jobs at linked-call safe points.
        // Opt in before execution; existing ports retain their callback schedule.
        void useReadyAudioCompletions();
        // With ready completions, also deliver them when an import call returns, not only a linked function: a routine
        // that starts a libsd transfer and then polls its completion flag in a loop with no call in it sees the flag.
        // Opt in before execution (it implies useReadyAudioCompletions); ports without it keep their schedule.
        void useReadyAudioCompletionsAfterImports();
        // The work a root call (a module's start, a callback) may do before it counts as stuck: 1,000,000 by default. A
        // module whose start legitimately does more (EA's AUDIOPF clears its large buffers byte by byte) raises it.
        void setRootCallBudget(uint64_t budget);
        // Map linked frame listeners to actual native game-frame completions.
        // Opt in before execution; no display interrupt or frame period is generated.
        void useNativeFrameCallbacks();
        // Opt-in file I/O for compiled SDK disc callers. Reads copy actual ISO
        // bytes synchronously; sync queries owned work, and callbacks are native
        // notifications after the copy. No drive clock, registers or interrupts.
        void useNativeDiscFiles();
        // libsd's sceSdBlockTransStatus one 1 KB block ahead of the sample playing, as the SPU2's input DMA reports it
        // (audio::Libsd::setStatusBlockAhead). Opt in before execution; ports without it keep the byte played next.
        void useBlockTransStatusAhead();
        // The clock moves only with its own events (deadlines, timers, the EE's time), not with the work compiled code
        // does: a timer handler's work no longer delays its next period (an IOP timer's period is its compare value,
        // whatever its handler does), and native code written for a compiled routine meets the same times. Opt in
        // before execution.
        void useWorkFreeClock();
        void notifyFrameCompleted();
        // Submit a copied user message to a registered linked native command handler.
        // No system command, transport packet processor or interrupt is executed.
        uint32_t submitCommand(uint32_t command,std::span<const uint8_t> data);
        // With arguments the module's start gets argc and argv as modload gives them: argv[0] is its name.
        int32_t startImage(const std::string &name, std::span<const std::string> arguments = {});
        void reset();
        audio::Mixer *advanceTo(uint64_t eeCycle);
        // A driver that asks the EE for the next part of its sound stream (a user command) and plays it a few
        // milliseconds later needs the answer before it plays on, as on the console where both processors run at
        // once. Brought up to the EE clock in batches (a frame, a part of one), the IOP played on without it: Kung Fu
        // Fighting's SNDDRV refills a 1024-sample ring a 512-sample half at a time from one staging buffer the game
        // fills on each request, and played 28 % of its halves from the stale buffer again (crackle). With a limit, an
        // advance stops at each command the IOP sends the EE, and the IOP waits (advanceTo does nothing) until the EE
        // sends it something (a transfer or a command) or its clock has gone `maxEeCycles` past: then it catches up.
        // 0 (the default): off.
        void setAwaitEeAnswers(uint64_t maxEeCycles);
        void writeBuffer(uint32_t address, const uint8_t *data, uint32_t bytes);
        uint32_t allocateBuffer(uint32_t bytes);
        bool freeBuffer(uint32_t address);
        // A transient view into one live native allocation, never an image,
        // stack, opaque module handle, device address or freed block.
        std::span<uint8_t> allocatedBuffer(uint32_t address,uint32_t bytes);
        uint64_t nativeCalls() const;
        // Save states (bozo/state.h): the IOP's memory, tasks, kernel objects, sound mixer and libsd, at the EE
        // dispatcher's safe point (no native task running). The images and bindings are set up again by the port.
        std::string unsaveable() const;
        void serialize(state::Archive &a);

      private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
    };
} // namespace bozo::native::irx
