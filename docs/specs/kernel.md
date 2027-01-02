# Spec: the EE kernel, the dispatcher and the cycle model (phase 2)

BozoEngine's own EE kernel and scheduler, as implemented in `runtime/ee/` (`bozo/ee/kernel.h`,
`bozo/ee/dispatcher.h`), and the EE time model the generated code and the dispatcher charge. Everything here was
written from the call logs' records (`calllog.md`), which say what the reference build decided and when; the record
that settled each rule is named next to it. The kernel and the dispatcher are the real runtime's: the call log only
stands in, behind the `ee::Host` interface, for the libraries BozoEngine does not implement yet (`tools/run/`,
`bozo-run`, section 7).

The dispatcher runs in one of two modes (section 4, "Free mode and pinned mode"). In **free mode**, the real
runtime's, BozoEngine's own cycle model decides when the vblank's events happen. In **pinned mode**, a verification
layer on top of it, they happen where the reference took them, as its log records them; every other decision is
still the native kernel's and dispatcher's.

## 1. Layout

| Piece | Where | What |
|---|---|---|
| Kernel | `runtime/ee/kernel.cpp` | threads, ready queues, semaphores, INTC/DMAC handlers and their queue, alarms, the vblank, the operations of `calllog.md` 4.8 |
| Dispatcher | `runtime/ee/dispatcher.cpp` | a `RuntimeServices`: runs guest code on the kernel's contexts, stops and resumes threads, charges EE time, processes events at checkpoints, answers the kernel calls and syscalls natively |
| Host | `ee::Host` | everything else: library calls and port overrides, VU0 microprograms, I/O, CPCOND0, the libraries' continuations |
| Generated code | `recompiler/src/emitter.cpp` | the checkpoints and resume entries the dispatcher relies on (section 3) |

The kernel never runs guest code. Every operation it makes is emitted (an `OpEvent`, `calllog.md` 4.8) to an
observer before its consequences, which are one depth deeper; `bozo-run` checks each against the log.

## 2. The kernel

**Threads.** Thread 1 is the main thread, running at boot with priority 0, its context: pc the ELF entry, sp
0x1FFFFF0, vf0.w, Q and R 1.0, COP0 Status 0x10001 (the first CTX). `CreateThread` reads an `ee_thread_t` (func at
+4, stack +8, stack size +12, gp +16, initial priority +20, attr +28, option +32); ids count up from 2 and are never
reused. `InitThread`, and `InitSys` which calls it, give their caller priority 1, as libkernel's own do. `StartThread` gives the thread a fresh context: a0 the argument, gp, sp = stack + size, pc the entry, ra 0,
vf0.w and Q 1.0 (R 0), Status 0x10001. A thread whose entry returns (to pc 0) ends: the dispatcher makes `exit`
(origin dispatcher). `TerminateThread` returns 0, or -413 (KE_DORMANT) for a thread that has ended (boot #1394773);
`DeleteThread` returns 0. A thread or handler frame these calls take away (`ExitDeleteThread`, `DeleteThread`,
`TerminateThread`) is freed only at the dispatcher's next dispatch (`Kernel::releaseRetired`): a thread that deletes
itself is still the frame `Dispatcher::runFrame` writes to as the guest stops (Breath of Fire: Dragon Quarter's
`movie_thread` ends each movie so; freed at once, it crashed about 1 boot in 70).

**Ready queues.** One FIFO per priority (0 highest) holds the ready threads; the running thread is outside them.
The scheduler runs the running thread unless a ready thread has a strictly higher priority, else the head of the
highest non-empty queue. A preempted thread goes back to the head of its queue; a thread that gives way (a
`transfer` that switches, the end of its time slice) to the tail (boot #729731: thread 1 had given way behind the
preempted thread 2). A woken or started thread goes to the tail. `ChangeThreadPriority` of the running thread only
changes its priority; of a ready thread it moves it to the tail of the new queue.

**RotateThreadReadyQueue(p).** Returns 0 (boot #228421: v0 0 after every rotation TMB makes, all through its
switchThread override). When the running thread has priority p it asks for a switch: the next `transfer` gives
way even if it is alone at that priority (the dispatcher then picks it again: boot #228443, its transfer recorded
with thread 0 and no SWITCH after). Otherwise the head of queue p goes to its tail.

**transfer.** A non-interrupt kernel call ends with it (`StartThread`, `SignalSema`, `DeleteSema`), and the TMB
port's `switchThread` override makes one: the running thread gives way when a switch was asked for or a ready thread
outranks it. The operation is emitted after the decision, so it carries thread 0 when it gives way.

**Waits.** `block` takes the running thread out (reason, object, token, a vblank wait's fixed result, whether the
library that made it completes it). `wake` sets the thread's v0 to the result and readies it; if the wait has a
completion, the library's continuation runs when the dispatcher next picks the thread (section 4).

**Semaphores.** `CreateSema` reads an `ee_sema_t` (max count +4, initial count +8, attr +16, option +20); ids from 1,
never reused. `WaitSema` takes a unit or blocks (FIFO); `SignalSema` wakes the first waiter with result id, else
counts up.

**Interrupts.** INTC and DMAC each keep a mask and a pending set; at boot INTC causes 2 and 3 (the vblank's start and
end) and every DMAC channel are enabled (the first irq records). `irq` emits whether the cause was enabled; if it
was, every enabled handler registered for it is queued (kind interrupt, a0 the cause, a1 its argument, gp, sp 0),
else the cause is kept pending until `EnableIntc`/`EnableDmac` (for a DMAC channel only if its D_STAT bit is still
set: the host answers, `calllog.md` section 6). Handler ids count from 1, separately for INTC and DMAC, never
reused; `AddIntcHandler(cause, pc, next, arg)` inserts at the head for next 0, else at the tail. Enable/Disable
Intc/Dmac return 0 in every TMB record.

**The handler queue.** Each queued handler gets the next sequence number (from 1). The dispatcher stacks it on the
thread it is about to run (section 4), or on a thread of its own (negative id) when none is ready. Its context is
fresh with a0-a3, gp, ra and pc set; sp, when the queue gave none, is that thread's handler stack: 0x1FFFFF0 - 0x4000
x slot, slots given out in the order threads first get a handler (thread 1 slot 0; boot's decode threads 2, 4, 6:
slots 1-3).

That fixed-address rule is a recorded-call convention, not allocated storage.
FreeHost enables `useOwnedHandlerStacks()` after boot: when no explicit SP is
provided, a callback uses the live SP of its selected thread, inside that thread's
declared stack. It reserves 128 bytes for the suspended call's eight 128-bit
argument/home slots and aligns the callback SP down to 16 bytes. Nested callbacks
use the current frame's live SP. A callback queued while all user threads wait
borrows below the main thread's parked frame; the dispatcher resumes an active
pseudo-handler before any ready user thread. Explicit callback SP values and the
default recorded-host convention are unchanged. Missing bounds, an escaped owned
frame, or insufficient headroom reject without consuming the queued callback.
Ports that deliberately move a running frame onto a temporary work stack bracket
the original switch with `parkThreadStack`/`resumeThreadStack`. The saved live SP
must lie in the owning thread's declared RAM stack; it belongs to that frame,
including across nested callbacks, and the return must match it exactly. Automatic
callbacks then use space below the parked RAM SP, leaving the work stack intact.
This avoids treating an unreserved fixed arena as storage: VP2S's seventh handler
slot otherwise overwrote a live heap allocation at `0x1fe7f80`.

**The vblank.** The field lasts `294,912,000 x den / num` EE cycles, rounded down (4,920,115 for 60000/1001, also the
default before the game sets its rate); vblank n starts at n x field and ends 147,456 cycles later. At a start the
vblank count goes up, the threads waiting for a count below it are woken in thread id order (match1p and boot
#1315977: not in the order they blocked), with their fixed result or, for -1, the inverted parity of the count; then
INTC 2 is raised. The end raises INTC 3. Events due by the same cycle are processed in due order.

**Syscalls.** A `syscall` with v1 = N reaches the native service for N, so a stripped ELF's libkernel wrappers
(`li v1, N; syscall; jr ra`) work with no symbol (Soulcalibur III has none). A syscall is known by its return address
(the log's target). Numbers are as the SDK's wrappers load them, negative for the interrupt-safe entries; each one was
checked against the named wrappers of Champions of Norrath's ELF (143 of them), and -47 against SC3's libkernel, which
calls it to compare a target with the current thread:

| Numbers | Service |
|---|---|
| 1, 2 | ResetEE, SetGsCrt |
| 16-19 | Add/RemoveIntcHandler, Add/RemoveDmacHandler |
| 20-23, -26 to -29 | Enable/DisableIntc, Enable/DisableDmac and their i variants |
| 32-37, -38 | Create/Delete/Start/Exit/ExitDelete/TerminateThread, iTerminateThread |
| 41, -42, 43, -44, 45, -46 | Change priority, rotate the ready queue, release a wait, and their i variants |
| 47, -47, 48, -49 | GetThreadId (both), Refer/iReferThreadStatus |
| 50, 51, -52, 53, -54 | SleepThread, Wakeup/iWakeupThread, Cancel/iCancelWakeupThread |
| 55, -56, 57, -58 | Suspend/iSuspendThread, Resume/iResumeThread |
| 60 | SetupThread: returns stack + size |
| 61 | SetupHeap: returns the start rounded up to 16 |
| 62 | EndOfHeap |
| 64-66, -67, 68, 69, -70, 71, -72 | the semaphores |
| 74, 75, 110, 111 | Set/GetOsdConfigParam, Set/GetOsdConfigParam2 |
| 97, 98, 100, -104, 127 | EnableCache, DisableCache, FlushCache, iFlushCache, GetMemorySize |
| 112, -112, 113, -113, 115 | GsGetIMR, GsPutIMR and their i variants, SetVSyncFlag |
| 118, -118, 119, -119 | sceSifDmaStat, sceSifSetDma: the host's native library functions (`Host::librarySyscall`) |
| 252, 253, -254, -255 | SetAlarm, ReleaseAlarm, iSetAlarm, iReleaseAlarm |

A number outside the table faults with the number. So does a listed call with no answer yet (45, -46, 71, -72, 1).
A call that blocks or gives way goes on after the syscall, at the return address when the next instruction is the
wrapper's `jr ra`. Left out on purpose: what the SDK's `_InitSys` uses to patch the console's kernel (90 Copy, 91, 116,
131 FindAddress, 85-89, 130, 13, 14). There is no kernel memory to patch. No-op answers would be wrong as well, since
its installer loops until FindAddress returns two matching addresses. `_InitSys` itself is the native call
(`KernelCall::InitSys`, by name or through a symbol map); a stripped ELF without that name faults at 116.

**Suspend and resume.** `SuspendThread` takes a ready thread out of its queue (`Suspended`) and marks a waiting one
(`WaitSuspended`); `ResumeThread` puts them back, a resumed ready thread at the tail of its queue. Both return the id,
-406 for 0 or the running thread, -407 for an unknown thread; suspending a dormant one returns -413, resuming a thread
that is not suspended -415. The interrupt-safe entries do the same without giving way.

**The heap's end.** `EndOfHeap` returns SetupHeap's start plus its size; a negative size runs up to the main thread's
stack as SetupThread set it.

**State with no device behind it.** `GsPutIMR` stores a mask and returns the old one, `GsGetIMR` reads it (0x7F00, all
masked, at boot); nothing raises a GS interrupt. `SetGsCrt` answers 0: the renderer owns the display. `GetOsdConfigParam`
and `SetOsdConfigParam` read and write one word held by the dispatcher (`Dispatcher::osdConfig`, English, 4:3, version 2
at boot), `...Param2` a zeroed 256-byte block (address, size, offset; out of range faults).

**Alarms.** `SetAlarm(time, handler, arg)` is a deadline (`scheduleDeadline`) `time` horizontal blanks from now, one
key per alarm id. The handler is queued as `handler(id, the horizontal blank count at due, arg)`, kind alarm, with the
caller's gp. Ids are the lowest free of 64; none free returns -1. `ReleaseAlarm(id)` returns 0 while the alarm is
pending, else -1. A horizontal blank is `field x 2 / lines` EE cycles, 525 lines at the NTSC rate, 625 at PAL, so an
alarm follows the EE clock like every deadline. No timer register or compare is behind it. SC3 links these wrappers
and never calls them: its delays go through libkernel's own timer library (below, K3).

**The native frame boundary.** `SetVSyncFlag(flag, csr)` keeps two addresses. Where a game frame ends
(`Dispatcher::frameCompleted`, from `FreeHost::endFrame`) the kernel writes 1 to the flag word and the frame count's
parity, as FIELD (bit 13), to the 64-bit CSR word, then queues the callback `sceGsSyncVCallback` set (kind GS callback,
a0 2, the caller's gp). Neither follows the field clock: a game on the PC's clock gets them once per frame it makes.

A port whose frame waits on a semaphore that the callback signals (FFOP: SignalSema, then WaitSema until the callback's
iSignalSema) declares `Registry::syncVCallbackAtVblank()`. The callback is then queued at each vblank's start, after
the vblank's INTC handlers, as libgraph's own vblank handler calls it, and never at the frame boundary: the waiting
thread blocks until the vblank and the lower-priority threads run meanwhile. Without it, the callback signals the
semaphore at once and no thread below the waiting one ever runs.

**Results.** A kernel call's result is written to v0 as a whole 128-bit register, its upper half cleared (boot frame
1615, FlushCache).

## 3. The cycle model

EE time is charged only at checkpoints. What the generated code charges (`recompiler/src/emitter.cpp`) and the
dispatcher adds, all from the logs:

| Where | Cycles | Can stop there |
|---|---|---|
| A taken branch or `j` to a label of the same function at or before it | 32 | yes, resuming at the target |
| A call (`jal`, `jalr`, `bal`...) | 8, before the callee | yes, resuming at the target (the callee's entry or the stub) |
| An inner call: a call to a label inside the same function (texmActivateTextureAsm's calls to texmUpdateLastUsedAsm and texmFindVramSpaceAsm), or to the function's own start when the function before it is a two-instruction thunk whose `j` goes there (bspVecTest into bspVecTestIn: one function for the reference) | 8, counted; a goto | events taken in place (below); a stop they call for waits for the call's return (match1p #14757679) |
| The return to an inner call's return address, by the invocation that made it | 0; a goto back there | events taken in place; a stop they call for happens there (boot frame 2088, match1p #14757679: pc 0x1fba84, after the callee ran) |
| A recursive call to the function's own start (no thunk) | 8, an ordinary call | yes (match1p #17531044) |
| A return (`jr ra`) to anything but those calls' return addresses, by an invocation that made a recursive call or a call to one of its own labels | 0; it goes through the dispatcher (the frames below are gone) | yes |
| A `jr` through any register but ra (a copy of ra included), and a jump table the reference does not resolve | 8, then the jump goes through the dispatcher (the jumping function's frame is gone) | yes |
| A jump table the reference resolves: its base built in place (`lui r; addiu r, r, lo`) and an `sltiu` range check before it | 0, a switch | no |
| A direct `j` or branch to another function, falling into the next function | 0 | no |
| `jr ra` | 0 | no |
| The dispatcher starting guest code | 8 | events due by then are processed first (boot #1315977) |
| An out-call | its record's `cycleAfter - cycle` | the log's flags say whether it left to the dispatcher |
| An EE timer read | the log's pending cycles, charged at the next checkpoint | |

**Frames.** Guest code stops by unwinding to the dispatcher (a C++ exception, `ee::StopGuest`) with the context's pc
at the point it goes on from; the dispatcher later runs it on through the generated resume entries (every function
can be entered at any label and at the return address after each call). So, as in the reference, a function whose
C++ frame is gone returns to the dispatcher, and running its caller on costs a dispatcher start (boot #191: 16
cycles from sceCdGetError to the override 0x1c2ba8). After every call the generated code compares ctx->pc with the
call's return address and returns too when they differ: an override that left guest code elsewhere (0x1d2ea0 returns
with pc 0x1fba84, boot #228128) is run on from there.

**Inner calls.** The invocation that makes an inner call keeps its return address (a return stack of its own); its
return there is a goto. Until all of them have returned, guest code does not leave to the dispatcher: an event due at
the inner call, at any checkpoint between (a call the callee makes) or at the return is taken in place, the frames
kept, and costs one dispatcher start (8 cycles, one checkpoint), as if the dispatcher had stopped guest code and
resumed it where it is with nothing lost. Only a handler to run or a thread to switch to stops it: at once at a
checkpoint or an inner return, at the call's return when the event was taken at the inner call itself. Records:
- boot frame 2088, match1p #14757679: texmActivateTextureAsm's inner call ends at 23149141076 with the vblank (due
  23149141075) and its handler queued: the irq is recorded there, the handler starts once the callee ran, and guest
  code resumes at the return address 0x1fba84 (no lost frame: one dispatcher start, then the jump through t9 and its
  own start).
- match1p #18297743 (K1, frame 5773): a vblank start (disabled, no handler) due at 30445671620 during bspVecTestIn's
  11-deep recursion is taken at its call to bspPlaneTest2Vec (30445671627): one dispatcher start; the levels return
  to each other without the dispatcher, and the recursion's exit goes through it as every such exit does. Stopping
  there instead (every level lost) costs 12 dispatcher starts too many by #18297744.
- match1p #24702159, #31440533: a vblank end taken at bspVecTestIn's inner call itself (36133472019, 41540678403):
  one dispatcher start.
- An invocation the dispatcher resumed in the middle has no return stack: its returns to those addresses are plain
  returns, each a dispatcher start (match1p #17538427: bspVecTestIn resumed at 0x201418 three levels deep after the
  override 0x1d2ea0 stopped there: three dispatcher starts at 0x201418). A recursive call to the function's own start
  without a thunk is an ordinary call whose frames a stop loses (match1p #17531044, _M_erase).

**What has a hardware reason and what is the reference's.** Free mode needs a clock that advances with guest work
so the vblank (every field, 60/1.001 Hz) and the time slice land at sensible points; any monotonic charge would do.
These rules have no reason on real hardware and are there because the reference's runtime has them. They keep
BozoEngine's checkpoint count equal to the reference's between out-calls, which is what pinned mode places events
by, so both modes keep them:
- the exact charges: 8 per call, 32 per backward branch, 8 per dispatcher start, 16 for a jump through a register;
- the frames a stop loses, and the dispatcher start each lost frame's return costs;
- the `recursed` exit through the dispatcher;
- which jump tables are a switch;
- inner calls: events taken in place, a stop deferred to the call's return, the invocation's own return stack.
A free mode that never needs to be compared with the reference (phase 3 onward) can charge a single cost per
checkpoint and treat inner calls as ordinary calls.

**Which jump tables the reference resolves.** dbsTraverse's table (`lui a0; addiu v1, a0, lo`) is not resolved: each
jump costs 16 and loses the frames (boot, 3,359 jumps: 6,719 checkpoints); uiFadeText's (`lui v0; addiu v0, v0, lo`,
`sltiu`) is resolved (boot record 228027); the table at 0x17f304, built in place but with no `sltiu`, is not
(match1p #17536212).

## 3b. A port's overrides (phase 4)

A port's override (`bozo/port.h`: TMB_Recomp's `runtime/`) is one out-call, like a library call: the dispatcher binds
it at its address (`bindLibrary`) and the host runs it (`bozo-run`'s log host checking it against its record, the free
host). Unlike a library call it may run guest code: TMB's call the game's own function they replace (`hier__Fi`,
`fileReadf`, `TheGame::Update`...), and that guest code makes out-calls of its own. The reference (the PS2Recomp fork)
logged all of it as the override's one CALL record: the out-calls made inside are only its traced calls and its OPs
(`calllog.md` section 1). What its records show, and BozoEngine does (`Dispatcher::beginOutcall` / `endOutcall`):

- **Checkpoints charge as anywhere** (the record's EE time is the guest code's), but **no event is taken in place**:
  an event due (or, at depth 0, a queued handler, a switch, the end of the time slice) makes guest code **leave** the
  override at that checkpoint. The override's record then ends with the transfer flag and the checkpoint's pc (boot
  #1316122: `hier__Fi` leaves at 0x1ea728, the vblank's irq taken right after with 0 checkpoints; #170: `fileReadf`
  leaves at its second `sceCdSync`'s call, pc 0x211f50, the read's 5 M cycles having passed a vblank; #193:
  `zipInflateAll` at its `sceCdRead`'s call). The call at that pc is then made from the dispatcher (frames lost).
- **A call inside that blocks** (a library's wait, a kernel call that gives way) leaves the override right after the
  call, the thread going on at its return address once it runs again (match1p #16897525: `fileReadf`'s `sceCdSync`
  blocks, the record unwound with pc 0x1c2288; boot #228421: `switchThread`'s `RotateThreadReadyQueue`, reached by a
  tail jump, gives way, pc the override's return address).
- **A jump through a register** leaves it too (as anywhere: the frames are lost), except a return to `ra` by an
  invocation that recursed or called its own labels, which stays a plain return inside the override.
- **An inner call's return** (to the inner call's return address, by the invocation that made it) leaves the override
  (boot #228128, every frame: TMB's `hier` override ends at `texmActivateTextureAsm`'s inner return 0x1fba84, sp 0, the
  rest of the frame's traversal run from the dispatcher), and so does a **recursive call's return** to the caller's
  level (match1p #17531043: TMB's `texmInit` override ends at `_M_erase`'s recursive return 0x1fabd8, no traced call
  made).
- **Overrides nest**: an override reached by guest code inside another is part of the outer one's record (traced when
  it is at a name of the reference's).
- **An override calling the original where the original is a library** BozoEngine implements calls the native
  library (`bozo::port::callLibrary`), not the guest code there: the reference's stub (TMB's `sceGsSetDefLoadImage`
  override returns libgraph's 0 through the stub, boot #192, where the game's own copy returns 6).

How guest code leaves: the stop is **deferred** (`Dispatcher::leave`): the context's pc is set to where the thread
goes on, `ctx->leaving` is set, and the generated code returns at the next checkpoint (`bozo::checkpoint` returns
true), after the call it just made (the check after every call also tests `ctx->leaving`), at the jump, or at the inner
return (`bozo::innerReturn` returns true) or the recursive call's return (the runtime's `bozo_leave`). Up the C++ chain the callers return (their
return address is not the pc, or `leaving` is set) to the override, whose own code after the guest call runs, as the
reference's did; when it returns the host stops the thread at the pc (`Dispatcher::takeDeferredStop`, then `stop`).
The override's C++ is never unwound by an exception.

**Guest code on an override's own context.** An override may run guest code on a context other than the thread's:
TMB's `TMB_KILL_ENEMIES` cheat calls the game's `vehicleTakeHit` on a copy of the context, once per opponent, inside
its `TheGame::Update` override. Nothing can run such code on from a pc (the dispatcher only resumes the thread's own
frames), so it never leaves: the dispatcher (`Dispatcher::ownContext`: inside an out-call, a context that is not the
running frame's) takes no event and makes no stop for it at a checkpoint (its limit is lifted; the events due wait
for the thread's own code), an inner call's or a recursive call's return there is a plain return (`bozo_leave` does
nothing, so `bozo::innerReturn` and the generated recursion check go on when `ctx->leaving` stays 0), and a jump
through a register is made by the generated code. A call there that blocks cannot be honoured and faults. Before
this rule the copy left: `vehicleTakeHit` reached bspVecTestIn's inner return 0x2014f0 (an inner return leaves an
override, above), the stop was deferred on the copy, and the guest code run next (the next copy, or the update on
the thread's context: `leaving` 0, a cycle limit set before) ran on to cosf's or sinf's call to
`__ieee754_rem_pio2f` (0x215268): the free story run with `TMB_PLAYER_GOD=1 TMB_KILL_ENEMIES=15` faulted at frame
5458 ("an out-call at 0x215268 after a stop deferred inside a native out-call"). Pinned runs never use the cheat and
are unchanged. The EE time such code charges stays on the copy (the thread's clock does not move). An override that such code calls returns to it as well (`FreeHost::runOverride`): it neither stops nor leaves at its end, whatever thread the kernel then runs. MotoGP 4's port runs the game's EE RPC handler for NUFILE.IRX on a context of its own while every thread waits (the IOP brought up between threads), and the handler calls the port's `SignalSema`; before this, the override's end compared the kernel's running thread with none and stopped outside guest code (`StopGuest` uncaught).

In a pinned run (section 4) the host says where guest code leaves: the reference's record has the transfer flag, its
pc and its end cycle; guest code leaves at the first checkpoint at that pc once every traced call of the record was
made and the clock reached the record's end (`Host::outcallDeadline`, `outcallLeave`), or at the first such
checkpoint when a timed library call inside took a time the log does not hold (a disc read's). Whether a timed
library call inside waits is the reference's too: the record's OP `block` for the thread.

A free host's library calls inside an override are made natively as anywhere; a hardware register a port reads or
writes itself (`bozo::port::ioRead32` / `ioWrite32`: TMB's frame end restarting T0) is not one of the game's stores
(it does not complete the IPU's transfer: match1p #14450438).

## 4. The dispatcher

The loop: process the events due by now (vblank, origin events); choose; charge the dispatcher start (8); if an
event is now due, go back to the start (the choice is made again); report a SWITCH when the (thread, depth) differs
from the last one that ran; check and apply the CTX; run guest code until it stops or the bottom function returns.

**Choosing.** A handler interrupted on a thread of its own goes on first. Otherwise the scheduler's thread is made
the running one; if a library's completion of its wait is due, it runs first (origin resume) and may block it again,
and the choice is made again (boot #228467). Then a queued handler is stacked on that thread (an INVOKE), or on a
thread of its own if no thread is ready (boot #729696: the completion's MEM comes before the INVOKE).

**Stopping.** A checkpoint stops guest code when an event is due, or, on a thread's own context (depth 0), when a
handler is queued, a switch is pending, or its time slice is over. A handler at depth 1 is not stopped for a queued
handler (the next one starts when it returns: boot #729748) nor for a switch, but it is for an event (boot #729698:
the decode thread's library handler preempted by the vblank).

**The time slice.** 65,536 cycles, counted from the dispatcher's decision that picked the thread out of the ready
queue (before its 8-cycle start; boot #729788 and #729793: preempted exactly 65,536 cycles later), not restarted by
a handler stacked on it (match1p #14760095). When it ends and a ready thread of the same or a higher priority exists,
the thread goes to the tail of its queue (no operation is recorded) and the SWITCH says preempted.

**Free mode and pinned mode.** In free mode (`Dispatcher::pinned` false), an event is due when the EE clock reaches
it (`Kernel::nextEvent`). In pinned mode the host says when: the vblank's next event (its start or end, in the
kernel's own order: `Kernel::processNextEvent`) is due at the point its first record has in the log. That point is
the out-calls made before it, the checkpoints passed since the last one ended, and the pc. Nothing else changes:
- every checkpoint counts as in free mode;
- the event stops guest code, is taken in place inside inner calls, and wakes, queues and switches through the
  native kernel;
- the kernel's records (OP, INVOKE, SWITCH, CTX) are checked in lockstep.

The other asynchronous decisions need no pin, because they follow from these events and from out-calls that are
answered at their own records:
- handler invocations, wait completions, the MEM records of library continuations (origin resume, handler-end,
  thread-end);
- preemption at the end of a time slice: the clock is resynced to the log's at every record, and the native slice
  matched every SWITCH of boot and match1p.

When an event is near (the next record is one, before the next out-call), every checkpoint asks the dispatcher
(`Host::eventPinnedSoon`); otherwise checkpoints run at full speed. Two tolerances, both settled by records:
- **The record's pc inside inner calls.** A record carries the reference's context pc when it was made. Outside
  inner calls that is the checkpoint's pc: every event of boot (6,144) and match1p (32,808) outside inner calls
  matches it exactly. Inside inner calls the
  reference's context pc lags: it is the pc of a checkpoint passed lately in the same inner calls.
  - match1p #18297743, at bspPlaneTest2Vec's call: 0x201418, the return address of the inner call before.
  - #18359662, at the inner call itself: 0x201660, the call before.
  - #31601175, at bspPlaneTest2Vec's call after an inner call that returns to 0x201490: 0x201418.

  So inside inner calls the logged pc is also accepted when it is one of the last 64 checkpoints' pcs. An inner
  call's own pc is its return address (#14757679 at texmActivateTextureAsm: 0x1fba84; #24702159).
- **One checkpoint late.** When BozoEngine's count is one ahead of the reference's in a stretch, the logged count
  is reached one checkpoint early, at another pc. The event is then taken at the next checkpoint, if that one goes
  on at the logged pc, and reported. This happened twice in match1p (#50893616, #50900546, frame 11358).
  - #50893616 (frame 11358): animation code after timerGetCurTics' io-load. findCurrentKeyframe's loop reaches
    count 203 at 0x1bea20 at cycle 57900060779; the reference is at 0x1bea80, the next checkpoint, at cycle
    57900060803.
  - So BozoEngine counts one 8-cycle checkpoint before the loop that the reference does not. Which one is open
    (section 9, K5).

  **Stale inner pc at an exact event point.** The reference's context pc is metadata, and can retain an ancestor's
  inner return while executing its leaf callee. When the checkpoint count and EE cycle both equal the event's
  recorded values exactly, pinned mode also accepts a recorded pc in the current function or its immediate caller
  (`ra`), provided an inner call is active. This is counted separately as `staleInnerPc`; it never authorizes the
  one-checkpoint adjustment. Stage-level6 frame 7105 is the regression: both clocks and the count agree at
  bspPlaneTest2Vec's call, while the recorded context retains bspVecTestIn's return at 0x2014f0.

  A count that passes the logged one by more, or a pc that matches neither way, is a divergence. EE time is reported,
not checked:
- the records at another cycle, and those at another checkpoint count (the K4 kind: for a CALL, a difference ends
  at the next out-call);
- eeCycle, BozoEngine's clock at the frame's end. Out-calls set the clock to the log's, so this is the clock at the
  frame's out-call plus how far it was from the log's there.

**COP0 registers a game writes.** A game's profiling code sets the performance counters with Status.ERL set and
leaves through `eret` (Soulcalibur III's 0x427420). The dispatcher keeps PCCR as written, EPC and ErrorEPC for `eret`,
and answers PCR0 and PCR1 from the EE clock: each counts EE cycles from its last written value while PCCR's bit 31 is
set, whatever event the game selected, and holds its value while the bit is clear. Nothing else is modelled: no event
selection, no overflow interrupt.

**SWITCH reasons.** Start for the first; handler-end after a handler returned; handler-start for a handler stacked on
the thread that ran; else from the state of the thread that ran last: blocked (with its wait), preempted (ready),
ended (dormant), suspended, deleted.

**Ends.** A handler returns to address 0: INVOKE_END with its v0 and v1, then its completion (origin handler-end)
when it has one, then its frame is dropped. A thread's entry returns to 0: `exit` by the dispatcher, then the
library's thread-end continuation if any.

## 5. The reference record's `calls`

The calls hashed per frame are the calls made by `jal`/`jalr` to a named stub (NAME) and raw syscalls, each followed
by the traced calls the log's CALL carries. Not in the list: a named stub reached by a jump (a tail call: boot frame
1, 9 calls), or run by the dispatcher at the bottom of a thread (resumed at a stub's address: boot frame 0, 9 calls).
Entries are 7 words {id, a0-a3, v0, flags}: flags 1 for a call that blocked (v0 0), 2 for the call the frame ended
inside (v0 0); the traced calls keep only their blocked bit.

## 6. What the dispatcher asks of a Host

`libraryCall` (a stub or override at ctx->pc), `vu0Microprogram`, `ioRead`/`ioWrite`, `cop0Condition`, the kernel
call and syscall brackets (for checking), and the notifications of its own decisions: INVOKE, INVOKE_END, SWITCH,
the context about to run, the libraries' continuations, faults. A Host stops guest code with `Dispatcher::stop`
(a call that blocked, gave way, or stacked a handler). The real runtime's Host will be the native libraries.

## 7. bozo-run's Host (the call log)

`tools/run/log_host.cpp` answers every non-native out-call from the log and checks, in lockstep, every record: each
CALL (kind, target, a0-a3 or the store's value, ra, sp, cycle, seq, thread, depth, timer cycles pending), each
operation the kernel makes (op, origin, depth, call, arguments, wide, thread, cycle), INVOKE, INVOKE_END, SWITCH, and
each CTX (the context guest code resumes with: the words the reference changed must be the ones BozoEngine's kernel
changed, except where only a library knows them: a library handler's first context, a wait completion's changes).
A kernel call's record must equal what the native call did (every context word but pc, no memory, its flags). The
operations a library made (depth 0 in a CALL, origin resume or handler-end) are made again on the kernel; their
consequences must come out as the log's records of depth 1. The FRAME record ends the frame: its time, its memory
and traced calls, then the PS2XREF1 record.

## 8. Results (TMB)

| Run | Mode | Frames | Matching (ram, scratchpad, calls, threads, eeCycle) | Records matched | Time |
|---|---|---|---|---|---|
| boot | pinned | 3000 | all 3000 on every field | 4,650,558 of 4,650,558 | 17 s |
| match1p | pinned | 16000 | all 16000 on every field (eeCycle reported, not checked) | 74,615,923 of 74,615,923 | 164 s |
| boot | free | 3000 | all 3000 on every field | 4,650,558 of 4,650,558 | 14 s |
| match1p | free | 16000 | 5,786 (frames 0-5785) on every field | 18,359,663 of 74,615,923 | 41 s |

Pinned mode is the check (section 4). Free mode stops at match1p frame 5786 on K4 (section 9), a difference of the
reference's EE time and not of the game's state.

## 9. Open questions

**K1.** (settled: section 3, inner calls) A vblank inside bspVecTestIn's recursion (match1p frame 5773, #18297744).

**K4. One more dispatcher start after some events taken at an inner call (match1p frame 5786, #18359663).**
Settled for pinned mode, which places these events at their records' points (section 4). It remains a free-mode
difference of EE time only, kept here as history; it is not worked on further (the fork's own cycle accounting). Seven
events of TMB's match1p land on bspVecTestIn's inner call at 0x201410 (a vblank due at or up to 6 cycles before its
charge, no handler). Each record's cycle and checkpoint count equal BozoEngine's right after that inner call. Two of
them (#24702159, #31440533, depths 12 and 5) then cost one dispatcher start, as section 3 says; five (#18359662,
#31497573, #31540689, #31581810, #37796924: depths 3, 1, 3, 1, 7) cost exactly one more before the next record (+8
cycles and +1 checkpoint, wherever it is placed: no record lies between). The only field that tells them apart is
the record's pc: 0x201418 (the inner call's return address) for the first kind, 0x201660 (bspPlaneTest2Vec, the call
the new level makes next) for the second. Neither the depth, nor how late the event is, nor the vblank's kind (start
or end) separates them. Charging the extra start for exactly those five carries match1p to frame 9177 (#37860383, a
separate +48 on an OP, 4 checkpoints against 1, not looked at), but that is a fit, not a rule, and is not in the code.
Open: what state of the reference's the pc 0x201660 reflects.

**K5. A checkpoint BozoEngine counts and the reference does not (match1p #50893616, frame 11358).** It sits between
timerGetCurTics' io-load and findCurrentKeyframe's loop: animationResume twice, 0x1bf108, animationUpdateFromControlNode,
animationGetCurrentTime, timerGetFieldCount, each an 8-cycle call here. Pinned mode takes the event one checkpoint
later, at the logged pc. Which call the reference does not count is open.

**K2.** (settled) texmActivateTextureAsm's return after its calls to texmFindVramSpaceAsm (#17538483) and
bspVecTestIn's return after it recursed (#17537437, #17538428, #17538329) go through the dispatcher (section 3).

**Native sleep/wakeup (VP2S startup).** `SleepThread` consumes one queued wakeup credit or blocks the current
thread with sleep reason. `WakeupThread`/`iWakeupThread` release a sleep wait or accumulate a 32-bit credit without
releasing other wait reasons. The SDK ABI returns the target id on success; zero/self, unknown and dormant targets
return -406/-407/-413. Cancel returns and clears the count (zero selects the current thread). Normal wakeup allows
priority preemption; the interrupt-safe variant defers it. Releasing a suspended wait leaves the thread suspended.
Starting a dormant thread clears old credits. `thread_sleep` tests these state transitions and runs two native
synthetic threads through blocking, higher-priority wakeup/preemption and exact return-PC/value resumption. This
adds no clock, device state, polling, alarm or deadline implementation. Other games' full routes are not qualified
by this test. Sleeping inside an interrupt handler returns -1 rather than blocking the handler's owning thread.

**Native callback deadlines.** `scheduleDeadline(key, cycle, QueuedHandler)` schedules one native callback per
key in the scheduler's absolute clock domain. Replacing/cancelling affects pending deadlines only, never an
already queued callback. Due callbacks use the existing handler queue and execute at ordinary safe dispatcher
boundaries; they also wake an idle scheduler before its next field. Field events win equal-cycle ties and callback
ties use ascending keys. Invalid infinite deadlines or zero callback addresses reject before replacement. No
hardware counter, compare register, polling or SDK-specific alarm record is modeled. The native `deadlines` test
covers replacement/cancellation, ordering, payload/ownership isolation, and actual running/idle dispatcher routes.
This API does not itself implement any console SDK's SetAlarm or cancellation ABI.

**K3.** Not reached by TMB: event flags (the kernel records the operation and has no effect yet for those `calllog.md`
lists but TMB never makes). Alarms, suspend/resume, `SetVSyncFlag` and the sync-V callback are settled (section 2).

libkernel's own timer library (newer SDKs: `SetTimerAlarm` and its users, on T2's compare and overflow interrupts) is
answered natively at its entry points by name (`libraries.md` section 16), on `scheduleNative`, deadlines that run native
code. T2 reads answer from the clock (`libraries.md` section 11); no timer interrupt is raised, by rule.
