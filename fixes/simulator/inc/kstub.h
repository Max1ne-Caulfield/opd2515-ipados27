#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <map>
#include <string>
#include <vector>
#define __printflike(a,b)
#define NSEC_PER_MSEC 1000000ull
#define ENXIO 6
#define EINTR 4
typedef int kern_return_t; typedef int IOReturn; typedef uint64_t AbsoluteTime; typedef int wait_result_t; typedef void* event_t;
typedef void* thread_t; typedef void* thread_call_param_t; typedef void (*thread_call_func_t)(void*,void*);
struct TCall{thread_call_func_t f;void*p0;void*p1;uint64_t due;bool pend;}; typedef TCall* thread_call_t;
struct IOLock{int owner=-1;};
#define KERN_SUCCESS 0
#define kIOReturnSuccess 0
#define kIOReturnBadArgument 1
#define THREAD_UNINT 0
#define THREAD_ABORTSAFE 2
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1
#define THREAD_CONTINUE_NULL nullptr
#define kIOMapAnywhere 0
#define kIOMapInhibitCache 0
extern "C++" {
uint64_t mach_absolute_time(); void IOSleep(unsigned); inline void IODelay(unsigned){}
inline void nanoseconds_to_absolutetime(uint64_t n,uint64_t*o){*o=n;} inline void absolutetime_to_nanoseconds(uint64_t a,uint64_t*o){*o=a;}
inline void clock_interval_to_deadline(uint32_t i,uint32_t s,uint64_t*d){*d=mach_absolute_time()+(uint64_t)i*s;}
IOLock*IOLockAlloc(); void IOLockLock(IOLock*); void IOLockUnlock(IOLock*); inline void IOLockWakeup(IOLock*,void*,bool){}
inline int IOLockSleepDeadline(IOLock*,void*,uint64_t,int){return 1;} inline int IOLockSleep(IOLock*,void*,int){return 1;}
thread_call_t thread_call_allocate(thread_call_func_t,void*); bool thread_call_enter(thread_call_t); bool thread_call_cancel(thread_call_t);
bool thread_call_enter_delayed(thread_call_t,uint64_t); bool thread_call_enter_delayed_with_leeway(thread_call_t,void*,uint64_t,uint64_t,uint32_t);
int kernel_thread_start(void(*)(void*,int),void*,thread_t*); inline void thread_deallocate(thread_t){} inline thread_t current_thread(){return nullptr;}
int assert_wait_deadline(event_t,int,uint64_t); void clear_wait(thread_t,int); int thread_block(void*); void thread_wakeup(event_t);
bool PE_parse_boot_argn(const char*,void*,int);
void IOLog(const char*,...);
}
struct OSMetaClass; struct OSObject{virtual ~OSObject(){} void release(){} void retain(){}};
struct OSNumber:OSObject{uint64_t v;static OSNumber*withNumber(uint64_t n,int){auto*o=new OSNumber;o->v=n;return o;}uint32_t unsigned32BitValue(){return(uint32_t)v;}};
struct OSData:OSObject{static OSData*withBytes(const void*,size_t){return new OSData;}};
struct OSSymbol:OSObject{static const OSSymbol*withCStringNoCopy(const char*){return new OSSymbol;}void release()const{}};
struct OSDictionary:OSObject{std::map<std::string,OSObject*>m;static OSDictionary*withCapacity(int){return new OSDictionary;}bool setObject(const char*k,OSObject*o){m[k]=o;return true;}OSObject*getObject(const char*k){auto i=m.find(k);return i==m.end()?nullptr:i->second;}};
#define OSDynamicCast(T,o) dynamic_cast<T*>(static_cast<OSObject*>(o))
#define OSSafeReleaseNULL(x) do{(x)=nullptr;}while(0)
struct OSMetaClass{static const OSMetaClass*getMetaClassWithName(const OSSymbol*){static OSMetaClass m;return&m;}};
struct IOService:OSObject{
 static IOService*getPlatform(){static IOService s;return&s;} bool init(){return true;} bool attach(IOService*){return true;} bool start(IOService*){return true;} void stop(IOService*){} void detach(IOService*){} void registerService(){}
 bool setProperty(const char*,OSObject*){return true;} bool setProperty(const char*,const char*){return true;} bool setProperty(const char*,bool){return true;} bool setProperty(const char*,unsigned long long,int){return true;}
 virtual IOReturn setProperties(OSObject*){return 0;} };
struct IOMemoryMap:OSObject{uint64_t getVirtualAddress(){return 0x1000;}};
struct IODeviceMemory:OSObject{uint64_t p;static IODeviceMemory*withRange(uint64_t a,uint64_t){auto*o=new IODeviceMemory;o->p=a;return o;}IOMemoryMap*map(int){return new IOMemoryMap;}};
