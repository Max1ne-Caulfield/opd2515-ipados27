// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real queueFrame, with OS/device scheduling replaced. Framing fixtures are not decoded pictures.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <vector>
#include <map>
#include "qcom_iris/kernel/VtWire.h"
#include "qcom_iris/kernel/VtPieces.h"
using namespace vtwire;
constexpr unsigned MaxInputs=4096, MaxReplay=16, MaxBacklog=32;
constexpr uint32_t MaxReplayBytes=16u<<20, ShedMs=500;
struct Session {
    void *lock=nullptr;
    uint64_t lastInputAt=0, resumeAfter=0, shedAfter=0;
    bool finished=false, idleDrained=false, resync=false, outputStreaming=true;
    bool idleClosed=false, replayable=false, parametersSent=false, decodeOrder=true;
    uint32_t codec=cc("avc1"), nalLength=4, parameterSetsSize=0, inputBytes=1u<<20;
    uint8_t *parameterSets=nullptr;
    uint32_t inputHead=0, inputTail=0, replayCount=0, replaySize=0;
    uint32_t temporalLayers=1, shed=0, v4l2=0, pendingFrames=0, statIn=0, outstandingCount=0;
    int64_t lastInputUs=INT64_MIN, minStepUs=INT64_MAX;
    uint32_t steps=0, events=0;
    struct Input {int64_t frame; uint8_t *bytes; uint32_t size,capacity; int64_t ptsUs; uint8_t tid;} inputs[MaxInputs]{};
    struct Saved {int64_t frame; uint8_t *bytes; uint32_t size; int64_t ptsUs; uint8_t tid;} replay[MaxReplay]{};
    int64_t outstanding[MaxInputs]{};
};
static std::map<void *,size_t> live;
static unsigned allocations, refused, wakes, checks, failures;
static bool failAllocation;
static void check(bool ok,const char *what) {++checks; if(!ok){++failures; std::printf("FAIL: %s\n",what);}}
void *IOMalloc(size_t n) {++allocations; if(failAllocation)return nullptr; void *p=std::malloc(n); if(p)live[p]=n; return p;}
void IOFree(void *p,size_t n) {auto it=live.find(p); check(it!=live.end()&&it->second==n,"exact-size free"); if(it!=live.end())live.erase(it); std::free(p);}
void IOLockLock(void *){} void IOLockUnlock(void *){}
void IOLockWakeup(void *,void *,bool){++wakes;}
uint64_t mach_absolute_time(){return 100;}
void nanoseconds_to_absolutetime(uint64_t n,uint64_t *out){*out=n;}
void IOLog(const char *,...){}
void failed(int,int32_t){}
void clearReplay(Session *s){s->replayable=false;}
void handOverDropped(Session *,int64_t,bool,int32_t=0){++refused;}
void resumeSession(Session *){} void replayInputs(Session *){}
bool hevcSession(const Session *s){return s->codec==cc("hvc1");}
bool rawBitstreamSession(const Session *s){return s->codec==cc("vp09")||s->codec==cc("av01");}
bool syncSample(Session *,const uint8_t *,const uint8_t *){return false;}
unsigned keptLayer(const Session *){return 7;}
int64_t presentationUs(const Atom &){return 0;}
uint32_t vt_host_frames_in=0,vt_host_frames_too_large=0,vt_host_frames_skipped=0;
#include "queue.inc"

static std::vector<uint8_t> message(const std::vector<uint8_t> &sample) {
    std::vector<uint8_t> m(104+sample.size());
    put32(m.data(),48); put32(m.data()+4,cc("vtpv"));
    put32(m.data()+48,24); put32(m.data()+52,cc("para"));
    put32(m.data()+56,cc(",frm")); put32(m.data()+60,cc("=s64")); put64(m.data()+64,17);
    put32(m.data()+72,uint32_t(32+sample.size())); put32(m.data()+76,cc("para"));
    put32(m.data()+80,cc(",sbf")); put32(m.data()+84,cc("=sbf"));
    put32(m.data()+88,uint32_t(16+sample.size())); put32(m.data()+92,cc("sbuf"));
    put32(m.data()+96,uint32_t(8+sample.size())); put32(m.data()+100,cc("sdat"));
    if(!sample.empty())std::memcpy(m.data()+104,sample.data(),sample.size());
    return m;
}
static std::vector<uint8_t> nalSample(unsigned length,unsigned count,unsigned payload) {
    std::vector<uint8_t> b;
    for(unsigned j=0;j<count;++j){
        for(unsigned i=length;i;--i)b.push_back(uint8_t(payload>>(8*(i-1))));
        for(unsigned i=0;i<payload;++i)b.push_back(uint8_t(0x61+(i%7)));
    }
    return b;
}
static void cleanup(Session &s){
    for(unsigned i=0;i<s.inputHead;++i)IOFree(s.inputs[i].bytes,s.inputs[i].capacity);
    check(live.empty(),"no leaked allocation");
}
int main(){
    for(unsigned prefix=1;prefix<=4;++prefix) for(unsigned count: {1u,8u,128u}) {
        Session s; s.nalLength=prefix;
        auto sample=nalSample(prefix,count,1); auto m=message(sample);
        const unsigned before=allocations;
        check(queueFrame(&s,m.data(),uint32_t(m.size()))==0,"complete length-framed sample accepted");
        check(s.inputHead==1&&s.pendingFrames==1,"one complete frame queued");
        if(s.inputHead){
            const auto &in=s.inputs[0];
            check(in.size==count*5,"all NAL units retained, not a silent prefix");
            check(in.capacity==in.size,"exact converted size, no guessed double allocation");
            if(in.size==count*5)for(unsigned j=0;j<count;++j){
                check(be32(in.bytes+j*5)==1&&in.bytes[j*5+4]==0x61,"Annex B output against independent framing reference");
            }
        }
        check(allocations==before+1,"one frame allocation"); cleanup(s);
    }
    for(auto sample: {std::vector<uint8_t>{0,0,0,4,0x61,0x62},
                     std::vector<uint8_t>{0,0,0,1,0x61,0},
                     std::vector<uint8_t>{0,0,0,0},std::vector<uint8_t>{}}){
        Session s; auto m=message(sample); unsigned before=allocations, drops=refused;
        check(queueFrame(&s,m.data(),uint32_t(m.size()))!=0,"truncated/zero-length/empty sample rejected");
        check(!s.inputHead&&!s.pendingFrames&&!s.parametersSent,"invalid sample changes no publication state");
        check(refused==drops+1,"invalid frame handed back exactly once");
        check(allocations==before,"invalid framing rejected before allocation"); cleanup(s);
    }
    {
        Session s; s.inputBytes=4; auto m=message(nalSample(4,1,1)); unsigned before=allocations;
        check(queueFrame(&s,m.data(),uint32_t(m.size()))!=0,"oversize picture refused");
        check(allocations==before&&!s.parametersSent&&!s.inputHead,"oversize refused before allocation/publication"); cleanup(s);
    }
    {
        Session s; uint8_t parameters[]={0,0,0,1,0x67}; s.parameterSets=parameters; s.parameterSetsSize=sizeof parameters;
        auto m=message(nalSample(4,1,2)); check(queueFrame(&s,m.data(),uint32_t(m.size()))==0,"parameter prefix accepted");
        check(s.inputs[0].size==11&&std::memcmp(s.inputs[0].bytes,parameters,5)==0,"parameter prefix retained"); cleanup(s);
    }
    for(uint32_t codec: {cc("vp09"),cc("av01")}){
        Session s; s.codec=codec; const std::vector<uint8_t> raw={0x82,0,3,0x99}; auto m=message(raw);
        check(queueFrame(&s,m.data(),uint32_t(m.size()))==0,"raw VP9/AV1 sample accepted");
        check(s.inputs[0].size==raw.size()&&std::memcmp(s.inputs[0].bytes,raw.data(),raw.size())==0,"raw codec remains byte-exact"); cleanup(s);
    }
    {
        Session s; failAllocation=true; auto m=message(nalSample(4,1,2));
        check(queueFrame(&s,m.data(),uint32_t(m.size()))!=0&&!s.parametersSent&&!s.inputHead,"allocation failure leaves publication unchanged");
        failAllocation=false; cleanup(s);
    }
    std::printf("video queue: checks=%u failures=%u; exact NAL framing, all-or-none publication, raw passthrough\n",checks,failures);
    return failures?1:0;
}
