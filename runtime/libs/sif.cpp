// The SIF layer (libraries.md section 14): RPC to native servers, the IOP heap, module loading, the SIF registers and
// DMA, with no IOP. What TMB calls: sceSifInitRpc, sceSifBindRpc, sceSifCallRpc, sceSifCheckStatRpc, sceSifGetSreg,
// sceSifSetSreg, sceSifInitIopHeap, sceSifAllocIopHeap, sceSifFreeIopHeap, sceSifLoadModule, sceSifRebootIop,
// sceSifSyncIop (and, inside port overrides only, sceSifSetDma and sceSifDmaStat).
#include "bozo/libs/libraries.h"
#include <stdexcept>
#include "bozo/ee/dispatcher.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace bozo::libs
{
    // ---- IopHeap -------------------------------------------------------------------------------------------------

    void IopHeap::reset()
    {
        free_.clear();
        used_.clear();
        free_[kStart] = kEnd - kStart;
    }

    uint32_t IopHeap::allocate(uint32_t bytes)
    {
        const uint32_t n = std::max<uint32_t>(16u, (bytes + 15u) & ~15u);
        for (auto it = free_.begin(); it != free_.end(); ++it)
            if (it->second >= n)
            {
                const uint32_t a = it->first, left = it->second - n;
                free_.erase(it);
                if (left)
                    free_[a + n] = left;
                used_[a] = n;
                return a;
            }
        return 0;
    }

    bool IopHeap::release(uint32_t address)
    {
        auto u = used_.find(address);
        if (u == used_.end())
            return false;
        uint32_t a = address, n = u->second;
        used_.erase(u);
        auto next = free_.lower_bound(a);
        if (next != free_.end() && next->first == a + n)
        {
            n += next->second;
            next = free_.erase(next);
        }
        if (next != free_.begin())
        {
            auto prev = std::prev(next);
            if (prev->first + prev->second == a)
            {
                prev->second += n;
                return true;
            }
        }
        free_[a] = n;
        return true;
    }

    uint32_t IopHeap::largestFree() const
    {
        uint32_t largest = 0;
        for (const auto &[start, bytes] : free_)
            largest = std::max(largest, bytes);
        return largest;
    }

    uint32_t IopHeap::totalFree() const
    {
        uint32_t total = 0;
        for (const auto &[start, bytes] : free_)
            total += bytes;
        return total;
    }

    uint32_t IopHeap::blockAt(uint32_t address) const
    {
        auto it = used_.upper_bound(address);
        if (it == used_.begin())
            return 0;
        --it;
        return address < it->first + it->second ? it->first : 0;
    }

    // ---- The library ---------------------------------------------------------------------------------------------

    namespace
    {
        // The services a native server answers: TMB's 989SND.
        constexpr uint32_t k989snd = 0x123456u;

        // sceSifInitRpc(mode): 0. The RPC layer needs no setup here.
        void initRpc(Libraries &, Guest &g) { g.ret(0); }

        // sceSifBindRpc(client, service, mode): the client header's rpc_id is the next one and its semaphore -1; once
        // the service's server exists, the client points at its server data (the reference keeps it in EE RAM at
        // 0x1f10000) and the server data starts with the service id. The reference's 989SND registered its server
        // after the game's first attempt (its IOP still starting the module), so a service binds at the second one.
        void bindRpc(Libraries &l, Guest &g)
        {
            const uint32_t client = g.arg(0), service = g.arg(1);
            SifState &s = l.sif;
            g.write32(client + 4, ++s.rpcId);
            g.write32(client + 8, 0xFFFFFFFFu);
            if (s.servers.count(service)) {
                // The server handle is opaque to the EE client; native providers need no fake server RAM.
                g.write32(client + 0x24, service | 0x80000000u);
                s.bound[client]=service;
            }
            else if (service == k989snd && s.bindAttempts[service]++ >= 1)
            {
                g.write32(client + 0x24, SifState::kServerData);
                g.write32(SifState::kServerData, service);
                s.bound[client] = service;
            }
            g.ret(0);
        }

        // Words of guest memory (zero past a null pointer).
        std::vector<uint32_t> words(Guest &g, uint32_t at, uint32_t bytes)
        {
            std::vector<uint32_t> w((bytes + 3) / 4, 0);
            if (at)
                for (size_t i = 0; i < w.size(); ++i)
                    w[i] = g.read32(at + static_cast<uint32_t>(4 * i));
            return w;
        }

        // sceSifCallRpc(client, fno, mode, send, ssize, receive, rsize, end_function, end_param): the server answers
        // within the call (the reference's replies all land inside it), so the call is complete when it returns; 0.
        // The client header keeps the mode and the function; the server data the request's fields (its packet address,
        // reply mode and id 0).
        void callRpc(Libraries &l, Guest &g)
        {
            const uint32_t client = g.arg(0), fno = g.arg(1), mode = g.arg(2), send = g.arg(3);
            const uint32_t ssize = g.arg(4), recv = g.arg(5), rsize = g.arg(6);
            g.write32(client + 0x0C, mode);
            g.write32(client + 0x10, fno);
            const auto binding=l.sif.bound.find(client);
            if (binding!=l.sif.bound.end()) {
                const auto provider=l.sif.servers.find(binding->second);
                if (provider!=l.sif.servers.end()) {
                    provider->second(l,g,NativeRpcRequest{fno,send,ssize,recv,rsize});
                    if (const uint32_t callback=g.arg(7)) {
                        ee::QueuedHandler handler;
                        handler.kind=ee::kInvokeRpcCallback; handler.pc=callback;
                        handler.a[0]=g.arg(8); handler.gp=g.context()->r[28].uw[0];
                        l.queueHandler(handler, Resume{});
                    }
                    g.ret(0); return;
                }
            }
            const uint32_t server = g.read32(client + 0x24);
            if (server)
            {
                g.write32(server + 0x0C, ssize);
                g.write32(server + 0x1C, client);
                g.write32(server + 0x20, 0); // the packet's address on the IOP: none
                g.write32(server + 0x24, fno);
                g.write32(server + 0x28, recv);
                g.write32(server + 0x2C, rsize);
                g.write32(server + 0x30, 0); // the reply's mode and id: 0 (stage-level0 #13052622: a level load had
                g.write32(server + 0x34, 0); // overwritten 0x1f10000; the reference's call wrote every word back)
            }
            // 989SND's client (bound at sceSifBindRpc): not the server data's first word, which the game's own data can
            // overwrite (the story's second level loads over 0x1f10000; the call then went unanswered and the client
            // waited for its reply for ever).
            if (auto b = l.sif.bound.find(client); b != l.sif.bound.end() && b->second == k989snd)
            {
                SndDriver &snd = l.snd;
                snd.noteBuffers(send, recv);
                const std::vector<uint32_t> request = words(g, send, ssize);
                std::vector<uint32_t> reply;
                if (l.sndNative)
                {
                    snd.call(l, g, fno, request, recv, rsize, reply, l.pin.logWord ? &l.pin.logWord : nullptr, false);
                    for (size_t i = 0; i < reply.size() && 4 * i + 4 <= rsize; ++i)
                        g.write32(recv + static_cast<uint32_t>(4 * i), reply[i]);
                }
                else if (l.pin.logWord)
                {
                    // The driver answered from the log: its reply words, then the driver's state follows them.
                    for (uint32_t i = 0; i + 4 <= rsize; i += 4)
                    {
                        uint32_t v;
                        if (l.pin.logWord(recv + i, v))
                            g.write32(recv + i, v);
                    }
                    SndDriver::LogWord memory = [&g](uint32_t a, uint32_t &v) {
                        v = g.read32(a);
                        return true;
                    };
                    snd.call(l, g, fno, request, recv, rsize, reply, &memory, true);
                }
            }
            if(binding==l.sif.bound.end())
                throw std::runtime_error("native RPC call has no bound server");
            g.ret(0);
        }

        // sceSifCheckStatRpc(client): 0, the call is never in flight.
        void checkStatRpc(Libraries &, Guest &g) { g.ret(0); }

        // sceSifGetSreg(reg), sceSifSetSreg(reg, value) (returns the old value): the 32 SIF software registers.
        void getSreg(Libraries &l, Guest &g) { g.retU(l.sif.sreg[g.arg(0) & 31]); }
        void setSreg(Libraries &l, Guest &g)
        {
            uint32_t &r = l.sif.sreg[g.arg(0) & 31];
            const uint32_t old = r;
            r = g.arg(1);
            g.retU(old);
        }

        // sceSifInitIopHeap(): 0. sceSifAllocIopHeap(bytes): the block's IOP address (0 if none). sceSifFreeIopHeap
        // (address): 0.
        void initIopHeap(Libraries &, Guest &g) { g.ret(0); }
        // sceSifQueryMemSize(), sceSifQueryMaxFreeMemSize(), sceSifQueryTotalFreeMemSize(): the IOP heap's figures.
        void queryMemSize(Libraries &, Guest &g) { g.retU(IopHeap::kEnd); }
        void queryMaxFreeMemSize(Libraries &l, Guest &g) { g.retU(l.sif.heap.largestFree()); }
        void queryTotalFreeMemSize(Libraries &l, Guest &g) { g.retU(l.sif.heap.totalFree()); }
        void allocIopHeap(Libraries &l, Guest &g) { g.retU((l.sif.allocateBuffer ? l.sif.allocateBuffer(g.arg(0)) : l.sif.heap.allocate(g.arg(0)))); }
        void freeIopHeap(Libraries &l, Guest &g)
        {
            // -1 for a block that is not allocated (match4p #11334788: the movie player's stream buffer freed a second
            // time).
            g.ret((l.sif.freeBuffer ? l.sif.freeBuffer(g.arg(0)) : l.sif.heap.release(g.arg(0))) ? 0 : -1);
        }

        // sceSifLoadModule(path, args, argp): nothing is loaded (the driver behind each module is native); the module
        // id, 1 for the first module since the IOP's reboot, then 2, 3...
        void loadModule(Libraries &l, Guest &g) {
            if (l.sif.moduleLoaderWithArguments)
            {
                std::vector<std::string> arguments;
                const uint32_t bytes = g.arg(1), at = g.arg(2);
                if (bytes && at)
                {
                    const auto *data = reinterpret_cast<const char *>(g.in(at, bytes));
                    for (uint32_t i = 0; i < bytes;)
                    {
                        const std::string argument(data + i, strnlen(data + i, bytes - i));
                        if (!argument.empty()) arguments.push_back(argument);
                        i += static_cast<uint32_t>(argument.size()) + 1;
                    }
                }
                g.ret(l.sif.moduleLoaderWithArguments(g.string(g.arg(0)), arguments));
                return;
            }
            if (l.sif.moduleLoader) { g.ret(l.sif.moduleLoader(g.string(g.arg(0)))); return; }
            g.ret(static_cast<int32_t>(++l.sif.modules));
        }
        void nothing(Libraries &, Guest &g) { g.ret(0); }

        void isAliveIop(Libraries &, Guest &g) { g.ret(1); }

        // sceSifAllocSysMemory(type, size, address): a block of the IOP's memory, as sceSifAllocIopHeap.
        void allocSysMemory(Libraries &l, Guest &g)
        {
            g.retU(l.sif.allocateBuffer ? l.sif.allocateBuffer(g.arg(1)) : l.sif.heap.allocate(g.arg(1)));
        }

        // A module from EE memory: nothing is loaded either, the next id.
        void loadModuleBuffer(Libraries &l, Guest &g) { g.ret(static_cast<int32_t>(++l.sif.modules)); }

        // The ...StartModule forms give the module's start result (0, resident) through their fourth argument.
        void loadStartModule(Libraries &l, Guest &g)
        {
            if (g.arg(3))
                g.write32(g.arg(3), 0);
            loadModule(l, g);
        }

        void loadStartModuleBuffer(Libraries &l, Guest &g)
        {
            if (g.arg(3))
                g.write32(g.arg(3), 0);
            loadModuleBuffer(l, g);
        }

        // sceSifRebootIop(image): the IOP starts again with no module; 1. sceSifSyncIop(): 1 (the IOP is up).
        void rebootIop(Libraries &l, Guest &g)
        {
            l.sif.modules = 0;
            if (l.sif.resetProvider) l.sif.resetProvider();
            else l.snd.iopReset(l.now(g));
            g.ret(1);
        }
        void syncIop(Libraries &, Guest &g) { g.ret(1); }

        // sceSifSetDma(transfers, count): the transfer's id (1, 2, ...): the data reaches the IOP at once, and the
        // DMAC interrupt of channel 5 (SIF0) is raised as the call returns (boot #2157635: inside TMB's
        // audioDecSendToIOP override, at sceSifSetDma's return address, one per call).
        // sceSifDmaStat(id): -1, finished.
        // The transfers (16 bytes each: EE source, IOP destination, bytes, attributes) go to the sound driver's IOP RAM
        // (TMB's only transfers: the movie's PCM into 989SND's movie buffer).
        void setDma(Libraries &l, Guest &g)
        {
            if (l.sif.transfer || l.sndNative)
            {
                const uint32_t transfers = g.arg(0), count = g.arg(1);
                for (uint32_t i = 0; i < count && i < 32; ++i)
                {
                    const uint32_t t = transfers + 16u * i;
                    const uint32_t source = g.read32(t), dest = g.read32(t + 4), bytes = g.read32(t + 8);
                    if (bytes && bytes <= 0x200000u)
                        if (l.sif.transfer) l.sif.transfer(dest,g.in(source,bytes),bytes);
                        else l.snd.iopWrite(l,l.now(g),dest,g.in(source,bytes),bytes);
                }
            }
            g.retU(++l.sif.dmaId);
            l.io.stat |= 1u << 5;
            l.dispatcher()->kernel().irq(true, 5);
        }
        void dmaStat(Libraries &, Guest &g) { g.ret(-1); }

        // ---- SIF commands, the EE side (spec 14.6) ----
        // BOZO_SIF_TRACE=1: the EE side's SIF commands (sent, handlers, delivered) to stderr.
        bool sifTrace()
        {
            static const bool on = [] {
                const char *e = std::getenv("BOZO_SIF_TRACE");
                return e && *e && *e != '0';
            }();
            return on;
        }

        // sceSifSetCmdBuffer(table, entries): the game's user command handler table; the table it replaces (0: none).
        void setCmdBuffer(Libraries &l, Guest &g)
        {
            SifState &s = l.sif;
            const uint32_t old = s.eeCommandTable, table = g.arg(0), entries = g.arg(1);
            if (table && (entries > 0x10000u || !g.runtime().memory.hostPointer(table, entries * 8u)))
                throw std::runtime_error("native sceSifSetCmdBuffer: the table is not EE RAM");
            s.eeCommandTable = table;
            s.eeCommandCapacity = table ? entries : 0;
            s.eeCommandGp.clear();
            g.retU(old);
        }
        // sceSifAddCmdHandler(command, function, data) / sceSifRemoveCmdHandler(command): the table's entry written (the
        // function and data, or zeros), the caller's gp kept for the handler.
        void writeCmdHandler(Libraries &l, Guest &g, uint32_t command, uint32_t function, uint32_t data)
        {
            SifState &s = l.sif;
            const uint32_t index = command & 0x7FFFFFFFu;
            if (command & 0x80000000u)
                throw std::runtime_error("native sceSifAddCmdHandler: system command handlers are not answered natively");
            if (!s.eeCommandTable || index >= s.eeCommandCapacity)
                throw std::runtime_error("native sceSifAddCmdHandler: command " + std::to_string(index) +
                                         " is outside the handler table (sceSifSetCmdBuffer)");
            g.write32(s.eeCommandTable + index * 8u, function);
            g.write32(s.eeCommandTable + index * 8u + 4u, data);
            if (function)
                s.eeCommandGp[index] = g.context()->r[28].uw[0];
            else
                s.eeCommandGp.erase(index);
            if (sifTrace())
                std::fprintf(stderr, "[sif] EE command %u handler 0x%x data 0x%x\n", index, function, data);
        }
        void addCmdHandler(Libraries &l, Guest &g)
        {
            writeCmdHandler(l, g, g.arg(0), g.arg(1), g.arg(2));
            g.ret(0);
        }
        void removeCmdHandler(Libraries &l, Guest &g)
        {
            writeCmdHandler(l, g, g.arg(0), 0, 0);
            g.ret(0);
        }
        // sceSifSendCmd / isceSifSendCmd(command, packet, packet bytes, extra source, extra destination, extra bytes):
        // the extra data to IOP memory (SifState::transfer), the packet's header written (word 0: packet bytes | extra
        // bytes << 8; word 1: the extra's destination; word 2: the command) in the caller's packet too, as the SDK
        // writes it, and the packet handed to SifState::sendCommand. The set-sreg system command (0x80000001) writes the
        // IOP's software register (index at +0x10, value at +0x14). The command's id; 0 for a packet outside 16..112
        // bytes.
        void sendCmd(Libraries &l, Guest &g)
        {
            SifState &s = l.sif;
            const uint32_t command = g.arg(0), at = g.arg(1), bytes = g.arg(2);
            const uint32_t extraSource = g.arg(3), extraDest = g.arg(4);
            const int32_t extraSigned = g.sarg(5);
            const uint32_t extraBytes = extraSigned > 0 ? static_cast<uint32_t>(extraSigned) : 0;
            if (sifTrace())
                std::fprintf(stderr, "[sif] EE send command 0x%x packet 0x%x (%u bytes) extra 0x%x -> IOP 0x%x (%d bytes)\n",
                             command, at, bytes, extraSource, extraDest, extraSigned);
            if (bytes < 16 || bytes > 112 || extraBytes > 0xFFFFFFu)
            {
                g.ret(0);
                return;
            }
            if (extraBytes)
            {
                if (!s.transfer)
                    throw std::runtime_error("native sceSifSendCmd: extra data with no IOP memory provider (SifState::transfer)");
                s.transfer(extraDest, g.in(extraSource, extraBytes), extraBytes);
            }
            g.write32(at, bytes | (extraBytes << 8));
            g.write32(at + 4, extraBytes ? extraDest : 0);
            g.write32(at + 8, command);
            std::vector<uint8_t> packet(bytes);
            std::memcpy(packet.data(), g.in(at, bytes), bytes);
            if (command == 0x80000001u)
            {
                uint32_t index = 0, value = 0;
                std::memcpy(&index, packet.data() + 0x10, 4);
                if (bytes >= 0x18)
                    std::memcpy(&value, packet.data() + 0x14, 4);
                s.iopSreg[index & 31u] = value;
                g.retU(++s.dmaId);
                return;
            }
            if (command & 0x80000000u)
                throw std::runtime_error("native sceSifSendCmd: system command " + std::to_string(command & 0x7FFFFFFFu) +
                                         " is not answered natively");
            if (!s.sendCommand)
                throw std::runtime_error("native sceSifSendCmd: no IOP command producer (SifState::sendCommand)");
            g.retU(s.sendCommand(command, packet));
        }

        // sceSifGetOtherData(receive data, IOP source, EE destination, bytes, mode): IOP memory to the EE. The SDK sends
        // a SIF command and the IOP's sifcmd sends the bytes back by SIF DMA (mode 0 waits for them); natively they are
        // read from the IOP host's memory at once (SifState::receive) and the call returns 0. The receive data record
        // (src, dest, size) is filled as the SDK's is.
        void getOtherData(Libraries &l, Guest &g)
        {
            const uint32_t record = g.arg(0), source = g.arg(1), dest = g.arg(2);
            const int32_t bytes = static_cast<int32_t>(g.arg(3));
            if (!l.sif.receive)
                throw std::runtime_error("native sceSifGetOtherData: no IOP memory provider (SifState::receive)");
            if (bytes > 0)
            {
                std::vector<uint8_t> data(static_cast<size_t>(bytes));
                if (!l.sif.receive(source, data.data(), static_cast<uint32_t>(bytes)))
                    throw std::runtime_error("native sceSifGetOtherData: IOP source outside the provider's memory");
                g.write(dest, data.data(), static_cast<uint32_t>(bytes));
            }
            if (record)
            {
                g.write32(record, source);
                g.write32(record + 4, dest);
                g.write32(record + 8, static_cast<uint32_t>(bytes));
            }
            g.ret(0);
        }
    }

    uint32_t deliverEeCommand(Libraries &l, uint32_t command, std::span<const uint8_t> packet, uint32_t extraDestination,
                              std::span<const uint8_t> extra)
    {
        SifState &s = l.sif;
        if (packet.size() < 16 || packet.size() > ee::kSifCommandPacketBytes)
            throw std::runtime_error("native SIF command to the EE: a packet must be 16..128 bytes");
        Runtime &rt = l.dispatcher()->runtime();
        if (!extra.empty())
        {
            uint8_t *to = rt.memory.hostPointer(extraDestination, static_cast<uint32_t>(extra.size()));
            if (!to)
                throw std::runtime_error("native SIF command to the EE: its extra data's destination is not EE RAM");
            std::memcpy(to, extra.data(), extra.size());
        }
        const uint32_t index = command & 0x7FFFFFFFu;
        if (command & 0x80000000u)
            throw std::runtime_error("native SIF command to the EE: system commands are not answered natively");
        if (!s.eeCommandTable || index >= s.eeCommandCapacity)
            throw std::runtime_error("native SIF command to the EE: no handler table holds command " +
                                     std::to_string(index) + " (sceSifSetCmdBuffer)");
        const uint8_t *entry = rt.memory.hostPointer(s.eeCommandTable + index * 8u, 8);
        if (!entry)
            throw std::runtime_error("native SIF command to the EE: the handler table is not EE RAM");
        uint32_t function = 0, data = 0;
        std::memcpy(&function, entry, 4);
        std::memcpy(&data, entry + 4, 4);
        const uint64_t tag = ++s.eeCommandSerial;
        if (sifTrace())
        {
            uint32_t word4 = 0;
            if (packet.size() >= 20)
                std::memcpy(&word4, packet.data() + 16, 4);
            std::fprintf(stderr, "[sif] IOP command 0x%x to the EE (%zu bytes, extra %zu to 0x%x, word 0x10 = 0x%x): handler 0x%x\n",
                         command, packet.size(), extra.size(), extraDestination, word4, function);
        }
        if (function)
        {
            const auto gp = s.eeCommandGp.find(index);
            s.eeCommandPackets[tag].assign(packet.begin(), packet.end());
            ee::QueuedHandler h;
            h.kind = ee::kInvokeSifCommand;
            h.pc = function;
            h.a[1] = data;
            h.gp = gp != s.eeCommandGp.end() ? gp->second : 0;
            h.tag = tag;
            l.queueHandler(h, Resume{});
        }
        return static_cast<uint32_t>(tag);
    }

    void placeEeCommand(Libraries &l, uint64_t tag, uint32_t address)
    {
        auto it = l.sif.eeCommandPackets.find(tag);
        if (it == l.sif.eeCommandPackets.end())
            throw std::runtime_error("native SIF command handler stacked with no packet");
        uint8_t *to = l.dispatcher()->runtime().memory.hostPointer(address, static_cast<uint32_t>(it->second.size()));
        if (!to)
            throw std::runtime_error("native SIF command handler's packet space is not EE RAM");
        std::memcpy(to, it->second.data(), it->second.size());
        l.sif.eeCommandPackets.erase(it);
        if (sifTrace())
            std::fprintf(stderr, "[sif] IOP command handler started (tag %llu, packet 0x%x)\n",
                         static_cast<unsigned long long>(tag), address);
    }

    void addSif(std::vector<Function> &out)
    {
        out.push_back({"sceSifInitRpc", kSif, initRpc});
        out.push_back({"sceSifExitRpc", kSif, nothing});
        out.push_back({"sceSifExitCmd", kSif, nothing});
        // The SIF command layer's set-up, and the DMA chain armed before a sceSifSetDma: nothing to set up or arm (the
        // native sceSifSetDma's data reaches the IOP at once). Amplitude's sound set-up calls sceSifInitCmd itself.
        out.push_back({"sceSifInitCmd", kSif, nothing});
        out.push_back({"sceSifSetDChain", kSif, nothing});
        out.push_back({"isceSifSetDChain", kSif, nothing});
        out.push_back({"sceSifLoadFileReset", kSif, nothing});
        out.push_back({"sceSifWriteBackDCache", kSif, nothing});
        out.push_back({"sceSifResetIop", kSif, rebootIop});
        out.push_back({"sceSifIsAliveIop", kSif, isAliveIop});
        out.push_back({"sceSifAllocSysMemory", kSif, allocSysMemory});
        out.push_back({"sceSifFreeSysMemory", kSif, freeIopHeap});
        out.push_back({"sceSifLoadStartModule", kSif, loadStartModule});
        out.push_back({"sceSifLoadModuleBuffer", kSif, loadModuleBuffer});
        out.push_back({"_sceSifLoadModuleBuffer", kSif, loadModuleBuffer});
        out.push_back({"sceSifLoadStartModuleBuffer", kSif, loadStartModuleBuffer});
        out.push_back({"sceSifBindRpc", kSif, bindRpc});
        out.push_back({"sceSifCallRpc", kSif, callRpc, false, false, true});
        out.push_back({"sceSifCheckStatRpc", kSif, checkStatRpc});
        out.push_back({"sceSifGetSreg", kSif, getSreg});
        out.push_back({"sceSifSetSreg", kSif, setSreg});
        out.push_back({"sceSifInitIopHeap", kSif, initIopHeap});
        out.push_back({"sceSifAllocIopHeap", kSif, allocIopHeap});
        out.push_back({"sceSifFreeIopHeap", kSif, freeIopHeap});
        out.push_back({"sceSifQueryMemSize", kSif, queryMemSize});
        out.push_back({"sceSifQueryMaxFreeMemSize", kSif, queryMaxFreeMemSize});
        out.push_back({"sceSifQueryTotalFreeMemSize", kSif, queryTotalFreeMemSize});
        out.push_back({"sceSifLoadModule", kSif, loadModule});
        out.push_back({"sceSifRebootIop", kSif, rebootIop});
        out.push_back({"sceSifSyncIop", kSif, syncIop});
        out.push_back({"sceSifSetDma", kSif, setDma});
        out.push_back({"sceSifDmaStat", kSif, dmaStat});
        out.push_back({"sceSifGetOtherData", kSif, getOtherData});
        out.push_back({"sceSifSetCmdBuffer", kSif, setCmdBuffer});
        out.push_back({"sceSifAddCmdHandler", kSif, addCmdHandler});
        out.push_back({"sceSifRemoveCmdHandler", kSif, removeCmdHandler});
        out.push_back({"sceSifSendCmd", kSif, sendCmd});
        out.push_back({"isceSifSendCmd", kSif, sendCmd});
    }
}
