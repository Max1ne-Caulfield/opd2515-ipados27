// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "Opd2515MotionHid.h"
#include "slot.inc"
static constexpr unsigned kKindAccel=0, kKindGyro=5, TOUCH_FINGERS=10;
static struct Sensors {SnsSlot slots[6]; int32_t pubOrient;} state, *gSns=&state;
static int rotation=-1;
void opd2515_buttons_set_display_rotation(unsigned o, int) {rotation=(int)o;}
void sm8845_usbcon_printf(const char *, ...) {}
void IOSleep(unsigned) {assert(false);}
#include "bridge.inc"
using IOReturn=int;
struct OSObject {};
#define OSDynamicCast(type, obj) static_cast<type *>(obj)
#define OSSafeReleaseNULL(ptr) do {if (ptr) (ptr)->release(); ptr=nullptr;} while (0)
enum {kIOReturnSuccess=0,kIOReturnNotReady,kIOReturnBadArgument,kIOReturnNoMemory,kIODirectionNone};
static unsigned native_touch_seq, native_touch_count, native_touch_hid_reports;
static int native_touch_xs[10],native_touch_ys[10],native_touch_ids[10];
namespace edge {unsigned native_touch_hid_multi[3];}
void native_hid_input_observed(int,int) {}
struct IOBufferMemoryDescriptor {
    unsigned char data[62];
    static IOBufferMemoryDescriptor *withBytes(const void *p, unsigned n, int) {
        assert(n<=62); auto *buf=new IOBufferMemoryDescriptor{}; memcpy(buf->data,p,n); return buf;
    }
    void release() {delete this;}
};
struct NativeHidInput;
static unsigned checkpoints=0;
static bool requested=false;
void native_hid_live_checkpoint(NativeHidInput *) {++checkpoints;}
bool native_hid_input_requested() {return requested;}
bool hasEventDriver(NativeHidInput *, int);
struct IOTimerEventSource {
    unsigned delay=0;
    void setTimeoutMS(unsigned ms) {delay=ms;}
};
struct Loop {
    using Action=int (*)(OSObject *,void *,void *,void *,void *);
    int runAction(Action action,OSObject *obj,void *arg=nullptr) {return action(obj,arg,nullptr,nullptr,nullptr);}
};
struct NativeHidInput : OSObject {
    unsigned counts[7]={};
    unsigned char reports[7][62]={};
    bool touchRetry=false,attached=true;
    unsigned motionKind=0,buttons=0;
    bool sensorOnly=false,powerKeyOnly=false,touchOnly=false,touchEnabled=true,down=false;
    IOTimerEventSource clock,*timer=&clock;
    void motionTick() {assert(false);}
    int failedId=-1;
    Loop loop, *inputLoop=&loop;
    bool hasEventDriverCached() const {return attached;}
    int submitReport(IOBufferMemoryDescriptor *buf) {
        const int id=buf->data[0]; assert(id>0 && id<7);
        if(id==failedId) return kIOReturnNotReady;
        ++counts[id]; memcpy(reports[id],buf->data,62); return kIOReturnSuccess;
    }
#include "hid.inc"
};
bool hasEventDriver(NativeHidInput *d, int) {return d->attached;}

int main() {
    NativeHidInput d;
    native_accel_set_sink(NativeHidInput::sensorNotify,&d);
    LegacyDelivery sent;
    int32_t last=-1;
    auto tick=[&] {legacyBridgeStep(last,sent);};
    auto &s=state.slots[0];
    s.lastVals[0]=9806; s.lastVals[1]=-9806; s.lastVals[2]=9806;
    s.lastValCount=3; s.samples=1; publishMotionSnapshot(s);
    d.attached=false; tick(); assert(!sent.sample);
    d.attached=true; d.failedId=6; tick(); assert(!sent.sample && d.counts[5]==1);
    d.failedId=-1; tick(); assert(sent.sample==1 && d.counts[5]==1 && d.counts[6]==1);
    const unsigned char expected[]={4,0x18,0xfc,0xe8,0x03,0x18,0xfc};
    assert(!memcmp(d.reports[4],expected,sizeof expected));
    const auto initial=d.counts[4];
    for(unsigned i=0;i<100;++i) tick();
    assert(d.counts[4]==initial);
    for(int i=1;i<=4;++i) {
        state.pubOrient=i%4; tick();
        assert(rotation==i%4 && d.reports[6][1]==opd2515_motion::orientFlags(rotation));
    }
    ++s.motionEpoch; tick(); ++s.motionEpoch; // odd = writer in progress
    s.lastValCount=1; ++s.samples; publishMotionSnapshot(s); tick();
    assert(sent.sample==1 && d.counts[4]==initial+4);
    s.lastValCount=3; ++s.samples; publishMotionSnapshot(s);
    d.failedId=4; tick(); assert(sent.sample==1);
    d.failedId=-1; tick(); assert(sent.sample==3);
    native_accel_set_sink(nullptr,nullptr);
    state.pubOrient=1; tick(); assert(rotation==1); // no sink yet
    NativeHidInput other;
    native_accel_set_sink(NativeHidInput::sensorNotify,&other);
    tick(); assert(other.counts[4]==1 && other.counts[6]==1);

    native_touch_seq=1;
    assert(d.touchSend()==8 && d.touchRetry);
    native_touch_seq=2; native_touch_count=2;
    native_touch_ids[0]=3; native_touch_ids[1]=7; native_touch_xs[0]=123;
    assert(!d.touchSend() && d.reports[3][61]==2 && !d.touchRetry);
    native_touch_count=1; native_touch_ids[0]=7; native_touch_seq=4;
    d.failedId=3;
    for(int i=0;i<3;++i) assert(d.touchSend()==8 && d.lastSeq==2);
    assert(d.touchSend()==1000);
    d.failedId=-1; assert(!d.touchSend());
    const auto *r=d.reports[3];
    assert(r[1]==3 && r[2]==7 && r[7]==2 && r[8]==3 && r[9]==123 && r[61]==2);
    native_touch_count=0; native_touch_seq=6; d.attached=false;
    assert(d.touchSend()==8 && d.touchRetry);
    d.attached=true; assert(!d.touchSend() && r[1]==2 && r[2]==7);
    assert(!d.touchSend() && d.counts[3]==3);
    // Exercise the real workloop timer: slow attach retries cannot starve matching.
    d.touchOnly=true; d.attached=false; d.retryCount=3; d.touchRetry=true; native_touch_seq=8;
    const auto checkpointsBefore=checkpoints;
    NativeHidInput::tick(&d,d.timer);
    assert(d.timer->delay==1000 && checkpoints==checkpointsBefore+1);
    d.attached=true; native_touch_seq=7; d.retryCount=0;
    for(unsigned i=0;i<3;++i) {NativeHidInput::tick(&d,d.timer); assert(d.timer->delay==8);}
    NativeHidInput::tick(&d,d.timer);
    assert(d.timer->delay==1000 && checkpoints==checkpointsBefore+2);
    native_touch_seq=8; NativeHidInput::tick(&d,d.timer);
    assert(!d.touchRetry && d.timer->delay==1000);
    // A pending composite button release wins over a new touch retry.
    d.touchOnly=false; d.down=true; d.timer->delay=100; native_touch_seq=9;
    NativeHidInput::touchAction(&d,nullptr,nullptr,nullptr,nullptr);
    assert(d.touchRetry && d.timer->delay==100);
    NativeHidInput::tick(&d,d.timer);
    assert(!d.down && d.reports[2][1]==0 && d.timer->delay==1000 && d.touchRetry);
    puts("HID: 100 unchanged snapshots -> 0 extra reports; axes, rotations, retry, reattach, touches and shared timer passed");
}
