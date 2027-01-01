// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual feedFrame and retireFrame, with simulated mappings and device queue.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "qcom_iris/include/QcomIrisColor.h"
#include "encoder-view.inc"
static unsigned checks, failures, queues, errors, completes, releases, mapsReleased;
static bool descriptorOK=true, prepareOK=true, mapOK=true;
static int queueResult=0, held=1;
static int32_t lastError=0;
static int64_t lastFrame=0;
static void check(bool ok,const char *what){++checks;if(!ok){++failures;std::printf("FAIL encoder: %s\n",what);}}
struct IOMemoryMap {
    uintptr_t address;
    uintptr_t getVirtualAddress(){return address;}
    void release(){++mapsReleased;delete this;}
};
constexpr int kIOReturnSuccess=0,kIODirectionInOut=1,kIOMapAnywhere=2,kernel_task=0;
struct IOMemoryDescriptor {
    uintptr_t address;
    static IOMemoryDescriptor *withAddressRange(uint64_t base,uint64_t,int,int){return descriptorOK?new IOMemoryDescriptor{uintptr_t(base)}:nullptr;}
    int prepare(){return prepareOK?0:-1;}
    IOMemoryMap *createMappingInTask(int,int,int){return mapOK?new IOMemoryMap{address}:nullptr;}
    void complete(){++completes;check(prepareOK,"complete only follows successful prepare");}
    void release(){++releases;delete this;}
};
#define OSSafeReleaseNULL(p) do {if(p){(p)->release();(p)=nullptr;}} while(0)
static void IOLockLock(int *){check(held==0,"lock reacquired once");held=1;}
static void IOLockUnlock(int *){check(held==1,"unlock paired");held=0;}
static void failed(int,int){}
#define IOLog(...) ((void)0)
constexpr unsigned OutputBuffers=2;
struct Mapped {uint8_t *bytes=nullptr;uint32_t length=0;bool queued=false;};
struct Session {
    struct Frame {bool fed=false,forceKeyFrame=false;SurfaceView view{};int64_t frame=0;uint8_t pts[24]{};};
    struct Client {int task=0;} clientObject;
    struct Meter {void add(int64_t){}} encMeter;
    Client *client=&clientObject;int *lock=nullptr;
    Mapped output[OutputBuffers]{};Frame frames[64]{};
    unsigned frameHead=1,frameTail=0;uint32_t width=4,height=2,encStride=8,encScanline=32,v4l2=1,spsSize=0;
    bool encFullRange=false,encTenBit=false,encTookLogged[2]{};
    int32_t encDeliveryError=0;
};
static bool cmTimeUs(const uint8_t *,int64_t &us){us=1;return true;}
static bool fullRangeFormat(uint32_t f){return f==qcom_iris_apple_pixel_format(false,true)||f==qcom_iris_apple_pixel_format(true,true);}
static void applyEncoderFrameRate(Session *){}
static void applyEncoderColours(Session *){}
constexpr int CidForceKeyFrame=1,TypeOutputMplane=2;
static int setEncControl(Session *,int,int){return 0;}
struct V4l2Buffer {unsigned index=0,type=0;int64_t sec=0;struct {uint32_t bytesused=0;} plane;};
static int queueBuffer(Session *,V4l2Buffer &b,Mapped &out){
    ++queues;check(held==0,"device queue outside lock");check(b.plane.bytesused<=out.length,"bytesused inside output");return queueResult;
}
static unsigned vt_host_widened_frames=0,vt_host_ten_bit_frames=0;
void emitEncoded(Session *,const Session::Frame &f,const uint8_t *data,uint32_t size,bool key,int32_t error){
    check(held==0,"error callback outside lock");check(!data&&!size&&!key&&error,"drop has explicit error and no sample");++errors;lastError=error;lastFrame=f.frame;
}
#include "encoder.inc"
struct Case {
    Session s;std::vector<uint8_t> input,output;
    Case():input(128,0x11),output(4096,0xaa){
        auto &v=s.frames[0].view;v.base=uintptr_t(input.data());v.size=input.size();v.planes=2;v.format=qcom_iris_apple_pixel_format(false,false);
        v.plane[0]={4,2,0,8};v.plane[1]={2,1,32,8};s.frames[0].frame=37;s.output[0]={output.data(),uint32_t(output.size()),false};
        descriptorOK=prepareOK=mapOK=true;queueResult=0;queues=errors=completes=releases=mapsReleased=0;lastError=0;held=1;
    }
    void run(){check(feedFrame(&s),"worker consumes pending frame");check(held==1,"worker returns holding lock");}
    void rejected(){run();check(!queues,"invalid surface never reaches VPU");check(errors==1&&lastError&&lastFrame==37,"one error keeps original frame ID");check(!s.output[0].queued&&s.frameTail==s.frameHead,"drop reclaims output and retires frame");check(!feedFrame(&s)&&errors==1,"drop is not retried or duplicated");}
};
int main(){
    {Case c;c.run();check(queues==1&&!errors,"valid NV12 is queued");check(c.output[0]==0x11&&c.output[8]==0x11&&c.output[256]==0x11,"both active planes copied");check(c.output[4]==0&&c.output[16]==0&&c.output[260]==0&&c.output.back()==0,"all padding and alignment bytes initialized");check(completes==1&&releases==1&&mapsReleased==1,"successful mapping balanced");}
    {Case c;c.s.frames[0].view.format=qcom_iris_apple_pixel_format(true,false);c.rejected();}
    {Case c;c.s.frames[0].view.format=0x42414421;c.rejected();}
    {Case c;c.s.frames[0].view.planes=1;c.rejected();}
    {Case c;c.s.frames[0].view.plane[0].height=1;c.rejected();}
    {Case c;c.s.frames[0].view.plane[1].height=0;c.rejected();}
    {Case c;c.s.frames[0].view.plane[0].bytesPerRow=3;c.rejected();}
    {Case c;c.s.frames[0].view.plane[1].offset=127;c.rejected();}
    {Case c;c.s.frames[0].view.plane[0].offset=UINT64_MAX-3;c.rejected();}
    {Case c;c.s.frames[0].view.plane[0].bytesPerRow=UINT64_MAX;c.rejected();}
    {Case c;c.s.encStride=2;c.rejected();}
    {Case c;c.s.encScanline=1;c.rejected();}
    {Case c;c.s.width=UINT32_MAX;c.rejected();}
    {Case c;c.s.encStride=0;c.rejected();}
    {Case c;c.s.encStride=UINT32_MAX;c.s.encScanline=UINT32_MAX;c.rejected();}
    {Case c;c.s.height=0xfffffffeu;c.s.encStride=3000000000u;c.s.encScanline=0xffffffffu;c.rejected();}
    {Case c;c.s.output[0].length=128;c.rejected();}
    {Case c;descriptorOK=false;c.rejected();check(!completes&&!releases,"missing descriptor needs no release");}
    {Case c;prepareOK=false;c.rejected();check(!completes&&releases==1,"failed prepare releases without complete");}
    {Case c;mapOK=false;c.rejected();check(completes==1&&releases==1&&!mapsReleased,"map failure still completes prepared descriptor");}
    {Case c;queueResult=-5;c.run();check(queues==1&&errors==1&&lastError&&c.s.frameTail==1&&!c.s.output[0].queued,"qbuf failure retires with one error");}
    {Case c;c.s.encTenBit=true;c.run();check(queues==1&&!errors&&c.output[0]==0&&c.output[1]==0x11,"8-bit widens to P010");}
    {Case c;c.s.encTenBit=true;c.s.frames[0].view.format=qcom_iris_apple_pixel_format(true,true);c.run();check(queues==1&&!errors&&c.output[0]==0x11&&c.output[7]==0x11,"P010 and full-range passthrough");}
    {Case c;c.s.frames[0].view.format=0x42414421;c.s.frames[1]=c.s.frames[0];c.s.frames[1].frame=38;c.s.frames[1].view.format=qcom_iris_apple_pixel_format(false,false);c.s.frameHead=2;c.run();check(c.s.frameTail==1&&errors==1&&!queues,"failed oldest leaves next frame pending");c.run();check(queues==1&&errors==1&&c.s.frames[1].fed,"next valid frame can reuse released output");}
    for (unsigned mode=0;mode<3;++mode) for (unsigned w=2;w<=18;w+=2) for (unsigned h=2;h<=10;h+=2) {
        Case c;auto &s=c.s;auto &v=s.frames[0].view;
        const bool ten=mode==1,widen=mode==2;
        s.width=w;s.height=h;s.encTenBit=ten||widen;s.encStride=(w*(s.encTenBit?2:1)+7)&~7u;s.encScanline=(h+31)&~31u;
        const unsigned sourceRow=w*(ten?2:1),sourceStride=sourceRow+5;
        const unsigned uvOffset=3+sourceStride*h+7,sourceBytes=uvOffset+sourceStride*(h/2)+11;
        c.input.resize(sourceBytes);for(unsigned i=0;i<sourceBytes;++i)c.input[i]=uint8_t(i*17+3);
        v.base=uintptr_t(c.input.data());v.size=c.input.size();v.format=qcom_iris_apple_pixel_format(ten,false);
        v.plane[0]={w,h,3,sourceStride};v.plane[1]={w/2,h/2,uvOffset,sourceStride};
        EncoderLayout layout{};std::vector<uint8_t> actual(4096+32,0xcd),expect(4096,0);
        Mapped output{actual.data()+16,4096,false};
        check(copyEncoderSurface(&s,v,c.input.data(),output,layout),"strided source layout accepted");
        for(unsigned plane=0;plane<2;++plane) for(unsigned y=0;y<(plane?h/2:h);++y) for(unsigned x=0;x<sourceRow;++x){
            const unsigned src=(plane?uvOffset:3)+y*sourceStride+x;
            const unsigned dst=(plane?s.encStride*s.encScanline:0)+y*s.encStride+x*(widen?2:1);
            if(widen){expect[dst]=0;expect[dst+1]=c.input[src];}else expect[dst]=c.input[src];
        }
        check(!std::memcmp(actual.data()+16,expect.data(),4096),"all active bytes and every padding byte match independent reference");
        bool intact=true;for(unsigned i=0;i<16;++i)intact=intact&&actual[i]==0xcd&&actual[4112+i]==0xcd;
        check(intact,"output guards untouched");
    }
    std::printf("encoder submission: checks=%u failures=%u; invalid copies never queue stale pixels\n",checks,failures);return failures?1:0;
}
