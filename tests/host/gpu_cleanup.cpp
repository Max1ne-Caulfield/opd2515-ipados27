// SPDX-License-Identifier: BSD-2-Clause-Patent
// Actual AGXDeviceUserClient::unmapAll / shut / free / find / clientMemoryForType and agx_surface_watch source slices
// (package/Opd2515AgxAccelerator.cpp), with host locks, a model GPU/space, model descriptors and the real
// opd2515_surface table helpers from Opd2515AgxSurface.h. The slices are written by tests/host/run.py into
// gpu_cleanup_bo.inc / gpu_cleanup_watch.inc in its build directory. Not an SDK build and not a device run.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <strings.h>
#include <thread>
#include <type_traits>
#include <vector>
#include "Opd2515AgxSurface.h"

#if !defined(XNU_TARGET_OS_OSX)
// Host-only: compile the conditional agx_surface_unwatch() calls of shut(). Whether the OPD2515 target compiles
// this file with XNU_TARGET_OS_OSX stays a target gate (not proven here).
#define XNU_TARGET_OS_OSX 1
#endif

using UInt32 = uint32_t;
using IOOptionBits = uint32_t;
using IOReturn = int;
using task_t = void *;
enum {
    kIOReturnSuccess = 0, kIOReturnNotReady, kIOReturnBadArgument, kIOReturnUnsupported, kIOReturnNotFound,
    kIOReturnNotOpen, kIOReturnNoMemory
};

static unsigned checks, failures;
static void check(bool ok, const char *what)
{
    ++checks;
    if (!ok) {
        ++failures;
        std::printf("FAIL gpu_cleanup: %s\n", what);
    }
}

// ---- one host lock for both halves: a real mutex, same-thread reacquisition counted (must stay 0) ----
struct IOLock {
    std::mutex m;
    std::atomic<void *> owner{nullptr};
    std::atomic<int> depth{0};
};
static thread_local char hostThreadToken;
static void *hostSelf(void) { return &hostThreadToken; }
static std::atomic<int> lockRecursions{0}, lockMisuses{0}, lockAllocCalls{0}, lockAllocOk{0}, lockFreeCalls{0};
static std::atomic<int> failLocks{0};
static std::function<void(int)> lockAllocHook;

static IOLock *hostNewLock(void) { return new IOLock; }

void IOLockLock(IOLock *l)
{
    if (l->owner.load() == hostSelf()) {
        ++lockRecursions;
        l->depth.fetch_add(1);
        return;
    }
    l->m.lock();
    l->owner.store(hostSelf());
    l->depth.store(1);
}

void IOLockUnlock(IOLock *l)
{
    if (l->owner.load() != hostSelf()) {
        ++lockMisuses;
        return;
    }
    if (l->depth.load() > 1) {
        l->depth.fetch_sub(1);
        return;
    }
    l->owner.store(nullptr);
    l->depth.store(0);
    l->m.unlock();
}

IOLock *IOLockAlloc(void)
{
    const int n = ++lockAllocCalls;
    if (lockAllocHook) {
        lockAllocHook(n);
    }
    if (failLocks.load() > 0) {
        --failLocks;
        return nullptr;
    }
    ++lockAllocOk;
    return hostNewLock();
}

void IOLockFree(IOLock *l)
{
    ++lockFreeCalls;
    delete l;
}

static void hostResetLockStats(void)
{
    lockRecursions = 0;
    lockMisuses = 0;
    lockAllocCalls = 0;
    lockAllocOk = 0;
    lockFreeCalls = 0;
    failLocks = 0;
    lockAllocHook = nullptr;
}

// ---- close/free half: actual unmapAll / shut / free / find / clientMemoryForType slices ----
namespace bo_test {

struct AgxBoHoldNode { int tag; };

struct IOMemoryDescriptor {
    int id = 0;
    std::atomic<int> retains{0}, releases{0}, completes{0};
    IOMemoryDescriptor() = default;
    explicit IOMemoryDescriptor(int i) : id(i) {}
    void retain() { ++retains; }
    void release() { ++releases; }
    void complete() { ++completes; }
};
struct IOBufferMemoryDescriptor : IOMemoryDescriptor {};

struct AGXBo {
    uint64_t handle = 0;
    uint64_t bytes = 0;
    uint64_t iova = 0;
    IOMemoryDescriptor *memory = nullptr;
    IOMemoryDescriptor *view = nullptr;
    AgxBoHoldNode *hold = nullptr;
    uint32_t leases = 0;
    bool imported = false;
    bool cc = false;
    uint32_t watch = 0;
};
struct AGXInv { int x = 0; };

// The model GPU space: idle/done and unmap answers are set by each scenario.
struct AGXGpu {
    bool isDone = true, waitOk = true, unmapOk = true;
    int waitCalls = 0, unmapCalls = 0, destroyCalls = 0;
    uint32_t unmappedSpace = 0, destroyedSpace = 0;
    uint64_t unmappedIova = 0, unmappedBytes = 0, waitedFence = 0;
    bool done(uint32_t) const { return isDone; }
    bool wait(uint32_t fence, uint32_t) { ++waitCalls; waitedFence = fence; return waitOk; }
    int unmap(uint32_t space, uint64_t iova, uint64_t bytes)
    {
        ++unmapCalls;
        unmappedSpace = space;
        unmappedIova = iova;
        unmappedBytes = bytes;
        return unmapOk ? 0 : -1;
    }
    void space_destroy(uint32_t space) { ++destroyCalls; destroyedSpace = space; }
};
AGXGpu agx_a840;
IOBufferMemoryDescriptor statPageObject;

constexpr uint32_t kAGXStatType = 1000;
constexpr IOOptionBits kIOMapReadOnly = 0x1;

struct IOUserClient {
    int baseFrees = 0;
    void free() { ++baseFrees; }
};

struct AGXDeviceUserClient;
IOLock clientsLockObj;
IOLock *agx_clients_lock = &clientsLockObj;
AGXDeviceUserClient *agx_clients = nullptr;

static int invRetires = 0;
static std::atomic<int> viewEvents{0};
static bool tlbkeepEnabled = false;

struct AGXDeviceUserClient : IOUserClient {
    char name_[24] = "gpu-cleanup";
    IOLock *lock_ = nullptr;
    AGXGpu *gpu_ = nullptr;
    uint32_t space_ = 0;
    bool live_ = false, closed_ = false, stopped_ = false;
    AGXBo *bos_ = nullptr;
    uint32_t cap_ = 0, count_ = 0;
    uint64_t look_ = 0;
    uint32_t made_ = 0, imports_ = 0, submits_ = 0, last_ = 0;
    uint64_t ibs_ = 0;
    AGXInv *inv_ = nullptr;
    uint32_t invCap_ = 0;
    uint32_t kfp_ = 0, refused_ = 0;
    AGXDeviceUserClient *link_ = nullptr;

    void invRetire(bool fold) { (void)fold; ++invRetires; }
    bool releaseBo(IOMemoryDescriptor *memory, IOMemoryDescriptor *view, AgxBoHoldNode *hold, uint64_t bytes,
        bool owned, bool cc = false);
    void unmapAll(bool wait);
    bool shut(void);
    void free(void);
    AGXBo *find(uint64_t handle);
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory);
};

static std::atomic<int> allocCalls{0}, arrayDeletes{0}, invDeletes{0};
static bool failAlloc = false;

template <class T> T *newZero(uint32_t n)
{
    ++allocCalls;
    if (failAlloc) {
        return nullptr;
    }
    return new T[n]();
}

template <class T> void del(T *p, uint32_t n)
{
    (void)n;
    if (p == nullptr) {
        return;
    }
    if constexpr (std::is_same_v<T, AGXBo>) {
        ++arrayDeletes;
    } else {
        ++invDeletes;
    }
    delete[] p;
}

struct ReleaseCall {
    IOMemoryDescriptor *memory, *view;
    AgxBoHoldNode *hold;
    uint64_t bytes;
    bool owned, cc;
};
static std::vector<ReleaseCall> releases;
static std::function<void()> releaseHook;

static uint32_t unwatched[16];
static int unwatchCount = 0;

bool AGXDeviceUserClient::releaseBo(IOMemoryDescriptor *memory, IOMemoryDescriptor *view, AgxBoHoldNode *hold,
    uint64_t bytes, bool owned, bool cc)
{
    releases.push_back({ memory, view, hold, bytes, owned, cc });
    if (releaseHook) {
        std::function<void()> hook = releaseHook;
        releaseHook = nullptr;
        hook();
    }
    return true;
}

void IOLog(const char *, ...) {}
void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns) { *ns = abs * 10; }
bool opd2515_gpu_tlbkeep(void) { return tlbkeepEnabled; }
void agx_surface_unwatch(uint32_t watch)
{
    if (watch != 0 && unwatchCount < (int)(sizeof(unwatched) / sizeof(unwatched[0]))) {
        unwatched[unwatchCount++] = watch;
    }
}
IOBufferMemoryDescriptor *agx_stat_page(void) { return &statPageObject; }
void agx_bo_view_event(AGXBo *) { ++viewEvents; }

static void boReset(void)
{
    hostResetLockStats();
    allocCalls = 0;
    arrayDeletes = 0;
    invDeletes = 0;
    failAlloc = false;
    releases.clear();
    releaseHook = nullptr;
    unwatchCount = 0;
    for (uint32_t &u : unwatched) {
        u = 0;
    }
    invRetires = 0;
    viewEvents = 0;
    tlbkeepEnabled = false;
    agx_clients = nullptr;
}

static void prime(AGXDeviceUserClient &c, uint32_t cap, AGXGpu &gpu)
{
    c.lock_ = hostNewLock();
    c.bos_ = newZero<AGXBo>(cap);
    c.cap_ = cap;
    c.live_ = true;
    c.gpu_ = &gpu;
    c.space_ = 7;
}

static AGXBo makeBo(uint64_t handle, uint64_t bytes, uint64_t iova, IOMemoryDescriptor *memory,
    IOMemoryDescriptor *view = nullptr, AgxBoHoldNode *hold = nullptr, bool imported = false, bool cc = false,
    uint32_t watch = 0)
{
    AGXBo b;
    b.handle = handle;
    b.bytes = bytes;
    b.iova = iova;
    b.memory = memory;
    b.view = view;
    b.hold = hold;
    b.imported = imported;
    b.cc = cc;
    b.watch = watch;
    return b;
}

#define IONewZero(T, n) ::bo_test::newZero<T>(n)
#define IODelete(p, T, n) ::bo_test::del<T>(p, n)
#include "gpu_cleanup_bo.inc"
#undef IONewZero
#undef IODelete

static void run(void)
{
    {
        // 1. The cleanup allocation cannot be made: every live buffer and its watch must still be released.
        AGXGpu gpu;
        AGXDeviceUserClient c;
        prime(c, 4, gpu);
        IOMemoryDescriptor m0(10), m1(11), v0(12);
        AgxBoHoldNode h0{13};
        c.bos_[0] = makeBo(11, 8192, 0x1000, &m0, &v0, &h0, false, true, 0);
        c.bos_[1] = makeBo(12, 4096, 0x9000, &m1, nullptr, nullptr, true, false, 5);
        c.count_ = 2;
        boReset();
        agx_clients = &c;
        failAlloc = true;
        check(c.shut(), "OOM close: shut() returns true");
        check(releases.size() == 2, "OOM close: both live buffers go to releaseBo without any cleanup allocation");
        if (releases.size() == 2) {
            check(releases[0].memory == &m0 && releases[0].view == &v0 && releases[0].hold == &h0 &&
                  releases[0].bytes == 8192 && releases[0].owned && releases[0].cc,
                "OOM close: owned buffer released with its view, hold, bytes and cc flag");
            check(releases[1].memory == &m1 && releases[1].view == nullptr && releases[1].hold == nullptr &&
                  releases[1].bytes == 4096 && !releases[1].owned && !releases[1].cc,
                "OOM close: imported buffer released with owned=false");
        }
        check(allocCalls == 0, "close path allocates nothing");
        check(c.closed_ && c.bos_ == nullptr && c.cap_ == 0 && c.count_ == 0,
            "close hands the whole table over (bos_ NULL, cap_ 0, count_ 0)");
        check(agx_clients == nullptr, "close unlinks the connection");
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        check(unwatchCount == 1 && unwatched[0] == 5, "close drops the watched surface too");
#else
        check(unwatchCount == 0, "without the surface macro no unwatch is called");
#endif
        check(!c.shut(), "second close is refused");
        check(releases.size() == 2 && allocCalls == 0, "second close releases and allocates nothing");
        c.free();
        check(arrayDeletes == 1, "the table is deleted once in shut, not again in free");
        check(c.baseFrees == 1 && lockFreeCalls == 1, "free() releases the object and its lock once");
        check(lockRecursions == 0 && lockMisuses == 0, "no lock was held over releaseBo or misused");
        failAlloc = false;
    }
    {
        // 2. Idle close with a mapped buffer and a KINV list.
        AGXGpu gpu;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        c.inv_ = newZero<AGXInv>(4);
        c.invCap_ = 4;
        IOMemoryDescriptor m(20), v(21);
        AgxBoHoldNode h{22};
        c.bos_[0] = makeBo(21, 16384, 0x4000, &m, &v, &h, false, false, 0);
        c.count_ = 1;
        boReset();
        agx_clients = &c;
        check(c.shut(), "idle close: shut() returns true");
        check(gpu.unmapCalls == 1 && gpu.unmappedSpace == 7 && gpu.unmappedIova == 0x4000 &&
              gpu.unmappedBytes == 16384 && gpu.destroyCalls == 1 && gpu.destroyedSpace == 7,
            "idle close unmaps each mapped buffer and destroys the GPU space");
        check(releases.size() == 1 && releases[0].memory == &m && releases[0].view == &v &&
              releases[0].hold == &h && releases[0].bytes == 16384 && releases[0].owned && !releases[0].cc,
            "idle close releases the buffer once with its stored fields");
        check(allocCalls == 0, "idle close allocates nothing for its cleanup");
        check(c.bos_ == nullptr && c.cap_ == 0 && c.count_ == 0, "idle close hands the table over");
        c.free();
        check(arrayDeletes == 1, "idle close: one AGXBo array deletion across shut and free");
        check(invDeletes == 1 && c.inv_ == nullptr, "free deletes the KINV list once");
        check(c.baseFrees == 1 && lockFreeCalls == 1, "free releases the object and lock once");
        check(lockRecursions == 0, "no lock was held over releaseBo");
    }
    {
        // 3. The unmap's TLB sync did not finish (icegpu_tlbkeep): the pages stay wired, never released early.
        AGXGpu gpu;
        gpu.unmapOk = false;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        IOMemoryDescriptor m(30), v(31);
        AgxBoHoldNode h{32};
        c.bos_[0] = makeBo(31, 4096, 0x2000, &m, &v, &h, false, false, 7);
        c.count_ = 1;
        boReset();
        agx_clients = &c;
        tlbkeepEnabled = true;
        check(c.shut(), "tlbkeep close: shut() returns true");
        check(gpu.unmapCalls == 1 && gpu.waitCalls == 0 && gpu.destroyCalls == 1,
            "tlbkeep close: the idle close still asks for the unmap and gives the space back");
        check(releases.empty(), "TLB-unsynced unmap keeps the pages wired: releaseBo is never called");
        check(m.completes.load() == 0 && m.releases.load() == 0, "kept descriptor is neither completed nor released");
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        check(unwatchCount == 1 && unwatched[0] == 7, "tlbkeep close still drops the surface watch");
#endif
        check(c.bos_ == nullptr && c.cap_ == 0, "tlbkeep close hands the table over");
        c.free();
        check(arrayDeletes == 1, "tlbkeep close deletes one table");
        check(lockRecursions == 0, "tlbkeep close holds no lock over the release loop");
    }
    {
        // 4. Unmap failed but icegpu_tlbkeep is off: as before, the buffer is released.
        AGXGpu gpu;
        gpu.unmapOk = false;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        IOMemoryDescriptor m(40), v(41);
        AgxBoHoldNode h{42};
        c.bos_[0] = makeBo(41, 8192, 0x3000, &m, &v, &h, false, false, 0);
        c.count_ = 1;
        boReset();
        agx_clients = &c;
        tlbkeepEnabled = false;
        check(c.shut(), "unmap failure without tlbkeep: shut() returns true");
        check(gpu.unmapCalls == 1, "unmap failure without tlbkeep: unmap was asked once");
        check(releases.size() == 1 && releases[0].memory == &m, "unmap failure without tlbkeep releases the buffer as before");
        check(c.bos_ == nullptr, "unmap failure without tlbkeep hands the table over");
        c.free();
        check(arrayDeletes == 1, "unmap failure without tlbkeep deletes one table");
    }
    {
        // 5. The last fence never came: the GPU may still touch everything; nothing is released, no space destroyed.
        AGXGpu gpu;
        gpu.isDone = false;
        gpu.waitOk = false;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        c.last_ = 77;
        c.made_ = 1;
        c.submits_ = 1;
        c.ibs_ = 1;
        c.look_ = 5;
        IOMemoryDescriptor m(50), v(51);
        AgxBoHoldNode h{52};
        c.bos_[0] = makeBo(51, 4096, 0x5000, &m, &v, &h, false, false, 0);
        c.count_ = 1;
        boReset();
        agx_clients = &c;
        check(c.shut(), "hung fence close: shut() returns true");
        check(gpu.waitCalls == 1 && gpu.waitedFence == 77, "hung fence close waits once for the last fence");
        check(gpu.unmapCalls == 0 && gpu.destroyCalls == 0, "hung fence close keeps the space and the buffers mapped");
        check(releases.empty(), "hung fence close never releases a buffer the GPU may still touch");
        check(c.stopped_ && c.closed_, "hung fence close marks the connection stopped and closed");
        check(c.bos_ == nullptr && c.cap_ == 0 && c.count_ == 0, "hung fence close still hands the empty table over");
        c.free();
        check(arrayDeletes == 1, "hung fence close deletes one table");
    }
    {
        // 6. stop() ran first (stopped_ true, live_ true): shut() releases what unmapAll left mapped then.
        AGXGpu gpu;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        IOMemoryDescriptor m(60), v(61);
        AgxBoHoldNode h{62};
        c.bos_[0] = makeBo(61, 4096, 0x6000, &m, &v, &h, false, false, 0);
        c.count_ = 1;
        c.stopped_ = true;
        boReset();
        agx_clients = &c;
        check(c.shut(), "stop-then-close: shut() returns true");
        check(gpu.unmapCalls == 0 && gpu.waitCalls == 0 && gpu.destroyCalls == 0,
            "stop-then-close: unmapAll does nothing once stopped");
        check(releases.size() == 1 && releases[0].memory == &m && releases[0].view == &v,
            "stop-then-close: buffers stop() left mapped are released at the close");
        c.free();
        check(arrayDeletes == 1, "stop-then-close deletes one table");
    }
    {
        // 7. free() without a close, connection up.
        AGXGpu gpu;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        IOMemoryDescriptor m(70), v(71);
        AgxBoHoldNode h{72};
        c.bos_[0] = makeBo(71, 4096, 0x7000, &m, &v, &h, false, false, 0);
        c.count_ = 1;
        boReset();
        agx_clients = &c;
        c.free();
        check(c.closed_ && releases.size() == 1 && c.bos_ == nullptr && c.cap_ == 0,
            "free() without a close runs shut(): releases the buffer and hands the table over");
        check(arrayDeletes == 1 && allocCalls == 0, "free() without a close deletes one table and allocates nothing");
        check(c.baseFrees == 1 && lockFreeCalls == 1 && agx_clients == nullptr, "free() unlinks, frees the lock and the object");
    }
    {
        // 8. A connection that never came up (live_ false) with an allocated empty table.
        AGXDeviceUserClient c;
        c.lock_ = hostNewLock();
        c.bos_ = newZero<AGXBo>(2);
        c.cap_ = 2;
        c.live_ = false;
        boReset();
        check(c.shut(), "never-opened close: shut() returns true");
        check(releases.empty(), "never-opened close: no buffer released");
        check(c.bos_ == nullptr && c.cap_ == 0 && c.count_ == 0 && c.closed_,
            "never-opened close hands its empty table over and sets closed_");
        c.free();
        check(arrayDeletes == 1 && c.baseFrees == 1 && lockFreeCalls == 1,
            "never-opened free deletes the table once, the lock and the object");
    }
    {
        // 9. Repeated close and free: no second release, allocation or table deletion.
        AGXGpu gpu;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        IOMemoryDescriptor m(90), v(91);
        AgxBoHoldNode h{92};
        c.bos_[0] = makeBo(91, 4096, 0x8000, &m, &v, &h, false, false, 0);
        c.count_ = 1;
        boReset();
        agx_clients = &c;
        check(c.shut(), "repeated close: first shut() true");
        check(!c.shut(), "repeated close: second shut() refused");
        check(releases.size() == 1 && arrayDeletes == 1 && allocCalls == 0,
            "repeated close: second call neither releases, allocates nor deletes again");
        c.free();
        c.free(); // harness smoke: free() is terminal in IOKit; the second call must not touch a freed table or lock
        check(arrayDeletes == 1 && lockFreeCalls == 1 && releases.size() == 1,
            "repeated free: table deleted once, lock freed once, one release");
    }
    {
        // 10. A second thread reads the connection under lock_ while shut() is still in its release loop.
        AGXGpu gpu;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        IOMemoryDescriptor m(100), v(101);
        AgxBoHoldNode h{102};
        c.bos_[0] = makeBo(42, 4096, 0x9000, &m, &v, &h, false, false, 0);
        c.count_ = 1;
        boReset();
        agx_clients = &c;
        struct Reader {
            std::atomic<int> done{0};
            AGXBo *bos = (AGXBo *)0x1;
            uint32_t cap = 0xffffffffu;
            AGXBo *found = (AGXBo *)0x1;
            IOReturn result = kIOReturnSuccess;
            IOMemoryDescriptor *out = nullptr;
        } rr;
        rr.out = &m;
        releaseHook = [&rr, &c]() {
            std::thread t([&rr, &c]() {
                IOLockLock(c.lock_);
                rr.bos = c.bos_;
                rr.cap = c.cap_;
                rr.found = c.find(42);
                IOLockUnlock(c.lock_);
                IOOptionBits opt = 0;
                rr.result = c.clientMemoryForType(1, &opt, &rr.out);
                rr.done = 1;
            });
            t.join();
        };
        check(c.shut(), "reader-during-release: shut() returns true");
        check(rr.done == 1, "reader-during-release: the reader ran while shut() was still releasing");
        check(rr.bos == nullptr && rr.cap == 0,
            "reader-during-release: a reader under lock_ sees no table after the hand-over");
        check(rr.found == nullptr, "reader-during-release: find() touches no handed-over slot");
        check(rr.result == kIOReturnNotReady && rr.out == nullptr,
            "reader-during-release: clientMemoryForType refuses the closed connection without touching bos_/cap_");
        check(lockRecursions == 0 && lockMisuses == 0, "reader-during-release: releaseBo runs outside lock_");
        c.free();
        check(arrayDeletes == 1 && c.bos_ == nullptr, "reader-during-release: table deleted once");
    }
    {
        // 11. clientMemoryForType on the open connection (the cap_/bos_ token path) still works.
        AGXGpu gpu;
        AGXDeviceUserClient c;
        prime(c, 2, gpu);
        IOMemoryDescriptor m(110), v(111);
        c.bos_[0] = makeBo(43, 4096, 0, &m, &v, nullptr, false, false, 0);
        c.bos_[0].leases = 1;
        c.count_ = 1;
        boReset();
        IOOptionBits opt = 99;
        IOMemoryDescriptor *out = nullptr;
        IOReturn r = c.clientMemoryForType(1, &opt, &out);
        check(r == kIOReturnSuccess && out == &v && opt == 0, "open connection: clientMemoryForType(1) hands the view out");
        check(v.retains.load() == 1 && viewEvents.load() == 1,
            "open connection: the view is retained and marked as mapped");
        opt = 99;
        out = nullptr;
        r = c.clientMemoryForType(2, &opt, &out);
        check(r == kIOReturnNotFound && out == nullptr, "open connection: an empty token is not found");
        c.free();
        check(arrayDeletes == 1 && c.bos_ == nullptr && releases.size() == 1,
            "open-path clientMemoryForType scenario frees its table once and releases its buffer");
    }
}

} // namespace bo_test

// ---- surface watch first-init half: actual agx_surface_watch slice + the real opd2515_surface helpers ----
namespace watch_test {

struct FakeRef {
    std::atomic<int> releases{0};
    void retain() {}
    void release() { ++releases; }
};
struct OSObject : FakeRef {};

FakeRef cacheObject;      // what cacheFor() returns: the table's key and the reference attach() takes over
OSObject rootObject;
OSObject surfaceObject;

static opd2515_surface::Table agx_watched;
static opd2515_surface::Stats agx_watch_stats;
static IOLock *agx_watched_lock = nullptr;
static IOLock watchClientsLockObj;
static IOLock *agx_clients_lock = &watchClientsLockObj;

static IOLock *agx_clients_lock_get(void) { return agx_clients_lock; }

static OSObject *lookupSurface = &surfaceObject;
static bool lookupReturnsSurface = true;
static bool holdsImport = true;

static OSObject *agx_surface_root(void) { return &rootObject; }
static OSObject *agx_surface_lookup(OSObject *, unsigned, task_t)
{
    return lookupReturnsSurface ? lookupSurface : nullptr;
}
static bool agx_surface_holds(OSObject *, const opd2515_surface::Span &) { return holdsImport; }

struct AGXSurfaceOs {
    void *accelerator;
    bool done(uint32_t) { return true; }
    int wait(uint32_t, uint32_t) { return 0; }
    uint32_t limitMs(void) { return 250; }
    uint64_t now(void) { return 0; }
    void *cacheFor(void *) { return &cacheObject; }
    void setControl(void *) {}
    void *current(void *) { return nullptr; }
    void setCurrent(void *) {}
    void markValid(void *) {}
    void signal(void *, uint64_t) {}
    void release(void *object) { static_cast<FakeRef *>(object)->release(); }
    void lockTable(void) { IOLockLock(agx_watched_lock); }
    void unlockTable(void) { IOLockUnlock(agx_watched_lock); }
};

static std::atomic<int> tableAllocCalls{0}, tableAllocOk{0}, tableDeletes{0};
static int failEntries = 0;

template <class T> T *newZero(uint32_t n)
{
    ++tableAllocCalls;
    if (failEntries > 0) {
        --failEntries;
        return nullptr;
    }
    ++tableAllocOk;
    return new T[n]();
}

template <class T> void del(T *p, uint32_t n)
{
    (void)n;
    ++tableDeletes;
    delete[] p;
}

#define IONewZero(T, n) ::watch_test::newZero<T>(n)
#define IODelete(p, T, n) ::watch_test::del<T>(p, n)
#include "gpu_cleanup_watch.inc"
#undef IONewZero
#undef IODelete

static int tableLive(void) { return tableAllocOk.load() - tableDeletes.load(); }
static int lockLive(void) { return lockAllocOk.load() - lockFreeCalls.load(); }

static void resetState(void)
{
    // Harness-only: the driver makes the table and its lock once per boot; this simulates a fresh boot between cases.
    if (agx_watched.entries != nullptr) {
        delete[] agx_watched.entries;
    }
    if (agx_watched_lock != nullptr) {
        delete agx_watched_lock;
    }
    agx_watched = opd2515_surface::Table{ nullptr, 0, 0, 0 };
    agx_watched_lock = nullptr;
    agx_watch_stats = opd2515_surface::Stats{};
    tableAllocCalls = 0;
    tableAllocOk = 0;
    tableDeletes = 0;
    failEntries = 0;
    cacheObject.releases = 0;
    surfaceObject.releases = 0;
    lookupSurface = &surfaceObject;
    lookupReturnsSurface = true;
    holdsImport = true;
    hostResetLockStats();
}

static uint32_t watchCall(void *accelerator = (void *)0x1234, uint32_t id = 7, task_t task = nullptr)
{
    const opd2515_surface::Span import{ 0x1000u, 0x2000u, 0x1000u };
    return agx_surface_watch(accelerator, id, task, import);
}

static std::mutex hookMutex;
static std::condition_variable hookCv;
static bool hookEntered = false, hookGate = false;

static void gateFirstAlloc(int n)
{
    if (n != 1) {
        return;
    }
    std::unique_lock<std::mutex> lk(hookMutex);
    hookEntered = true;
    hookCv.notify_all();
    hookCv.wait(lk, [] { return hookGate; });
}

static void hookReset(void)
{
    std::lock_guard<std::mutex> lk(hookMutex);
    hookEntered = false;
    hookGate = false;
}

static bool hookWaitEntered(void)
{
    std::unique_lock<std::mutex> lk(hookMutex);
    return hookCv.wait_for(lk, std::chrono::seconds(2), [] { return hookEntered; });
}

static void hookReleaseGate(void)
{
    {
        std::lock_guard<std::mutex> lk(hookMutex);
        hookGate = true;
    }
    hookCv.notify_all();
}

static void run(void)
{
    {
        // 1. The Entry table cannot be allocated: nothing is published, no lock is asked for.
        resetState();
        hookReset();
        failEntries = 1;
        check(watchCall() == 0, "watch init: failed table allocation refuses the name");
        check(agx_watched.entries == nullptr, "watch init: failed table allocation publishes no table");
        check(agx_watch_stats.refused == 1 && agx_watch_stats.named == 0, "watch init: one refusal counted");
        check(agx_watched.size == 0, "watch init: failed table allocation leaves no table size published");
        check(tableAllocCalls.load() == 1 && tableAllocOk.load() == 0 && tableDeletes.load() == 0 && tableLive() == 0,
            "watch init: failed table allocation holds nothing");
        check(lockAllocCalls.load() == 0 && lockAllocOk.load() == 0, "watch init: no lock is asked for without a table");
        check(agx_watched_lock == nullptr, "watch init: no lock published without a table");
    }
    {
        // 2. The table is made, then IOLockAlloc fails: the table is rolled back and a retry starts from nothing.
        resetState();
        hookReset();
        failLocks = 1;
        check(watchCall() == 0, "watch init: lock allocation failure refuses the name");
        check(agx_watched.entries == nullptr && agx_watched_lock == nullptr,
            "watch init: a failed lock publishes neither table nor lock");
        check(agx_watched.size == 0, "watch init: a failed lock leaves no table size published");
        check(tableAllocCalls.load() == 1 && tableAllocOk.load() == 1 && tableDeletes.load() == 1 && tableLive() == 0,
            "watch init: the table made before a failed lock is rolled back (deleted, none live)");
        check(lockAllocCalls.load() == 1 && lockAllocOk.load() == 0 && lockFreeCalls.load() == 0,
            "watch init: the failed lock allocation is counted once");
        check(agx_watch_stats.refused == 1, "watch init: the failed lock counts one refusal");
        const uint32_t slot1 = watchCall();
        check(slot1 != 0, "watch init: the retry after a lock failure succeeds");
        check(agx_watched.entries != nullptr && agx_watched_lock != nullptr &&
              agx_watched.size == opd2515_surface::kTableEntries,
            "watch init: a successful retry publishes table, size and lock together");
        check(tableAllocCalls.load() == 2 && tableAllocOk.load() == 2 && tableDeletes.load() == 1 && tableLive() == 1,
            "watch init: the retry leaves exactly one live table");
        check(lockAllocCalls.load() == 2 && lockAllocOk.load() == 1 && lockFreeCalls.load() == 0 && lockLive() == 1,
            "watch init: the retry leaves exactly one live lock");
        check(agx_watch_stats.named == 1 && agx_watch_stats.refused == 1, "watch init: retry names the surface once");
        const uint32_t slot2 = watchCall();
        check(slot2 == slot1, "watch init: a second name of the same surface uses the same slot");
        check(tableAllocCalls.load() == 2 && lockAllocCalls.load() == 2 && agx_watch_stats.named == 1,
            "watch init: later names allocate neither table nor lock");
        if (slot1 != 0) {
            AGXSurfaceOs os{ nullptr };
            opd2515_surface::detach(os, agx_watched, (int)slot1 - 1);
            opd2515_surface::detach(os, agx_watched, (int)slot1 - 1);
            check(agx_watched.used == 0, "watch init: both references dropped, table empty again");
            check(cacheObject.releases.load() == 2 && surfaceObject.releases.load() == 2,
                "watch init: the extra attach releases its references, the last drop the entry's");
        }
    }
    {
        // 3. Two threads first-name a surface at once: one table, one lock, the same watch slot.
        resetState();
        hookReset();
        lockAllocHook = gateFirstAlloc;
        std::atomic<uint32_t> slotA{0}, slotB{0};
        std::atomic<bool> bStarted{false};
        std::thread a([&slotA]() { slotA = watchCall(); });
        const bool entered = hookWaitEntered();
        std::thread b([&slotB, &bStarted]() {
            bStarted = true;
            slotB = watchCall();
        });
        for (int i = 0; i < 200 && !bStarted.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        hookReleaseGate();
        a.join();
        b.join();
        lockAllocHook = nullptr;
        check(entered, "watch init concurrent: the first caller reached the lock allocation");
        check(tableAllocCalls.load() == 1 && tableAllocOk.load() == 1 && tableDeletes.load() == 0 && tableLive() == 1,
            "watch init concurrent: two first callers make exactly one table");
        check(lockAllocCalls.load() == 1 && lockAllocOk.load() == 1 && lockFreeCalls.load() == 0 && lockLive() == 1,
            "watch init concurrent: two first callers make exactly one lock");
        check(slotA.load() != 0 && slotB.load() != 0 && slotA.load() == slotB.load(),
            "watch init concurrent: both first callers get the same watch slot");
        check(agx_watch_stats.named == 1 && agx_watch_stats.refused == 0,
            "watch init concurrent: the surface is named once, no refusal");
        check(agx_watched.entries != nullptr && agx_watched_lock != nullptr &&
              agx_watched.size == opd2515_surface::kTableEntries,
            "watch init concurrent: table, lock and size published once");
        if (slotA.load() != 0) {
            AGXSurfaceOs os{ nullptr };
            opd2515_surface::detach(os, agx_watched, (int)slotA.load() - 1);
            opd2515_surface::detach(os, agx_watched, (int)slotA.load() - 1);
            check(agx_watched.used == 0, "watch init concurrent: both references dropped");
        }
        check(lockRecursions.load() == 0 && lockMisuses.load() == 0,
            "watch init concurrent: the watch lock is never re-entered or misused");
    }
    {
        // 4. Two threads first-name a surface at once and the first caller's IOLockAlloc fails: it rolls back, the
        //    waiting caller retries the first init and succeeds, one table and one lock are live.
        resetState();
        hookReset();
        failLocks = 1;
        lockAllocHook = gateFirstAlloc;
        std::atomic<uint32_t> slotA{0}, slotB{0};
        std::atomic<bool> bStarted{false};
        std::thread a([&slotA]() { slotA = watchCall(); });
        const bool entered = hookWaitEntered();
        std::thread b([&slotB, &bStarted]() {
            bStarted = true;
            slotB = watchCall();
        });
        for (int i = 0; i < 200 && !bStarted.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        hookReleaseGate();
        a.join();
        b.join();
        lockAllocHook = nullptr;
        check(entered, "watch init retry: the first caller reached the lock allocation");
        check(tableAllocCalls.load() == 2 && tableAllocOk.load() == 2 && tableDeletes.load() == 1 && tableLive() == 1,
            "watch init retry: the failed caller's table is rolled back, the waiting caller makes the live one");
        check(lockAllocCalls.load() == 2 && lockAllocOk.load() == 1 && lockFreeCalls.load() == 0 && lockLive() == 1,
            "watch init retry: exactly one lock is allocated and stays live");
        check(slotA.load() == 0, "watch init retry: the caller whose lock allocation failed is refused");
        check(slotB.load() != 0, "watch init retry: the waiting caller retries first init and succeeds");
        check(agx_watched.entries != nullptr && agx_watched_lock != nullptr &&
              agx_watched.size == opd2515_surface::kTableEntries,
            "watch init retry: table, size and lock are published together");
        check(agx_watch_stats.named == 1 && agx_watch_stats.refused == 1,
            "watch init retry: one surface named, one refusal");
        if (slotB.load() != 0) {
            AGXSurfaceOs os{ nullptr };
            opd2515_surface::detach(os, agx_watched, (int)slotB.load() - 1);
            check(agx_watched.used == 0, "watch init retry: the reference is dropped");
        }
        check(lockRecursions.load() == 0 && lockMisuses.load() == 0,
            "watch init retry: the watch lock is never re-entered or misused");
    }
    resetState();
}

} // namespace watch_test

int main(void)
{
    hostResetLockStats();
    bo_test::run();
    watch_test::run();
    std::printf("gpu_cleanup: checks=%u failures=%u (host source slices: unmapAll/shut/free/find/clientMemoryForType, "
                "agx_surface_watch; real Opd2515AgxSurface.h helpers; no SDK build, no device)\n", checks, failures);
    return failures != 0;
}
