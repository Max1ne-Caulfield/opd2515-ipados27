#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <string>
static int attempts=0, delays=0, logs=0;
static bool teardownResult=true;
static std::string order;
static bool native_adreno_teardown_display_watch(void*) {
    ++attempts; order+="teardown;"; return teardownResult;
}
static void IOLog(const char*,...) { ++logs; }
struct Loop;
struct Source {
    bool enabled=true,attached=true;int releases=0;
    void disable(){enabled=false;order+="disable;";}
    void release(){assert(!enabled && !attached);++releases;order+="release;";}
};
struct Loop {
    int holds=0;
    void retain(){++holds;order+="retain;";}
    void release(){--holds;order+="lrelease;";}
    void removeEventSource(Source *s){s->attached=false;order+="remove;";}
};
struct Display {
    Source *fenceWakeSource=nullptr;
    Loop loop;
    Loop *getWorkLoop(){return &loop;}
#include "display-stop.inc"
};
int main() {
    for(bool detached:{true,false}) {
        Source s;Display d;d.fenceWakeSource=&s;
        attempts=delays=logs=0;teardownResult=detached;order.clear();
        d.stopFenceWake();
        assert(d.fenceWakeSource==nullptr && !s.enabled && !s.attached);
        assert(attempts==1 && delays==0);
        assert(order=="teardown;retain;disable;remove;"+std::string(detached?"release;lrelease;":""));
        if(detached) assert(s.releases==1 && d.loop.holds==0 && logs==0);
        else assert(s.releases==0 && d.loop.holds==1 && logs==1);
        const int before=attempts;d.stopFenceWake();assert(attempts==before);
    }
    std::puts("display caller: generated stop path drains with teardown, detaches, pins on refused teardown and is idempotent (host mocks)");
}
