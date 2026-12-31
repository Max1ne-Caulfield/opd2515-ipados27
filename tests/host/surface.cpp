// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual header templates; completion and time are simulated, not GPU execution.
#include <cstdint>
#include <cstdio>
#include "Opd2515AgxSurface.h"
using namespace opd2515_surface;
struct Os {
    bool complete=false;
    int waitResult=-1;
    unsigned signals=0, waits=0, releases=0;
    uint64_t ticks=0, lastValue=0;
    void *lastEvent=nullptr;
    bool done(uint32_t){return complete;}
    int wait(uint32_t,uint32_t){++waits; return waitResult;}
    uint32_t limitMs(){return 50;}
    uint64_t now(){return ++ticks;}
    void signal(void *event,uint64_t value){++signals;lastEvent=event;lastValue=value;}
    void release(void *){++releases;}
};
static unsigned checks,failures;
static void check(bool b,const char *what){++checks;if(!b){++failures;std::printf("FAIL surface: %s\n",what);}}
int main(){
    Entry entries[8]{}; Table t{entries,8,0,0}; Stats stats{}; Os os;
    int cacheObject=0,surfaceObject=0,eventObject=0; bool fresh=false;
    int slot=watch(t,&cacheObject,&surfaceObject,&fresh);
    check(slot>=0&&fresh,"watch entry created");
    SignalRequest r{0,42,&eventObject,123};
    control(os,t,stats,&cacheObject,kCacheSignal,uint64_t(uintptr_t(&r)));
    check(r.result==0&&os.signals==1,"no writer can signal immediately");
    noteWrite(t,slot,7);
    os.complete=true;
    control(os,t,stats,&cacheObject,kCacheSignal,uint64_t(uintptr_t(&r)));
    check(r.result==0&&os.signals==2&&!os.waits,"completed writer signals without waiting");
    os.complete=false; os.waitResult=0;
    control(os,t,stats,&cacheObject,kCacheSignal,uint64_t(uintptr_t(&r)));
    check(r.result==0&&os.signals==3&&os.waits==1,"waited completion signals");
    os.waitResult=-1;
    control(os,t,stats,&cacheObject,kCacheSignal,uint64_t(uintptr_t(&r)));
    check(r.result!=0&&os.signals==3,"timeout must not advertise completion");
    check(stats.late==1&&stats.waited==2,"timeout statistics retained");
    control(os,t,stats,&cacheObject,kCacheWait,0);
    check(stats.late==2&&os.signals==3,"bounded CPU-lock wait remains unchanged");
    control(os,t,stats,&cacheObject,kCacheRelease,0);
    check(os.releases==1,"cache reference release preserved");
    os.complete=true;
    control(os,t,stats,&cacheObject,kCacheSignal,uint64_t(uintptr_t(&r)));
    check(r.result==0&&os.signals==4&&os.lastEvent==&eventObject&&os.lastValue==42,"later retry signals exact event/value");
    std::printf("surface pipeline: checks=%u failures=%u; no false completion on timeout\n",checks,failures);
    return failures?1:0;
}
