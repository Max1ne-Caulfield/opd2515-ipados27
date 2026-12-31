#include "Opd2515DisplayProto.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
using namespace opd2515_disp;
struct FakeLock {
    std::atomic<bool> locked{false};
    std::atomic<int> held{0};
    std::atomic<int> pauses{0};
    int writes=0;
};
static FakeLock lk;
static void lockCommon() {
    while(lk.locked.exchange(true)) std::this_thread::yield();
    ++lk.held;
}
static void unlockCommon() {
    --lk.held;
    lk.locked.store(false);
}
static uintptr_t lockIrqSave(void*) { lockCommon(); return 0; }
static void unlockIrqRestore(void*, uintptr_t) { unlockCommon(); }
static void lockIsr(void*) { lockCommon(); }
static void unlockIsr(void*) { unlockCommon(); }
static void pauseUs(void*) { ++lk.pauses; std::this_thread::yield(); }
static uint32_t rdMdss(void*, uint32_t off) {
    if(off==kMdssHwIntrStatusOff) return kMdssIntrMdpBit;
    if(off==kIntf1TearIntrStatOff) return kIntf1TearIrqRdPtr;
    return 0u;
}
static void wrMdss(void*, uint32_t, uint32_t) { ++lk.writes; }
static uint64_t nowAbs(void*) { return 4242ULL; }
struct Ctx { std::atomic<unsigned> calls{0}; bool sawLock=false; };
static Ctx *gCtx;
static std::atomic<int> phase{0};
static std::atomic<bool> done{false};
static void notify(void *p) {
    auto *c=static_cast<Ctx*>(p);
    assert(lk.held.load()>0);
    ++c->calls;
    c->sawLock=true;
    if(c!=gCtx) { done.store(true); return; }
    phase.store(1);
    while(phase.load()!=2) { for(volatile int i=0;i<64;++i){} }
    done.store(true);
}
static void setup(DpuVblankState &st, Ctx &ctx) {
    DpuVblankIo io{};
    io.cookie=&st;
    io.rdMdss=rdMdss;io.wrMdss=wrMdss;io.nowAbs=nowAbs;
    io.lockIrqSave=lockIrqSave;io.unlockIrqRestore=unlockIrqRestore;
    io.lockIsr=lockIsr;io.unlockIsr=unlockIsr;io.pause=pauseUs;
    vblankInit(&st,io);
    st.attached=1;
    vblankRegister(&st,notify,&ctx);
    vblankArm(&st,true);
}
static int checks=0;
#define CHECK(x) do { ++checks; assert(x); } while(0)
int main() {
    DpuVblankState st{}; Ctx ctx; gCtx=nullptr;
    setup(st,ctx);
    CHECK(st.attached && st.armed && st.cb==notify && st.cbCtx==&ctx);
    // Handler invokes the fixed notify under the same IRQ lock; no outer copy.
    phase=0;done=false;
    vblankHandleIrq(&st);
    CHECK(ctx.calls==1 && ctx.sawLock && done.load() && st.inFlightIsr==0 && st.irqCount==1);
    // Phase 1 clears cb/ctx under lock even when an ISR tail refuses to drain;
    // false only reports the undrained tail and is not an ISR-drained claim.
    lk.pauses=0;
    st.inFlightIsr=1;
    CHECK(!vblankUnregisterAndDrain(&st,3));
    CHECK(st.cb==nullptr && st.cbCtx==nullptr && st.armed==0 && st.inFlightIsr==1);
    CHECK(lk.pauses==3 && st.drainLoops==3 && ctx.calls==1);
    st.inFlightIsr=0;
    CHECK(vblankUnregisterAndDrain(&st,3));
    // Existing suspend/drain semantics remain: suspended masks and drains tail.
    DpuVblankState sus{}; Ctx c2; setup(sus,c2);
    sus.inFlightIsr=1;
    CHECK(!vblankSuspendAndDrain(&sus,2));
    CHECK(sus.suspended==1 && sus.inFlightIsr==1);
    sus.inFlightIsr=0;
    CHECK(vblankDrainInFlight(&sus,2));
    // Notification vs teardown race: callback holds the lock, so unregister's
    // phase 1 must not clear/return until the short callback finishes.
    DpuVblankState race{}; Ctx rc; gCtx=&rc;
    setup(race,rc);
    phase=0;done=false;
    std::thread isr([&]{vblankHandleIrq(&race);});
    while(phase.load()!=1) std::this_thread::yield();
    std::atomic<bool> torn{false}; bool tearResult=false;
    std::thread tear([&]{tearResult=vblankUnregisterAndDrain(&race);torn.store(true);});
    for(int i=0;i<20000 && !torn.load();++i) std::this_thread::yield();
    CHECK(!torn.load()); // callback still running under the vblank lock
    phase.store(2);
    isr.join();tear.join();
    CHECK(done.load() && torn.load() && tearResult);
    CHECK(race.cb==nullptr && race.cbCtx==nullptr && race.armed==0 && race.inFlightIsr==0);
    CHECK(rc.calls==1 && rc.sawLock);
    // Re-register after teardown succeeds; ctx is never poisoned.
    Ctx next; gCtx=nullptr; phase=0;done=false;
    CHECK(vblankRegister(&race,notify,&next)==0);
    vblankArm(&race,true);
    vblankHandleIrq(&race);
    CHECK(next.calls==1 && next.sawLock);
    std::printf("display vblank: %d checks; lock-held notify, phase-1 ctx detach, undrained-tail reporting, suspend semantics and teardown serialization passed\n",checks);
}
