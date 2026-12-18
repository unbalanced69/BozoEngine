// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// libsd (the IOP's sound library) answered at its API on the native mixer (bozo/audio/mixer.h): the sound drivers a
// game runs on the IOP keep calling libsd, and each call acts on the mixer: a voice parameter, address or switch is
// that voice's playback state, an upload (sceSdVoiceTrans) a copy into the mixer's sound memory, done when the call
// returns. libsd's entries are a parameter, switch or address id | voice << 1 | core.
//
// The caller decodes libsd's calling convention (the export's arguments, its result in v0) and gives the IOP's side
// through LibsdHost. When the mixer is clocked, every call first brings it up to the IOP's cycle (Mixer::advanceTo),
// so what a driver sees changes only with the IOP's own time (docs/specs/libraries.md section 15.14).
//
// Moved from the team's own code on the PS2Recomp fork (PLAN.md section 7).
#pragma once

#include "bozo/audio/mixer.h"

#include <cstdint>
#include <unordered_map>

namespace bozo::audio
{
    // What libsd needs of the IOP.
    class LibsdHost
    {
    public:
        virtual ~LibsdHost() = default;
        // The IOP's clock now (its cycles: 36.864 MHz).
        virtual uint64_t iopCycle() = 0;
        // The IOP's RAM (2 MB): addresses are taken & 0x1FFFFFFF and wrap at its size.
        virtual uint8_t *iopRam() = 0;
        virtual uint32_t iopRamBytes() = 0;
        // Calls function(a0, a1) with gp as an interrupt handler, delay IOP cycles from the next point the IOP takes
        // queued interrupt calls.
        virtual void interruptCall(uint32_t function, uint32_t a0, uint32_t a1, uint32_t gp, uint32_t delay) = 0;
        // The same, after hardware work that takes `duration` IOP cycles (an SPU2 DMA the driver chains on). A host that
        // delivers completions at once (no transfer latency) still waits this long: drivers time their handshakes on it.
        virtual void interruptCallAfterWork(uint32_t function, uint32_t a0, uint32_t a1, uint32_t gp, uint32_t duration)
        {
            interruptCall(function, a0, a1, gp, duration);
        }
        // Writes to EE memory as a SIF DMA does: what a batch sends the EE (its functions 6 and 7). A host with no EE
        // side leaves it out.
        virtual void writeEe(uint32_t /*address*/, const uint8_t * /*data*/, uint32_t /*bytes*/) {}
    };

    class Libsd
    {
    public:
        // Sets the mixer's input-half callback (each half played: the channel's transfer end).
        Libsd(Mixer &mixer, LibsdHost &host);
        ~Libsd();
        Libsd(const Libsd &) = delete;
        Libsd &operator=(const Libsd &) = delete;

        // libsd's export numbers this class answers (2, 4 sceSdInit ... 28 sceSdGetTransIntrHandlerArgument, 30 sceSdStopTrans).
        static bool handles(uint32_t ordinal);
        // One export by its number: args are its arguments (a0-a3, then the stack's), gp the caller's; the result is
        // v0. False when the number is not one handles() takes.
        bool call(uint32_t ordinal, const uint32_t args[5], uint32_t gp, uint32_t &result);

        // The exports. call() and every one below that takes IOP memory or a channel bring the clocked mixer up to the
        // IOP's cycle first; the per-entry ones (setParam ... getCoreAttr, also a batch's entries) do not.
        void init();                                   // 4 sceSdInit
        void quit();                                   // 2 sceSdQuit
        void setParam(uint32_t entry, uint32_t value); // 5
        uint32_t getParam(uint32_t entry);             // 6
        void setSwitch(uint32_t entry, uint32_t value); // 7
        uint32_t getSwitch(uint32_t entry);             // 8
        void setAddr(uint32_t entry, uint32_t value);   // 9
        uint32_t getAddr(uint32_t entry);               // 10
        void setCoreAttr(uint32_t entry, uint32_t value); // 11
        uint32_t getCoreAttr(uint32_t entry);             // 12
        // 15, 16: batches of 8-byte entries {u16 function, u16 entry, u32 value} in IOP memory; results to returns.
        // Functions 6 and 7 send the EE a value, or the results so far (entry bytes of returns).
        uint32_t procBatch(uint32_t batch, uint32_t returns, uint32_t count);
        uint32_t procBatchEx(uint32_t batch, uint32_t returns, uint32_t count, uint32_t voices);
        // 17: mode 0 (or 3) writes, 1 reads, 2 stops; done when it returns, the channel's end signalled after.
        uint32_t voiceTrans(uint32_t channel, uint32_t mode, uint32_t iop, uint32_t sound, uint32_t size);
        uint32_t voiceTransStatus(uint32_t channel);   // 19: 1 (done)
        // 18: the sound data input of core channel from the driver's buffer in IOP memory (mode 0 from its start, 3
        // from start, | 0x10 loops; 2 stops and returns where it was; 1 not done). Each half played signals the
        // channel's end.
        uint32_t blockTrans(uint32_t channel, uint32_t mode, uint32_t iop, uint32_t size, uint32_t start);
        // 20: where the input plays now, | 1 << 24 in the 2nd half; while a signalled half is unread, the start of the
        // half that followed it (each signalled half answered once, in turn).
        uint32_t blockTransStatus(uint32_t channel);
        // sceSdBlockTransStatus as the SPU2's input DMA reports it: its transfer address, the start of the 1 KB block
        // after the one playing (off: the byte played next, as TMB's logs have it). Set by the port before execution.
        void setStatusBlockAhead(bool on) { m_statusBlockAhead = on; }
        uint32_t setTransCallback(uint32_t channel, uint32_t function, uint32_t gp);                       // 21
        uint32_t setTransIntrHandler(uint32_t channel, uint32_t function, uint32_t argument, uint32_t gp); // 26
        uint32_t setIrqCallback(uint32_t function);
        uint32_t setSpu2IntrHandler(uint32_t function, uint32_t argument, uint32_t gp);           // 27                                                        // 22
        uint32_t setEffectAttr(uint32_t core, uint32_t attr); // 23: attr {core, mode, depth L/R, delay, feedback}
        uint32_t getEffectAttr(uint32_t core, uint32_t attr); // 24
        uint32_t setEffectMode(uint32_t core, uint32_t attr);       // 32: the mode, its delay, feedback and depth 0
        uint32_t setEffectModeParams(uint32_t core, uint32_t attr); // 33: the current mode only: its depth; delay, feedback in modes 7, 8
        uint32_t clearEffectWorkArea(uint32_t core, uint32_t channel, uint32_t mode); // 25: returns once the area is clear
        uint32_t cleanEffectWorkArea(uint32_t core, uint32_t channel, uint32_t mode); // 31: its DMA channel's transfer end reports it
        uint32_t transIntrHandlerArgument(uint32_t channel);                         // 28
        uint32_t stopTrans(uint32_t channel);                                        // 30

        // 13, 14: libsd's equal-temperament conversions (pitch 0x1000 plays at the sample's rate; a note's fine part is
        // 1/128 semitone), the same integer results as the SDK's.
        static uint32_t note2Pitch(uint32_t centerNote, uint32_t centerFine, uint32_t note, uint32_t fine);
        static uint32_t pitch2Note(uint32_t centerNote, uint32_t centerFine, uint32_t pitch);

        // The transfer-end delay (IOP cycles) after a transfer or an input half.
        static constexpr uint32_t kTransferDelay = 2000u;
        // The SPU2 interrupt's handler runs this long (IOP cycles: 32 samples, 0.67 ms) after the IRQ address is
        // reached: the IOP's response and its driver's work before what it does lands. Harmonix's softFX points the IRQ
        // 8 samples before the end of the input half it then refills: run at once (the IOP's work takes no time here),
        // its transfer landed 2 samples before that half had played, its tail the next half's samples, a click at
        // every half; on the console its software mix of the half takes far longer than those 8 samples.
        static constexpr uint32_t kIrqResponse = 32u * 768u;
        // SPU2 DMA time per halfword (IOP cycles), as a clear of an effect work area takes: VP2's reverb change
        // (Csm export 8) clears core 0, then core 1, then releases its lock; the EE asks (Csi RPC 0x1c) about two
        // frames after the request whether it is still running and sends the request again when it is not, forever
        // if the clear takes no time. 16 is the value PS2Recomp settled on for the same handshake.
        static constexpr uint32_t kSpu2DmaCyclesPerHalfword = 16u;
        void serialize(state::Archive &a); // the settings and callbacks (audio_state.cpp)

    private:
        void walk(state::Archive &a, bool handler); // serialize, in one layout
        void sync();
        uint32_t batchOne(uint32_t function, uint32_t entry, uint32_t value, uint32_t returns);
        void sendEe(uint32_t ee, uint32_t iop, uint32_t bytes);
        void transferDone(uint32_t channel, uint32_t work = 0u); // work: hardware time before the end (IOP cycles)
        void inputHalf(uint32_t channel, uint32_t half);
        void spu2Interrupt(int core); // the mixer reached a core's IRQ address
        uint32_t blockPosition(uint32_t channel);

        uint32_t physical(uint32_t address);
        uint8_t r8(uint32_t address);
        uint16_t r16(uint32_t address);
        uint32_t r32(uint32_t address);
        void w8(uint32_t address, uint8_t value);
        void w16(uint32_t address, uint16_t value);
        void w32(uint32_t address, uint32_t value);

        Mixer &m_mixer;
        LibsdHost &m_host;
        bool m_statusBlockAhead = false;
        struct Callback
        {
            uint32_t function = 0, argument = 0, gp = 0;
        };
        struct State
        {
            std::unordered_map<uint32_t, uint32_t> params, switches, addresses, coreAttributes; // the rest, as set
            uint32_t transferAddress[2] = {};
            Callback transCallback[2], transHandler[2]; // per DMA channel
            uint32_t irqCallback = 0;
            Callback spu2Handler; // sceSdSetSpu2IntrHandler: handler(core bit, argument) at the SPU2's interrupt
            uint32_t blockBuffer[2] = {}, blockSize[2] = {}; // the block transfer playing as each core's input
            // The halves signalled and not yet read by sceSdBlockTransStatus (oldest first, at most two).
            uint32_t halves[2][2] = {}, halvesPending[2] = {};
            uint32_t effectEnd[2] = {0x1DFFFFu, 0x1FFFFFu}; // sceSdInit's effect end addresses
            struct Effect
            {
                uint32_t mode = 0, delay = 0, feedback = 0;
            } effect[2];
        } m_state;
    };
}
