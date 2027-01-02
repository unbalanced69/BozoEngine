// The hardware registers TMB still loads and stores (libraries.md section 11), answered by a native model of only what
// the game observes: no DMA, VIF, GIF, IPU or GS runs behind them. A transfer the game starts completes (its D_STAT
// bit, its DMAC interrupt) as the reference completed it; the timer counts EE time; the rest keeps what is written.
#pragma once

#include <array>
#include <cstdint>

namespace bozo::libs
{
    // Retired graphics channels and registers. Movie input (channel 4) and the game timer are independent.
    inline bool graphicsIo(uint32_t address)
    {
        const uint32_t a = address & 0x1FFFFFFFu;
        return (a >= 0x10003000u && a < 0x10007000u) || // GIF/VIF control and FIFOs; IPU's FIFO is separate
               (a >= 0x10008000u && a < 0x1000A040u) || // graphics DMA channels
               (a >= 0x11008000u && a < 0x11010000u) || // VU1 memory
               (a >= 0x12000000u && a < 0x12002000u);   // GS privileged registers
    }
    class Libraries;

    struct IoState
    {
        // ---- The timers (Tn_COUNT, Tn_MODE, Tn_COMP; TMB polls T0's count, SC3 calibrates T0 against T3) ----
        // Counts read from the EE clock; nothing counts or compares between reads, no interrupt is raised. T3 counts
        // horizontal blanks from boot, as the kernel leaves it (mode 0x83).
        struct Timer
        {
            uint32_t mode = 0;
            uint32_t comp = 0;
            uint64_t base = 0;      // the EE cycle the count was last written
            uint32_t start = 0;     // the count written then
            uint32_t lastRead = ~0u; // the last value read (a poll that reads it again charges a period)
            uint64_t irqDue = 0;     // the EE cycle its last compare interrupt was due (Libraries::timerHandlersOnTime)
        };
        std::array<Timer, 4> timers{Timer{}, Timer{}, Timer{}, Timer{0x83u}};
        // TMB's frame boundary (a port override) restarts the count inside it; while that override is answered from a
        // log, the next load of the count re-bases it on the log's value (bozo-run).
        bool t0Rebase = false;

        // ---- The DMA controller ----
        struct Channel
        {
            uint32_t chcr = 0, madr = 0, qwc = 0, tadr = 0;
            bool running = false; // started, not complete yet (channel 4: the reference completes it later)
        };
        std::array<Channel, 10> channels{};
        // Native SDK service diagnostics, not device registers. The first three channels
        // are native VU0 image selection, VIF1 graphics, and GIF graphics respectively.
        std::array<uint64_t, 3> nativeSubmissions{};
        std::array<uint32_t, 2> sprAddress{}; // the scratchpad offset the game stored for sceDmaRecvN / sceDmaSendN
        std::array<bool, 3> nativeCompleted{}; // completed SDK jobs, including callbacks masked at submission
        uint64_t nativeSynchronizations = 0;
        // Quadwords the game stored straight into the VIF0, VIF1 and GIF FIFOs (0x10004000, 0x10005000, 0x10006000),
        // past the DMA controller (libvu0's sceVpu0Reset, libgraph's sceGsResetPath). Libraries::fifoWritten sees them.
        std::array<uint64_t, 3> fifoWrites{};
        // VIF0_MARK, VIF1_MARK: as the game stored them, or as a port's VIF model set them executing a MARK VIFcode (NGL's
        // VIF1 interrupt handler reads VIF1_MARK to know which interrupt it is: Shrek SuperSlam 0x332350).
        std::array<uint32_t, 2> vifMark{};
        // VIF0_ERR, VIF1_ERR and GIF_MODE, as stored (RenderWare's PS2 driver reads VIF0_ERR to set bits in both ERRs).
        std::array<uint32_t, 2> vifErr{};
        uint32_t gifMode = 0;
        // What a port's VIF and GIF model holds back, for GIF_STAT: PATH3 masked by VIF1 (M3P) and PATH3 data waiting for
        // it in the GIF FIFO (FQC). A driver that streams textures over PATH3 beside VIF1's geometry waits for both.
        bool path3Masked = false, path3Held = false;
        // libmpeg's decoder asked the game for more data (it queued the game's nodata callback) since channel 4 was
        // last started: the IPU has taken that transfer, which completes at the game's next store.
        bool ipuDemand = false;
        // The access being made is a port's own (bozo::port::ioWrite32: TMB's frame end restarting T0), not one of the
        // game's stores: it does not complete the IPU's transfer (match1p #14450438: none at the frame end's T0 write).
        bool hostAccess = false;
        uint32_t ctrl = 0, stat = 0, pcr = 0, sqwc = 0, rbsr = 0, rbor = 0, stadr = 0, enable = 0;

        bool pcrWritten = false;
        // The transfers CPCOND0 sees completed: D_STAT's channel bits as completions set them and the game's D_STAT
        // stores clear them, and none after a FlushCache (the reference: TMB's hierCheckVifComplete, right after
        // hier__Fi's FlushCache, reads CPCOND0 false whatever completed before: match1p #17540836 and every call after
        // it; libraries.md section 11).
        uint32_t cpcondDone = 0;

        // CPCOND0 (BC0F/BC0T) as the reference answers it (replay.md section 3): every channel D_PCR names has
        // completed; before the game writes D_PCR, any channel has.
        bool cpcond0() const
        {
            if (!pcrWritten)
                return (cpcondDone & 0x3FFu) != 0;
            return (pcr & 0x3FFu) != 0 && (cpcondDone & pcr & 0x3FFu) == (pcr & 0x3FFu);
        }
        // FlushCache: the completions so far no longer count for CPCOND0.
        void flushCache() { cpcondDone = 0; }

        // ---- GS CSR ----
        // The vblank count when the game last cleared VSINT (a CSR store with bit 3 set): VSINT reads 1 once a vblank
        // has started since (Kung Fu Fighting's Screen_WaitVSync clears it and polls it).
        uint64_t gsVsintCleared = 0;
        // FINISH (bit 1): set as a VIF1 or GIF transfer completes (at its start: the GS has then taken everything sent,
        // a FINISH register write included), until a CSR store with bit 1 set clears it (Kung Fu Fighting's PS2_sync
        // clears it, sends a FINISH write and polls it).
        bool gsFinish = false;
    };

    // The access being made (bozo-run hands it to the I/O library's function, ioFunction()).
    struct IoAccess
    {
        uint32_t address = 0, size = 0;
        bool store = false;
        uint64_t value = 0;        // a store's value; a load's result
        uint32_t timerPending = 0; // the timer-poll cycles pending (in: before the access; out: after it)
        uint32_t pc = 0;           // the store's instruction, when the generated code set it (a port's store patch)
        uint64_t valueHigh = 0;    // a 16-byte store's upper 64 bits (the VIF and GIF FIFOs)
    };

    // GS CSR's FIFO field (bits 14-15) as every CSR load reads it: 01, empty (libraries.md, the I/O table).
    constexpr uint64_t kGsCsrFifoEmpty = 1ull << 14;
    // GS CSR's VSINT event bit (bit 3): set at each vblank start until a CSR store with it set clears it.
    constexpr uint64_t kGsCsrVsint = 1ull << 3;
    // GS CSR's FINISH event bit (bit 1): set as a VIF1 or GIF transfer completes, until a CSR store with it set clears it.
    constexpr uint64_t kGsCsrFinish = 1ull << 1;
    // Whether the model answers an access (a register it knows, of a size it answers).
    bool ioKnown(uint32_t address, uint32_t size, bool store);
    // A load: its value (the low 64 bits; the upper ones 0) and the timer-poll cycles pending after it.
    uint64_t ioLoad(Libraries &l, uint32_t address, uint32_t size, uint32_t &timerPending, uint64_t cycle);
    // A store: the register's new state and what it starts (a transfer's completion: D_STAT, the DMAC interrupt).
    void ioStore(Libraries &l, uint32_t address, uint32_t size, uint64_t value, uint64_t cycle, uint64_t valueHigh = 0);
}
