#include "Opd2515DisplayWatch.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
using namespace opd2515_display_watch;
static std::atomic<int> lockHeld{0};
struct Os {
    using Token = int;
    static Token lock(State &s) {
        while(__atomic_exchange_n(&s.lock,1u,__ATOMIC_ACQUIRE)) std::this_thread::yield();
        ++lockHeld;
        return 0;
    }
    static void unlock(State &s,Token) {
        --lockHeld;
        __atomic_store_n(&s.lock,0u,__ATOMIC_RELEASE);
    }
};
static State *active;
static int checks=0;
#define CHECK(x) do { ++checks; assert(x); } while(0)
struct Ctx { int tag; std::atomic<unsigned> calls{0}; };
// Contract-conforming notify: short, non-sleeping, non-reentrant, no watch APIs.
static void counting(void *p) {
    auto *c=static_cast<Ctx*>(p);
    assert(lockHeld.load()>0);
    assert(active && active->inFlight==1 && active->lock==1u);
    ++c->calls;
}
static void first(void *p) { auto *c=static_cast<Ctx*>(p); assert(c->tag==1); counting(p); }
static void second(void *p) { auto *c=static_cast<Ctx*>(p); assert(c->tag==2); counting(p); }
static State *spinState;
static std::atomic<int> spinPhase{0};
static std::atomic<bool> spinDone{false};
static void spinning(void *p) {
    auto *c=static_cast<Ctx*>(p); assert(c->tag==1);
    assert(lockHeld.load()>0);
    assert(spinState->inFlight==1 && spinState->lock==1u);
    ++c->calls;
    spinPhase.store(1);
    // Short non-sleeping self-spin (no condition_variable, sleep, watch API or gate).
    while(spinPhase.load()!=2) {
        for(volatile int i=0;i<64;++i){}
    }
    spinDone.store(true);
}
int main() {
    State s{}; Ctx one{1},two{2}; active=&s;
    CHECK(registerWake<Os>(s,first,&one));
    arm<Os>(s,10);fire<Os>(s,9,false);CHECK(one.calls==0);
    fire<Os>(s,10,false);fire<Os>(s,11,false);CHECK(one.calls==1);
    CHECK(s.inFlight==0);
    arm<Os>(s,20);disarm<Os>(s);fire<Os>(s,20,false);CHECK(one.calls==1);
    arm<Os>(s,0xfffffff0u);fire<Os>(s,2,false);CHECK(one.calls==2);
    arm<Os>(s,200);fire<Os>(s,0,true);CHECK(one.calls==3);
    CHECK(!registerWake<Os>(s,second,&two)); // Existing owner must retire first.
    CHECK(!teardown<Os>(s,&two));
    CHECK(teardown<Os>(s,&one));CHECK(teardown<Os>(s,&one));
    arm<Os>(s,1);fire<Os>(s,1,false);CHECK(one.calls==3);
    CHECK(registerWake<Os>(s,first,&one));
    // Teardown serializes with the locked notification; ctx is not poisoned and
    // re-registration succeeds. The callback never observes another lock holder.
    spinState=&s; spinPhase=0; spinDone=false;
    CHECK(registerWake<Os>(s,spinning,&one));
    arm<Os>(s,5);
    std::thread notifier([&]{fire<Os>(s,5,false);});
    while(spinPhase.load()!=1) std::this_thread::yield();
    std::atomic<bool> tearDone{false}; bool tearResult=false;
    std::thread tearer([&]{tearResult=teardown<Os>(s,&one);tearDone.store(true);});
    for(int i=0;i<20000 && !tearDone.load();++i) std::this_thread::yield();
    CHECK(!tearDone.load()); // callback still holds the state lock
    spinPhase.store(2);
    notifier.join();tearer.join();
    CHECK(tearResult && tearDone.load() && spinDone.load() && one.calls==4);
    CHECK(s.ctx==nullptr && s.cb==nullptr && s.inFlight==0 && s.armed==0);
    // No callback can run after teardown returns, before/while the work loop
    // removes the event source (simulated by repeated armed/forced attempts).
    for(int i=0;i<16;++i) fire<Os>(s,5,true);
    CHECK(one.calls==4);
    active=&s;
    CHECK(registerWake<Os>(s,second,&two));
    arm<Os>(s,5);fire<Os>(s,5,false);CHECK(two.calls==1);
    CHECK(teardown<Os>(s,&two));
    for(int i=0;i<16;++i) fire<Os>(s,5,true);
    CHECK(two.calls==1);
    // Paired claims under contention remain single-fire per arm.
    CHECK(registerWake<Os>(s,second,&two));
    for(unsigned wave=0;wave<12;++wave) {
        arm<Os>(s,wave);
        std::thread a([&]{for(int i=0;i<80;++i)fire<Os>(s,wave,false);});
        std::thread b([&]{for(int i=0;i<80;++i)fire<Os>(s,wave,false);});
        a.join();b.join();CHECK(two.calls==wave+2);
    }
    CHECK(teardown<Os>(s,&two));
    CHECK(s.inFlight==0 && s.ctx==nullptr && s.cb==nullptr);
    std::printf("display watch: %d checks; locked notify, teardown serialization, no ctx poison, re-register and racing claims passed\n",checks);
}
