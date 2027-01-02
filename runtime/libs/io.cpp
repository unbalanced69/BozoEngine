// The hardware registers TMB still touches (libraries.md section 11). Every address answered here was settled on the
// call logs' io-load and io-store records (their values, and the interrupts raised inside them).
#include "bozo/libs/io.h"

#include "bozo/ee/dispatcher.h"
#include "bozo/libs/libraries.h"
#include "bozo/port.h"
#include <stdexcept>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace bozo::libs
{
    namespace
    {
        // The DMA channels' register blocks (CHCR at +0, MADR +0x10, QWC +0x20, TADR +0x30).
        constexpr uint32_t kChannelBase[10] = {0x10008000u, 0x10009000u, 0x1000A000u, 0x1000B000u, 0x1000B400u,
                                               0x1000C000u, 0x1000C400u, 0x1000C800u, 0x1000D000u, 0x1000D400u};
        constexpr uint32_t kIpuTo = 4;

        int channelOf(uint32_t a, uint32_t &reg)
        {
            for (int ch = 0; ch < 10; ++ch)
                if (a >= kChannelBase[ch] && a < kChannelBase[ch] + 0x40u && (a & 0xFu) == 0)
                {
                    reg = (a - kChannelBase[ch]) >> 4;
                    return ch;
                }
            return -1;
        }

        constexpr uint64_t kNtscHblank = 18743; // a line of the default field rate, without a dispatcher
        // Tn_MODE's bits: the clock (0-1), ZRET (6: the count clears as it reaches COMP), CUE (7: counting), CMPE (8:
        // an interrupt as it reaches COMP), OVFE (9), EQUF and OVFF (10, 11: the events, cleared by writing 1).
        constexpr uint32_t kTimerZret = 0x40u, kTimerCue = 0x80u, kTimerCmpe = 0x100u, kTimerEquf = 0x400u,
                           kTimerOvff = 0x800u;
        constexpr uint32_t kHardTimerKeys = 0x85000000u; // the kernel deadline of timer n's compare: | n
        uint64_t timerPeriod(Libraries &l, uint32_t mode);

        // Timer n's compare interrupt: due at the first tick after `cycle` whose count equals COMP, while the timer
        // counts with CMPE set (EA's TIMER library: T1 at 100 Hz, its tick drives the game's task loop); else none.
        void scheduleTimerCompare(Libraries &l, uint32_t n, uint64_t cycle)
        {
            if (!l.dispatcher())
                return;
            const IoState::Timer &t = l.io.timers[n];
            if ((t.mode & (kTimerCue | kTimerCmpe)) != (kTimerCue | kTimerCmpe))
            {
                l.dispatcher()->kernel().cancelDeadline(kHardTimerKeys | n);
                return;
            }
            const uint64_t period = timerPeriod(l, t.mode);
            const uint64_t at = cycle > t.base ? (cycle - t.base) / period : 0; // ticks since the count was written
            const uint64_t next = at + 1 + ((t.comp - (t.start + at + 1)) & 0xFFFFu);
            l.scheduleDeadline(kHardTimerKeys | n, t.base + next * period, kDeadlineHardTimerCompare, {n, 0u, 0u});
        }

        // Timer n's register block: T0 0x10000000, T1 0x10000800, T2 0x10001000, T3 0x10001800.
        int timerOf(uint32_t a, uint32_t &reg)
        {
            if (a < 0x10000000u || a >= 0x10002000u)
                return -1;
            const uint32_t off = a & 0x7FFu;
            if (off != 0 && off != 0x10u && off != 0x20u)
                return -1;
            reg = off >> 4;
            return static_cast<int>((a - 0x10000000u) >> 11);
        }

        // The cycle timer n's registers are read or written at: its compare interrupt's due cycle while that interrupt
        // is unacknowledged (EQUF) and an interrupt handler is running, with Libraries::timerHandlersOnTime.
        uint64_t timerCycle(Libraries &l, const IoState::Timer &t, uint64_t cycle)
        {
            if (!l.timerHandlersOnTime || !(t.mode & kTimerEquf) || t.irqDue == 0 || t.irqDue >= cycle || t.irqDue < t.base ||
                !l.dispatcher() || l.dispatcher()->currentDepth() == 0)
                return cycle;
            return t.irqDue;
        }

        uint64_t timerPeriod(Libraries &l, uint32_t mode)
        {
            switch (mode & 3u)
            {
            case 0: return 2;
            case 1: return 32;
            case 2: return 512;
            default: return l.dispatcher() ? l.dispatcher()->kernel().hblank() : kNtscHblank;
            }
        }

        constexpr uint32_t kFromScratchpadChannel = 8, kToScratchpadChannel = 9;

        // A scratchpad channel in normal mode: the copy is all the transfer is. The chain modes are not reached.
        void copyScratchpad(Libraries &l, uint32_t ch, const IoState::Channel &c)
        {
            if (!l.dispatcher() || (c.chcr & 0xCu) != 0)
                return;
            auto &memory = l.dispatcher()->runtime().memory;
            uint32_t address = c.madr, at = l.io.sprAddress[ch - kFromScratchpadChannel];
            for (uint32_t i = 0; i < c.qwc; ++i, address += 16u, at += 16u)
            {
                uint8_t *ram = memory.hostPointer(address, 16);
                uint8_t *scratchpad = memory.hostPointer(0x70000000u | (at & 0x3FF0u), 16);
                if (!ram || !scratchpad)
                    throw std::runtime_error("scratchpad transfer outside memory");
                if (ch == kFromScratchpadChannel)
                    std::memcpy(ram, scratchpad, 16);
                else
                    std::memcpy(scratchpad, ram, 16);
            }
        }

        // MpegOptions::ipuInput: a normal transfer to the IPU, its QWC quadwords from MADR, is the decoder's video.
        void ipuInput(Libraries &l, const IoState::Channel &c)
        {
            static const bool log = [] { const char *e = std::getenv("BOZO_MPEG_LOG"); return e && *e == '1'; }();
            if (log)
                std::fprintf(stderr, "[mpeg] channel 4 starts: CHCR %08x MADR %08x QWC %x TADR %08x\n", c.chcr, c.madr, c.qwc, c.tadr);
            if ((c.chcr & 0xCu) == 4u)
                return; // a source chain: the decoder takes its blocks as it needs them (mpegIpuPull)
            if (!l.dispatcher() || (c.chcr & 0xCu) != 0 || c.qwc == 0)
                throw std::runtime_error("IPU input: only normal transfers and source chains from memory are taken");
            const uint8_t *p = l.dispatcher()->runtime().memory.hostPointer(c.madr, c.qwc * 16u);
            if (!p)
                throw std::runtime_error("IPU input outside memory");
            mpegIpuInput(l, p, c.qwc * 16u);
        }

        // A transfer completes: CHCR's STR clears, its D_STAT bit is set, the DMAC interrupt is raised (the kernel
        // runs the channel's handlers if it is enabled, else keeps it pending).
        void complete(Libraries &l, uint32_t ch)
        {
            IoState &io = l.io;
            IoState::Channel &c = io.channels[ch];
            c.running = false;
            c.chcr &= ~0x100u;
            io.stat |= 1u << ch;
            io.cpcondDone |= 1u << ch;
            if (ch == 1 || ch == 2) // VIF1, GIF: the GS has taken all of it (CSR's FINISH)
                io.gsFinish = true;
            l.dispatcher()->kernel().irq(true, ch);
        }

    }

    // MpegOptions::ipuInput, a source chain on channel 4: its next block to the decoder, the registers left as the
    // hardware leaves them after it (a game that stops the channel reads from MADR how far it got). False: the channel
    // is not running a chain, or it ended.
    bool ioIpuPull(Libraries &l)
    {
        IoState::Channel &c = l.io.channels[kIpuTo];
        if (!l.dispatcher() || !c.running || (c.chcr & 0xCu) != 4u)
            return false;
        auto &memory = l.dispatcher()->runtime().memory;
        const auto lastTag = [&c] { const uint32_t id = (c.chcr >> 28) & 7u; return id == 0u || id == 7u; }; // REFE, END
        for (uint32_t tags = 0; c.qwc == 0; ++tags)
        {
            const uint8_t *p = memory.hostPointer(c.tadr & 0x7FFFFFF0u, 16);
            if (!p || tags > 4096u)
                throw std::runtime_error("IPU input: a chain tag outside memory, or a chain of empty tags");
            uint32_t tag, address;
            std::memcpy(&tag, p, 4);
            std::memcpy(&address, p + 4, 4);
            address &= 0x7FFFFFF0u;
            c.chcr = (c.chcr & 0xFFFFu) | (tag & 0xFFFF0000u);
            c.qwc = tag & 0xFFFFu;
            switch ((tag >> 28) & 7u)
            {
            case 0: case 3: case 4: c.madr = address; c.tadr += 16u; break;                  // REFE, REF, REFS
            case 1: c.madr = c.tadr + 16u; c.tadr = c.madr + c.qwc * 16u; break;             // CNT
            case 2: c.madr = c.tadr + 16u; c.tadr = address; break;                          // NEXT
            case 7: c.madr = c.tadr + 16u; break;                                            // END
            default: throw std::runtime_error("IPU input: a CALL or RET tag in the chain");
            }
            if (c.qwc == 0 && lastTag())
            {
                complete(l, kIpuTo);
                return false;
            }
        }
        const uint32_t bytes = c.qwc * 16u;
        const uint8_t *data = memory.hostPointer(c.madr, bytes);
        if (!data)
            throw std::runtime_error("IPU input outside memory");
        mpegIpuInput(l, data, bytes);
        c.madr += bytes;
        c.qwc = 0;
        if (lastTag())
            complete(l, kIpuTo);
        return true;
    }

    void hardTimerCompare(Libraries &l, const std::array<uint32_t, 3> &args, uint64_t due)
    {
        const uint32_t n = args[0] & 3u;
        IoState::Timer &t = l.io.timers[n];
        if ((t.mode & (kTimerCue | kTimerCmpe)) != (kTimerCue | kTimerCmpe))
            return;
        t.mode |= kTimerEquf;
        t.irqDue = due;
        if (t.mode & kTimerZret)
        {
            t.start = 0;
            t.base = due;
        }
        scheduleTimerCompare(l, n, due);
        l.dispatcher()->kernel().irq(false, 9u + n); // INTC_TIM0..3
    }

    bool ioKnown(uint32_t address, uint32_t size, bool store)
    {
        const uint32_t a = address & 0x1FFFFFFFu;
        uint32_t reg = 0;
        if (timerOf(a, reg) >= 0)
            return size == 4;
        if (channelOf(a, reg) >= 0)
            return size == 1 || size == 2 || size == 4;
        if (a >= 0x1000E000u && a <= 0x1000E060u && (a & 0xFu) == 0)
            return size == 4;
        if (a == 0x1000F520u || a == 0x1000F590u)
            return size == 4;
        if (a == 0x1000D080u || a == 0x1000D480u)
            return size == 4;
        if (store && a >= 0x12000000u && a <= 0x120000F0u && (a & 0xFu) == 0)
            return size == 8;
        if (a == 0x12001000u) // FIELD, VSINT and FIFO reads; a store clearing VSINT
            return size == 8 || size == 4;
        if (a == 0x12001010u || a == 0x12001080u) // IMR, SIGLBLID: no device behind them, nothing raises INTC 0
            return store && (size == 8 || size == 4);
        if (a >= 0x10002000u && a <= 0x10002030u && (a & 0xFu) == 0) // IPU_CMD, IPU_CTRL, IPU_BP, IPU_TOP: an idle decoder
            return size == 4 && (!store || a == 0x10002010u || a == 0x10002000u);
        if (a == 0x10003020u || a == 0x10003800u || a == 0x10003C00u) // GIF_STAT, VIF0_STAT, VIF1_STAT: idle (GIF_STAT: PATH3)
            return !store && size == 4;
        if (a == 0x10003010u) // GIF_MODE: kept, seen through GIF_STAT
            return store && size == 4;
        if (a == 0x10003820u || a == 0x10003C20u) // VIF0_ERR, VIF1_ERR: kept, read back; there is no error to mask
            return size == 4;
        // GIF_CTRL, VIF0/VIF1 FBRST (resets: the library queues or stalls nothing; a port's VIF model hears FBRST).
        if (a == 0x10003000u || a == 0x10003810u || a == 0x10003C10u)
            return store && size == 4;
        if (a == 0x10003830u || a == 0x10003C30u) // VIF0_MARK, VIF1_MARK: kept, read back
            return size == 4;
        if (a == 0x10004000u || a == 0x10005000u || a == 0x10006000u) // VIF0, VIF1, GIF FIFOs: quadword stores
            return store && size == 16;
        return false;
    }

    uint64_t ioLoad(Libraries &l, uint32_t address, uint32_t, uint32_t &timerPending, uint64_t cycle)
    {
        IoState &io = l.io;
        const uint32_t a = address & 0x1FFFFFFFu;
        uint64_t v = 0;
        uint32_t reg = 0;
        if (const int n = timerOf(a, reg); n >= 0)
        {
            IoState::Timer &t = io.timers[static_cast<uint32_t>(n)];
            cycle = timerCycle(l, t, cycle);
            if (reg == 0)
            {
                // Tn_COUNT: the count written last plus the periods since; reading the same count again (a poll loop)
                // charges a period at the next checkpoint (calllog.md section 2).
                const uint64_t period = timerPeriod(l, t.mode);
                const uint32_t count = static_cast<uint32_t>((t.start + (cycle - t.base) / period) & 0xFFFFu);
                if (count == t.lastRead)
                    timerPending = static_cast<uint32_t>(period);
                t.lastRead = count;
                v = count;
            }
            else
                v = reg == 1 ? t.mode : t.comp;
        }
        else if (a == 0x12001000u)
        {
            // CSR: FIELD (bit 13) is the vblank count's parity (read inside TMB's vblankHandler override, boot #729700
            // on: gp - 0x36d4 alternates 1, 0, ... from an odd count). FIFO (bits 14-15) reads 01, empty: the runtime
            // consumes what is sent to the GS as it is sent, so there is never a queue (Kung Fu Fighting's
            // PS2_flushwindow waits for it). Nothing else of it is observed.
            // VSINT (bit 3) is set by every vblank start and stays set until the game clears it.
            const uint64_t vblanks = l.dispatcher() ? l.dispatcher()->kernel().vblankCount() : 0u;
            v = (static_cast<uint64_t>(vblanks & 1u) << 13) | kGsCsrFifoEmpty;
            if (vblanks > io.gsVsintCleared)
                v |= kGsCsrVsint;
            if (io.gsFinish)
                v |= kGsCsrFinish;
        }
        else if (const int ch = channelOf(a, reg); ch >= 0)
        {
            // CHCR reads back (STR clear once the transfer completed); MADR, QWC and TADR read 0, as the reference
            // answers them (TMB reads channel 4's MADR, always 0 in the logs, also before any transfer). A source chain
            // the decoder pulls from is really walked, so its registers tell how far it got: a game that stops the
            // channel saves them and starts it again from there.
            const IoState::Channel &c = io.channels[static_cast<uint32_t>(ch)];
            const bool walked = ch == static_cast<int>(kIpuTo) && l.mpegOptions.ipuInput && (c.chcr & 0xCu) == 4u;
            v = reg == 0 ? c.chcr : !walked ? 0u : reg == 1 ? c.madr : reg == 2 ? c.qwc : c.tadr;
        }
        else if (a == 0x1000E000u)
            v = io.ctrl;
        else if (a == 0x1000E010u)
            v = io.stat;
        else if (a == 0x1000E020u)
            v = io.pcr;
        else if (a == 0x1000D080u)
            v = io.sprAddress[0];
        else if (a == 0x1000D480u)
            v = io.sprAddress[1];
        else if (a == 0x10003830u || a == 0x10003C30u)
            v = io.vifMark[a == 0x10003C30u ? 1 : 0];
        else if (a == 0x10003820u || a == 0x10003C20u)
            v = io.vifErr[a == 0x10003C20u ? 1 : 0];
        else if (a == 0x10003020u) // GIF_STAT: M3R and IMT from GIF_MODE; M3P and a full FIFO (FQC 16) as the port has them
            v = (io.gifMode & 5u) | (io.path3Masked ? 2u : 0u) | (io.path3Held ? 16u << 24 : 0u);
        else if (a == 0x1000F520u)
            v = 0; // D_ENABLER: no transfer is ever suspended (none runs)
        return v;
    }

    void ioStore(Libraries &l, uint32_t address, uint32_t size, uint64_t value, uint64_t cycle, uint64_t valueHigh)
    {
        IoState &io = l.io;
        const uint32_t a = address & 0x1FFFFFFFu;
        if (a == 0x10004000u || a == 0x10005000u || a == 0x10006000u)
        {
            const uint32_t fifo = ((a >> 12) & 0xFu) - 4u; // 0x10004000: 0, 0x10005000: 1, 0x10006000: 2
            ++io.fifoWrites[fifo];
            if (l.fifoWritten)
                l.fifoWritten(fifo, value, valueHigh);
            return;
        }
        if (a == 0x10002000u)
        {
            // IPU_CMD: BCLR (code 0) empties an input FIFO that holds nothing. Any other asks for a decode with no answer.
            if (static_cast<uint32_t>(value) >> 28)
                throw std::runtime_error("IPU_CMD: only BCLR is answered");
            return;
        }
        if (a == 0x10003830u || a == 0x10003C30u)
        {
            io.vifMark[a == 0x10003C30u ? 1 : 0] = static_cast<uint32_t>(value) & 0xFFFFu;
            return;
        }
        if (a == 0x10003820u || a == 0x10003C20u)
        {
            io.vifErr[a == 0x10003C20u ? 1 : 0] = static_cast<uint32_t>(value) & 7u;
            return;
        }
        if (a == 0x10003010u)
        {
            io.gifMode = static_cast<uint32_t>(value) & 5u;
            return;
        }
        if (a == 0x10003810u || a == 0x10003C10u)
        {
            if (l.vifFbrst)
                l.vifFbrst(a == 0x10003C10u ? 1u : 0u, static_cast<uint32_t>(value));
            return;
        }
        uint32_t v = static_cast<uint32_t>(value);
        uint32_t reg = 0;
        // Channel 4 (to the IPU) completes as the reference completed it: at the game's first store after libmpeg's
        // decoder took the transfer (asked for more data), before the store's own effect (libraries.md section 11).
        // A source chain the decoder pulls from (MpegOptions::ipuInput) completes at its last block instead.
        if (io.channels[kIpuTo].running && io.ipuDemand && !io.hostAccess &&
            !(l.mpegOptions.ipuInput && (io.channels[kIpuTo].chcr & 0xCu) == 4u))
            complete(l, kIpuTo);
        if (a == 0x12001000u)
        {
            // CSR: writing 1 to VSINT clears it until the next vblank, 1 to FINISH until the next VIF1 or GIF transfer;
            // the other event bits have nothing behind them.
            if (value & kGsCsrVsint)
                io.gsVsintCleared = l.dispatcher() ? l.dispatcher()->kernel().vblankCount() : 0u;
            if (value & kGsCsrFinish)
                io.gsFinish = false;
            return;
        }
        if (const int n = timerOf(a, reg); n >= 0)
        {
            IoState::Timer &t = io.timers[static_cast<uint32_t>(n)];
            cycle = timerCycle(l, t, cycle);
            if (reg == 0)
            {
                t.start = v & 0xFFFFu;
                t.base = cycle;
                // A restart keeps the last read, the port's (TMB's frame end: match1p #34736003) and the game's alike:
                // the next read of the same count is a poll (stage-level0 #13062314: the game read 0, wrote 0, read 0
                // again).
            }
            else if (reg == 1)
            {
                // A new clock goes on from the count so far. EQUF and OVFF are cleared by writing 1, kept by 0.
                if ((v & 3u) != (t.mode & 3u) && cycle > t.base)
                {
                    t.start = static_cast<uint32_t>((t.start + (cycle - t.base) / timerPeriod(l, t.mode)) & 0xFFFFu);
                    t.base = cycle;
                }
                t.mode = (v & ~(kTimerEquf | kTimerOvff)) | (t.mode & (kTimerEquf | kTimerOvff) & ~v);
            }
            else
                t.comp = v & 0xFFFFu;
            scheduleTimerCompare(l, static_cast<uint32_t>(n), cycle);
        }
        else if (const int ch = channelOf(a, reg); ch >= 0)
        {
            IoState::Channel &c = io.channels[static_cast<uint32_t>(ch)];
            if (size < 4)
            {
                const uint32_t mask = size == 1 ? 0xffu : 0xffffu;
                const uint32_t old = reg == 0 ? c.chcr : reg == 1 ? c.madr : reg == 2 ? c.qwc : c.tadr;
                v = (old & ~mask) | (v & mask);
            }
            switch (reg)
            {
            case 0:
                c.chcr = v;
                if (!(v & 0x100u))
                    c.running = false; // STR cleared: the channel stops (TMB stops channel 4 at a movie's end)
                else if (!c.running)
                {
                    if (l.dmaStarted)
                        l.dmaStarted(static_cast<uint32_t>(ch), c);
                    if (ch == 0)
                        l.vu0.kick(v, c.tadr); // VIF0: the microcode image VU0 now holds
                    if (static_cast<uint32_t>(ch) == kFromScratchpadChannel || static_cast<uint32_t>(ch) == kToScratchpadChannel)
                        copyScratchpad(l, static_cast<uint32_t>(ch), c);
                    if (static_cast<uint32_t>(ch) == kIpuTo)
                    {
                        c.running = true;
                        io.ipuDemand = false;
                        if (l.mpegOptions.ipuInput)
                            ipuInput(l, c);
                    }
                    else
                    {
                        complete(l, static_cast<uint32_t>(ch)); // VIF0, VIF1, GIF: done at once (no DMA runs)
                    }
                }
                break;
            case 1: c.madr = v; break;
            case 2: c.qwc = v & 0xFFFFu; break;
            default: c.tadr = v; break;
            }
        }
        else if (a == 0x1000D080u)
            io.sprAddress[0] = v;
        else if (a == 0x1000D480u)
            io.sprAddress[1] = v;
        else if (a == 0x1000E000u)
            io.ctrl = v;
        else if (a == 0x1000E010u)
        {
            io.stat &= ~(v & 0x3FFu);               // the status bits written 1 clear
            io.cpcondDone &= ~(v & 0x3FFu);
            io.stat ^= v & 0x3FF0000u;               // the mask bits written 1 toggle
        }
        else if (a == 0x1000E020u)
        {
            io.pcr = v;
            io.pcrWritten = true;
        }
        else if (a == 0x1000E030u)
            io.sqwc = v;
        else if (a == 0x1000E040u)
            io.rbsr = v;
        else if (a == 0x1000E050u)
            io.rbor = v;
        else if (a == 0x1000E060u)
            io.stadr = v;
        else if (a == 0x1000F590u)
        {
            io.enable = v;
        }
        // Native presentation owns the display. Obsolete display-register stores are
        // acknowledged without retaining a GS register bank.
    }

    namespace
    {
        void access(Libraries &l, Guest &g)
        {
            IoAccess &a = l.ioAccess;
            // A port's patch of the game's register stores (bozo/port.h): the store is still the game's out-call, its
            // effect is not made (match1p #62516600: TMB's dialog kick, logged, no completion after it).
            if (a.store)
            {
                if (const port::StorePatch patch = port::storePatch();
                    patch && a.size <= 4 && patch(a.pc, a.address, static_cast<uint32_t>(a.value)))
                    return;
                ioStore(l, a.address, a.size, a.value, l.now(g), a.valueHigh);
            }
            else
                a.value = ioLoad(l, a.address, a.size, a.timerPending, l.now(g));
        }
    }

    const Function &Libraries::ioFunction()
    {
        static const Function f{"hardware register", kIo, access};
        return f;
    }

    namespace
    {
        uint32_t sdkChannel(Guest &g)
        {
            const uint32_t handle = g.arg(0) & 0x1fffffffu;
            for (uint32_t ch = 0; ch < 10; ++ch)
                if (handle == kChannelBase[ch])
                    return ch;
            throw std::runtime_error("native libdma: invalid channel handle");
        }

        constexpr uint32_t kFromScratchpad = 8, kToScratchpad = 9;

        void scratchpadCopy(Libraries &l, Guest &g, uint32_t ch)
        {
            uint32_t at = l.io.sprAddress[ch - kFromScratchpad];
            uint32_t address = g.arg(1);
            for (uint32_t i = 0; i < g.arg(2); ++i, address += 16, at += 16)
            {
                const uint32_t spr = 0x70000000u | (at & 0x3FF0u);
                if (ch == kFromScratchpad)
                    g.copy(address, spr, 16);
                else
                    g.copy(spr, address, 16);
            }
        }

        // libdma's address for a channel register: the scratchpad (0x7000xxxx) as SPR | offset.
        uint32_t dmaAddress(uint32_t address)
        {
            return (address >> 28) == 7u ? 0x80000000u | (address & 0x0FFFFFFFu) : address;
        }

        template <uint32_t Mode>
        void submitDma(Libraries &l, Guest &g)
        {
            const uint32_t ch = sdkChannel(g);
            if ((ch == kFromScratchpad || ch == kToScratchpad) && (Mode & 0xcu) == 0)
            {
                scratchpadCopy(l, g, ch);
                g.ret(0);
                return;
            }
            if (ch > 2 && ch != kIpuTo)
                throw std::runtime_error("native libdma: transfer needs a native data producer");
            if (!l.dispatcher())
                throw std::runtime_error("native libdma: no SDK scheduler attached");
            if (ch < 3u && port::nativeGraphics(&l.dispatcher()->runtime()))
            {
                ++l.io.nativeSubmissions[ch];
                l.io.nativeCompleted[ch] = true;
                if (ch == 0u && (Mode & 0xcu) == 4u) l.vu0.kick(Mode, g.arg(1));
                // Native work is complete. Notify the SDK scheduler directly; do not
                // manufacture CHCR, D_STAT, or CPCOND0 state for a retired device.
                l.dispatcher()->kernel().irq(true, ch);
                g.ret(0);
                return;
            }
            auto &c = l.io.channels[ch];
            if (c.running)
                throw std::runtime_error("native libdma: previous native transfer is still pending");
            c.chcr = (c.chcr & ~0xcu) | Mode;
            if (ch == 0 && (Mode & 0xcu) == 4u)
                l.vu0.kick(Mode, g.arg(1)); // select a native program image by its known source, no chain read
            if (ch < 3u && l.dmaStarted)
            {
                // A port that runs the graphics transfers is told of this one as of a store to CHCR: the registers as
                // libdma leaves them (sceDmaSend: TADR, no QWC; sceDmaSendN: MADR and QWC).
                if ((Mode & 0xcu) == 4u)
                    c.tadr = dmaAddress(g.arg(1)), c.qwc = 0;
                else
                    c.madr = dmaAddress(g.arg(1)), c.qwc = g.arg(2) & 0xFFFFu;
                l.dmaStarted(ch, c);
            }
            if (ch == kIpuTo)
            {
                // Native libmpeg supplies the stream to FFmpeg. Keep only its outstanding
                // completion until the decoder asks for more data, as for direct SDK stores.
                c.running = true;
                l.io.ipuDemand = false;
            }
            else
            {
                ++l.io.nativeSubmissions[ch];
                // Renderer work was already submitted by the port. Retain no packet address,
                // DMA length or transfer chain, and never run libdma's busy-polling code.
                complete(l, ch);
            }
            g.ret(0);
        }

        void syncDma(Libraries &l, Guest &g)
        {
            const uint32_t ch = sdkChannel(g);
            ++l.io.nativeSynchronizations;
            if (ch < 3u && l.dispatcher() && port::nativeGraphics(&l.dispatcher()->runtime()))
            {
                g.ret(0);
                return;
            }
            const bool busy = l.io.channels[ch].running;
            if (busy && g.arg(1) != 1u)
                throw std::runtime_error("native libdma: blocking wait needs a native completion service");
            g.ret(busy ? 1 : 0);
        }

        // Replace libdma's device-register reset loop at its SDK entry point. Nothing is
        // transferred; only outstanding native completion acknowledgements are cleared.
        void resetDma(Libraries &l, Guest &g)
        {
            l.dmaEnvironment.fill(0);
            if (l.dispatcher() && port::nativeGraphics(&l.dispatcher()->runtime()))
            {
                l.io.nativeCompleted.fill(false);
                g.ret(0);
                return;
            }
            auto &io = l.io;
            const uint32_t enabled = io.ctrl & 1u;
            io.channels = {};
            io.stat = io.cpcondDone = io.pcr = io.sqwc = io.rbsr = io.rbor = io.stadr = 0;
            io.pcrWritten = true;
            io.ipuDemand = false;
            io.ctrl = g.arg(0) == 1 ? 1u : enabled;
            g.ret(enabled);
        }

        void putDmaEnvironment(Libraries &l, Guest &g)
        {
            const auto *bytes = g.in(g.arg(0), l.dmaEnvironment.size());
            for (unsigned i = 0; i < 4; ++i)
                if (bytes[i] >= (i == 3 ? 7u : 10u))
                {
                    g.ret(-static_cast<int32_t>(i) - 1);
                    return;
                }
            std::memcpy(l.dmaEnvironment.data(), bytes, l.dmaEnvironment.size());
            g.ret(0);
        }
        void getDmaEnvironment(Libraries &l, Guest &g)
        {
            g.write(g.arg(0), l.dmaEnvironment.data(), l.dmaEnvironment.size());
            g.ret(0);
        }

        void getChannel(Libraries &, Guest &g) { g.retU(g.arg(0) < 10 ? kChannelBase[g.arg(0)] : 0); }

        void watchDma(Libraries &, Guest &g)
        {
            sdkChannel(g);
            g.ret(0);
        }

        void pauseDma(Libraries &l, Guest &g)
        {
            auto &c = l.io.channels[sdkChannel(g)];
            const uint32_t old = c.chcr;
            c.chcr = old & ~0x100u;
            c.running = false;
            g.retU(old);
        }

        void restartDma(Libraries &l, Guest &g)
        {
            const uint32_t ch = sdkChannel(g);
            auto &c = l.io.channels[ch];
            const uint32_t old = c.chcr;
            c.chcr = g.arg(1);
            c.running = ch == kIpuTo && (c.chcr & 0x100u) != 0;
            g.ret((old >> 8) & 1);
        }

        void putStallAddress(Libraries &l, Guest &g)
        {
            const uint32_t old = l.io.stadr;
            l.io.stadr = g.arg(0);
            g.retU(old);
        }
    }

    void addDma(std::vector<Function> &out)
    {
        out.push_back({"sceDmaReset", kIo, resetDma});
        out.push_back({"sceDmaSend", kIo, submitDma<0x105u>});
        out.push_back({"sceDmaSendN", kIo, submitDma<0x101u>});
        out.push_back({"sceDmaSendI", kIo, submitDma<0x109u>});
        out.push_back({"sceDmaSync", kIo, syncDma});
        out.push_back({"sceDmaPutEnv", kIo, putDmaEnvironment});
        out.push_back({"sceDmaGetEnv", kIo, getDmaEnvironment});
        out.push_back({"sceDmaGetChan", kIo, getChannel});
        out.push_back({"sceDmaRecv", kIo, submitDma<0x104u>});
        out.push_back({"sceDmaRecvN", kIo, submitDma<0x100u>});
        out.push_back({"sceDmaRecvI", kIo, submitDma<0x108u>});
        out.push_back({"sceDmaWatch", kIo, watchDma});
        out.push_back({"sceDmaPause", kIo, pauseDma});
        out.push_back({"sceDmaRestart", kIo, restartDma});
        out.push_back({"sceDmaPutStallAddr", kIo, putStallAddress});
    }
}
