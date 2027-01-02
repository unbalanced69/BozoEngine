// bozo-libs-tests: the native libraries' parts no call log checks yet (docs/specs/libraries.md): the memory card's
// save path (the `save` run has no call log), and the heap and rand rules on their own.
#include "bozo/libs/libraries.h"
#include "bozo/libs/crt_math.h"

#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <span>
#include <vector>
#include <filesystem>
#include <fstream>
#include <chrono>

namespace
{
    int g_failures = 0;
    void eq(const char *what, long long got, long long want)
    {
        if (got == want)
            return;
        ++g_failures;
        std::printf("FAIL %s: %lld, expected %lld\n", what, got, want);
    }

    struct Machine
    {
        std::unique_ptr<Runtime> rt = std::make_unique<Runtime>();
        R5900Context ctx;
        bozo::libs::Libraries libs;

        // Calls a native function with up to eight arguments; returns v0.
        int32_t call(const char *name, std::initializer_list<uint32_t> args)
        {
            int i = 0;
            for (uint32_t a : args)
            {
                if (i < 4)
                    ctx.r[4 + i].sd[0] = static_cast<int32_t>(a);
                else
                    ctx.r[8 + i - 4].sd[0] = static_cast<int32_t>(a);
                ++i;
            }
            const bozo::libs::Function *f = libs.find(name);
            if (!f)
            {
                ++g_failures;
                std::printf("FAIL no native %s\n", name);
                return 0;
            }
            bozo::libs::Guest g(*rt, &ctx);
            f->handler(libs, g);
            return ctx.r[2].sw[0];
        }
        // sceMcSync's result.
        int32_t result()
        {
            call("sceMcSync", {0, 0x100000, 0x100004});
            int32_t r;
            std::memcpy(&r, rt->memory.ram() + 0x100004, 4);
            return r;
        }
        void string(uint32_t at, const char *s) { std::memcpy(rt->memory.ram() + at, s, std::strlen(s) + 1); }
    };

    void linearPssDemux()
    {
        // sceMpegDemuxPss is sceMpegDemuxPssRing with ring 0: the data is read where it is, and the fifth argument (a
        // leftover register) is not a ring size.
        if (!bozo::libs::haveVideoDecoder())
            return;
        Machine m;
        uint8_t *ram = m.rt->memory.ram();
        const uint32_t data = 0x200000;
        const uint8_t payload[] = {0x00, 0x00, 0x01, 0xB3, 0x28, 0x01, 0xE0, 0x13};
        std::vector<uint8_t> sector(0x800, 0);
        const uint8_t video[] = {0x00, 0x00, 0x01, 0xE0, 0x00, 0x0B, 0x81, 0x00, 0x00};
        std::memcpy(&sector[0], video, sizeof(video));
        std::memcpy(&sector[sizeof(video)], payload, sizeof(payload));
        const size_t padAt = sizeof(video) + sizeof(payload);
        const size_t padLength = 0x800 - padAt - 6;
        const uint8_t padding[] = {0x00, 0x00, 0x01, 0xBE, static_cast<uint8_t>(padLength >> 8), static_cast<uint8_t>(padLength)};
        std::memcpy(&sector[padAt], padding, sizeof(padding));
        std::memcpy(ram + data, sector.data(), sector.size());
        std::memset(ram + 0x300000, 0xEE, 0x800);
        eq("linear demux takes the sector", m.call("sceMpegDemuxPssRing", {0x100000, data, 0x800, 0, 0x1234}), 0x800);
        eq("linear demux reads the data where it is", m.libs.mpeg.es.size(), sizeof(payload));
        eq("linear demux payload", m.libs.mpeg.es.size() == sizeof(payload) &&
                                       std::memcmp(m.libs.mpeg.es.data(), payload, sizeof(payload)) == 0, 1);
    }

    // SIF commands, the EE side (libraries.md 14.6): the game's handler table, and sceSifSendCmd's header, extra data and
    // producer; the set-sreg system command; refused sizes.
    void sifCommands()
    {
        Machine m;
        uint8_t *ram = m.rt->memory.ram();
        const uint32_t table = 0x100000, packet = 0x101000, extra = 0x102000;
        eq("SetCmdBuffer: no table before", m.call("sceSifSetCmdBuffer", {table, 4}), 0);
        eq("SetCmdBuffer: the old table", m.call("sceSifSetCmdBuffer", {table, 4}), static_cast<int32_t>(table));
        m.ctx.r[28].uw[0] = 0x123450;
        eq("AddCmdHandler", m.call("sceSifAddCmdHandler", {1, 0x150108, 0x2199c0}), 0);
        uint32_t entry[2];
        std::memcpy(entry, ram + table + 8, sizeof entry);
        eq("handler entry function", entry[0], 0x150108);
        eq("handler entry data", entry[1], 0x2199c0);
        eq("handler gp kept", m.libs.sif.eeCommandGp.at(1), 0x123450);
        m.call("sceSifRemoveCmdHandler", {1});
        std::memcpy(entry, ram + table + 8, sizeof entry);
        eq("removed handler entry", entry[0] | entry[1], 0);
        eq("removed handler gp", m.libs.sif.eeCommandGp.count(1), 0);

        std::vector<uint8_t> sent, moved;
        uint32_t sentCommand = 0, movedTo = 0;
        m.libs.sif.sendCommand = [&](uint32_t command, std::span<const uint8_t> p) {
            sentCommand = command;
            sent.assign(p.begin(), p.end());
            return 7u;
        };
        m.libs.sif.transfer = [&](uint32_t to, const uint8_t *data, uint32_t bytes) {
            movedTo = to;
            moved.assign(data, data + bytes);
        };
        for (uint32_t i = 0; i < 32; ++i)
            ram[packet + i] = static_cast<uint8_t>(0xA0 + i);
        for (uint32_t i = 0; i < 64; ++i)
            ram[extra + i] = static_cast<uint8_t>(i);
        eq("SendCmd: the producer's id", m.call("sceSifSendCmd", {2, packet, 24, extra, 0x45000, 64}), 7);
        eq("SendCmd: command", sentCommand, 2);
        eq("SendCmd: packet bytes", sent.size(), 24);
        uint32_t header[3];
        std::memcpy(header, sent.data(), sizeof header);
        eq("SendCmd: header size word", header[0], 24u | (64u << 8));
        eq("SendCmd: header destination", header[1], 0x45000);
        eq("SendCmd: header command", header[2], 2);
        eq("SendCmd: body kept", sent[16], 0xA0 + 16);
        eq("SendCmd: header written back", std::memcmp(ram + packet, sent.data(), 12), 0);
        eq("SendCmd: extra destination", movedTo, 0x45000);
        eq("SendCmd: extra bytes", moved.size() == 64 && std::memcmp(moved.data(), ram + extra, 64) == 0, 1);
        moved.clear();
        eq("isceSifSendCmd: no extra", m.call("isceSifSendCmd", {3, packet, 16, 0, 0, 0}), 7);
        std::memcpy(header, sent.data(), sizeof header);
        eq("no extra: size word", header[0], 16);
        eq("no extra: destination 0", header[1], 0);
        eq("no extra: nothing moved", moved.size(), 0);
        eq("SendCmd: packet under 16 bytes refused", m.call("sceSifSendCmd", {2, packet, 12, 0, 0, 0}), 0);
        eq("SendCmd: packet over 112 bytes refused", m.call("sceSifSendCmd", {2, packet, 128, 0, 0, 0}), 0);
        uint32_t sreg[2] = {5, 0xCAFE};
        std::memcpy(ram + packet + 16, sreg, sizeof sreg);
        sentCommand = 0;
        eq("set-sreg answered", m.call("sceSifSendCmd", {0x80000001u, packet, 24, 0, 0, 0}) != 0, 1);
        eq("set-sreg writes the IOP register", m.libs.sif.iopSreg[5], 0xCAFE);
        eq("set-sreg not sent to the producer", sentCommand, 0);
    }

    // sceSifGetOtherData(record, IOP source, EE destination, bytes, mode): the IOP host's bytes copied to the EE at once,
    // the record filled (src, dest, size); 0.
    void sifGetOtherData()
    {
        Machine m;
        std::vector<uint8_t> iop(0x1000);
        for (size_t i = 0; i < iop.size(); ++i)
            iop[i] = static_cast<uint8_t>(i * 7 + 3);
        m.libs.sif.receive = [&](uint32_t address, uint8_t *out, uint32_t bytes) {
            if (address < 0xd0000 || address + bytes > 0xd0000 + iop.size())
                return false;
            std::memcpy(out, iop.data() + (address - 0xd0000), bytes);
            return true;
        };
        eq("GetOtherData returns 0", m.call("sceSifGetOtherData", {0x100000, 0xd0100, 0x200000, 0x40, 0}), 0);
        eq("GetOtherData copies the IOP bytes", std::memcmp(m.rt->memory.ram() + 0x200000, iop.data() + 0x100, 0x40), 0);
        uint32_t record[3];
        std::memcpy(record, m.rt->memory.ram() + 0x100000, sizeof record);
        eq("record src", record[0], 0xd0100);
        eq("record dest", record[1], 0x200000);
        eq("record size", record[2], 0x40);
    }

    void memoryCard()
    {
        Machine m;
        m.call("sceMcInit", {});
        m.call("sceMcGetInfo", {0, 0, 0x100010, 0x100014, 0x100018});
        eq("first GetInfo: a new card", m.result(), -1);
        m.call("sceMcGetInfo", {0, 0, 0x100010, 0x100014, 0x100018});
        eq("second GetInfo", m.result(), 0);
        uint32_t freeClusters;
        std::memcpy(&freeClusters, m.rt->memory.ram() + 0x100014, 4);
        eq("free clusters of an empty card", freeClusters, 0x2000);

        // The save run's sequence (tmb-calls.md section 5): the folder, its files, the save, globalFile.
        m.string(0x101000, "BASCUS-97101/globalFile");
        m.call("sceMcGetDir", {0, 0, 0x101000, 0, 1, 0x102000});
        eq("globalFile on a fresh card", m.result(), -4);
        m.string(0x101000, "/BASCUS-97101");
        m.call("sceMcMkdir", {0, 0, 0x101000});
        eq("Mkdir", m.result(), 0);
        m.call("sceMcMkdir", {0, 0, 0x101000});
        eq("Mkdir again (exists: -4)", m.result(), -4);
        m.string(0x101000, "/BASCUS-97101/icon.sys");
        m.call("sceMcOpen", {0, 0, 0x101000, 0x203});
        const int32_t fd = m.result();
        eq("Open with CREAT", fd > 0, 1);
        m.string(0x103000, "PS2D-icon");
        m.call("sceMcWrite", {static_cast<uint32_t>(fd), 0x103000, 964});
        eq("Write", m.result(), 964);
        eq("Flush submission", m.call("sceMcFlush", {static_cast<uint32_t>(fd)}), 0);
        eq("Flush completion", m.result(), 0);
        uint32_t completed = 0;
        std::memcpy(&completed, m.rt->memory.ram() + 0x100000, 4);
        eq("Flush command identity", completed, 0xA);
        eq("Flush preserves the open cursor", m.libs.mc.files.at(fd).position, 964);
        eq("Flush result consumed once", m.call("sceMcSync", {0, 0, 0}), -1);
        m.call("sceMcFlush", {static_cast<uint32_t>(fd)});
        eq("Repeated flush is supported", m.result(), 0);
        m.call("sceMcClose", {static_cast<uint32_t>(fd)});
        eq("Close", m.result(), 0);
        m.call("sceMcFlush", {static_cast<uint32_t>(fd)});
        eq("Flush rejects a closed descriptor", m.result(), -4);
        m.call("sceMcOpen", {0, 0, 0x101000, 0x1});
        const int32_t rd = m.result();
        m.call("sceMcRead", {static_cast<uint32_t>(rd), 0x104000, 2000});
        eq("Read what was written", m.result(), 964);
        eq("Read's bytes", std::memcmp(m.rt->memory.ram() + 0x104000, "PS2D-icon", 10), 0);
        m.call("sceMcClose", {static_cast<uint32_t>(rd)});
        m.string(0x101000, "BASCUS-97101/*");
        m.call("sceMcGetDir", {0, 0, 0x101000, 0, 50, 0x102000});
        eq("the folder's listing: ., .., icon.sys", m.result(), 3);
        eq("third entry's name", std::strcmp(reinterpret_cast<const char *>(m.rt->memory.ram() + 0x102000 + 128 + 32), "icon.sys"), 0);
        m.string(0x101000, "*");
        m.call("sceMcGetDir", {0, 0, 0x101000, 0, 50, 0x102000});
        eq("the root: ., .., BASCUS-97101", m.result(), 3);
        m.string(0x101000, "BASCUS-97101/missing");
        m.call("sceMcOpen", {0, 0, 0x101000, 0x1});
        eq("Open of a missing file", m.result(), -4);
        m.string(0x101000, "BASLUS-20933SCSYS/*");
        m.call("sceMcGetDir", {0, 0, 0x101000, 0, 50, 0x102000});
        eq("a listing in a missing folder", m.result(), -4);
    }

    void heapAndRand()
    {
        Machine m;
        m.libs.heap.reset(0x751b20, 0x2000000);
        eq("malloc 0x3c0", m.call("malloc", {0x3c0}), 0x751b20);
        eq("malloc 0x408", m.call("malloc", {0x408}), 0x751ee0);
        m.call("free", {0x751ee0});
        eq("malloc 0x1008 reuses the freed block", m.call("malloc", {0x1008}), 0x751ee0);
        eq("malloc 0x18 rounds to 16", m.call("malloc", {0x18}), 0x752ef0);
        eq("next", m.call("malloc", {0x18}), 0x752f10);
        m.call("srand", {0});
        eq("rand 1", m.call("rand", {}), 0);
        eq("rand 2", m.call("rand", {}), 0x5851f42d);
        eq("rand 3", m.call("rand", {}), 0x40b18ccf);
        m.string(0x100000, "x%d");
        eq("scePrintf formats as printf", m.call("scePrintf", {0x100000, 42}), 3);
    }
}

// The CD stream's free-mode drive (libraries.md section 8): a sector every kSectorCycles from sceCdStStart, paused
// while the ring is full.
static void cdStream()
{
    using namespace bozo::libs;
    CdState cd;
    cd.ringSectors = 0x50;
    cd.producedAt = 1000;
    cd.advance(1000 + 10 * kSectorCycles + 5);
    eq("sectors arrived after 10 periods", static_cast<long long>(cd.produced), 10);
    eq("the next one's cycle", static_cast<long long>(cd.readyAt(11)), 1000 + 11 * kSectorCycles);
    cd.advance(1000 + 500 * kSectorCycles);
    eq("the ring fills and the drive waits", static_cast<long long>(cd.produced), 0x50);
    cd.delivered = 0x20;
    eq("reading on from a full ring", static_cast<long long>(cd.readyAt(0x40)),
       1000 + 500 * kSectorCycles + 0x10 * kSectorCycles);

    CdState paused;
    paused.ringSectors = 0x50;
    paused.producedAt = 1000;
    paused.advance(1000 + 4 * kSectorCycles);
    paused.paused = true;
    paused.advance(1000 + 40 * kSectorCycles);
    eq("a paused drive reads nothing", static_cast<long long>(paused.produced), 4);
    paused.paused = false;
    paused.advance(1000 + 43 * kSectorCycles);
    eq("it reads on from its resume", static_cast<long long>(paused.produced), 7);
}

// The SIF layer and the 989SND driver's rules that need no disc (libraries.md sections 14 and 15): the IOP heap, a
// bind, module ids, the SIF registers, a command batch and a direct call with the driver's last result.
static void sifAndSnd()
{
    using namespace bozo::libs;
    IopHeap heap;
    eq("first IOP block", heap.allocate(0x42C), 0x7FE60);
    eq("16-byte aligned", heap.allocate(0xA24), 0x80290);
    const uint32_t c = heap.allocate(0x5FC);
    eq("third", c, 0x80CC0);
    heap.release(0x80290);
    eq("first fit reuses the hole", heap.allocate(0x100), 0x80290);
    eq("block lookup", heap.blockAt(c + 8), c);

    {
        Machine q;
        eq("IOP RAM size", q.call("sceSifQueryMemSize", {}), 0x200000);
        eq("fresh heap's largest block", q.call("sceSifQueryMaxFreeMemSize", {}), 0x200000 - 0x7FE60);
        eq("fresh heap's free total", q.call("sceSifQueryTotalFreeMemSize", {}), 0x200000 - 0x7FE60);
        const uint32_t a = static_cast<uint32_t>(q.call("sceSifAllocIopHeap", {0x10000}));
        const uint32_t b = static_cast<uint32_t>(q.call("sceSifAllocIopHeap", {0x8000}));
        q.call("sceSifFreeIopHeap", {a});
        eq("largest block after a hole", q.call("sceSifQueryMaxFreeMemSize", {}), 0x200000 - 0x7FE60 - 0x18000);
        eq("free total counts the hole", q.call("sceSifQueryTotalFreeMemSize", {}), 0x200000 - 0x7FE60 - 0x8000);
        (void)b;
    }

    Machine m;
    m.libs.sndNative = true;
    const uint32_t client = 0x100000, send = 0x100100, recv = 0x100200;
    eq("bind, first attempt", m.call("sceSifBindRpc", {client, 0x123456, 0}), 0);
    uint32_t server;
    std::memcpy(&server, m.rt->memory.ram() + client + 0x24, 4);
    eq("no server yet", server, 0);
    m.call("sceSifBindRpc", {client, 0x123456, 0});
    std::memcpy(&server, m.rt->memory.ram() + client + 0x24, 4);
    eq("bound at the second", server, 0x1F10000);
    eq("module 1", m.call("sceSifLoadModule", {0x100400, 0, 0}), 1);
    eq("module 2", m.call("sceSifLoadModule", {0x100400, 0, 0}), 2);
    std::vector<std::string> arguments;
    m.libs.sif.moduleLoaderWithArguments = [&](const std::string &, const std::vector<std::string> &given)
    {
        arguments = given;
        return 7;
    };
    std::memcpy(m.rt->memory.ram() + 0x100500, "thpri=39\0spucore=2\0", 20);
    eq("a module loaded with arguments", m.call("sceSifLoadModule", {0x100400, 20, 0x100500}), 7);
    eq("its arguments split at their NULs", arguments == std::vector<std::string>({"thpri=39", "spucore=2"}), 1);
    eq("a module loaded with none", m.call("sceSifLoadModule", {0x100400, 0, 0}), 7);
    eq("no arguments", arguments.empty(), 1);
    m.libs.sif.moduleLoaderWithArguments = {};
    eq("set sreg (old value)", m.call("sceSifSetSreg", {8, 5}), 0);
    eq("get sreg", m.call("sceSifGetSreg", {8}), 5);

    // A batch: one SetMasterVolume(3, 0x334); then GetMasterVolume(3) directly, then a batch whose command has no
    // result: its slot holds the driver's last result.
    const uint32_t batch[9] = {1, 3, 0x334, 0, 0, 0, 0, 0, 0x09};
    std::memcpy(m.rt->memory.ram() + send, batch, sizeof(batch));
    m.call("sceSifCallRpc", {client, 0x4A, 1, send, 36, recv, 12, 0});
    const uint32_t group = 3;
    std::memcpy(m.rt->memory.ram() + send, &group, 4);
    m.call("sceSifCallRpc", {client, 0x0A, 1, send, 4, recv, 12, 0});
    uint32_t reply[3];
    std::memcpy(reply, m.rt->memory.ram() + recv, 12);
    eq("reply opens with -1", reply[0], 0xFFFFFFFFu);
    eq("GetMasterVolume", reply[1], 0x334);
    eq("reply closes with -1", reply[2], 0xFFFFFFFFu);
    const uint32_t stop[9] = {1, 0x80000002u, 0, 0, 0, 0, 0, 0, 0x15};
    std::memcpy(m.rt->memory.ram() + send, stop, sizeof(stop));
    m.call("sceSifCallRpc", {client, 0x4A, 1, send, 36, recv, 12, 0});
    std::memcpy(reply, m.rt->memory.ram() + recv, 12);
    eq("a command with no result leaves the last one", reply[1], 0x334);
    uint32_t fno;
    std::memcpy(&fno, m.rt->memory.ram() + 0x1F10024, 4);
    eq("server data: the function", fno, 0x4A);
}

void reentrantAllocator() {
    Machine m;
    m.libs.heap.reset(0x100000,0x200000);
    eq("malloc uses shared heap",m.call("malloc",{64}),0x100000);
    std::memset(m.rt->memory.ram()+0x100040,0xaa,32);
    eq("reentrant calloc follows malloc",m.call("_calloc_r",{0x800,2,16}),0x100040);
    eq("calloc zeroes",m.rt->memory.ram()[0x100040],0);
    m.call("_free_r",{0x800,0x100000});
    eq("reentrant free shares malloc allocator",m.call("_malloc_r",{0x800,64}),0x100000);
    const size_t blocks=m.libs.heap.blocks();
    eq("calloc overflow",m.call("_calloc_r",{0x800,0xffffffff,2}),0);
    eq("malloc alignment overflow",m.call("malloc",{0xfffffff8}),0);
    eq("overflow keeps allocator unchanged",m.libs.heap.blocks(),blocks);
}
void cardSlotAliases() {
    Machine m;
    m.call("sceMcGetInfo",{0,1,0x100010,0x100014,0x100018});
    eq("default card slot policy",m.result(),-4);
    m.libs.mc.slotMask=3;
    m.call("sceMcGetInfo",{0,1,0x100010,0x100014,0x100018});
    eq("configured alias detects card",m.result(),-1);
    uint32_t command;std::memcpy(&command,m.rt->memory.ram()+0x100000,4);
    eq("sync reports completed command",command,1);
    eq("sync without a pending operation",m.call("sceMcSync",{0,0,0}),-1);
}
// A port's own card folder, and a port with no card in it.
void cardPorts() {
    const auto root=std::filesystem::temp_directory_path()/
        ("bozo-mc-ports-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        Machine m;
        m.libs.mc.portDirectory[0]=(root/"mine").string();
        m.libs.mc.inserted[1]=false;
        m.call("sceMcGetInfo",{0,0,0x100010,0x100014,0x100018});
        eq("card in port 1",m.result(),-1);
        m.string(0x110000,"save");m.call("sceMcOpen",{0,0,0x110000,0x203});const auto fd=m.result();
        m.string(0x111000,"mine");m.call("sceMcWrite",{uint32_t(fd),0x111000,4});m.result();
        m.call("sceMcClose",{uint32_t(fd)});m.result();
        eq("saved in the port's own folder",std::filesystem::file_size(root/"mine"/"save"),4u);
        uint32_t type=7;
        std::memcpy(m.rt->memory.ram()+0x100010,&type,4);
        m.call("sceMcGetInfo",{1,0,0x100010,0x100014,0x100018});
        eq("empty port",m.result(),-10);
        std::memcpy(&type,m.rt->memory.ram()+0x100010,4);
        eq("empty port's card type",type,0u);
        m.call("sceMcOpen",{1,0,0x110000,0x203});
        eq("no file opened on an empty port",m.result()<0,1);
    }
    {
        Machine m;
        m.libs.mc.portDirectory[1]=(root/"mine").string(); // the card moved to the other port
        m.string(0x110000,"save");m.call("sceMcOpen",{1,0,0x110000,1});
        eq("the card's save in the other port",m.result()>0,1);
    }
    std::error_code ec;
    std::filesystem::remove(root/"mine"/"save",ec);std::filesystem::remove(root/"mine",ec);std::filesystem::remove(root,ec);
}
void nativeCardDirectories() {
    Machine m;
    m.call("sceMcInit",{});
    m.call("sceMcGetInfo",{0,0,0,0,0});m.result();
    m.libs.mc.card(0).create("SAVE",true,m.libs.mc.date);
    m.libs.mc.card(0).create("SAVE/one",false,m.libs.mc.date);
    m.libs.mc.card(0).create("SAVE/two",false,m.libs.mc.date);
    m.string(0x110000,"/SAVE");
    m.call("sceMcChdir",{0,0,0x110000,0x110100});
    eq("change directory completes",m.result(),0);
    eq("chdir returns old root",std::strcmp(reinterpret_cast<char *>(m.rt->memory.ram()+0x110100),"/"),0);
    m.string(0x110000,"one");
    m.call("sceMcOpen",{0,0,0x110000,1});
    const int32_t fd=m.result();
    eq("open relative to current directory",fd>0,1);
    m.call("sceMcClose",{uint32_t(fd)});m.result();
    m.string(0x110000,"*");
    m.call("sceMcGetDir",{0,0,0x110000,0,2,0x120000});
    eq("first listing page includes dot entries",m.result(),2);
    m.call("sceMcGetDir",{0,0,0x110000,1,2,0x120000});
    eq("continued listing returns remaining files",m.result(),2);
    eq("continued page starts with one",std::strcmp(reinterpret_cast<char *>(m.rt->memory.ram()+0x120000+32),"one"),0);
    m.call("sceMcGetDir",{0,0,0x110000,1,2,0x120000});
    eq("listing terminates",m.result(),0);
    // Creation order, not name order: a card lists "b" made before "a" first, and a file made again keeps its place.
    m.libs.mc.card(0).create("ORDER",true,m.libs.mc.date);
    m.libs.mc.card(0).create("ORDER/b",false,m.libs.mc.date);
    m.libs.mc.card(0).create("ORDER/a",false,m.libs.mc.date);
    m.libs.mc.card(0).create("ORDER/b",false,m.libs.mc.date);
    const auto ordered=m.libs.mc.card(0).list("ORDER");
    eq("listing in creation order",ordered.size()==2&&ordered[0]=="ORDER/b"&&ordered[1]=="ORDER/a",1);
    m.string(0x110000,"..");
    m.call("sceMcChdir",{0,0,0x110000,0});eq("parent directory",m.result(),0);
    eq("parent restored root",m.libs.mc.currentDirectory[0].empty(),1);
}
void nativeCardFlushPersistence() {
    const auto root=std::filesystem::temp_directory_path()/
        ("bozo-mc-flush-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        Machine m;m.libs.mc.hostDirectory=root.string();
        m.call("sceMcGetInfo",{0,0,0,0,0});m.result();
        m.string(0x110000,"save");m.call("sceMcOpen",{0,0,0x110000,0x203});const auto fd=m.result();
        m.string(0x111000,"native-");m.call("sceMcWrite",{uint32_t(fd),0x111000,7});eq("host write",m.result(),7);
        m.call("sceMcFlush",{uint32_t(fd)});eq("host flush",m.result(),0);
        m.string(0x111000,"save");m.call("sceMcWrite",{uint32_t(fd),0x111000,4});eq("write after flush",m.result(),4);
        m.call("sceMcFlush",{uint32_t(fd)});eq("second host flush",m.result(),0);
        std::ifstream in(root/"mc0"/"save",std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)),{});
        eq("flushed bytes available before close",bytes=="native-save",1);
        m.call("sceMcClose",{uint32_t(fd)});m.result();
    }
    {
        Machine m;m.libs.mc.hostDirectory=root.string();
        m.call("sceMcGetInfo",{0,0,0,0,0});m.result();
        m.string(0x110000,"save");m.call("sceMcOpen",{0,0,0x110000,1});const auto fd=m.result();
        m.call("sceMcRead",{uint32_t(fd),0x111000,64});eq("flushed save reload size",m.result(),11);
        eq("flushed save reload bytes",std::memcmp(m.rt->memory.ram()+0x111000,"native-save",11),0);
        m.call("sceMcClose",{uint32_t(fd)});m.result();
    }
    std::filesystem::remove(root/"mc0"/"save");
    std::filesystem::remove(root/"mc0");std::filesystem::remove(root/"mc1");std::filesystem::remove(root);
}
// A card kept in a host folder is not part of a save state: loading a state takes it back from the folder, and the
// game's writes after it reach the folder (a state's card in memory had no folder and lost them).
void nativeCardStateKeepsHostFolder() {
    const auto root=std::filesystem::temp_directory_path()/
        ("bozo-mc-state-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::vector<uint8_t> saved;
    {
        Machine m; // the state's machine: a card in memory with a file of its own
        m.call("sceMcGetInfo",{0,0,0,0,0});m.result();
        m.string(0x110000,"state-only");m.call("sceMcOpen",{0,0,0x110000,0x203});const auto fd=m.result();
        m.call("sceMcClose",{uint32_t(fd)});m.result();
        bozo::state::Archive w;m.libs.serialize(w);saved=w.data();
    }
    {
        std::filesystem::create_directories(root/"mc0");
        std::ofstream(root/"mc0"/"kept",std::ios::binary)<<"kept";
    }
    {
        Machine m;m.libs.mc.hostDirectory=root.string();
        bozo::state::Archive r(saved);m.libs.serialize(r);
        eq("folder's file after a state",m.libs.mc.card(0).find("kept")!=nullptr,1);
        eq("state's own card dropped",m.libs.mc.card(0).find("state-only")==nullptr,1);
        m.string(0x110000,"after");m.call("sceMcOpen",{0,0,0x110000,0x203});const auto fd=m.result();
        m.string(0x111000,"x");m.call("sceMcWrite",{uint32_t(fd),0x111000,1});m.result();
        m.call("sceMcClose",{uint32_t(fd)});m.result();
        eq("write after a state on the host",std::filesystem::exists(root/"mc0"/"after"),1);
    }
    std::error_code ec;std::filesystem::remove_all(root,ec);
}
void scriptSticks() {
    bozo::libs::ScriptInput input;std::string error;
    eq("stick names parse",input.load(0,"0:LUP/2,0:RRIGHT/2,4:UP/2,4:LDOWN/2,8:LEFT/2",error),true);
    bozo::libs::PadInputState s;
    input.read(0,0,s);
    eq("LUP: no button",s.buttons,0);eq("LUP: left stick up",s.ly,0x00);eq("LUP: lx centred",s.lx,0x80);
    eq("RRIGHT: right stick right",s.rx,0xFF);eq("stick entries press nothing",s.pressure[2],0);
    input.read(4,0,s);
    eq("D-pad up still a button",s.buttons,bozo::libs::kPadUp);eq("LDOWN wins over the D-pad's push",s.ly,0xFF);
    input.read(8,0,s);eq("D-pad alone still pushes the stick",s.lx,0x00);
    input.read(10,0,s);eq("released sticks centre",s.ly,0x80);
    bozo::libs::ScriptInput part;eq("part of the way parses",part.load(0,"0:LUP50/2,0:LRIGHT0/2",error),true);
    part.read(0,0,s);eq("LUP50",s.ly,0x40);eq("LRIGHT0: centred",s.lx,0x80);
    eq("over 100 refused",part.load(0,"0:LUP101/2",error),false);
    bozo::libs::ScriptInput bad;eq("unknown names still refused",bad.load(0,"0:LSIDE/2",error),false);
}
void liveScriptInput() {
    const auto path=std::filesystem::temp_directory_path()/
        ("bozo-live-pad-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto write=[&](const char *text){std::ofstream out(path);out<<text;};
    bozo::libs::LiveScriptInput input(path.string());
    bozo::libs::PadInputState state;
    write("0:CROSS/2");input.read(100,0,state);
    eq("live script starts relative to update",state.buttons,bozo::libs::kPadCross);
    input.read(102,0,state);eq("live script releases",state.buttons,0);
    write("0:START/4");input.read(110,0,state);
    eq("changed live script restarts",state.buttons,bozo::libs::kPadStart);
    write("0:");input.read(111,0,state);
    eq("partial write keeps last valid input",state.buttons,bozo::libs::kPadStart);
    input.read(114,0,state);eq("partial write cannot hold button forever",state.buttons,0);
    std::filesystem::remove(path);
}
void nativeMultitap() {
    Machine m;
    eq("sceMtapInit",m.call("sceMtapInit",{}),1);
    eq("MTAPMAN major version 3",m.call("sceMtapGetModVersion",{})>>8,3);
    eq("no multitap in port 2",m.call("sceMtapPortOpen",{1}),0);
    eq("multitap in port 1",m.call("sceMtapPortOpen",{0}),1);
    eq("libpad sees it",m.libs.pad.multitap,true);
    eq("port 1 connected",m.call("sceMtapGetConnection",{0}),1);
    eq("port 2 not connected",m.call("sceMtapGetConnection",{1}),0);
    eq("the last report",m.call("mtapStatus",{0,0x2000,0x2004}),1);
    uint32_t report[2];std::memcpy(report,m.rt->memory.ram()+0x2000,8);
    eq("it says connected",report[0],1u);eq("and four slots",report[1],4u);
    eq("port 2's",m.call("mtapStatus",{1,0x2000,0x2004}),1);std::memcpy(report,m.rt->memory.ram()+0x2000,8);
    eq("is not",report[0],0u);eq("and has one",report[1],1u);
    eq("four slots behind the multitap",m.call("scePadGetSlotMax",{0}),4);
    eq("one slot on port 2",m.call("scePadGetSlotMax",{1}),1);
    eq("close",m.call("sceMtapPortClose",{0}),1);
    eq("libpad sees it closed",m.libs.pad.multitap,false);
    eq("one slot without the multitap",m.call("scePadGetSlotMax",{0}),1);
    eq("scePadPortClose",m.call("scePadPortClose",{0,0}),1);
    eq("scePadEnd",m.call("scePadEnd",{}),1);
    m.libs.pad.multitapAttached=false;
    eq("unplugged multitap does not open",m.call("sceMtapPortOpen",{0}),0);
    eq("unplugged multitap is not connected",m.call("sceMtapGetConnection",{0}),0);
}
void nativeIsoFiles() {
    std::vector<uint8_t> iso(24*2048);
    const auto word=[](uint8_t *at,uint32_t value){for(int i=0;i<4;++i){at[i]=uint8_t(value>>(8*i));at[7-i]=at[i];}};
    const auto record=[&](uint8_t *at,const std::string &name,uint32_t sector,uint32_t bytes,bool directory){
        const uint8_t size=uint8_t((33+name.size()+1)&~1u);
        at[0]=size;word(at+2,sector);word(at+10,bytes);at[25]=directory?2:0;
        at[28]=1;at[31]=1;at[32]=uint8_t(name.size());std::memcpy(at+33,name.data(),name.size());return size;
    };
    uint8_t *pvd=iso.data()+16*2048;pvd[0]=1;std::memcpy(pvd+1,"CD001",5);pvd[6]=1;
    record(pvd+156,std::string(1,'\0'),20,2048,true);
    record(iso.data()+20*2048,"ASSET",21,2048,true);
    record(iso.data()+21*2048,"DATA.BIN;1",22,3000,false);
    std::memset(iso.data()+22*2048,0x22,2048);std::memset(iso.data()+23*2048,0x33,2048);
    const auto path=std::filesystem::temp_directory_path()/("bozo-iso-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".iso");
    {std::ofstream f(path,std::ios::binary);f.write(reinterpret_cast<const char *>(iso.data()),iso.size());}
    {
        Machine m;m.libs.cd.imagePath=path.string();
        m.string(0x101000,"cdrom0:\\asset\\data.bin;1");
        eq("native ISO file search",m.call("sceCdSearchFile",{0x102000,0x101000}),1);
        uint32_t size;std::memcpy(&size,m.rt->memory.ram()+0x102004,4);eq("ISO byte size",size,3000);
        const auto fd=m.call("sceOpen",{0x101000,1});eq("native file descriptor",fd,3);
        eq("native file seek",m.call("sceLseek",{uint32_t(fd),2040,0}),2040);
        eq("unaligned sector-spanning file read",m.call("sceRead",{uint32_t(fd),0x103000,32}),32);
        eq("read first sector tail",m.rt->memory.ram()[0x103007],0x22);
        eq("read next sector head",m.rt->memory.ram()[0x103008],0x33);
        eq("sector read starts",m.call("sceCdRead",{22,2,0x104000,0}),1);
        eq("sector read is initially busy",m.call("sceCdSync",{1}),1);
        eq("cancel sector read",m.call("sceCdBreak",{}),1);
        eq("cancelled read is no longer busy",m.call("sceCdSync",{1}),0);
        eq("cancelled read reports SCECdErABRT",m.call("sceCdGetError",{}),1);
        eq("break does not undo bytes already delivered",m.rt->memory.ram()[0x104000],0x22);
        eq("break while idle succeeds",m.call("sceCdBreak",{}),1);
        eq("idle break stays idle",m.call("sceCdSync",{1}),0);
        eq("read after cancellation starts",m.call("sceCdRead",{23,1,0x104000,0}),1);
        eq("new read clears abort error",m.call("sceCdGetError",{}),0);
        eq("new read delivers its own sector",m.rt->memory.ram()[0x104000],0x33);
        eq("new read has its own completion time",m.call("sceCdSync",{1}),1);
        eq("native file close",m.call("sceClose",{uint32_t(fd)}),0);
        eq("closed descriptor cannot read",m.call("sceRead",{uint32_t(fd),0x103000,1}),-1);
        uint32_t lbn;std::memcpy(&lbn,m.rt->memory.ram()+0x102000,4);
        eq("no IOP memory, no IOP read",m.call("sceCdReadIOPm",{lbn,2,0x4000,0}),0);
        uint32_t iopAt=0;std::vector<uint8_t> iopData;
        m.libs.sif.transfer=[&](uint32_t at,const uint8_t *from,uint32_t bytes){iopAt=at;iopData.assign(from,from+bytes);};
        eq("sectors read into IOP memory",m.call("sceCdReadIOPm",{lbn,2,0x4000,0}),1);
        eq("the IOP address",iopAt,0x4000);
        eq("two sectors",iopData.size(),4096);
        eq("the first sector's tail",iopData[2047],0x22);
        eq("the next sector's head",iopData[2048],0x33);
        eq("sceCdSync sees the read",m.call("sceCdSync",{1}),1);
    }
    std::filesystem::remove(path);
}
void nativeDualLayerIso() {
    const auto word=[](uint8_t *at,uint32_t value){for(int i=0;i<4;++i){at[i]=uint8_t(value>>(8*i));at[7-i]=at[i];}};
    const auto record=[&](uint8_t *at,const std::string &name,uint32_t sector,uint32_t bytes,bool directory){
        const uint8_t size=uint8_t((33+name.size()+1)&~1u);
        at[0]=size;word(at+2,sector);word(at+10,bytes);at[25]=directory?2:0;
        at[28]=1;at[31]=1;at[32]=uint8_t(name.size());std::memcpy(at+33,name.data(),name.size());return size;
    };
    const auto volume=[&](uint8_t *base,uint32_t sectors,const std::string &file,uint8_t fill){
        uint8_t *pvd=base+16*2048;pvd[0]=1;std::memcpy(pvd+1,"CD001",5);pvd[6]=1;word(pvd+80,sectors);
        record(pvd+156,std::string(1,'\0'),18,2048,true);
        record(base+18*2048,"LEVELS",19,2048,true);
        record(base+19*2048,file,20,2048,false);
        std::memset(base+20*2048,fill,2048);
    };
    std::vector<uint8_t> iso((24+16)*2048);
    volume(iso.data(),24,"A.BIN;1",0xAA);
    std::vector<uint8_t> second(32*2048);
    volume(second.data(),32,"B.BIN;1",0xBB);
    std::memcpy(iso.data()+24*2048,second.data()+16*2048,16*2048);
    const auto path=std::filesystem::temp_directory_path()/("bozo-dvd9-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".iso");
    {std::ofstream f(path,std::ios::binary);f.write(reinterpret_cast<const char *>(iso.data()),iso.size());}
    {
        Machine m;m.libs.cd.imagePath=path.string();
        eq("dual-layer info returns",m.call("sceCdReadDvdDualInfo",{0x104000,0x104004}),1);
        uint32_t dual,start;std::memcpy(&dual,m.rt->memory.ram()+0x104000,4);std::memcpy(&start,m.rt->memory.ram()+0x104004,4);
        eq("image is dual-layer",dual,1);
        eq("second layer starts 16 sectors before its descriptor",start,8);
        m.string(0x101000,"\\LEVELS\\B.BIN;1");
        eq("layer 1 search",m.call("sceCdLayerSearchFile",{0x102000,0x101000,1}),1);
        uint32_t lbn;std::memcpy(&lbn,m.rt->memory.ram()+0x102000,4);eq("layer 1 extent is the disc's own sector",lbn,28);
        eq("layer 0 search does not see layer 1's file",m.call("sceCdSearchFile",{0x102000,0x101000}),0);
        m.string(0x101000,"\\LEVELS");
        eq("directory search on layer 1",m.call("sceCdLayerSearchFile",{0x102000,0x101000,1}),1);
        std::memcpy(&lbn,m.rt->memory.ram()+0x102000,4);eq("layer 1 directory sector",lbn,27);
        m.string(0x101000,"cdrom0:\\levels\\a.bin;1");
        eq("layer 0 search through the layer call",m.call("sceCdLayerSearchFile",{0x102000,0x101000,0}),1);
        std::memcpy(&lbn,m.rt->memory.ram()+0x102000,4);eq("layer 0 extent",lbn,20);
        eq("no third layer",m.call("sceCdLayerSearchFile",{0x102000,0x101000,2}),0);
    }
    std::filesystem::remove(path);
    std::vector<uint8_t> single(24*2048);
    volume(single.data(),24,"A.BIN;1",0xAA);
    const auto singlePath=std::filesystem::temp_directory_path()/("bozo-dvd5-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())+".iso");
    {std::ofstream f(singlePath,std::ios::binary);f.write(reinterpret_cast<const char *>(single.data()),single.size());}
    {
        Machine m;m.libs.cd.imagePath=singlePath.string();
        {const uint32_t ones=0xFFFFFFFFu;std::memcpy(m.rt->memory.ram()+0x104000,&ones,4);}
        eq("single-layer info returns",m.call("sceCdReadDvdDualInfo",{0x104000,0x104004}),1);
        uint32_t dual;std::memcpy(&dual,m.rt->memory.ram()+0x104000,4);eq("single-layer image",dual,0);
        m.string(0x101000,"\\LEVELS\\A.BIN;1");
        eq("no layer 1 on a single-layer image",m.call("sceCdLayerSearchFile",{0x102000,0x101000,1}),0);
    }
    std::filesystem::remove(singlePath);
}

static void padCalls()
{
    Machine m;
    m.call("scePadInit", {0});
    eq("no buffer before PortOpen", m.call("scePadGetDmaStr", {0, 0}), 0);
    m.call("scePadPortOpen", {0, 0, 0x100000});
    eq("the port's buffer", m.call("scePadGetDmaStr", {0, 0}), 0x100000);
    m.libs.framesEnded = 7;
    eq("frames counted while open", m.call("scePadGetFrameCount", {0, 0}), 7);
    eq("no count when closed", m.call("scePadGetFrameCount", {1, 0}), 0);
    eq("two ports", m.call("scePadGetPortMax", {}), 2);
    eq("the padman version libpad asks for", m.call("scePadGetModVersion", {}) >> 8, 4);
    eq("no combinations", m.call("scePadInfoComb", {0, 0, 0xFFFFFFFFu, 0}), 0);
    eq("warning level", m.call("scePadSetWarningLevel", {1}), 0);
    eq("vref", m.call("scePadSetVrefParam", {0, 0, 0x100100}), 1);
    eq("second init", m.call("scePadInit2", {0}), 1);

    eq("req state set", m.call("scePadSetReqState", {0, 0, 2}), 1);
    eq("req state read", m.call("scePadGetReqState", {0, 0}), 2);
    eq("another port's unchanged", m.call("scePadGetReqState", {1, 0}), 0);

    m.call("scePadSetMainMode", {0, 0, 1, 3});
    m.call("scePadEnterPressMode", {0, 0});
    m.libs.framesEnded = 10;
    m.call("scePadRead", {0, 0, 0x100200});
    eq("pressure mode", m.rt->memory.ram()[0x100201], 0x79);
    eq("exit press", m.call("scePadExitPressMode", {0, 0}), 1);
    eq("busy after a command", m.call("scePadGetState", {0, 0}), 5);
    m.libs.framesEnded = 12;
    m.call("scePadRead", {0, 0, 0x100200});
    eq("analog, not pressure", m.rt->memory.ram()[0x100201], 0x73);
    eq("button info", m.call("scePadSetButtonInfo", {0, 0, 0xFFF}), 1);
    eq("busy after button info", m.call("scePadGetState", {0, 0}), 5);

    m.call("scePadStateIntToStr", {6, 0x100300});
    eq("state name", std::strcmp(reinterpret_cast<const char *>(m.rt->memory.ram() + 0x100300), "STABLE"), 0);
    m.call("scePadStateIntToStr", {99, 0x100300});
    eq("no state name", m.rt->memory.ram()[0x100300], 0);
    m.call("scePadReqIntToStr", {2, 0x100300});
    eq("req name", std::strcmp(reinterpret_cast<const char *>(m.rt->memory.ram() + 0x100300), "BUSY"), 0);
}

// libpad2 and libvib (pad2.cpp): sockets on libpad's controllers, the 18-byte report, the profile and the motors.
static void pad2Calls()
{
    struct Recorder final : bozo::libs::PadInput
    {
        void read(uint32_t, int player, bozo::libs::PadInputState &out) override
        {
            out = bozo::libs::PadInputState{};
            out.connected = player == 0;
            if (player != 0)
                return;
            out.buttons = bozo::libs::kPadCross | bozo::libs::kPadR1 | bozo::libs::kPadSelect;
            out.lx = 0x10;
            out.ry = 0xF0;
            for (int i = 0; i < 12; ++i)
                out.pressure[static_cast<size_t>(i)] = (out.buttons & bozo::libs::kPadPressureOrder[i]) ? 0xC8 : 0x00;
        }
        void rumble(int player, bool small, uint8_t large) override { last = {player, small, large}; }
        struct { int player = -1; bool small = false; uint8_t large = 0; } last;
    } input;
    Machine m;
    m.libs.pad.input = &input;
    eq("dbc init", m.call("sceDbcInit", {}), 1);
    eq("pad2 init", m.call("scePad2Init", {0}), 1);
    auto words = [&](uint32_t at, std::initializer_list<uint32_t> values)
    {
        for (uint32_t v : values) { std::memcpy(m.rt->memory.ram() + at, &v, 4); at += 4; }
    };
    words(0x100000, {2, 0, 0, 0x5A5A}); // flag, port 0, slot 0, an uninitialised number
    words(0x100040, {2, 1, 0, 0});      // port 1
    eq("unaligned buffer", m.call("scePad2CreateSocket", {0x100000, 0x100204}), -1);
    const int32_t first = m.call("scePad2CreateSocket", {0x100000, 0x100200});
    const int32_t second = m.call("scePad2CreateSocket", {0x100040, 0x100300});
    eq("socket numbers", first >= 0 && second >= 0 && first != second, 1);
    eq("a connected pad is stable", m.call("scePad2GetState", {static_cast<uint32_t>(first)}), 1);
    eq("port 2's pad is there, idle", m.call("scePad2GetState", {static_cast<uint32_t>(second)}), 1);
    eq("no such socket", m.call("scePad2GetState", {99}), 0);
    eq("profile size", m.call("scePad2GetButtonProfile", {static_cast<uint32_t>(first), 0x100400}), 4);
    eq("every button id", m.rt->memory.ram()[0x100400] & m.rt->memory.ram()[0x100403], 0xFF);
    eq("report size", m.call("scePad2Read", {static_cast<uint32_t>(first), 0x100500}), 18);
    const uint8_t *d = m.rt->memory.ram() + 0x100500;
    eq("buttons active low, SELECT bit 0", d[0], 0xFE);
    eq("R1 and CROSS clear in the second byte", d[1], 0xFF & ~((bozo::libs::kPadR1 | bozo::libs::kPadCross) >> 8));
    eq("sticks RX RY LX LY", d[2] == 0x80 && d[3] == 0xF0 && d[4] == 0x10 && d[5] == 0x80, 1);
    eq("cross pressure in the controller's place (byte 12)", d[12], 0xC8);
    eq("R1 pressure after L1 (byte 15)", d[15], 0xC8);
    eq("L2 pressure (byte 16)", d[16], 0x00);
    eq("button info: cross (id 14) pressed", m.call("scePad2GetButtonInfo", {0, 0x100500, 14}), 1);
    eq("button info: start (id 3) released", m.call("scePad2GetButtonInfo", {0, 0x100500, 3}), 0);
    eq("button info: LX (id 18)", m.call("scePad2GetButtonInfo", {0, 0x100500, 18}), 0x10);
    eq("button info: no id 32", m.call("scePad2GetButtonInfo", {0, 0x100500, 32}), -1);
    eq("vibration profile", m.call("sceVibGetProfile", {static_cast<uint32_t>(first), 0x100600}), 1);
    eq("two motors", m.rt->memory.ram()[0x100600], 3);
    m.rt->memory.ram()[0x100700] = 0x01 | (0x55 << 1); // small on, large 0xD5's low seven bits
    m.rt->memory.ram()[0x100701] = 0x01;                // large bit 7
    eq("motors set", m.call("sceVibSetActParam", {static_cast<uint32_t>(first), 1, 0x100600, 2, 0x100700}), 1);
    eq("rumble to player 1", input.last.player == 0 && input.last.small && input.last.large == 0xD5, 1);
    eq("delete", m.call("scePad2DeleteSocket", {static_cast<uint32_t>(first)}), 1);
    eq("deleted socket has no pad", m.call("scePad2Read", {static_cast<uint32_t>(first), 0x100500}), -1);
    eq("end", m.call("scePad2End", {}), 1);
    eq("dbc end", m.call("sceDbcEnd", {}), 1);
}

// libmpeg off the reference layout (MpegOptions, a game on the SDK's model): the SDK's results, nothing written outside
// the work area, sceMpegAddBs taking ((bytes + 19) >> 4) << 4 bytes of coded video, sceMpegIsEnd from the stream alone.
static void mpegSdkModel()
{
    Machine m;
    // libmpeg's native functions exist only in builds with FFmpeg (runtime/CMakeLists.txt; CI builds without it).
    if (!m.libs.find("sceMpegInit"))
    {
        std::puts("libmpeg SDK model: skipped (no FFmpeg in this build)");
        return;
    }
    m.libs.mpegOptions.referenceLayout = false;
    m.libs.mpegOptions.paced = false;
    m.libs.mpegOptions.sdkNodata = true;
    const uint32_t tmbWord = 0x1717BC;
    std::memset(m.rt->memory.ram() + tmbWord, 0xAB, 4);
    eq("init (SDK)", m.call("sceMpegInit", {}), 1);
    eq("create (SDK)", m.call("sceMpegCreate", {0x100000, 0x110000, 0x122800}), 1);
    eq("no write to TMB's address", m.rt->memory.ram()[tmbWord], 0xAB);
    eq("first callback: none before", m.call("sceMpegAddCallback", {0x100000, 1, 0x1BE698, 0x200000}), 0);
    eq("again: the previous one", m.call("sceMpegAddCallback", {0x100000, 1, 0x1BE6A0, 0x200000}), 0x1BE698);
    // A sequence header and a picture start, 0xFB0 bytes given: 0xFC0 taken, as the SDK sends to the IPU.
    uint8_t *bs = m.rt->memory.ram() + 0x120000;
    std::memset(bs, 0, 0x1000);
    const uint8_t seq[] = {0, 0, 1, 0xB3}, pic[] = {0, 0, 1, 0x00};
    std::memcpy(bs, seq, 4);
    std::memcpy(bs + 0x40, pic, 4);
    eq("add bs", m.call("sceMpegAddBs", {0x100000, 0x120000, 0xFB0}), 1);
    eq("rounded up to 16 with the 19", m.libs.mpeg.es.size(), 0xFC0);
    eq("its picture counted", m.libs.mpeg.pictureStarts, 1);
    eq("not the end while input may come", m.call("sceMpegIsEnd", {0x100000}), 0);
    // MpegOptions::ipuInput: a transfer the game starts on channel 4 itself is coded video too (Shrek's NVL player;
    // io.cpp hands its bytes to mpegIpuInput, which needs the dispatcher's memory: here the bytes are given directly).
    uint8_t ipu[0x100] = {};
    std::memcpy(ipu, pic, 4);
    bozo::libs::mpegIpuInput(m.libs, ipu, sizeof ipu);
    eq("the IPU's input taken", m.libs.mpeg.es.size(), 0xFC0 + 0x100);
    eq("its picture counted too", m.libs.mpeg.pictureStarts, 2);
    // The stream ends at its sequence end: what follows (a buffer's stale tail) is not video.
    const uint8_t tail[0x20] = {0, 0, 1, 0xB7, 0, 0, 1, 0x00, 0, 0, 1, 0x00};
    bozo::libs::mpegIpuInput(m.libs, tail, sizeof tail);
    eq("the stream ends after its sequence end", m.libs.mpeg.es.size(), 0xFC0 + 0x100 + 4);
    eq("no picture after it", m.libs.mpeg.pictureStarts, 2);
    eq("the end seen", m.libs.mpeg.sequenceEnd, 1);
    bozo::libs::mpegIpuInput(m.libs, ipu, sizeof ipu);
    eq("nothing taken after the end", m.libs.mpeg.es.size(), 0xFC0 + 0x100 + 4);
    m.call("sceMpegReset", {0x100000});
    eq("reset leaves TMB's static word alone", m.rt->memory.ram()[0x171904], 0);
    eq("delete (SDK)", m.call("sceMpegDelete", {0x100000}), 1);
}

static void cardCalls()
{
    Machine m;
    auto put = [&](uint32_t at, const char *s) { std::strcpy(reinterpret_cast<char *>(m.rt->memory.ram() + at), s); };
    put(0x100400, "DIR");
    put(0x100440, "DIR/FILE");
    put(0x100480, "NEW");
    put(0x1004C0, "DIR/NEW");
    eq("one slot", m.call("sceMcGetSlotMax", {0}), 1);
    m.call("sceMcMkdir", {0, 0, 0x100400});
    eq("mkdir", m.result(), 0);
    m.call("sceMcOpen", {0, 0, 0x100440, 0x203});
    const int32_t fd = m.result();
    m.call("sceMcWrite", {uint32_t(fd), 0x100000, 100});
    eq("wrote", m.result(), 100);

    m.call("sceMcSeek", {uint32_t(fd), 10, 0});
    eq("seek from the start", m.result(), 10);
    m.call("sceMcSeek", {uint32_t(fd), 5, 1});
    eq("seek from here", m.result(), 15);
    m.call("sceMcSeek", {uint32_t(fd), 0xFFFFFFFEu, 2});
    eq("seek from the end", m.result(), 98);
    m.call("sceMcSeek", {uint32_t(fd), 0xFFFFFF00u, 0});
    eq("before the start", m.result(), -4);
    m.call("sceMcSeek", {999, 0, 0});
    eq("seek on no file", m.result(), -4);
    m.call("sceMcFlush", {uint32_t(fd)});
    eq("flush", m.result(), 0);
    m.call("sceMcFlush", {999});
    eq("flush of no file", m.result(), -4);

    m.call("sceMcDelete", {0, 0, 0x100440});
    eq("an open file stays", m.result(), -5);
    m.call("sceMcRename", {0, 0, 0x100440, 0x100480});
    eq("an open file keeps its name", m.result(), -5);
    m.call("sceMcClose", {uint32_t(fd)});
    m.result();

    uint8_t info[64] = {};
    info[5] = 11;
    info[8 + 5] = 12;
    info[20] = 0x27;
    std::memcpy(m.rt->memory.ram() + 0x100500, info, 64);
    m.call("sceMcSetFileInfo", {0, 0, 0x100440, 0x100500, 6});
    eq("set info", m.result(), 0);
    const auto *entry = m.libs.mc.card(0).find("DIR/FILE");
    eq("created kept", entry->created.month, 6);
    eq("modified set", entry->modified.month, 12);
    eq("attributes set", entry->attributes, 0x27);
    m.call("sceMcSetFileInfo", {0, 0, 0x100480, 0x100500, 6});
    eq("info of nothing", m.result(), -4);

    m.call("sceMcGetEntSpace", {0, 0, 0x100400});
    eq("entries free", m.result() > 0, 1);
    m.call("sceMcGetEntSpace", {0, 0, 0x100480});
    eq("no such directory", m.result(), -4);

    m.call("sceMcRename", {0, 0, 0x100440, 0x100480});
    eq("rename", m.result(), 0);
    eq("under the new name", m.libs.mc.card(0).exists("DIR/NEW"), 1);
    eq("not the old", m.libs.mc.card(0).exists("DIR/FILE"), 0);
    m.call("sceMcRename", {0, 0, 0x100440, 0x100480});
    eq("rename of nothing", m.result(), -4);
    m.call("sceMcDelete", {0, 0, 0x100400});
    eq("a directory with entries", m.result(), -6);
    m.call("sceMcDelete", {0, 0, 0x1004C0});
    eq("delete", m.result(), 0);
    m.call("sceMcDelete", {0, 0, 0x100400});
    eq("the empty directory", m.result(), 0);
    m.call("sceMcDelete", {0, 0, 0x100400});
    eq("deleted", m.result(), -4);

    m.call("sceMcMkdir", {0, 0, 0x100400});
    m.result();
    m.call("sceMcUnformat", {0, 0});
    eq("unformat", m.result(), 0);
    eq("empty", m.libs.mc.card(0).exists("DIR"), 0);
    m.call("sceMcGetInfo", {0, 0, 0, 0, 0x100600});
    m.result();
    uint32_t format = 1;
    std::memcpy(&format, m.rt->memory.ram() + 0x100600, 4);
    eq("not formatted", format, 0);
    m.call("sceMcFormat", {0, 0});
    eq("format", m.result(), 0);
    m.call("sceMcGetInfo", {0, 0, 0, 0, 0x100600});
    m.result();
    std::memcpy(&format, m.rt->memory.ram() + 0x100600, 4);
    eq("formatted", format, 1);

    m.call("sceMcChangeThreadPriority", {0x20});
    eq("priority", m.result(), 0);
    eq("end", m.call("sceMcEnd", {}), 0);

    const auto dir = std::filesystem::temp_directory_path() /
                     ("bozo-mc-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Machine host;
    host.libs.mc.hostDirectory = dir.string();
    auto hostPut = [&](uint32_t at, const char *s) { std::strcpy(reinterpret_cast<char *>(host.rt->memory.ram() + at), s); };
    hostPut(0x100400, "DIR");
    hostPut(0x100440, "DIR/FILE");
    hostPut(0x100480, "NEW");
    host.call("sceMcMkdir", {0, 0, 0x100400});
    host.result();
    host.call("sceMcOpen", {0, 0, 0x100440, 0x203});
    const int32_t hostFd = host.result();
    host.call("sceMcClose", {uint32_t(hostFd)});
    host.result();
    eq("on the host", std::filesystem::exists(dir / "mc0" / "DIR" / "FILE"), 1);
    host.call("sceMcRename", {0, 0, 0x100440, 0x100480});
    host.result();
    eq("renamed on the host", std::filesystem::exists(dir / "mc0" / "DIR" / "NEW"), 1);
    eq("old name gone on the host", std::filesystem::exists(dir / "mc0" / "DIR" / "FILE"), 0);
    host.call("sceMcFormat", {0, 0});
    host.result();
    eq("formatted on the host", std::filesystem::exists(dir / "mc0" / "DIR"), 0);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

static void dmaCalls()
{
    Machine m;
    eq("VIF0's handle", m.call("sceDmaGetChan", {0}), 0x10008000);
    eq("from scratchpad", m.call("sceDmaGetChan", {8}), 0x1000D000);
    eq("to scratchpad", m.call("sceDmaGetChan", {9}), 0x1000D400);
    eq("no such channel", m.call("sceDmaGetChan", {10}), 0);

    for (uint32_t i = 0; i < 32; ++i)
        m.rt->memory.ram()[0x100000 + i] = static_cast<uint8_t>(i + 1);
    bozo::libs::ioStore(m.libs, 0x1000D480, 4, 0x20, 0);
    eq("send to the scratchpad", m.call("sceDmaSendN", {0x1000D400, 0x100000, 2}), 0);
    eq("in the scratchpad", m.rt->memory.scratchpad()[0x20 + 17], 18);
    eq("sync of a copy", m.call("sceDmaSync", {0x1000D400, 1, 30}), 0);
    bozo::libs::ioStore(m.libs, 0x1000D080, 4, 0x20, 0);
    eq("receive from the scratchpad", m.call("sceDmaRecvN", {0x1000D000, 0x100100, 2}), 0);
    eq("in memory", m.rt->memory.ram()[0x100100 + 31], 32);
    eq("the store is known", bozo::libs::ioKnown(0x1000D080, 4, true), 1);
    eq("the load is known", bozo::libs::ioKnown(0x1000D080, 4, false), 1);
    {
        uint32_t pending = 0;
        eq("and reads the store back", static_cast<uint32_t>(bozo::libs::ioLoad(m.libs, 0x1000D080, 4, pending, 0)), 0x20);
    }
    eq("SIGLBLID is stored", bozo::libs::ioKnown(0x12001080u, 8, true), 1);
    eq("SIGLBLID is not read", bozo::libs::ioKnown(0x12001080u, 8, false), 0);

    eq("no watch left", m.call("sceDmaWatch", {0x10009000, 0x100000, 1, 0}), 0);
    eq("old stall address", m.call("sceDmaPutStallAddr", {0x100000}), 0);
    eq("new stall address", m.call("sceDmaPutStallAddr", {0}), 0x100000);
    m.libs.io.channels[1].chcr = 0x145;
    eq("pause gives the old CHCR", m.call("sceDmaPause", {0x10009000}), 0x145);
    eq("restart tells it was stopped", m.call("sceDmaRestart", {0x10009000, 0x145}), 0);
    eq("restart tells it was started", m.call("sceDmaRestart", {0x10009000, 0x45}), 1);
}

static void sifCalls()
{
    Machine m;
    for (const char *name : {"sceSifExitRpc", "sceSifExitCmd", "sceSifLoadFileReset"})
        eq(name, m.call(name, {}), 0);
    eq("write back", m.call("sceSifWriteBackDCache", {0x100000, 64}), 0);
    eq("alive", m.call("sceSifIsAliveIop", {}), 1);
    const int32_t block = m.call("sceSifAllocSysMemory", {0, 0x100, 0});
    eq("a block", block != 0, 1);
    eq("freed", m.call("sceSifFreeSysMemory", {uint32_t(block)}), 0);
    eq("freed once", m.call("sceSifFreeSysMemory", {uint32_t(block)}), -1);
    std::strcpy(reinterpret_cast<char *>(m.rt->memory.ram() + 0x100400), "cdrom0:\\M.IRX;1");
    eq("module 1", m.call("sceSifLoadStartModule", {0x100400, 0, 0, 0x100500}), 1);
    uint32_t result = 1;
    std::memcpy(&result, m.rt->memory.ram() + 0x100500, 4);
    eq("resident", result, 0);
    eq("buffer", m.call("sceSifLoadModuleBuffer", {0x100000, 0, 0}), 2);
    eq("inner buffer", m.call("_sceSifLoadModuleBuffer", {0x100000, 0, 0}), 3);
    eq("start buffer", m.call("sceSifLoadStartModuleBuffer", {0x100000, 0, 0, 0}), 4);
    m.libs.sndNative = false;
    eq("reset", m.call("sceSifResetIop", {0, 0}), 1);
    eq("modules gone", m.call("sceSifLoadModuleBuffer", {0x100000, 0, 0}), 1);
}

static void driveCalls()
{
    Machine m;
    bozo::libs::CdState &cd = m.libs.cd;
    eq("no disc", m.call("sceCdGetDiskType", {}), 0);
    cd.imagePath = "game.iso";
    eq("a DVD", m.call("sceCdGetDiskType", {}), 0x14);
    eq("ready", m.call("sceCdNcmdDiskReady", {}), 2);
    eq("no S command pending", m.call("sceCdSyncS", {1}), 0);
    eq("a break with nothing to break", m.call("sceCdBreak", {}), 1);
    eq("no error from it", m.call("sceCdGetError", {}), 0);

    eq("seek accepted", m.call("sceCdSeek", {1000}), 1);
    eq("the seek takes time", static_cast<long long>(cd.readEnd), static_cast<long long>(bozo::libs::kSeekCycles));
    eq("busy", m.call("sceCdNcmdDiskReady", {}), 6);
    eq("sync sees it busy", m.call("sceCdSync", {1}), 1);
    eq("break", m.call("sceCdBreak", {}), 1);
    eq("no longer busy", m.call("sceCdSync", {1}), 0);
    eq("aborted", m.call("sceCdGetError", {}), 1);
    eq("ready again", m.call("sceCdNcmdDiskReady", {}), 2);
    m.call("sceCdSeek", {1000});
    eq("a new command clears the error", m.call("sceCdGetError", {}), 0);
}

static void debugCalls()
{
    Machine m;
    eq("tty up", m.call("sceTtyInit", {}), 1);
    eq("every byte taken", m.call("sceTtyWrite", {0x100000, 16}), 16);
    eq("nothing to read", m.call("sceTtyRead", {0x100000, 16}), 0);
    for (const char *name : {"sceDeci2Open", "sceDeci2GrpOpen", "sceDeci2ReqSend", "sceDeci2Poll", "sceDeci2ExRecv",
                             "sceDeci2ExSend", "sceDeci2ExReqSend", "sceDeci2ExLock", "sceDeci2ExUnLock",
                             "sceDeci2Close", "sceDeci2GrpClose", "Deci2Call"})
        eq(name, m.call(name, {}), -1);
}

    // libm's float kernels (libraries.md section 3, L1): the Universal CRT's bits on every platform, within the band
    // the reduction keeps them in. Inputs where a correctly rounded value is one unit off (both of the CRT's paths:
    // below 2^-7 and the Taylor polynomials), and their negatives (sine odd, cosine even).
    void libmKernels()
    {
        const uint32_t sines[][2] = {{0x3a852018u, 0x3a852016u}, {0x3ab09237u, 0x3ab09233u}, {0x3e82a456u, 0x3e813a9cu},
                                     {0x3f3d7ca0u, 0x3f2ca6fcu}, {0x3f490fc3u, 0x3f3504e3u}};
        const uint32_t cosines[][2] = {{0x3a544395u, 0x3f7ffffau}, {0x3a77def6u, 0x3f7ffff8u}, {0x3ec84635u, 0x3f6ca9e1u},
                                       {0x3f3e5a71u, 0x3f3c6e51u}, {0x3f490fc5u, 0x3f350502u}};
        Machine m;
        for (int k = 0; k < 2; ++k)
            for (const auto &c : k ? cosines : sines)
                for (const uint32_t sign : {0u, 0x80000000u})
                {
                    m.ctx.fu[12] = c[0] ^ sign; // x
                    m.ctx.fu[13] = 0;           // y: always 0 from the reduction
                    m.call(k ? "__kernel_cosf" : "__kernel_sinf", {});
                    const uint32_t want = k ? c[1] : c[1] ^ sign;
                    eq(k ? "__kernel_cosf: the Universal CRT's bits" : "__kernel_sinf: the Universal CRT's bits",
                       m.ctx.fu[0], want);
                }
        // crtSinf and crtCosf past pi/4 (reduced by multiples of pi/2): near pi/2, where the reduced value is below
        // 2^-7, near pi, an angle past 22.78 and 100,000; ucrtbase.dll's bits, and their negatives.
        const uint32_t wide[][3] = {{0x3fc810bbu, 0x3f7ffe04u, 0x3bff1ef9u}, {0x3fc81e28u, 0x3f7ffe38u, 0x3bf1b213u},
                                    {0x40490fdau, 0x34222169u, 0xbf800000u}, {0x41b6365fu, 0xbf350507u, 0xbf3504e0u},
                                    {0x47c35000u, 0x3d126d55u, 0xbf7fd61cu}};
        for (const auto &w : wide)
            for (const uint32_t sign : {0u, 0x80000000u})
            {
                float x, sx, cx;
                const uint32_t xb = w[0] ^ sign;
                std::memcpy(&x, &xb, 4);
                sx = bozo::libs::crtSinf(x);
                cx = bozo::libs::crtCosf(x);
                uint32_t sb, cb;
                std::memcpy(&sb, &sx, 4);
                std::memcpy(&cb, &cx, 4);
                eq("crtSinf: the Universal CRT's bits", sb, w[1] ^ sign);
                eq("crtCosf: the Universal CRT's bits", cb, w[2]);
            }
    }

int main()
{
    libmKernels();
    padCalls();
    pad2Calls();
    mpegSdkModel();
    cardCalls();
    dmaCalls();
    sifCalls();
    debugCalls();
    driveCalls();
    reentrantAllocator();
    cardSlotAliases(); cardPorts();
    nativeMultitap();
    nativeIsoFiles();
    nativeDualLayerIso();
    nativeCardDirectories();
    liveScriptInput();
    scriptSticks();
    linearPssDemux();
    sifGetOtherData();
    sifCommands();
    {
        Machine m;
        m.ctx.fu[12] = std::bit_cast<uint32_t>(2.25f);
        m.call("sqrt", {});
        eq("float sqrt in f0", m.ctx.fu[0], std::bit_cast<uint32_t>(1.5f));
        m.libs.softDouble = true;
        m.ctx.r[4].ud[0] = std::bit_cast<uint64_t>(2.25);
        m.call("sqrt", {});
        eq("software-double sqrt in v0", static_cast<long long>(m.ctx.r[2].ud[0] == std::bit_cast<uint64_t>(1.5)), 1);
    }
    {
        // sceGsResetGraph's display mode stays the library's: the game may reuse scratchpad 0x100 (where the reference
        // also leaves it) before sceGsSetDefDispEnv (TMB from its fourth frame). NTSC interlaced, field mode off.
        Machine m;
        m.call("sceGsResetGraph", {0, 1, 2, 0});
        uint8_t *scratch = m.rt->memory.flat() + bozo::GuestMemory::flatOffset(bozo::kScratchpadBase + 0x100u, 4);
        eq("ResetGraph leaves its parameters at scratchpad 0x100", scratch[0] == 1 && scratch[1] == 2 && scratch[3] == 3, 1);
        std::memset(scratch, 0, 4);
        m.call("sceGsSetDefDispEnv", {0x100000, 0, 640, 448, 0, 0});
        uint64_t smode2 = 0;
        std::memcpy(&smode2, m.rt->memory.ram() + 0x100008, 8);
        eq("SetDefDispEnv's SMODE2 after the game reused the scratchpad", static_cast<long long>(smode2), 1);
    }
    {
        // Native graphics must reject the retired graphics paths without blocking movie input, T0 or VU0 data.
        for (uint32_t address : {0x10003000u, 0x10003C00u, 0x10008000u, 0x10009030u, 0x1000A000u,
                                 0x11008000u, 0x12001000u, 0xB2001000u})
            eq("retired graphics address", bozo::libs::graphicsIo(address), 1);
        for (uint32_t address : {0x10000000u, 0x10007000u, 0x1000B400u, 0x1000B410u, 0x1000E010u, 0x11004000u})
            eq("non-graphics service stays available", bozo::libs::graphicsIo(address), 0);
    }
    {
        // GS CSR: the FIFO reads empty (bits 14-15: 01), with FIELD 0 before any vblank; nothing else is set.
        bozo::libs::Libraries libs;
        uint32_t pending = 0;
        eq("GS CSR reads FIFO empty", static_cast<long long>(bozo::libs::ioLoad(libs, 0x12001000, 8, pending, 0)),
           static_cast<long long>(bozo::libs::kGsCsrFifoEmpty));
        eq("GS CSR FIFO field", static_cast<long long>((bozo::libs::ioLoad(libs, 0x12001000, 8, pending, 0) >> 14) & 3), 1);
        // VSINT: set while vblanks started after the last clear (no dispatcher: none has), cleared by a store of bit 3.
        libs.io.gsVsintCleared = 0;
        eq("GS CSR VSINT clear with no vblank since", static_cast<long long>(bozo::libs::ioLoad(libs, 0x12001000, 8, pending, 0) &
                                                                             bozo::libs::kGsCsrVsint), 0);
        bozo::libs::ioStore(libs, 0x12001000, 8, bozo::libs::kGsCsrVsint, 0);
        eq("GS CSR VSINT store records the vblank count", static_cast<long long>(libs.io.gsVsintCleared), 0);
        // FINISH: set by a GIF transfer's completion, cleared by a store of bit 1.
        libs.io.gsFinish = true;
        eq("GS CSR FINISH set", static_cast<long long>(bozo::libs::ioLoad(libs, 0x12001000, 8, pending, 0) &
                                                       bozo::libs::kGsCsrFinish), 2);
        bozo::libs::ioStore(libs, 0x12001000, 8, bozo::libs::kGsCsrFinish, 0);
        eq("GS CSR FINISH cleared by its store", static_cast<long long>(bozo::libs::ioLoad(libs, 0x12001000, 8, pending, 0) &
                                                                       bozo::libs::kGsCsrFinish), 0);
    }
    {
        // T0 on a temporary guest context must use that call's clock, including its reset epoch.
        // The thread's own context can still be at an earlier cycle while an override runs the temporary one.
        bozo::libs::Libraries libs;
        libs.io.timers[0].mode = 2; // 576 kHz: 512 EE cycles per tick
        bozo::libs::ioStore(libs, 0x10000000, 4, 7, 10000);
        uint32_t pending = 0;
        eq("T0 advances from the calling context's reset epoch",
           bozo::libs::ioLoad(libs, 0x10000000, 4, pending, 10000 + 10 * 512), 17);
        eq("T0 first read is not a poll", pending, 0);
        bozo::libs::ioLoad(libs, 0x10000000, 4, pending, 10000 + 10 * 512);
        eq("T0 repeated read charges one tick", pending, 512);
    }
    {
        // Timers 1-3 and the compare registers, read from the EE clock.
        for (uint32_t address : {0x10000020u, 0x10000800u, 0x10000810u, 0x10000820u, 0x10001000u, 0x10001010u, 0x10001020u,
                                 0x10001800u, 0x10001810u, 0x10001820u})
            eq("a timer register is known", bozo::libs::ioKnown(address, 4, false), 1);
        eq("Tn_HOLD is not", bozo::libs::ioKnown(0x10000030u, 4, false), 0);
        for (const uint32_t address : {0x10003020u, 0x10003800u, 0x10003C00u})
        {
            eq("an idle path's status is read", bozo::libs::ioKnown(address, 4, false), 1);
            eq("and not stored", bozo::libs::ioKnown(address, 4, true), 0);
        }
        eq("GIF_MODE is stored", bozo::libs::ioKnown(0x10003010u, 4, true), 1);
        eq("and not read", bozo::libs::ioKnown(0x10003010u, 4, false), 0);
        for (const uint32_t address : {0x10003820u, 0x10003C20u})
        {
            eq("a VIF's error mask is stored", bozo::libs::ioKnown(address, 4, true), 1);
            eq("and read", bozo::libs::ioKnown(address, 4, false), 1);
        }
        {
            // VIFn_ERR reads back its three bits; GIF_STAT gives GIF_MODE's M3R and IMT, and PATH3 as a port's model has it.
            bozo::libs::Libraries libs;
            uint32_t pending = 0;
            bozo::libs::ioStore(libs, 0x10003C20, 4, 0xFE, 0);
            eq("VIF1_ERR keeps 3 bits", bozo::libs::ioLoad(libs, 0x10003C20, 4, pending, 0), 6);
            eq("VIF0_ERR is its own", bozo::libs::ioLoad(libs, 0x10003820, 4, pending, 0), 0);
            eq("GIF_STAT is idle", bozo::libs::ioLoad(libs, 0x10003020, 4, pending, 0), 0);
            bozo::libs::ioStore(libs, 0x10003010, 4, 0xFF, 0);
            eq("M3R and IMT", bozo::libs::ioLoad(libs, 0x10003020, 4, pending, 0), 5);
            libs.io.path3Masked = true;
            eq("M3P", bozo::libs::ioLoad(libs, 0x10003020, 4, pending, 0), 7);
            libs.io.path3Held = true;
            eq("FQC with data held", bozo::libs::ioLoad(libs, 0x10003020, 4, pending, 0), 0x10000007);
        }
        for (const uint32_t address : {0x10003000u, 0x10003810u, 0x10003C10u})
        {
            eq("a path's reset is stored", bozo::libs::ioKnown(address, 4, true), 1);
            eq("and not read", bozo::libs::ioKnown(address, 4, false), 0);
        }
        {
            // MARK reads back what was stored (or what a port's VIF set); FBRST stores reach the port's hook.
            bozo::libs::Libraries libs;
            uint32_t pending = 0;
            std::vector<std::pair<uint32_t, uint32_t>> resets;
            libs.vifFbrst = [&](uint32_t vif, uint32_t value) { resets.push_back({vif, value}); };
            eq("VIF1_MARK is read", bozo::libs::ioKnown(0x10003C30u, 4, false), 1);
            eq("VIF0_MARK is stored", bozo::libs::ioKnown(0x10003830u, 4, true), 1);
            bozo::libs::ioStore(libs, 0x10003C30, 4, 0x12345, 0);
            eq("VIF1_MARK keeps 16 bits", bozo::libs::ioLoad(libs, 0x10003C30, 4, pending, 0), 0x2345);
            libs.io.vifMark[1] = 0x3007;
            eq("as a port's VIF set it", bozo::libs::ioLoad(libs, 0x10003C30, 4, pending, 0), 0x3007);
            eq("VIF0's is its own", bozo::libs::ioLoad(libs, 0x10003830, 4, pending, 0), 0);
            bozo::libs::ioStore(libs, 0x10003C10, 4, 8, 0);
            bozo::libs::ioStore(libs, 0x10003810, 4, 1, 0);
            eq("two FBRST stores seen", resets.size(), 2);
            eq("VIF1's STC", resets[0].first * 16 + resets[0].second, 0x18);
            eq("VIF0's reset", resets[1].first * 16 + resets[1].second, 0x01);
        }
        for (const uint32_t address : {0x10004000u, 0x10005000u, 0x10006000u})
        {
            eq("a FIFO takes a quadword", bozo::libs::ioKnown(address, 16, true), 1);
            eq("but not a word", bozo::libs::ioKnown(address, 4, true), 0);
            eq("and is not read", bozo::libs::ioKnown(address, 16, false), 0);
        }
        {
            // The FIFOs: counted, and handed in order to a port's hook with both halves (sceVpu0Reset, sceGsResetPath).
            bozo::libs::Libraries libs;
            std::vector<std::array<uint64_t, 3>> seen;
            bozo::libs::ioStore(libs, 0x10004000, 16, 1, 0, 2);
            libs.fifoWritten = [&](uint32_t fifo, uint64_t low, uint64_t high) { seen.push_back({fifo, low, high}); };
            bozo::libs::ioStore(libs, 0x10005000, 16, 0x11, 0, 0x22);
            bozo::libs::ioStore(libs, 0x10006000, 16, 0x33, 0, 0x44);
            eq("VIF0's FIFO counted without a hook", libs.io.fifoWrites[0], 1);
            eq("VIF1's FIFO counted", libs.io.fifoWrites[1], 1);
            eq("GIF's FIFO counted", libs.io.fifoWrites[2], 1);
            eq("the hook saw two quadwords", seen.size(), 2);
            eq("VIF1 is FIFO 1", seen[0][0], 1);
            eq("its low half", seen[0][1], 0x11);
            eq("its high half", seen[0][2], 0x22);
            eq("GIF is FIFO 2", seen[1][0], 2);
            eq("its high half", seen[1][2], 0x44);
        }
        eq("IPU_CTRL is read", bozo::libs::ioKnown(0x10002010u, 4, false), 1);
        eq("IPU_CTRL is stored", bozo::libs::ioKnown(0x10002010u, 4, true), 1);
        eq("IPU_CMD is read", bozo::libs::ioKnown(0x10002000u, 4, false), 1);
        eq("IPU_CMD is stored (BCLR; another command throws)", bozo::libs::ioKnown(0x10002000u, 4, true), 1);
        eq("IMR is stored", bozo::libs::ioKnown(0x12001010u, 8, true), 1);
        eq("IMR is not read", bozo::libs::ioKnown(0x12001010u, 8, false), 0);
        eq("a timer register is a word", bozo::libs::ioKnown(0x10001800u, 2, false), 0);

        bozo::libs::Libraries libs;
        uint32_t pending = 0;
        constexpr uint64_t line = 4920115ull * 2 / 525;
        eq("T3's mode as the kernel leaves it", bozo::libs::ioLoad(libs, 0x10001810, 4, pending, 0), 0x83);
        eq("T3 counts horizontal blanks from boot", bozo::libs::ioLoad(libs, 0x10001800, 4, pending, 5 * line), 5);
        eq("T3's first read is not a poll", pending, 0);
        bozo::libs::ioLoad(libs, 0x10001800, 4, pending, 5 * line + 1);
        eq("T3's repeated read charges a line", pending, line);

        bozo::libs::ioStore(libs, 0x10001010, 4, 0x82, 1000);
        bozo::libs::ioStore(libs, 0x10001000, 4, 40, 1000);
        bozo::libs::ioStore(libs, 0x10001020, 4, 77, 1000);
        pending = 0;
        eq("T2 counts at the clock its mode names", bozo::libs::ioLoad(libs, 0x10001000, 4, pending, 1000 + 3 * 512), 43);
        eq("T2's mode reads back", bozo::libs::ioLoad(libs, 0x10001010, 4, pending, 1000), 0x82);
        eq("T2's compare reads back", bozo::libs::ioLoad(libs, 0x10001020, 4, pending, 1000), 77);
        eq("the count wraps at 16 bits", bozo::libs::ioLoad(libs, 0x10001000, 4, pending, 1000 + 0x10000ull * 512), 40);
    }
    {
        // A frame-budget calibration: T0 at BUSCLK/256 measured over 256 changes of T3's count, each poll a few cycles.
        bozo::libs::Libraries libs;
        uint64_t cycle = 123456;
        uint32_t pending = 0;
        const auto poll = [&] {
            pending = 0;
            const uint64_t v = bozo::libs::ioLoad(libs, 0x10001800, 4, pending, cycle);
            cycle += pending + 40;
            return v;
        };
        bozo::libs::ioStore(libs, 0x10000010, 4, 0x82, cycle);
        for (uint64_t first = poll(); poll() == first;)
            ;
        bozo::libs::ioStore(libs, 0x10000000, 4, 0, cycle);
        for (int i = 0; i < 256; ++i)
            for (uint64_t last = poll(); poll() == last;)
                ;
        pending = 0;
        const uint64_t ticks = bozo::libs::ioLoad(libs, 0x10000000, 4, pending, cycle);
        constexpr uint64_t console = 256ull * (4920115ull * 2 / 525) / 512;
        eq("T0 over 256 lines is the console's, within 1%", ticks >= console - console / 100 && ticks <= console + console / 100, 1);
    }
    sifAndSnd();
    memoryCard();
    nativeCardFlushPersistence();
    nativeCardStateKeepsHostFolder();
    heapAndRand();
    cdStream();
    std::printf("%s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
