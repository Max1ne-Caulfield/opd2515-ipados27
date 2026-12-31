// SPDX-License-Identifier: BSD-2-Clause-Patent
// Drive one iteration at a time, stopping at a scheduling point, not a real timer.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef __printflike
#define __printflike(a,b)
#endif
struct kmod_info_t {const char *name;};
kmod_info_t g_kernel_kmod_info{"mock"};
using IOOptionBits = unsigned;
enum {kIODirectionInOut=1, kIOMemoryKernelUserShared=2, kOSReturnSuccess=0, KERN_SUCCESS=0, THREAD_UNINT=1};
struct IOBufferMemoryDescriptor {
    void *data;
    static IOBufferMemoryDescriptor *withOptions(unsigned, unsigned bytes, unsigned) {
        return new IOBufferMemoryDescriptor{calloc(1, bytes)};
    }
    void retain() {}
    void *getBytesNoCopy() {return data;}
};
struct OSMetaClass {
    static void *preModLoad(const char *) {return nullptr;}
    static int postModLoad(void *) {return 0;}
};
struct IOLock {bool held;};
static unsigned wakes, waits, timerCalls, failures;
static void *event;
static uint64_t ticks;
static void (*worker)(void *, int);
struct Yield {};
IOLock *IOLockAlloc() {return new IOLock{};}
void IOLockLock(IOLock *l) {assert(!l->held); l->held = true;}
void IOLockUnlock(IOLock *l) {assert(l->held); l->held = false;}
void IOLockSleep(IOLock *l, void *key, int) {IOLockUnlock(l); event=key; ++waits; throw Yield{};}
void IOLockWakeup(IOLock *l, void *key, bool) {assert(l->held && key == event); ++wakes;}
void IOSleep(unsigned) {++timerCalls; throw Yield{};}
struct mach_timebase_info_data_t {unsigned numer, denom;};
void clock_timebase_info(mach_timebase_info_data_t *tb) {*tb={625,12};}
uint64_t mach_absolute_time() {return ticks;}
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) {*t=ns*12/625;}
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) {*ns=t*625/12;}
using wait_result_t = int;
using thread_t = void *;
int kernel_thread_start(decltype(worker) fn, void *, thread_t *) {worker=fn; return 0;}
void thread_deallocate(thread_t) {}
extern "C" void sm8845_usbcon_printf(const char *, ...) {}
#include "pump-body.inc"
extern "C" void sheng_audio_service_ctors() {}
extern "C" void sheng_audio_service_start() {}

static int16_t received[SHENG_AUDIO_PERIOD_FRAMES * 2];
static void receive(const int16_t *src, uint32_t n) {
    assert(n==SHENG_AUDIO_PERIOD_FRAMES);
    memcpy(received, src, sizeof(received));
}
static void step() {try {worker(nullptr, 0);} catch (Yield &) {}}
#define CHECK(expr) do {if (!(expr)) {++failures; fprintf(stderr, "pump failed: %s\n", #expr);}} while (0)
int main() {
    opd2515_audio_init();
    opd2515_audio_set_sink(receive);
    step();
    CHECK(waits==1 && timerCalls==0);
    ticks=(kRingFrames-10ULL)*400;
    assert(!sheng_audio_request(ShengAudioStartOutput));
    CHECK(wakes==1);
    // A late producer has only published 25 frames, straddling the ring end.
    const auto start=gCtrl->out_frames;
    for(unsigned i=0;i<25;++i) gOutRing[2*((start+i)%kRingFrames)]=77;
    gCtrl->out_written=start+25;
    step();
    CHECK(received[0]==77 && received[48]==77 && received[50]==0);
    CHECK(!gOutRing[2*(kRingFrames-10)] && !gOutRing[0] && gCtrl->out_late==1);
    // Drain a final, deliberately short sound. Restart must cancel a pending stop.
    ticks+=400*kPeriodFrames;
    const auto next=gCtrl->out_frames;
    gOutRing[2*(next%kRingFrames)+1]=123;
    gCtrl->out_written=next+1;
    assert(!sheng_audio_request(ShengAudioStopOutput));
    assert(!sheng_audio_request(ShengAudioStartOutput));
    CHECK(!gStopPending && gOutRunning);
    assert(!sheng_audio_request(ShengAudioStopOutput));
    step();
    CHECK(received[1]==123 && !received[3] && !gOutRunning && gCtrl->out_late==1);
    const auto timers=timerCalls;
    step();
    CHECK(timerCalls==timers);
    // New capture after a large time jump must not re-expose old PCM in the gap.
    assert(!sheng_audio_request(ShengAudioStartInput));
    int16_t mono[8]={1,2,3,4,5,6,7,8};
    ticks=(2ULL*kRingFrames-4)*400;
    gInRing[kRingFrames-5]=42;
    opd2515_audio_push_mic(mono, 8);
    CHECK(gInRing[kRingFrames-5]==0 && gInRing[kRingFrames-1]==4 && gInRing[0]==5 && gInRing[3]==8);
    // All 481 possible publication lengths, with wrapping and a dirty destination.
    for(unsigned n=0;n<=kPeriodFrames;++n) {
        const uint64_t base=kRingFrames-(n*29%kPeriodFrames);
        for(unsigned i=0;i<kPeriodFrames;++i) {
            const auto j=2*((base+i)%kRingFrames);
            gOutRing[j]=i+1; gOutRing[j+1]=-(int)(i+1);
        }
        memset(gPeriodBuf,0x55,sizeof(gPeriodBuf));
        drainPeriod(base,n);
        for(unsigned i=0;i<kPeriodFrames;++i) {
            const auto j=2*((base+i)%kRingFrames);
            const int val=i<n ? (int)i+1 : 0;
            CHECK(gPeriodBuf[2*i]==val && gPeriodBuf[2*i+1]==-val);
            if(i<n) CHECK(!gOutRing[j] && !gOutRing[j+1]);
        }
    }
    static int16_t large[kRingFrames+11];
    for(unsigned i=0;i<kRingFrames+11;++i) large[i]=(int16_t)(1+i%30000);
    const auto pos=gCtrl->in_written;
    opd2515_audio_push_mic(large,kRingFrames+11);
    CHECK(gCtrl->in_written==pos+kRingFrames+11);
    for(unsigned i=11;i<kRingFrames+11;++i) CHECK(gInRing[(pos+i)%kRingFrames]==large[i]);
    puts("pump: 481 publication lengths and oversize mic block");
    printf("kernel pump: waits=%u wakes=%u timed sleeps=%u failures=%u\n", waits,wakes,timerCalls,failures);
    return failures!=0;
}
