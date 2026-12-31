// SPDX-License-Identifier: BSD-2-Clause-Patent
// Narrow HAL contract fixture: real setter, format and I/O code, synthetic hardware timeline.
#include <pthread.h>
#include <math.h>
static pthread_mutex_t gLock __attribute__((unused)) = PTHREAD_MUTEX_INITIALIZER;
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "ShengAudioAbi.h"
typedef float Float32;
typedef double Float64;
typedef int OSStatus;
typedef void *AudioServerPlugInDriverRef;
typedef uint32_t UInt32, AudioObjectID;
typedef struct { UInt32 mSelector, mScope, mElement; } AudioObjectPropertyAddress;
typedef struct {
    Float64 mSampleRate;
    UInt32 mFormatID, mFormatFlags, mBytesPerPacket, mFramesPerPacket;
    UInt32 mBytesPerFrame, mChannelsPerFrame, mBitsPerChannel, mReserved;
} AudioStreamBasicDescription;
typedef struct {struct {Float64 mSampleTime;} mCurrentTime, mOutputTime, mInputTime;} AudioServerPlugInIOCycleInfo;
static unsigned notifications, failures;
static void changed(void *h, UInt32 obj, UInt32 n, AudioObjectPropertyAddress *a) {++notifications;}
static struct Host {void (*PropertiesChanged)(void *,UInt32,UInt32,AudioObjectPropertyAddress *);} host={changed}, *gHost=&host;
enum {kDevice=2,kOutStream,kInStream,kVolume,kAudioFormatLinearPCM,kAudioLevelControlPropertyScalarValue,
      kAudioLevelControlPropertyDecibelValue,kAudioStreamPropertyVirtualFormat,kAudioStreamPropertyPhysicalFormat,
      kAudioDevicePropertyNominalSampleRate,kAudioStreamPropertyIsActive,kAudioObjectPropertyScopeGlobal,
      kAudioObjectPropertyElementMain,kAudioServerPlugInIOOperationWriteMix,kAudioServerPlugInIOOperationReadInput,
      kAudioHardwareBadPropertySizeError,kAudioHardwareUnknownPropertyError,kAudioDeviceUnsupportedFormatError,
      kAudioHardwareIllegalOperationError,kAudioFormatFlagIsFloat=1,kAudioFormatFlagsNativeEndian=0,
      kAudioFormatFlagIsPacked=8,kAudioFormatFlagIsNonInterleaved=32};
static const Float64 kRate=SHENG_AUDIO_RATE, gHostTicksPerFrame=400;
static union {ShengAudioControl control; uint64_t block[512];} page;
static ShengAudioControl *gControl=&page.control;
static int16_t gIn[SHENG_AUDIO_RING_FRAMES],gOut[SHENG_AUDIO_RING_FRAMES*2];
static uint64_t mach_absolute_time(void) {return 400ULL*SHENG_AUDIO_RING_FRAMES;}
static void noteThread(ShengAudioDiag *d) {}
#include "callbacks.inc"
#define CHECK(expr) do {if (!(expr)) {++failures; fprintf(stderr,"HAL failed: %s\n",#expr);}} while (0)
static void readAt(double start, unsigned n, float *data) {
    AudioServerPlugInIOCycleInfo times={0}; times.mInputTime.mSampleTime=start;
    DoIOOperation(NULL,kDevice,kInStream,0,kAudioServerPlugInIOOperationReadInput,n,&times,data,NULL);
}
static void writeAt(double start, unsigned n, float *data) {
    AudioServerPlugInIOCycleInfo times={0}; times.mOutputTime.mSampleTime=start;
    DoIOOperation(NULL,kDevice,kOutStream,0,kAudioServerPlugInIOOperationWriteMix,n,&times,data,NULL);
}
int main(void) {
    const unsigned r=SHENG_AUDIO_RING_FRAMES;
    AudioObjectPropertyAddress a={kAudioStreamPropertyVirtualFormat,0,0};
    AudioStreamBasicDescription f=format(2);
    CHECK(!setProperty(kOutStream,&a,sizeof(f),&f));
    f.mBitsPerChannel=16; f.mBytesPerFrame=f.mBytesPerPacket=4;
    CHECK(setProperty(kOutStream,&a,sizeof(f),&f)==kAudioDeviceUnsupportedFormatError);
    f=format(2); f.mFormatFlags |= kAudioFormatFlagIsNonInterleaved;
    CHECK(setProperty(kOutStream,&a,sizeof(f),&f)==kAudioDeviceUnsupportedFormatError);
    f=format(1); a.mSelector=kAudioStreamPropertyPhysicalFormat;
    CHECK(!setProperty(kInStream,&a,sizeof(f),&f));
    a.mSelector=kAudioStreamPropertyIsActive;
    UInt32 active=0;
    CHECK(!setProperty(kInStream,&a,sizeof(active),&active));
    CHECK(!setProperty(kInStream,&a,sizeof(active),&active) && notifications==1);
    gControl->in_written=r+2;
    gIn[0]=8192; gIn[1]=16384; gIn[2]=-16384; gIn[r-1]=-32768;
    float buf[8]={1,1,1,1};
    readAt(r,2,buf);
    CHECK(!buf[0] && !buf[1]);
    active=1; CHECK(!setProperty(kInStream,&a,sizeof(active),&active) && notifications==2);
    readAt(0,3,buf);
    CHECK(!buf[0] && !buf[1] && buf[2]==-0.5f);
    readAt(r-1,4,buf);
    CHECK(buf[0]==-1 && buf[1]==0.25f && buf[2]==0.5f && buf[3]==0);
    gControl->in_written=3; readAt(-1,3,buf);
    CHECK(buf[0]==0 && buf[1]==0.25f && buf[2]==0.5f);
    float mix[6]={1,-1,0.5f,-0.5f,0,0};
    gControl->out_frames=r-1; writeAt(r-1,3,mix);
    CHECK(gOut[2*r-2]==32767 && gOut[2*r-1]==-32767 && gOut[0]==16383 && gControl->out_written==r+2);
    writeAt(r,1,mix);
    CHECK(gOut[0]==32767 && gOut[1]==-32768 && gControl->out_written==r+2);
    writeAt(r,1,mix+4); CHECK(gOut[0]==32767 && gOut[1]==-32768);
    writeAt(3,1,mix); CHECK(gOut[6]==0);
    writeAt(2*r+4,1,mix); CHECK(gOut[8]==0 && gControl->out_written==r+2);
    a.mSelector=kAudioLevelControlPropertyScalarValue;
    float bad=NAN;
    CHECK(setProperty(kVolume,&a,sizeof(bad),&bad)!=0);
    CHECK(setProperty(kVolume,&a,sizeof(float),NULL)!=0);
    float silent=0;
    CHECK(!setProperty(kVolume,&a,sizeof(silent),&silent));
    writeAt(r+5,1,mix); CHECK(gOut[10]==0 && gControl->out_written==r+6);
    float maxGain=1;
    CHECK(!setProperty(kVolume,&a,sizeof(maxGain),&maxGain));
    a.mSelector=kAudioStreamPropertyIsActive;
    active=0; CHECK(!setProperty(kOutStream,&a,sizeof(active),&active));
    writeAt(r+7,1,mix); CHECK(gControl->out_written==r+6 && !gOut[14]);
    active=1; CHECK(!setProperty(kOutStream,&a,sizeof(active),&active));
    float malformed[]={NAN, INFINITY, -2, 4};
    writeAt(r+7,2,malformed);
    CHECK(!gOut[14] && !gOut[15] && gOut[16]==-32768 && gOut[17]==32767);
    readAt(NAN,2,buf); CHECK(!buf[0] && !buf[1]);
    readAt(-INFINITY,1,buf); CHECK(!buf[0]);
    writeAt(0x1p63,2,mix); CHECK(gControl->out_written==r+9);
    // A signed linear reference, independent of liveFrames and the ring cursor logic.
    for(unsigned i=0;i<r;++i) gIn[i]=(int16_t)(1+i%30000);
    for(unsigned i=0;i<4096;++i) {
        const int64_t end=i%4==0 ? (int64_t)(i%67) : (int64_t)((i*7919u)%(4*r));
        const int64_t low=end>r ? end-r : 0;
        const int64_t start=(i%3==0 ? end : i%3==1 ? low : (low+end)/2) + (int)(i%83)-42;
        const unsigned n=1+(i*17)%64;
        float got[64]; gControl->in_written=(uint64_t)end;
        readAt((double)start,n,got);
        for(unsigned j=0;j<n;++j) {
            const int64_t at=start+j;
            const float expected=at>=low && at<end ? gIn[at%r]/32768.0f : 0;
            CHECK(got[j]==expected);
        }
    }
    puts("capture: 4096 windows against independent linear reference");
    printf("audio HAL: notifications=%u failures=%u\n",notifications,failures);
    return failures!=0;
}
