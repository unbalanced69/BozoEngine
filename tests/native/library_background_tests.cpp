// SPDX-License-Identifier: MIT
// A module's own idle loop (the lowest priority, never waiting), and turns that end with interrupts disabled.
#include "bozo/native/compiled_libraries.h"
#include <cstdio>
#include <stdexcept>
#include <string>
using namespace bozo::native::irx;
namespace {
void check(bool ok,const char *what){if(!ok)throw std::runtime_error(std::string("native background task: ")+what);}
constexpr uint32_t kRoot=0xd000,kIdle=0xd020,kInside=0xd040,kLeave=0xd060,kWorker=0xd080,kWoken=0xd0a0,
    kCreate=0xd300,kStart=0xd308,kSuspend=0xd310,kResume=0xd318,kDelay=0xd320;
unsigned idle=0,sections=0,worked=0;
bool endless=false;
void call(Env &e,uint32_t target){e.cpu.gpr[31]=0xd004;check(e.call(target,0xd004),"unexpected yield");}
void spawn(Env &e,uint32_t entry,uint32_t priority){
    const uint32_t d[]={0,0,entry,0x800,priority};for(unsigned n=0;n<5;++n)e.w32(0xd1a0+n*4,d[n]);
    e.cpu.gpr[4]=0xd1a0;call(e,kCreate);e.cpu.gpr[4]=e.cpu.gpr[2];e.cpu.gpr[5]=0;call(e,kStart);
}
void root(Env &e){const auto caller=e.cpu.gpr[31];spawn(e,kWorker,20);spawn(e,kIdle,126);e.cpu.gpr[2]=0;e.cpu.pc=caller;}
// for(;;){ CpuSuspendIntr; 5000 instructions, longer than any background turn; CpuResumeIntr; }
void idleLoop(Env &e){++idle;e.tick(10);e.cpu.gpr[4]=0xd1c0;e.cpu.gpr[31]=kInside;(void)e.call(kSuspend,kInside);}
void inside(Env &e){e.tick(5000);e.cpu.pc=endless?kInside:kLeave;}
void leave(Env &e){++sections;e.cpu.gpr[4]=e.r32(0xd1c0);e.cpu.gpr[31]=kIdle;(void)e.call(kResume,kIdle);}
void worker(Env &e){
    if(e.cpu.pc==kWoken)++worked;
    e.cpu.gpr[4]=1000;e.cpu.gpr[31]=kWoken;if(!e.call(kDelay,kWoken))return;
}
const Entry entries[]={{kRoot,root},{kIdle,idleLoop},{kInside,inside},{kLeave,leave},{kWorker,worker},{kWoken,worker}};
const Registration registration("background",0x911,0xd000,0x400,entries,6);
void add(CompiledLibraries &h){
    h.addImage({"background",0x911,0xd000,kRoot,0,std::vector<uint8_t>(0x400),
        {{kCreate,"thbase",4},{kStart,"thbase",6},{kSuspend,"intrman",17},{kResume,"intrman",18},{kDelay,"thbase",33}},{},false});
}
}
int main(){try{
    {
        bozo::libs::Libraries libraries;CompiledLibraries host(libraries,0x10000);
        host.setRootCallBudget(20000);add(host);
        check(host.startImage("background")==1,"the module starts");
        for(uint64_t ms=1;ms<=40;++ms)host.advanceTo(ms*294912);
        check(idle>40 && sections>40,"the loop keeps running, its sections whole");
        check(worked>=20,"the other task's delays come due beside it");
        const unsigned before=idle;for(uint64_t ms=41;ms<=50;++ms)host.advanceTo(ms*294912);
        check(idle>before && idle-before<2000,"a short turn each time");
    }
    {
        endless=true;bozo::libs::Libraries libraries;CompiledLibraries host(libraries,0x10000);
        host.setRootCallBudget(20000);add(host);bool failed=false;
        try{host.startImage("background");for(uint64_t ms=1;ms<=5;++ms)host.advanceTo(ms*294912);}
        catch(const std::runtime_error &e){failed=std::string(e.what()).find("callbacks excluded")!=std::string::npos;}
        check(failed,"a section that never ends is an error");
    }
    std::puts("native background loop, short turns, whole interrupt-disabled sections and endless section rejection passed");return 0;
}catch(const std::exception &e){std::fprintf(stderr,"%s\n",e.what());return 1;}}
