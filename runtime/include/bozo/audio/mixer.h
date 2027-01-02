// SPDX-License-Identifier: MIT
// Copyright (c) 2026 The Bozos (boubou666 and Arzaroth). MIT licence (see LICENSE at the repository root).
//
// The native sound mixer: the game's sample banks (PS2 ADPCM, as its drivers upload them) played by 48 voices (two
// groups of 24, as libsd addresses them) with their pitch, ADSR envelope and volume, mixed at 48 kHz. There is no sound
// chip here: no registers, no DMA, no interrupts, no chip timing. What a driver sets is a voice's playback state, what
// it reads back (a voice's envelope, which voices reached their end) is that state as it plays. Its behaviour, as
// drivers observe it, is docs/specs/libraries.md section 15.14.
//
// Reverb: each group's effect send through libsd's reverb presets (room ... pipe, echo and delay with their delay
// time and feedback), the reverb's delay lines in sound memory below the effect end address as the drivers place
// them, at 24 kHz, mixed back at the group's effect volume.
//
// The sound data input: a driver's PCM stream (sceSdBlockTrans) played from its buffer in IOP memory, 16-bit stereo at
// 48 kHz in blocks of 256 left samples then 256 right, looping or once, with a signal at each half for the driver to
// refill the other. Each group's mix (MMIX) routes the voices, the input and (group 1) group 0's output to the output
// and the reverb.
//
// Not done: noise, pitch modulation.
//
// Moved from the team's own code on the PS2Recomp fork (PLAN.md section 7).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace bozo::state
{
    class Archive;
}

namespace bozo::audio
{
    class PortStream;

    class Mixer
    {
    public:
        static constexpr uint32_t kSoundMemory = 2u * 1024u * 1024u; // bytes
        static constexpr uint32_t kSampleRate = 48000u;
        static constexpr uint32_t kIopCyclesPerSample = 768u; // 36.864 MHz / 48 kHz
        static constexpr int kGroups = 2, kVoices = 24;
        static constexpr size_t kQueueFrames = 16384u; // 0.34 s: also the most one advanceTo mixes

        Mixer() { m_groups[1].mix = 0xFFCu; } // sceSdInit's mixes: group 1 also takes group 0's output (dry)

        // Every voice, group setting and the input back to sceSdInit's state (sound memory and the clock are kept).
        void reset();
        // The drivers' uploads: bytes into sound memory at address (wrapping at 2 MB).
        void write(uint32_t address, const uint8_t *data, uint32_t bytes);
        void read(uint32_t address, uint8_t *data, uint32_t bytes) const;

        // A voice's playback settings, as libsd's voice parameters give them (volume: fixed when bit 15 is clear,
        // value << 1 the level; pitch: 0x1000 plays a sample per 48 kHz output sample; ADSR: the PS2's two words).
        void setVolume(int group, int voice, int side, uint16_t value);
        void setPitch(int group, int voice, uint16_t pitch);
        void setAdsr(int group, int voice, int word, uint16_t value);
        void setStart(int group, int voice, uint32_t address);
        void setLoop(int group, int voice, uint32_t address);
        uint16_t volume(int group, int voice, int side) const;
        // The voice's current volume on a side, 0..0x7FFF: its setting, or where its sweep has brought it (bit 15).
        uint16_t currentVolume(int group, int voice, int side) const;
        uint16_t pitch(int group, int voice) const;
        uint16_t adsr(int group, int voice, int word) const;
        uint16_t envelope(int group, int voice) const; // ENVX: the envelope's level now (0..0x7FFF)
        uint32_t start(int group, int voice) const;
        uint32_t loop(int group, int voice) const;
        uint32_t position(int group, int voice) const; // NAX: the block playing now

        // Key on / off (masks of the group's 24 voices); ended (ENDX): voices that passed a block with the end flag
        // since their key on (the drivers poll it to free voices).
        void keyOn(int group, uint32_t mask);
        void keyOff(int group, uint32_t mask);
        uint32_t ended(int group) const;
        void clearEnded(int group, uint32_t mask);
        // Which voices go to the output (left / right) and to the effect send.
        void setDryMask(int group, int side, uint32_t mask);
        void setWetMask(int group, int side, uint32_t mask);
        uint32_t dryMask(int group, int side) const;
        uint32_t wetMask(int group, int side) const;
        // A group's master and effect volumes (the volume encoding above).
        void setMasterVolume(int group, int side, uint16_t value);
        void setEffectVolume(int group, int side, uint16_t value);
        uint16_t masterVolume(int group, int side) const;
        uint16_t effectVolume(int group, int side) const;

        // A group's reverb: mode 0 (off) .. 9 (pipe) as libsd numbers them; delay and feedback (0..127) for the echo
        // and delay modes; end, the effect area's last byte in sound memory (the area is the mode's size below it).
        void setEffect(int group, int mode, uint32_t delay, uint32_t feedback, uint32_t end);
        void setEffectEnable(int group, bool enable);
        // Zeroes the area mode's reverb uses below end.
        void clearEffectArea(int mode, uint32_t end);
        static uint32_t effectAreaBytes(int mode);
        // The reverb from its 32 registers instead of a mode (the PS1's SPU, psx-spx "SPU Reverb Registers"): index 0
        // dAPF1 .. 31 vRIN, in the presets' order; its work area from start to end (bytes), the delay lines wrapping
        // inside it, the current position back at its start (as the PS1's mBASE register sets it).
        void setReverbRegister(int group, int index, uint16_t value);
        void setReverbArea(int group, uint32_t start, uint32_t end);
        // The effect return's volume as a plain signed level, no sweep (the PS1's vLOUT / vROUT).
        void setEffectLevel(int group, int side, int16_t level);

        // How voices are resampled between their samples, for every mixer: 4-point Catmull-Rom (the default: nearly flat
        // up to the top) or the SPU2's own 4-point Gaussian table (setGaussianInterpolation(true): the highs rolled off
        // as the console's, e.g. -2.5 dB at 8-12 kHz and -4 dB at 12-16 kHz in Shinobido's music). A port's choice.
        static void setGaussianInterpolation(bool on);
        static bool gaussianInterpolation();
        // The Gaussian interpolation between y1 and y2 at t, a 12-bit fraction (y0..y3 four consecutive samples).
        static int32_t gaussian(int32_t y0, int32_t y1, int32_t y2, int32_t y3, uint32_t t);

        // A group's mix switches (MMIX: bits 0-3 group 0's output into group 1, 4-7 the input, 8-11 the voices; wet
        // right, wet left, dry right, dry left) and its input volume (16-bit level).
        void setMix(int group, uint16_t mix);
        uint16_t mix(int group) const;
        void setInputVolume(int group, int side, uint16_t value);
        uint16_t inputVolume(int group, int side) const;
        // The input: bytes at memory (a buffer in IOP RAM, which the driver refills while it plays) from offset; loop
        // or once. half(group, half) is called (on the mixing thread, under the mixer's lock) each time a half has
        // played, half 0 or 1.
        void startInput(int group, const uint8_t *memory, uint32_t bytes, uint32_t offset, bool loop);
        void stopInput(int group);
        bool inputPlaying(int group) const;
        uint32_t inputOffset(int group) const; // the byte the input plays next
        // Clocked: the IOP cycle at which the next input half ends (its half callback), 0 when no input plays.
        uint64_t nextInputHalfCycle() const;
        // Clocked: the IOP cycle at which the output write-back next reaches an enabled core's IRQ address (its irq
        // call made), 0 when no IRQ address is in the output areas. A sample-clocked timer's handler (Harmonix's softFX
        // refills its stream buffers on it) then runs before the mix goes on, as on the console.
        uint64_t nextOutputIrqCycle() const;
        void setInputHalfCallback(std::function<void(int group, int half)> half);
        // The SPU2's interrupt: a core's IRQ address (SD_A_IRQA) and its enable (SD_CORE_IRQ_ENABLE). Reached by a voice
        // reading the 16-byte block that holds it (a block decoded, a key on) or a transfer writing over it, an enabled
        // core calls irq(core) once and stays disabled until it is enabled again, as the SPU2's IRQ flag is cleared.
        void setIrqAddress(int group, uint32_t address);
        void setIrqEnabled(int group, bool enabled);
        void setIrqCallback(std::function<void(int group)> irq);
        // The output write-back's areas, halfwords first to end, whose IRQ address the output position reaches: the
        // SPU2's 0x400-0x2000 (the default); the PS1's capture buffers are 0x000-0x800.
        void setCaptureAreas(uint32_t first, uint32_t end);
        // A port's stream, added to each output sample after the voices (null: none). It outlives its use here.
        void setPortStream(PortStream *stream);
        // The cores' sound data input read from sound memory while no block transfer (AutoDMA) feeds it, as the SPU2
        // reads it: core c's left samples at bytes 0x4000 + 0x800 c, its right ones 0x400 further, 512 each, at the
        // output position (the ring the output write-back and its IRQ follow). A driver that writes its own mix there
        // by ordinary transfers is then heard (Amplitude's softFX: the song previews). Off by default.
        void setMemoryInput(bool on);
        // Core 0's sound data input is a bitstream for the optical output (Dolby Digital, DTS): it plays on (its halves
        // are signalled) but is not heard, as coded data played as samples is loud noise. Off by default and at reset.
        void setBitstreamInput(bool on);

        // Free-running: the audio device asks for frames stereo 16-bit samples and they are mixed then.
        // Clocked (setClocked(true)): render() only takes the samples advanceTo made from a queue (silence when it
        // runs dry, the oldest dropped when the device falls behind by more than the queue holds).
        void render(int16_t *out, size_t frames);
        // Clocked: takes up to `frames` of the queued samples (no silence added); the count taken. For a host that
        // pushes what the clock made to its device (or a file) instead of letting the device pull.
        size_t take(int16_t *out, size_t frames);
        size_t queuedFrames();

        // Clocked by the IOP: sample n is made when the IOP clock reaches n * 768 (advanceTo(the IOP's cycle) mixes
        // samples up to floor(cycle / 768)), so what the drivers read back (envelopes, ended voices, input positions
        // and halves) changes only with IOP time. The first call after setClocked (or a cycle below the last one: the
        // IOP's clock restarted) only sets the origin. One call mixes at most kQueueFrames samples; the clock skips
        // the rest.
        void setClocked(bool clocked);
        bool clocked() const { return m_clocked; }
        void advanceTo(uint64_t iopCycle);
        // Clocked: the samples made so far (the IOP cycle / 768 of the last advanceTo).
        uint64_t samplesMade() const;

        // The samples mixed since the last take (render or advanceTo): FNV-1a 64 of them (int16 little-endian, left
        // then right) and their count (stereo samples); 0, 0 when none.
        void takeMixed(uint64_t &hash, uint32_t &count);

        struct Stats
        {
            uint64_t frames = 0, keyOns = 0, uploaded = 0, halves = 0;
            int32_t peak = 0; // the loudest sample since the last stats() call
            int voicesPlaying = 0;
        };
        Stats stats();
        // Save states (bozo/state.h; audio_state.cpp): voices, effects, sound memory. An input playing from host
        // memory is saved as its offset from `inputBase` (the IOP memory it plays from).
        void serialize(state::Archive &a, const uint8_t *inputBase, size_t inputBytes);

    private:
        void walk(state::Archive &a, const uint8_t *inputBase, size_t inputBytes, bool irq); // serialize, in one layout
        struct Volume
        {
            uint16_t setting = 0;
            int32_t level = 0;
            uint32_t counter = 0;
            void set(uint16_t value);
            void tick();
        };
        struct Voice
        {
            Volume volume[2];
            uint16_t pitch = 0;
            uint16_t adsr[2] = {};
            uint32_t start = 0, loop = 0, block = 0;
            bool loopSet = false;
            enum class Phase : uint8_t
            {
                Off,
                Attack,
                Decay,
                Sustain,
                Release
            } phase = Phase::Off;
            int32_t level = 0;
            uint32_t envelopeCounter = 0;
            uint32_t counter = 0;      // 12-bit fraction of the position in the decoded block
            uint8_t flags = 0;         // the block's flags (1 end, 2 repeat, 4 loop start)
            int16_t samples[31] = {};  // 3 of the previous block, then the 28 of this one
            int32_t history[2] = {};
        };
        struct Reverb
        {
            int mode = 0;
            bool enabled = false;
            uint16_t settings[32] = {}; // the preset's: dAPF1, dAPF2, vIIR ... mRAPF2, vLIN, vRIN (offsets in 8 bytes)
            uint32_t start = 0, size = 0;  // the delay lines: first sample (16-bit units) and how many
            uint32_t position = 0;
            bool phase = false;            // the reverb steps every other output sample
            int32_t input[2] = {}, out[2] = {}, previous[2] = {};
        };
        struct Input
        {
            const uint8_t *memory = nullptr;
            uint32_t samples = 0, position = 0; // in stereo samples
            bool playing = false, loop = false;
            int16_t volume[2] = {0x7FFF, 0x7FFF};
        };
        struct Group
        {
            Voice voices[kVoices];
            uint32_t ended = 0;
            uint32_t dry[2] = {}, wet[2] = {};
            Volume master[2], effect[2];
            Reverb reverb;
            uint16_t mix = 0xFF0u;
            Input input;
            uint32_t irqAddress = 0;
            bool irqEnabled = false;
        };

        void decode(Voice &voice);
        void stepEnvelope(Voice &voice);
        int32_t sample(Group &group, int index, Voice &voice);
        void stepReverb(Reverb &reverb, const int32_t send[2], int32_t out[2]);
        void mix(int16_t *out, size_t frames); // under m_mutex
        void reachOutputIrq();                  // under m_mutex: the output write-back reaching an IRQ address
        void noteMixed(const int16_t *frames, size_t count);

        mutable std::mutex m_mutex;
        Stats m_stats;
        // Clocked mode: the samples made (the last IOP cycle / 768) and the queue the device drains.
        bool m_clocked = false;
        bool m_clockStarted = false;
        uint64_t m_samplesMade = 0;
        std::mutex m_queueMutex;
        std::vector<int16_t> m_queue; // ring of kQueueFrames stereo samples
        size_t m_queueRead = 0, m_queueFill = 0;
        std::vector<int16_t> m_scratch;
        std::vector<uint8_t> m_memory = std::vector<uint8_t>(kSoundMemory, 0u);
        Group m_groups[kGroups];
        // The output write-back's position in its 512-sample rings. Not in save states: after a load the next IRQ comes
        // at most one ring (about 11 ms) early or late.
        uint32_t m_outputPosition = 0;
        bool m_memoryInput = false; // setMemoryInput
        bool m_bitstreamInput = false; // setBitstreamInput
        uint32_t m_captureFirst = 0x400u, m_captureEnd = 0x2000u; // setCaptureAreas (halfwords)
        std::function<void(int group, int half)> m_inputHalf;
        std::function<void(int group)> m_irq;
        void reachIrq(uint32_t address, uint32_t bytes); // under m_mutex
        PortStream *m_portStream = nullptr;
        // takeMixed's digest.
        std::mutex m_digestMutex;
        uint64_t m_digestHash = 0xCBF29CE484222325ull;
        uint32_t m_digestCount = 0;
    };
}
