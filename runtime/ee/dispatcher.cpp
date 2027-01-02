// BozoEngine's dispatcher. See bozo/ee/dispatcher.h and docs/specs/kernel.md.
#include "bozo/ee/dispatcher.h"

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <format>

namespace bozo::ee
{
    namespace
    {
        constexpr uint64_t kDispatchCycles = 8; // each time the dispatcher starts guest code (calllog.md section 2)
        constexpr uint64_t kTimeSlice = 65536;  // a thread's time slice against threads of its priority

        Dispatcher &self(Runtime *rt) { return *static_cast<Dispatcher *>(rt->services); }
        uint32_t arg(const R5900Context *ctx, int i) { return ctx->r[4 + i].uw[0]; }
        // A kernel call's result: v0 as a whole 128-bit register (its upper half cleared, as the reference's).
        void ret(R5900Context *ctx, int32_t v)
        {
            ctx->r[2].sd[0] = v;
            ctx->r[2].ud[1] = 0;
        }
    }

    KernelCall kernelCallByName(const std::string &full)
    {
        static const std::map<std::string, KernelCall> names = {
            {"InitSys", KernelCall::InitSys},
            {"InitThread", KernelCall::InitThread},
            {"CreateThread", KernelCall::CreateThread},
            {"StartThread", KernelCall::StartThread},
            {"ExitThread", KernelCall::ExitThread},
            {"ExitDeleteThread", KernelCall::ExitDeleteThread},
            {"TerminateThread", KernelCall::TerminateThread},
            {"iTerminateThread", KernelCall::iTerminateThread},
            {"DeleteThread", KernelCall::DeleteThread},
            {"ChangeThreadPriority", KernelCall::ChangeThreadPriority},
            {"iChangeThreadPriority", KernelCall::iChangeThreadPriority},
            {"RotateThreadReadyQueue", KernelCall::RotateThreadReadyQueue},
            {"iRotateThreadReadyQueue", KernelCall::iRotateThreadReadyQueue},
            {"ReleaseWaitThread", KernelCall::ReleaseWaitThread},
            {"iReleaseWaitThread", KernelCall::iReleaseWaitThread},
            {"GetThreadId", KernelCall::GetThreadId},
            {"ReferThreadStatus", KernelCall::ReferThreadStatus},
            {"iReferThreadStatus", KernelCall::iReferThreadStatus},
            {"SleepThread", KernelCall::SleepThread},
            {"WakeupThread", KernelCall::WakeupThread},
            {"iWakeupThread", KernelCall::iWakeupThread},
            {"CancelWakeupThread", KernelCall::CancelWakeupThread},
            {"iCancelWakeupThread", KernelCall::iCancelWakeupThread},
            {"SuspendThread", KernelCall::SuspendThread},
            {"iSuspendThread", KernelCall::iSuspendThread},
            {"ResumeThread", KernelCall::ResumeThread},
            {"iResumeThread", KernelCall::iResumeThread},
            {"CreateSema", KernelCall::CreateSema},
            {"DeleteSema", KernelCall::DeleteSema},
            {"iDeleteSema", KernelCall::iDeleteSema},
            {"SignalSema", KernelCall::SignalSema},
            {"iSignalSema", KernelCall::iSignalSema},
            {"WaitSema", KernelCall::WaitSema},
            {"PollSema", KernelCall::PollSema},
            {"iPollSema", KernelCall::iPollSema},
            {"ReferSemaStatus", KernelCall::ReferSemaStatus},
            {"iReferSemaStatus", KernelCall::iReferSemaStatus},
            {"AddIntcHandler", KernelCall::AddIntcHandler},
            {"AddIntcHandler2", KernelCall::AddIntcHandler2},
            {"RemoveIntcHandler", KernelCall::RemoveIntcHandler},
            {"AddDmacHandler", KernelCall::AddDmacHandler},
            {"AddDmacHandler2", KernelCall::AddDmacHandler2},
            {"RemoveDmacHandler", KernelCall::RemoveDmacHandler},
            {"EnableIntc", KernelCall::EnableIntc},
            {"DisableIntc", KernelCall::DisableIntc},
            {"EnableDmac", KernelCall::EnableDmac},
            {"DisableDmac", KernelCall::DisableDmac},
            {"iEnableIntc", KernelCall::iEnableIntc},
            {"iDisableIntc", KernelCall::iDisableIntc},
            {"iEnableDmac", KernelCall::iEnableDmac},
            {"iDisableDmac", KernelCall::iDisableDmac},
            {"FlushCache", KernelCall::FlushCache},
            {"SyncDCache", KernelCall::FlushCache},
            {"iSyncDCache", KernelCall::iFlushCache},
            {"InvalidDCache", KernelCall::FlushCache},
            {"iInvalidDCache", KernelCall::iFlushCache},
            {"iFlushCache", KernelCall::iFlushCache},
            {"EnableCache", KernelCall::EnableCache},
            {"DisableCache", KernelCall::DisableCache},
            {"EndOfHeap", KernelCall::EndOfHeap},
            {"GetMemorySize", KernelCall::GetMemorySize},
            {"GsGetIMR", KernelCall::GsGetIMR},
            {"GsPutIMR", KernelCall::GsPutIMR},
            {"iGsGetIMR", KernelCall::iGsGetIMR},
            {"iGsPutIMR", KernelCall::iGsPutIMR},
            {"SetGsCrt", KernelCall::SetGsCrt},
            {"ResetEE", KernelCall::ResetEE},
            {"GetOsdConfigParam", KernelCall::GetOsdConfigParam},
            {"SetOsdConfigParam", KernelCall::SetOsdConfigParam},
            {"GetOsdConfigParam2", KernelCall::GetOsdConfigParam2},
            {"SetOsdConfigParam2", KernelCall::SetOsdConfigParam2},
            {"SetVSyncFlag", KernelCall::SetVSyncFlag},
            {"SetAlarm", KernelCall::SetAlarm},
            {"iSetAlarm", KernelCall::iSetAlarm},
            {"ReleaseAlarm", KernelCall::ReleaseAlarm},
            {"iReleaseAlarm", KernelCall::iReleaseAlarm},
        };
        std::string name = full;
        if (name.rfind("ps2_", 0) == 0) // the reference's names for the kernel's own wrappers ("ps2__EnableIntc")
            name.erase(0, 4);
        while (!name.empty() && name[0] == '_')
            name.erase(0, 1);
        auto it = names.find(name);
        return it == names.end() ? KernelCall::None : it->second;
    }

    KernelCall kernelCallBySyscall(int32_t number)
    {
        static const std::map<int32_t, KernelCall> numbers = {
            {1, KernelCall::ResetEE},
            {2, KernelCall::SetGsCrt},
            {16, KernelCall::AddIntcHandler},
            {17, KernelCall::RemoveIntcHandler},
            {18, KernelCall::AddDmacHandler},
            {19, KernelCall::RemoveDmacHandler},
            {20, KernelCall::EnableIntc},
            {21, KernelCall::DisableIntc},
            {22, KernelCall::EnableDmac},
            {23, KernelCall::DisableDmac},
            {-26, KernelCall::iEnableIntc},
            {-27, KernelCall::iDisableIntc},
            {-28, KernelCall::iEnableDmac},
            {-29, KernelCall::iDisableDmac},
            {32, KernelCall::CreateThread},
            {33, KernelCall::DeleteThread},
            {34, KernelCall::StartThread},
            {35, KernelCall::ExitThread},
            {36, KernelCall::ExitDeleteThread},
            {37, KernelCall::TerminateThread},
            {-38, KernelCall::iTerminateThread},
            {41, KernelCall::ChangeThreadPriority},
            {-42, KernelCall::iChangeThreadPriority},
            {43, KernelCall::RotateThreadReadyQueue},
            {-44, KernelCall::iRotateThreadReadyQueue},
            {45, KernelCall::ReleaseWaitThread},
            {-46, KernelCall::iReleaseWaitThread},
            {47, KernelCall::GetThreadId},
            {-47, KernelCall::GetThreadId},
            {48, KernelCall::ReferThreadStatus},
            {-49, KernelCall::iReferThreadStatus},
            {50, KernelCall::SleepThread},
            {51, KernelCall::WakeupThread},
            {-52, KernelCall::iWakeupThread},
            {53, KernelCall::CancelWakeupThread},
            {-54, KernelCall::iCancelWakeupThread},
            {55, KernelCall::SuspendThread},
            {-56, KernelCall::iSuspendThread},
            {57, KernelCall::ResumeThread},
            {-58, KernelCall::iResumeThread},
            {62, KernelCall::EndOfHeap},
            {64, KernelCall::CreateSema},
            {65, KernelCall::DeleteSema},
            {66, KernelCall::SignalSema},
            {-67, KernelCall::iSignalSema},
            {68, KernelCall::WaitSema},
            {69, KernelCall::PollSema},
            {-70, KernelCall::iPollSema},
            {71, KernelCall::ReferSemaStatus},
            {-72, KernelCall::iReferSemaStatus},
            {74, KernelCall::SetOsdConfigParam},
            {75, KernelCall::GetOsdConfigParam},
            {97, KernelCall::EnableCache},
            {98, KernelCall::DisableCache},
            {100, KernelCall::FlushCache},
            {-104, KernelCall::iFlushCache},
            {110, KernelCall::SetOsdConfigParam2},
            {111, KernelCall::GetOsdConfigParam2},
            {112, KernelCall::GsGetIMR},
            {-112, KernelCall::iGsGetIMR},
            {113, KernelCall::GsPutIMR},
            {-113, KernelCall::iGsPutIMR},
            {115, KernelCall::SetVSyncFlag},
            {127, KernelCall::GetMemorySize},
            {252, KernelCall::SetAlarm},
            {253, KernelCall::ReleaseAlarm},
            {-254, KernelCall::iSetAlarm},
            {-255, KernelCall::iReleaseAlarm},
        };
        auto it = numbers.find(number);
        return it == numbers.end() ? KernelCall::None : it->second;
    }

    const char *librarySyscall(int32_t number)
    {
        switch (number)
        {
        case 118:
        case -118: return "sceSifDmaStat";
        case 119:
        case -119: return "sceSifSetDma";
        default: return nullptr;
        }
    }

    Dispatcher::Dispatcher(Host &host) : host_(host) { rt_.services = this; }

    void Dispatcher::setFunctions(const BozoFunctionEntry *table, size_t count, const BozoResumeEntry *resume,
                                  size_t resumeCount)
    {
        rt_.functions.setGenerated(table, count);
        rt_.functions.setResume(resume, resumeCount);
    }

    void Dispatcher::bindKernelCall(uint32_t address, KernelCall call)
    {
        kernelCalls_[address] = call;
        rt_.functions.setOverride(address, &Dispatcher::kernelEntry);
    }

    void Dispatcher::bindLibrary(uint32_t address) { rt_.functions.setOverride(address, &Dispatcher::libraryEntry); }

    void Dispatcher::boot(uint32_t entry, uint32_t sp) { kernel_.boot(entry, sp); }

    void Dispatcher::setNow(R5900Context *ctx, uint64_t cycle)
    {
        if (inGuest_ && (ctx || currentFrame_))
            (ctx ? ctx : &currentFrame_->ctx)->cycles = cycle;
        else
            cycle_ = cycle;
    }

    uint64_t Dispatcher::checkpointsSince() const
    {
        const uint64_t now = inGuest_ && currentFrame_ ? currentFrame_->ctx.checkpoints : checkpoints_;
        return now - outcallCheckpoints_;
    }

    void Dispatcher::markOutcallEnd(const R5900Context *ctx)
    {
        if (ownContext(ctx))
            return; // a copied context's checkpoints do not belong to the running thread
        outcallCheckpoints_ = inGuest_ ? ctx->checkpoints : checkpoints_;
    }

    void Dispatcher::stop(R5900Context *ctx, uint32_t pc)
    {
        ctx->pc = pc;
        ++stops;
        if constexpr (kJumpStopsAvailable)
            if (stopJump_)
                __builtin_longjmp(stopJump_, 1);
        throw StopGuest{};
    }

    void Dispatcher::beginOutcall(R5900Context *ctx)
    {
        ++outcallDepth_;
        ctx->outcall = outcallDepth_;
        updateLimit(ctx);
    }

    void Dispatcher::endOutcall(R5900Context *ctx)
    {
        if (outcallDepth_)
            --outcallDepth_;
        ctx->outcall = outcallDepth_;
    }

    void Dispatcher::leave(R5900Context *ctx, uint32_t pc)
    {
        if (!outcallDepth_)
            stop(ctx, pc);
        if (ownContext(ctx))
            host_.fault(*this, ctx, std::format("guest code an override runs on a context of its own blocked at 0x{:x} "
                                                "(only the thread's own context can leave)", pc));
        ctx->pc = pc;
        ctx->leaving = 1;
        ctx->cycleLimit = 0; // every checkpoint returns from here on
        deferredPc_ = pc;
        rt_.stopDeferred = true;
    }

    bool Dispatcher::takeDeferredStop(R5900Context *ctx, uint32_t &pc)
    {
        if (!rt_.stopDeferred)
            return false;
        rt_.stopDeferred = false;
        ctx->leaving = 0;
        pc = deferredPc_;
        return true;
    }

    bool Dispatcher::eventDue(const R5900Context *ctx, uint64_t cycle)
    {
        return pinned ? host_.eventPinned(*this, ctx) : cycle >= kernel_.nextEvent();
    }

    void Dispatcher::takeEvents(uint64_t cycle)
    {
        if (pinned)
            kernel_.processNextEvent();
        else
            kernel_.processEvents(cycle);
    }

    bool Dispatcher::mustStop(const R5900Context *ctx, uint64_t cycle)
    {
        if (eventDue(ctx, cycle))
            return true;
        if (current_ && current_->depth() == 0 && cycle >= sliceStart_ + kTimeSlice && kernel_.sliceContender())
            return true;
        // A queued handler or a thread switch waits while a handler runs (it starts when the handler has returned).
        return current_ && current_->depth() == 0 && (kernel_.handlerQueuedFor(current_->id) || kernel_.reschedulePending());
    }

    void Dispatcher::updateLimit(R5900Context *ctx)
    {
        if (outcallDepth_ && (rt_.stopDeferred || pinned))
        {
            // Inside a native out-call (kernel.md section 3b). Pinned: guest code leaves it where the reference's did
            // (the host's deadline); free: as anywhere (below), an event due or a switch makes it leave.
            ctx->cycleLimit = traceCheckpoints || timerPending_ || rt_.stopDeferred ? 0 : host_.outcallDeadline(*this);
            return;
        }
        if (traceCheckpoints || timerPending_ ||
            (current_ && current_->depth() == 0 && (kernel_.handlerQueuedFor(current_->id) || kernel_.reschedulePending())) ||
            (pinned && host_.eventPinnedSoon(*this)))
            ctx->cycleLimit = 0;
        else
        {
            ctx->cycleLimit = pinned ? ~0ull : kernel_.nextEvent();
            if (current_ && current_->depth() == 0 && kernel_.sliceContender() && sliceStart_ + kTimeSlice < ctx->cycleLimit)
                ctx->cycleLimit = sliceStart_ + kTimeSlice;
        }
    }

    Frame &Dispatcher::stackOnCurrent(const QueuedHandler &h)
    {
        QueuedHandler q = h;
        q.sequence = kernel_.sequence();
        Frame &f = kernel_.stackOn(*current_, q);
        host_.invoked(*this, *current_, f, true);
        return f;
    }

    // ---- Out-calls ---------------------------------------------------------------------------------------------

    void Dispatcher::kernelEntry(uint8_t *, R5900Context *ctx, Runtime *rt)
    {
        Dispatcher &d = self(rt);
        const uint32_t target = ctx->pc;
        const KernelCall call = d.kernelCalls_[target];
        d.host_.kernelCallBegin(d, ctx, target, 1);
        const bool stopping = d.kernelCall(call, ctx);
        d.host_.kernelCallEnd(d, ctx, target, stopping);
        d.markOutcallEnd(ctx);
        if (stopping)
            d.leave(ctx, ctx->r[31].uw[0]); // inside a native out-call: deferred (kernel.md section 3b)
        d.updateLimit(ctx);
    }

    void Dispatcher::libraryEntry(uint8_t *, R5900Context *ctx, Runtime *rt)
    {
        Dispatcher &d = self(rt);
        if (d.outcallDepth_ && rt->stopDeferred && !d.ownContext(ctx))
            d.host_.fault(d, ctx, std::format("an out-call at 0x{:x} after a stop deferred inside a native out-call (depth {}, "
                                              "deferred pc 0x{:x})",
                                              ctx->pc, d.outcallDepth_, d.deferredPc_));
        d.host_.libraryCall(d, ctx, ctx->pc);
        d.markOutcallEnd(ctx);
        d.updateLimit(ctx);
    }

    void Dispatcher::syscall(uint8_t *, R5900Context *ctx, Runtime *, uint32_t)
    {
        const int32_t number = ctx->r[3].sw[0];
        const uint32_t at = ctx->pc + 4; // a syscall is known by its return address (the log's target)
        const KernelCall call = kernelCallBySyscall(number);
        const char *library = librarySyscall(number);
        if (number != 60 && number != 61 && call == KernelCall::None && !library)
        {
            host_.fault(*this, ctx, std::format("syscall {} at 0x{:x}: no native kernel service has this number", number,
                                                ctx->pc));
            return;
        }
        host_.kernelCallBegin(*this, ctx, at, 3);
        bool stopping = false;
        if (number == 60) // SetupThread(gp, stack, stack size, args, root): the main thread's stack
            ret(ctx, static_cast<int32_t>(kernel_.threadSetup(arg(ctx, 1), arg(ctx, 2), arg(ctx, 0))));
        else if (number == 61) // SetupHeap(start, size): the heap starts at the end of the program, aligned to 16 bytes
        {
            heapStart_ = (arg(ctx, 0) + 15u) & ~15u;
            heapSize_ = static_cast<int32_t>(arg(ctx, 1));
            ret(ctx, static_cast<int32_t>(heapStart_));
        }
        else if (call != KernelCall::None)
        {
            syscall_ = number;
            stopping = kernelCall(call, ctx);
            syscall_ = 0;
        }
        else if (!host_.librarySyscall(*this, ctx, library))
        {
            host_.fault(*this, ctx, std::format("syscall {} ({}) at 0x{:x}: the host has no native answer", number,
                                                library, ctx->pc));
            return;
        }
        host_.kernelCallEnd(*this, ctx, at, stopping);
        markOutcallEnd(ctx);
        if (stopping)
        {
            // The thread goes on after the syscall; after a libkernel wrapper's (`syscall; jr ra`), at its return
            // address, the only resume entry there.
            uint32_t next = at, word = 0;
            if (const uint8_t *p = rt_.memory.hostPointer(at, 4))
            {
                std::memcpy(&word, p, 4);
                if (word == 0x03E00008u)
                    next = ctx->r[31].uw[0];
            }
            leave(ctx, next);
        }
        updateLimit(ctx);
    }

    void Dispatcher::vu0CallMicroprogram(uint8_t *, R5900Context *ctx, Runtime *, uint32_t address)
    {
        host_.vu0Microprogram(*this, ctx, address);
        markOutcallEnd(ctx);
        updateLimit(ctx);
    }

    void Dispatcher::ioRead(R5900Context *ctx, Runtime *, uint32_t address, uint32_t size, uint64_t value[2])
    {
        host_.ioRead(*this, ctx, address, size, value);
        markOutcallEnd(ctx);
        updateLimit(ctx);
    }

    void Dispatcher::ioWrite(R5900Context *ctx, Runtime *, uint32_t address, uint32_t size, const uint64_t value[2])
    {
        host_.ioWrite(*this, ctx, address, size, value);
        markOutcallEnd(ctx);
        updateLimit(ctx);
    }

    bool Dispatcher::cop0Condition(R5900Context *ctx, Runtime *) { return host_.cop0Condition(*this, ctx); }

    void Dispatcher::unknownTarget(uint8_t *, R5900Context *ctx, Runtime *, uint32_t target)
    {
        host_.fault(*this, ctx, std::format("jump to 0x{:x}: no generated code and no override there", target));
    }
    void Dispatcher::resumeFailed(uint8_t *, R5900Context *ctx, Runtime *, uint32_t pc)
    {
        host_.fault(*this, ctx, std::format("resume at 0x{:x}: not a label of its function", pc));
    }
    void Dispatcher::breakpoint(uint8_t *, R5900Context *ctx, Runtime *, uint32_t code)
    {
        host_.fault(*this, ctx, std::format("break 0x{:x} at 0x{:x}", code, ctx->pc));
    }
    void Dispatcher::trap(uint8_t *, R5900Context *ctx, Runtime *)
    {
        host_.fault(*this, ctx, std::format("trap at 0x{:x}", ctx->pc));
    }
    void Dispatcher::unimplemented(uint8_t *, R5900Context *ctx, Runtime *, uint32_t word)
    {
        host_.fault(*this, ctx, std::format("untranslated instruction 0x{:08x} at 0x{:x}", word, ctx->pc));
    }
    void Dispatcher::eret(uint8_t *, R5900Context *ctx, Runtime *)
    {
        uint32_t &status = rt_.cop0Status;
        if (status & kStatusERL)
        {
            status &= ~kStatusERL;
            ctx->pc = errorEpc_;
        }
        else if (status & kStatusEXL)
        {
            status &= ~kStatusEXL;
            ctx->pc = epc_;
        }
        else
            host_.fault(*this, ctx, std::format("eret at 0x{:x} outside an exception level", ctx->pc));
    }
    uint32_t Dispatcher::perfCounter(const R5900Context *ctx, int counter) const
    {
        const uint64_t running = pccr_ & kPccrCountEnable ? now(ctx) - perfSince_ : 0;
        return pcr_[counter] + static_cast<uint32_t>(running);
    }
    uint32_t Dispatcher::cop0Read(R5900Context *ctx, Runtime *, uint32_t reg)
    {
        switch (reg)
        {
        case 9: return static_cast<uint32_t>(now(ctx)) + countOffset_;
        case kCop0Pccr: return pccr_;
        case kCop0Pcr0: return perfCounter(ctx, 0);
        case kCop0Pcr1: return perfCounter(ctx, 1);
        case kCop0Epc: return epc_;
        case kCop0ErrorEpc: return errorEpc_;
        default: break;
        }
        host_.fault(*this, ctx, std::format("mfc0 {} at 0x{:x}", reg, ctx->pc));
        return 0;
    }
    void Dispatcher::cop0Write(R5900Context *ctx, Runtime *, uint32_t reg, uint32_t value)
    {
        switch (reg)
        {
        case kCop0Pccr:
            pcr_[0] = perfCounter(ctx, 0);
            pcr_[1] = perfCounter(ctx, 1);
            perfSince_ = now(ctx);
            pccr_ = value;
            return;
        case kCop0Pcr0:
        case kCop0Pcr1:
        {
            const int written = reg == kCop0Pcr0 ? 0 : 1;
            pcr_[1 - written] = perfCounter(ctx, 1 - written);
            pcr_[written] = value;
            perfSince_ = now(ctx);
            return;
        }
        case 9: countOffset_ = value - static_cast<uint32_t>(now(ctx)); return; // Count (Bully's timer, 0x2102e0)
        case kCop0Epc: epc_ = value; return;
        case kCop0ErrorEpc: errorEpc_ = value; return;
        default: break;
        }
        host_.fault(*this, ctx, std::format("mtc0 {} at 0x{:x}", reg, ctx->pc));
    }
    uint32_t Dispatcher::vu0ControlRead(R5900Context *ctx, Runtime *, uint32_t reg)
    {
        // VPU-STAT: no VU is ever running. Native VU0 microprograms finish inside the VCALLMS that starts them, and VU1's
        // work is the port's (drawn natively when its transfer starts), so a game polling for either sees them idle.
        // FBRST reads 0 as well: its force-break and reset bits clear themselves, and the debug and trap enables (DE, TE)
        // are not kept (nothing breaks or traps). libvu0's sceVpu0Reset and libgraph's sceGsResetPath read it to set a
        // reset bit (Shrek SuperSlam, 0x2b6630).
        if (reg == 29 || reg == 28)
            return 0;
        host_.fault(*this, ctx, std::format("cfc2 {} at 0x{:x}", reg, ctx->pc));
        return 0;
    }
    void Dispatcher::vu0ControlWrite(R5900Context *ctx, Runtime *, uint32_t reg, uint32_t)
    {
        // FBRST: a VU reset or force break has nothing to stop or clear, no VU is ever running.
        if (reg == 28)
            return;
        host_.fault(*this, ctx, std::format("ctc2 {} at 0x{:x}", reg, ctx->pc));
    }

    // ---- Checkpoints ---------------------------------------------------------------------------------------------

    void Dispatcher::yield(uint8_t *, R5900Context *ctx, Runtime *)
    {
        if (traceCheckpoints)
        {
            static uint64_t last = 0;
            std::printf("    checkpoint -> 0x%x at cycle %llu (#%llu) +%lld\n", ctx->pc,
                        static_cast<unsigned long long>(ctx->cycles), static_cast<unsigned long long>(ctx->checkpoints),
                        static_cast<long long>(ctx->cycles - last));
            last = ctx->cycles;
        }
        recentPcs_[recentNext_++ & 63u] = ctx->pc;
        if (timerPending_)
        {
            ctx->cycles += timerPending_;
            timerPending_ = 0;
        }
        // Inside a native out-call (kernel.md section 3b): guest code leaves it (the stop deferred to its end, the
        // checkpoints returning) where the reference's left: pinned, at the host's point; free, when an event is due or
        // a switch or handler waits (as a stop anywhere else). Events are not taken in place there.
        if (ownContext(ctx))
        {
            // Guest code on an override's own context (kernel.md section 3b): it runs on to its return; the events
            // due wait for the thread's own code (its next checkpoint, or the override's end).
            ctx->cycleLimit = ~0ull;
            return;
        }
        if (outcallDepth_)
        {
            if (rt_.stopDeferred)
            {
                ctx->leaving = 1;
                ctx->cycleLimit = 0;
                return;
            }
            const bool leaveNow = pinned ? host_.outcallLeave(*this, ctx) : mustStop(ctx, ctx->cycles);
            if (leaveNow)
            {
                leave(ctx, ctx->pc);
                return;
            }
            updateLimit(ctx);
            return;
        }
        // Inner calls in progress, at an inner call and at an inner call's return (kernel.md section 3): the events
        // due are taken in place, guest code's frames kept, with the dispatcher's start of guest code charged; guest
        // code stops only when they call for it (a handler to run, another thread to run), at once at a checkpoint
        // or an inner return, at the call's return when they were taken at the inner call itself (match1p
        // #14757679, #18297743, #18359662). Nothing else stops guest code inside inner calls.
        if (ctx->stopDue && ctx->inPlace != 2)
        {
            ctx->stopDue = 0;
            stop(ctx, ctx->pc);
        }
        const bool inPlace = ctx->noStop || ctx->inPlace;
        while (inPlace && !ctx->stopDue && current_ && !current_->pseudo &&
               !(current_->depth() == 0 && ctx->cycles >= sliceStart_ + kTimeSlice && kernel_.sliceContender()) &&
               eventDue(ctx, ctx->cycles))
        {
            kernel_.setOrigin(kOriginEvents);
            takeEvents(ctx->cycles);
            if ((current_->depth() == 0 && kernel_.handlerQueuedFor(current_->id)) || kernel_.best() != current_->id)
            {
                if (ctx->inPlace != 2)
                    stop(ctx, ctx->pc);
                ctx->stopDue = 1;
                ctx->cycleLimit = 0; // the next checkpoint or inner return stops
                return;
            }
            ctx->cycles += kDispatchCycles;
            ++ctx->checkpoints;
            ++dispatches;
        }
        if (ctx->noStop)
        {
            updateLimit(ctx);
            return;
        }
        if (mustStop(ctx, ctx->cycles))
        {
            // The end of a time slice: the thread gives way to the next one of its priority (no operation recorded).
            if (current_ && current_->depth() == 0 && ctx->cycles >= sliceStart_ + kTimeSlice &&
                kernel_.sliceContender() && !eventDue(ctx, ctx->cycles))
                kernel_.deschedule(true);
            stop(ctx, ctx->pc);
        }
        updateLimit(ctx);
    }

    // A jump through a register goes back to the dispatcher, which runs on from the target (the jumping function's
    // frame and every frame below it are gone: their returns come back to the dispatcher too).
    bool Dispatcher::jump(uint8_t *, R5900Context *ctx, Runtime *, uint32_t target)
    {
        // Inside a native out-call (kernel.md section 3b): a jump through a register leaves the override too (its frames
        // are gone, as anywhere), the stop deferred to the override's return and the dispatcher then running on from
        // the target; a return to ra by an invocation that recursed or called its own labels is a plain return there
        // (hierTraverseAsm's, inside TMB's hier override).
        if (outcallDepth_)
        {
            if (target == ctx->r[31].uw[0] || ownContext(ctx))
                return false; // an override's own context: the generated code makes the jump (it cannot leave)
            ++jumps;
            leave(ctx, target);
            return true;
        }
        ++jumps;
        stop(ctx, target);
    }

    // ---- The dispatcher's loop -----------------------------------------------------------------------------------

    Thread *Dispatcher::choose()
    {
        for (;;)
        {
            // A handler interrupted on a thread of its own goes on first.
            for (auto &[id, t] : kernel_.threads())
                if (t->pseudo && t->frames.size() > 1)
                {
                    kernel_.setRunning(id);
                    return t.get();
                }
            // The thread to run: the scheduler's choice. A library's completion of its wait runs first (it may block
            // it again); then a queued handler is stacked on it (on a thread of its own if no thread is ready).
            const int32_t b = kernel_.best();
            Thread *t = b ? kernel_.thread(b) : nullptr;
            if (t)
            {
                kernel_.setRunning(b);
                if (t->completionDue)
                {
                    t->completionDue = false;
                    kernel_.setOrigin(kOriginResume);
                    host_.waitCompleted(*this, *t);
                    continue;
                }
            }
            if (kernel_.handlerQueuedFor(t ? t->id : 0))
            {
                Thread *on = t ? t : &kernel_.pseudoThread();
                kernel_.setRunning(on->id);
                Frame &h = kernel_.stackHandler(*on);
                ++handlersRun;
                host_.invoked(*this, *on, h, false);
                return on;
            }
            return t;
        }
    }

    void Dispatcher::idleUntilEvent()
    {
        if (pinned)
        {
            // Every thread waits: nothing passes a checkpoint until the next event, taken here.
            host_.idle(*this, cycle_, cycle_);
            kernel_.setOrigin(kOriginEvents);
            kernel_.processNextEvent();
            return;
        }
        const uint64_t to = kernel_.nextEvent();
        host_.idle(*this, cycle_, to);
        if (to > cycle_)
            cycle_ = to;
    }

    void Dispatcher::run()
    {
        for (;;)
        {
            kernel_.releaseRetired(); // no frame is being run: what the last one's kernel calls took away can go
            if (safePointDue.load(std::memory_order_relaxed))
            {
                safePointDue.store(false, std::memory_order_relaxed);
                if (safePoint)
                    safePoint();
            }
            kernel_.setOrigin(kOriginEvents);
            if (pinned)
                while (eventDue(nullptr, cycle_))
                    takeEvents(cycle_);
            else
                kernel_.processEvents(cycle_);
            const uint64_t picks = kernel_.picks();
            Thread *t = choose();
            // A time slice runs from the decision that picked the thread out of the ready queue (a handler stacked on
            // the running thread does not start a new one).
            if (kernel_.picks() != picks)
                sliceStart_ = cycle_;
            if (!t)
            {
                idleUntilEvent();
                continue;
            }
            cycle_ += kDispatchCycles;
            ++checkpoints_;
            ++dispatches;
            // Starting guest code is a checkpoint: an event due by now is processed first, and the choice made again.
            if (eventDue(nullptr, cycle_))
                continue;
            const uint32_t depth = t->depth();
            if (!started_ || t->id != lastThread_ || depth != lastDepth_)
            {

                uint16_t reason = kSwitchOther;
                uint32_t waitReason = 0, waitObject = 0;
                uint64_t token = 0;
                Thread *from = kernel_.thread(lastThread_);
                if (!started_)
                    reason = kSwitchStart;
                else if (lastHandlerEnded_ && t->id == lastThread_ && depth + 1 == lastDepth_)
                    reason = kSwitchHandlerEnd;
                else if (t->id == lastThread_ && depth == lastDepth_ + 1)
                    reason = kSwitchHandlerStart;
                else if (lastHandlerEnded_)
                    reason = kSwitchHandlerEnd;
                else if (!from)
                    reason = kSwitchDeleted;
                else
                    switch (from->state)
                    {
                    case ThreadState::Waiting:
                        reason = kSwitchBlocked;
                        waitReason = from->waitReason;
                        waitObject = from->waitObject;
                        token = from->waitToken;
                        break;
                    case ThreadState::Ready:
                    case ThreadState::Running: reason = kSwitchPreempted; break;
                    case ThreadState::Dormant: reason = kSwitchEnded; break;
                    case ThreadState::Suspended:
                    case ThreadState::WaitSuspended: reason = kSwitchSuspended; break;
                    }
                host_.switched(*this, started_ ? lastThread_ : 0, started_ ? lastDepth_ : 0, t->id, depth, reason,
                               waitReason, waitObject, token);
            }
            started_ = true;
            Frame &f = t->top();
            if (traceCheckpoints)
                std::printf("    dispatch -> thread %d depth %u pc 0x%x at cycle %llu\n", t->id, depth, f.ctx.pc,
                            static_cast<unsigned long long>(cycle_));
            host_.resuming(*this, *t, f, depth);
            runFrame(*t, f);
        }
    }

    void Dispatcher::enter(R5900Context *ctx)
    {
        const uint32_t pc = ctx->pc;
        if (RecompiledFunction o = rt_.functions.override(pc))
        {
            rt_.tailCall = true; // not a call made by guest code (the dispatcher runs the thread on at an out-call)
            o(rt_.memory.flat(), ctx, &rt_);
            rt_.tailCall = false;
            ctx->pc = ctx->r[31].uw[0]; // an out-call at the bottom returns to its caller
            return;
        }
        if (const BozoResumeEntry *e = rt_.functions.resumeEntry(pc))
        {
            e->resume(rt_.memory.flat(), ctx, &rt_);
            return;
        }
        host_.fault(*this, ctx, std::format("no code at 0x{:x}", pc));
    }

    // Its own function, not inlined: after the jump back nothing of runFrame's locals is relied on (only what was set
    // before the __builtin_setjmp and not changed since: this and ctx).
    __attribute__((noinline)) bool Dispatcher::enterCatchingStops(R5900Context *ctx)
    {
        void *buf[5];
        if (__builtin_setjmp(buf))
        {
            stopJump_ = nullptr;
            return false;
        }
        stopJump_ = buf;
        struct Clear // an exception passing through (a host ending the run) leaves no jump target behind
        {
            void **&p;
            ~Clear() { p = nullptr; }
        } clear{stopJump_};
        updateLimit(ctx);
        enter(ctx);
        return ctx->pc == 0;
    }

    void Dispatcher::runFrame(Thread &t, Frame &f)
    {
        current_ = &t;
        currentFrame_ = &f;
        R5900Context *ctx = &f.ctx;
        rt_.cop0Status = f.status;
        ctx->cycles = cycle_;
        ctx->checkpoints = checkpoints_;
        inGuest_ = true;
        lastHandlerEnded_ = false;
        bool ended = false;
        if (jumpStops && kJumpStopsAvailable)
            ended = enterCatchingStops(ctx);
        else
            try
            {
                updateLimit(ctx);
                // Guest code runs until it stops or the bottom function returns: then into a function whose frame is
                // gone (the dispatcher goes on there, at ctx->pc, as after any stop), or to 0 (the thread or handler
                // ends).
                enter(ctx);
                ended = ctx->pc == 0;
            }
            catch (const StopGuest &)
            {
            }
        inGuest_ = false;
        ctx->noStop = 0; // a stop or a return to the dispatcher ends every inner call (their return stack is gone)
        ctx->inPlace = 0;
        ctx->stopDue = 0;
        cycle_ = ctx->cycles;
        checkpoints_ = ctx->checkpoints;
        f.status = rt_.cop0Status;
        f.ran = true;
        if (keepStopWords)
            toWords(f.ctx, f.status, f.last);
        lastThread_ = t.id;
        lastDepth_ = t.depth();
        current_ = nullptr;
        currentFrame_ = nullptr;
        if (!ended)
            return;
        if (t.depth() > 0)
        {
            host_.invokeEnded(*this, t, f);
            if (f.completion)
            {
                kernel_.setOrigin(kOriginHandlerEnd);
                host_.handlerCompleted(*this, t, f);
            }
            kernel_.endHandler(t);
            lastHandlerEnded_ = true;
        }
        else
        {
            kernel_.setOrigin(kOriginDispatcher);
            kernel_.exitThread(t.id, false);
            kernel_.setOrigin(kOriginThreadEnd);
            host_.threadEnded(*this, t);
        }
    }

    // ---- The native frame boundary --------------------------------------------------------------------------------

    void Dispatcher::frameCompleted()
    {
        ++framesCompleted_;
        if (vsyncFlag_)
            if (uint8_t *p = rt_.memory.hostPointer(vsyncFlag_, 4))
            {
                const uint32_t one = 1;
                std::memcpy(p, &one, 4);
            }
        if (vsyncCsr_)
            if (uint8_t *p = rt_.memory.hostPointer(vsyncCsr_, 8))
            {
                const uint64_t field = (framesCompleted_ & 1u) << 13;
                std::memcpy(p, &field, 8);
            }
        if (syncVCallback_ && !syncVAtVblank_)
        {
            QueuedHandler h;
            h.kind = kInvokeGsCallback;
            h.pc = syncVCallback_;
            h.a[0] = 2; // INTC cause of the vblank's start, what libgraph's handler receives
            h.gp = syncVGp_;
            kernel_.queue(h);
        }
    }

    uint32_t Dispatcher::setSyncVCallback(uint32_t pc, uint32_t gp)
    {
        const uint32_t old = syncVCallback_;
        syncVCallback_ = pc;
        syncVGp_ = gp;
        updateVblankHandler();
        return old;
    }

    void Dispatcher::setSyncVAtVblank(bool on)
    {
        syncVAtVblank_ = on;
        updateVblankHandler();
    }

    void Dispatcher::updateVblankHandler()
    {
        QueuedHandler h;
        if (syncVAtVblank_ && syncVCallback_)
        {
            h.kind = kInvokeGsCallback;
            h.pc = syncVCallback_;
            h.a[0] = 2;
            h.gp = syncVGp_;
        }
        kernel_.setVblankHandler(h);
    }

    // ---- Kernel calls ------------------------------------------------------------------------------------------

    bool Dispatcher::kernelCall(KernelCall call, R5900Context *ctx)
    {
        Kernel &k = kernel_;
        uint8_t *ram = rt_.memory.ram();
        auto word = [&](uint32_t address) {
            uint32_t v = 0;
            if (uint8_t *p = rt_.memory.hostPointer(address, 4))
                std::memcpy(&v, p, 4);
            return v;
        };
        (void)ram;
        const int32_t a0 = static_cast<int32_t>(arg(ctx, 0));
        switch (call)
        {
        case KernelCall::InitSys: // libkernel's calls InitThread
            k.changePriority(0, 1, false);
            ret(ctx, 0);
            return false;
        case KernelCall::InitThread:
            // libkernel's own creates its top thread and then gives the caller priority 1: threads a game makes with
            // priority 1 take turns with the main thread (Bully's movie player rotates that queue).
            k.changePriority(0, 1, false);
            ret(ctx, 1);
            return false;
        case KernelCall::CreateThread:
        {
            // ee_thread_t: status, func, stack, stack_size, gp_reg, initial_priority, current_priority, attr, option.
            const uint32_t p = arg(ctx, 0);
            ret(ctx, k.createThread(word(p + 4), word(p + 8), word(p + 12), word(p + 20), word(p + 16), word(p + 28),
                                    word(p + 32)));
            return false;
        }
        case KernelCall::StartThread:
            ret(ctx, k.startThread(a0, arg(ctx, 1), false));
            return k.transfer(false);
        case KernelCall::TerminateThread: ret(ctx, k.terminateThread(a0, false, false)); return false;
        case KernelCall::iTerminateThread: ret(ctx, k.terminateThread(a0, false, true)); return false;
        case KernelCall::DeleteThread: ret(ctx, k.deleteThread(a0, false)); return false;
        case KernelCall::ExitThread:
        case KernelCall::ExitDeleteThread:
            k.exitThread(k.running(), call == KernelCall::ExitDeleteThread);
            return true;
        case KernelCall::ChangeThreadPriority:
            ret(ctx, k.changePriority(a0, arg(ctx, 1), false));
            return k.transfer(false);
        case KernelCall::iChangeThreadPriority: ret(ctx, k.changePriority(a0, arg(ctx, 1), true)); return false;
        case KernelCall::RotateThreadReadyQueue:
            ret(ctx, k.rotateReadyQueue(arg(ctx, 0), false));
            return k.transfer(false);
        case KernelCall::iRotateThreadReadyQueue: ret(ctx, k.rotateReadyQueue(arg(ctx, 0), true)); return false;
        case KernelCall::GetThreadId: ret(ctx, k.running()); return false;
        case KernelCall::SleepThread:
            ret(ctx, k.sleepThread());
            return k.running() == 0;
        case KernelCall::WakeupThread:
            ret(ctx, k.wakeupThread(a0, false));
            return k.transfer(false);
        case KernelCall::iWakeupThread: ret(ctx, k.wakeupThread(a0, true)); return false;
        case KernelCall::CancelWakeupThread: ret(ctx, k.cancelWakeupThread(a0, false)); return false;
        case KernelCall::iCancelWakeupThread: ret(ctx, k.cancelWakeupThread(a0, true)); return false;
        case KernelCall::ReferThreadStatus:
        case KernelCall::iReferThreadStatus:
        {
            const Thread *thread = k.thread(a0 == 0 ? k.running() : a0);
            if (!thread)
            {
                ret(ctx, -1);
                return false;
            }
            constexpr uint32_t states[] = {0x10, 0x02, 0x01, 0x04, 0x08, 0x0c};
            const uint32_t words[] = {states[static_cast<unsigned>(thread->state)], thread->entry,
                thread->stack, thread->stackSize, thread->gp, thread->initPriority, thread->priority,
                thread->attr, thread->option, thread->waitReason, thread->waitObject,
                static_cast<uint32_t>(thread->wakeupCount)};
            if (arg(ctx, 1) == 0)
            {
                ret(ctx, static_cast<int32_t>(words[0]));
                return false;
            }
            uint8_t *out = rt_.memory.hostPointer(arg(ctx, 1), sizeof(words));
            if (!out)
            {
                host_.fault(*this, ctx, "ReferThreadStatus: status buffer outside guest memory");
                return false;
            }
            std::memcpy(out, words, sizeof(words));
            ret(ctx, thread->id);
            return false;
        }
        case KernelCall::ReferSemaStatus:
        case KernelCall::iReferSemaStatus:
        {
            // SemaParam: current count, max count, initial count, waiting threads, attr, option. The id, or -408
            // (KE_UNKNOWN_SEMID) as the other semaphore calls answer an unknown id. Steambot Chronicles' graphics
            // interrupt handlers call the i-form.
            const Semaphore *s = k.findSema(static_cast<int32_t>(a0));
            if (!s)
            {
                ret(ctx, -408);
                return false;
            }
            const uint32_t words[] = {static_cast<uint32_t>(s->count), static_cast<uint32_t>(s->max),
                                      static_cast<uint32_t>(s->init), static_cast<uint32_t>(s->waiters.size()), s->attr,
                                      s->option};
            if (arg(ctx, 1))
            {
                uint8_t *out = rt_.memory.hostPointer(arg(ctx, 1), sizeof(words));
                if (!out)
                {
                    host_.fault(*this, ctx, "ReferSemaStatus: status buffer outside guest memory");
                    return false;
                }
                std::memcpy(out, words, sizeof(words));
            }
            ret(ctx, s->id);
            return false;
        }
        case KernelCall::CreateSema:
        {
            // ee_sema_t: count, max_count, init_count, wait_threads, attr, option.
            const uint32_t p = arg(ctx, 0);
            ret(ctx, k.createSema(static_cast<int32_t>(word(p + 8)), static_cast<int32_t>(word(p + 4)), word(p + 16),
                                  word(p + 20)));
            return false;
        }
        case KernelCall::DeleteSema:
            ret(ctx, k.deleteSema(a0, false));
            return k.transfer(false);
        case KernelCall::iDeleteSema: ret(ctx, k.deleteSema(a0, true)); return false;
        case KernelCall::SignalSema:
            ret(ctx, k.signalSema(a0, false));
            return k.transfer(false);
        case KernelCall::iSignalSema: ret(ctx, k.signalSema(a0, true)); return false;
        case KernelCall::WaitSema:
        {
            const int32_t id = k.thread(k.running()) ? a0 : a0;
            ret(ctx, k.waitSema(id));
            return k.running() == 0;
        }
        case KernelCall::PollSema:
        case KernelCall::iPollSema: ret(ctx, k.pollSema(a0)); return false;
        case KernelCall::AddIntcHandler:
        case KernelCall::AddIntcHandler2:
            ret(ctx, k.addHandler(false, arg(ctx, 0), arg(ctx, 1), static_cast<int32_t>(arg(ctx, 2)), arg(ctx, 3),
                                  ctx->r[28].uw[0], ctx->r[29].uw[0]));
            return false;
        case KernelCall::AddDmacHandler:
        case KernelCall::AddDmacHandler2:
            ret(ctx, k.addHandler(true, arg(ctx, 0), arg(ctx, 1), static_cast<int32_t>(arg(ctx, 2)), arg(ctx, 3),
                                  ctx->r[28].uw[0], ctx->r[29].uw[0]));
            return false;
        case KernelCall::RemoveIntcHandler: ret(ctx, k.removeHandler(false, arg(ctx, 0), static_cast<int32_t>(arg(ctx, 1)))); return false;
        case KernelCall::RemoveDmacHandler: ret(ctx, k.removeHandler(true, arg(ctx, 0), static_cast<int32_t>(arg(ctx, 1)))); return false;
        case KernelCall::EnableIntc:
        case KernelCall::iEnableIntc: ret(ctx, k.causeEnable(false, arg(ctx, 0), true)); return false;
        case KernelCall::DisableIntc:
        case KernelCall::iDisableIntc: ret(ctx, k.causeEnable(false, arg(ctx, 0), false)); return false;
        case KernelCall::EnableDmac:
        case KernelCall::iEnableDmac: ret(ctx, k.causeEnable(true, arg(ctx, 0), true)); return false;
        case KernelCall::DisableDmac:
        case KernelCall::iDisableDmac: ret(ctx, k.causeEnable(true, arg(ctx, 0), false)); return false;
        case KernelCall::FlushCache:
        case KernelCall::iFlushCache: ret(ctx, 0); return false;
        case KernelCall::EnableCache:
        case KernelCall::DisableCache: ret(ctx, 0); return false;
        case KernelCall::GetMemorySize: ret(ctx, 0x2000000); return false;
        case KernelCall::SetVSyncFlag:
            vsyncFlag_ = arg(ctx, 0);
            vsyncCsr_ = arg(ctx, 1);
            ret(ctx, 0);
            return false;
        case KernelCall::SetAlarm:
        case KernelCall::iSetAlarm:
            ret(ctx, k.setAlarm(now(ctx) + (arg(ctx, 0) & 0xFFFFu) * k.hblank(), arg(ctx, 1), arg(ctx, 2), ctx->r[28].uw[0],
                                call == KernelCall::iSetAlarm));
            return false;
        case KernelCall::ReleaseAlarm:
        case KernelCall::iReleaseAlarm: ret(ctx, k.releaseAlarm(a0, call == KernelCall::iReleaseAlarm)); return false;
        case KernelCall::SuspendThread: ret(ctx, k.suspendThread(a0, false)); return false;
        case KernelCall::iSuspendThread: ret(ctx, k.suspendThread(a0, true)); return false;
        case KernelCall::ResumeThread:
            ret(ctx, k.resumeThread(a0, false));
            return k.transfer(false);
        case KernelCall::iResumeThread: ret(ctx, k.resumeThread(a0, true)); return false;
        case KernelCall::EndOfHeap:
        {
            const Thread *main = k.thread(1);
            if (heapSize_ >= 0)
                ret(ctx, static_cast<int32_t>(heapStart_ + static_cast<uint32_t>(heapSize_)));
            else
                ret(ctx, static_cast<int32_t>(main && main->stack ? main->stack : 0x2000000u));
            return false;
        }
        case KernelCall::GsGetIMR:
        case KernelCall::iGsGetIMR: ret(ctx, static_cast<int32_t>(gsImr_)); return false;
        case KernelCall::GsPutIMR:
        case KernelCall::iGsPutIMR:
        {
            const uint64_t old = gsImr_;
            gsImr_ = ctx->r[4].ud[0];
            ret(ctx, static_cast<int32_t>(old));
            return false;
        }
        case KernelCall::SetGsCrt: ret(ctx, 0); return false;
        case KernelCall::GetOsdConfigParam:
        case KernelCall::SetOsdConfigParam:
        {
            uint8_t *p = rt_.memory.hostPointer(arg(ctx, 0), 4);
            if (!p)
            {
                host_.fault(*this, ctx, "OSD configuration word outside guest memory");
                return false;
            }
            if (call == KernelCall::GetOsdConfigParam)
                std::memcpy(p, &osdConfig, 4);
            else
                std::memcpy(&osdConfig, p, 4);
            ret(ctx, 0);
            return false;
        }
        case KernelCall::GetOsdConfigParam2:
        case KernelCall::SetOsdConfigParam2:
        {
            const uint32_t size = arg(ctx, 1), offset = arg(ctx, 2);
            uint8_t *p = rt_.memory.hostPointer(arg(ctx, 0), size);
            if (!p || offset > osdConfig2.size() || size > osdConfig2.size() - offset)
            {
                host_.fault(*this, ctx, std::format("OSD configuration block access ({} bytes at {}) out of range", size, offset));
                return false;
            }
            if (call == KernelCall::GetOsdConfigParam2)
                std::memcpy(p, osdConfig2.data() + offset, size);
            else
                std::memcpy(osdConfig2.data() + offset, p, size);
            ret(ctx, 0);
            return false;
        }
        default:
            host_.fault(*this, ctx, syscall_ ? std::format("syscall {} (kernel call {}) at 0x{:x}: not implemented yet", syscall_,
                                                         static_cast<int>(call), ctx->pc)
                                             : std::format("kernel call {} at 0x{:x}: not implemented yet", static_cast<int>(call), ctx->pc));
            return false;
        }
    }
}

namespace bozo::ee
{
    std::string Dispatcher::unsaveable() const
    {
        if (inGuest_ || current_ || outcallDepth_ || syscall_ || rt_.stopDeferred || stopJump_)
            return "guest code is running (not at the dispatcher's safe point)";
        return kernel_.unsaveable();
    }

    void Dispatcher::serialize(state::Archive &a)
    {
        if (const std::string why = unsaveable(); !why.empty())
            throw state::Error("save state: " + why);
        a.begin("memory");
        a.raw(rt_.memory.flat(), kFlatBytes);
        a.end();
        a.begin("dispatcher");
        state::fields(a, rt_.cop0Status, osdConfig, osdConfig2, cycle_, countOffset_, pccr_, pcr_, perfSince_, epc_, errorEpc_,
                      heapStart_, heapSize_, gsImr_, vsyncFlag_, vsyncCsr_, syncVCallback_, syncVGp_, syncVAtVblank_,
                      framesCompleted_, checkpoints_, sliceStart_, timerPending_, outcallCheckpoints_, recentPcs_,
                      recentNext_, lastThread_, lastDepth_, lastHandlerEnded_, started_, deferredPc_, dispatches, stops,
                      handlersRun, jumps);
        a.end();
        kernel_.serialize(a);
    }
}
