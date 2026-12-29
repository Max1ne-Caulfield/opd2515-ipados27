// SPDX-License-Identifier: BSD-2-Clause-Patent
// CoreBrightness on 24A446. XN254's nominal SDR curve is in 16.16 nits.
// DCS transfers run on the DPU's coalescing worker, never on backboardd.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include "Opd2515Backlight.h"

extern "C" {
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void opd2515_dpu_set_backlight(int pct);
void opd2515_dpu_set_backlight_raw_dbv(uint32_t level);
void opd2515_dpu_set_restore_backlight_pct(int pct);
int opd2515_dpu_get_backlight_pct(void);
void opd2515_backlight_publish(int pct);
void opd2515_backlight27_probe(void);
void opd2515_backlight_set_screen_off(int off);
void opd2515_backlight_prepare_wake_pct(void);
void opd2515_backlight_request_lock_fade(void);
int opd2515_backlight27_is_active(void);
int opd2515_backlight27_ui_lit(void);
int opd2515_buttons_wake_in_progress(void);
uint32_t opd2515_backlight27_requests(void);
void opd2515_buttons_set_screen_off(int off, const char *reason);
extern volatile uint32_t native_legacy_panel_off;
}

namespace {
using namespace opd2515_bl;
IOService *gService;
IOLock *gLock;
thread_call_t gScreenCall;
volatile int32_t gPendingOff = -1;
int gLastPct = 55;
int gSteadyPct = 55;
int gPendingDropPct = 0;
bool gFadeInProgress = false;
// screenTransitionWork is running. XNU may run a plain thread call on several threads at once: a second run used to
// take the wake request away from the run that was still fading, which then turned the panel off behind SpringBoard.
bool gScreenWorkRunning = false;
bool gOwnOff = false; // screenTransitionWork itself is switching the panel off
uint64_t gPendingDropAbs = 0;
uint64_t gWakeIgnoreDimUntil = 0;
uint32_t gRequests = 0;
uint64_t gManualOffUntil = 0;
// Last CoreBrightness request was non-zero, i.e. SpringBoard believes the screen is lit.
volatile uint32_t gUiLit = 1;
// A pct==0 request seen inside the post-wake ignore window. It is re-checked, never dropped:
// a real lock in that window otherwise leaves the panel on with SpringBoard drawing black.
bool gBlankDeferred = false;
thread_call_t gBlankRecheckCall;

constexpr uint64_t kSteadyDropNs = 1500000000ULL;
constexpr uint64_t kWakeIgnoreDimNs = 450000000ULL;
constexpr uint32_t kBlankRecheckMs = 1000u;

void maybePromotePendingDropLocked(uint64_t now) {
    if (gPendingDropPct <= 0 || gPendingDropAbs == 0ULL || now < gPendingDropAbs) return;
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(now - gPendingDropAbs, &ns);
    if (ns >= kSteadyDropNs) {
        gSteadyPct = gPendingDropPct;
        gPendingDropPct = 0;
        gPendingDropAbs = 0ULL;
    }
}

void trackSteadyPctLocked(int pct, uint64_t now) {
    gLastPct = pct;
    if (pct >= gSteadyPct) {
        gSteadyPct = pct;
        gPendingDropPct = 0;
        gPendingDropAbs = 0ULL;
    } else if (pct != gPendingDropPct) {
        gPendingDropPct = pct;
        gPendingDropAbs = now;
    }
}

void screenTransitionWork(thread_call_param_t, thread_call_param_t) {
    IOLockLock(gLock);
    if (gScreenWorkRunning) {
        IOLockUnlock(gLock);
        return; // The run in progress picks the request up: it only ends, under gLock, with nothing pending.
    }
    gScreenWorkRunning = true;
    IOLockUnlock(gLock);
    for (;;) {
        IOLockLock(gLock);
        const int32_t want = gPendingOff;
        gPendingOff = -1;
        gFadeInProgress = (want == 1);
        const int startPct = gLastPct > 0 ? gLastPct : (gSteadyPct > 0 ? gSteadyPct : 55);
        if (want != 0 && want != 1) gScreenWorkRunning = false;
        IOLockUnlock(gLock);
        if (want != 0 && want != 1) break;
        if (want == 1) {
            // Smooth ~240 ms Gamma-2.0 OLED fade-out down to DBV 0 using raw DCS 0x51 writes.
            // Starts from current gLastPct (never flashes brighter) while keeping gSteadyPct
            // untouched so CoreBrightness's rapid pre-lock dim ramp never traps wake at 5%.
            bool aborted = false;
            if (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) == 0u) {
                const uint32_t startDbv = opd2515_bl::dbv(startPct);
                for (int i = 19; i >= 0; --i) {
                    IOLockLock(gLock);
                    const bool wakePending = (gPendingOff == 0);
                    const int restorePct = gSteadyPct >= 5 ? gSteadyPct : 55;
                    if (wakePending) {
                        gLastPct = restorePct;
                        gPendingDropPct = 0;
                        gPendingDropAbs = 0ULL;
                        gFadeInProgress = false;
                    }
                    IOLockUnlock(gLock);
                    if (wakePending) {
                        const uint32_t targetDbv = opd2515_bl::dbv(restorePct);
                        const uint32_t curDbv = (startDbv * static_cast<uint32_t>(i + 1) * static_cast<uint32_t>(i + 1)) / (20u * 20u);
                        const int32_t delta = static_cast<int32_t>(targetDbv) - static_cast<int32_t>(curDbv);
                        for (uint32_t step = 1u; step <= 6u; ++step) {
                            const uint32_t dbv = (step == 6u)
                                ? targetDbv
                                : static_cast<uint32_t>(static_cast<int32_t>(curDbv) + (delta * static_cast<int32_t>(step)) / 6);
                            opd2515_dpu_set_backlight_raw_dbv(dbv);
                            if (step < 6u) IOSleep(10);
                        }
                        opd2515_dpu_set_restore_backlight_pct(restorePct);
                        aborted = true;
                        break;
                    }
                    const uint32_t dbv = (startDbv * static_cast<uint32_t>(i) * static_cast<uint32_t>(i)) / (20u * 20u);
                    opd2515_dpu_set_backlight_raw_dbv(dbv);
                    IOSleep(12);
                }
            }
            IOLockLock(gLock);
            gFadeInProgress = false;
            const bool wakeAfterFade = (gPendingOff == 0);
            gOwnOff = !aborted && !wakeAfterFade;
            IOLockUnlock(gLock);
            if (aborted || wakeAfterFade) continue;
            opd2515_buttons_set_screen_off(1, "bl");
            IOLockLock(gLock);
            gOwnOff = false;
            IOLockUnlock(gLock);
        } else {
            opd2515_buttons_set_screen_off(0, "bl");
        }
    }
}

void scheduleScreenStateLocked(int wantOff) {
    gPendingOff = wantOff ? 1 : 0;
}

// Runs kBlankRecheckMs after a deferred blank. Any later non-zero request or screen-off has
// cleared the flag, so a flag still set means SpringBoard really is asleep.
void blankRecheckWork(thread_call_param_t, thread_call_param_t) {
    bool enterWork = false;
    IOLockLock(gLock);
    if (gBlankDeferred) {
        gBlankDeferred = false;
        if (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) == 0u && gPendingOff != 1 && !gFadeInProgress) {
            scheduleScreenStateLocked(1);
            enterWork = true;
        }
    }
    IOLockUnlock(gLock);
    if (enterWork && gScreenCall) thread_call_enter(gScreenCall);
}
constexpr uint32_t kCurve[] = {
    0, 30u<<16, 36u<<16, 44u<<16, 54u<<16, 66u<<16, 80u<<16, 98u<<16, 120u<<16,
    147u<<16, 179u<<16, 219u<<16, 268u<<16, 328u<<16, 401u<<16, 491u<<16, kMaxNits<<16
};

bool number(OSDictionary *d, const char *key, uint32_t value) {
    OSNumber *n = OSNumber::withNumber(value, 32);
    const bool ok = n && d->setObject(key, n);
    OSSafeReleaseNULL(n);
    return ok;
}

bool range(OSDictionary *d, const char *key, uint32_t low, uint32_t high, uint32_t value) {
    OSDictionary *r = OSDictionary::withCapacity(3);
    const bool ok = r && number(r, "min", low) && number(r, "max", high) &&
                    number(r, "value", value) && d->setObject(key, r);
    OSSafeReleaseNULL(r);
    return ok;
}

// Accept both direct setters and IODisplay parameter dictionaries.
OSNumber *parameter(OSDictionary *d, const char *key) {
    OSObject *item = d->getObject(key);
    if (auto *rangeDict = OSDynamicCast(OSDictionary, item)) item = rangeDict->getObject("value");
    return OSDynamicCast(OSNumber, item);
}

bool publish(IOService *service, int pct) {
    OSDictionary *params = OSDictionary::withCapacity(3);
    const uint32_t milli = pct ? milliNits(pct) : 0;
    const bool ok = params &&
        range(params, "brightness", 0, kSliderMax, pct ? slider(pct) : 0) &&
        range(params, "brightness-nits", 0, kCurve[16], (milli / 1000u) << 16) &&
        range(params, "BrightnessMilliNits", milliNits(kMinPct), milliNits(100), milli) &&
        service->setProperty("IODisplayParameters", params);
    OSSafeReleaseNULL(params);
    return ok;
}

bool calibrate(IOService *s) {
    OSDictionary *cal = OSDictionary::withCapacity(6);
    OSData *table = OSData::withBytes(kCurve, sizeof(kCurve));
    OSData *peak = OSData::withBytes(&kCurve[16], sizeof(uint32_t));
    const bool ok = cal && table && peak &&
        number(cal, "lMinProduct", kCurve[1]) && number(cal, "lMinPanel", kCurve[1]) &&
        number(cal, "lMidProduct", kCurve[8]) && number(cal, "lMidPanel", kCurve[8]) &&
        number(cal, "lMaxProduct", kCurve[16]) && number(cal, "lMaxPanel", kCurve[16]) &&
        s->setProperty("backlight-calibration-parameters", cal) &&
        s->setProperty("backlight-marketing-table", table) &&
        s->setProperty("LminProduct", 30ULL, 32) && s->setProperty("LmidProduct", 120ULL, 32) &&
        s->setProperty("LmaxProduct", peak) && s->setProperty("Built-In", true);
    OSSafeReleaseNULL(peak);
    OSSafeReleaseNULL(table);
    OSSafeReleaseNULL(cal);
    return ok;
}
}

// AppleARMPlatform owns AppleARMBacklight. Resolve its metaclass by name only
// for the published instance. Keep the compiler's signed arm64e vtable intact.
class Opd2515Backlight27 final : public IOService {
    OSDeclareDefaultStructors(Opd2515Backlight27)
    const OSMetaClass *apple = nullptr;
public:
    bool configure(const OSMetaClass *base) {
        if (!base || !calibrate(this) || !publish(this, gLastPct)) return false;
        __atomic_store_n(&apple, base, __ATOMIC_RELEASE);
        if (setProperty("NativeSandboxGrantProcess", "backboardd") &&
            setProperty("backlight-control", true)) return true;
        __atomic_store_n(&apple, static_cast<const OSMetaClass *>(nullptr), __ATOMIC_RELEASE);
        return false;
    }

    IOReturn setProperties(OSObject *obj) override {
        OSDictionary *d = OSDynamicCast(OSDictionary, obj);
        if (!d) return kIOReturnBadArgument;
        if (auto *params = OSDynamicCast(OSDictionary, d->getObject("IODisplayParameters"))) d = params;
        OSNumber *n = parameter(d, "brightness-nits");
        OSNumber *level = parameter(d, "brightness");
        OSNumber *milli = parameter(d, "BrightnessMilliNits");
        if (!n && !level && !milli) return kIOReturnSuccess;
        const uint32_t value = (n ? n : level ? level : milli)->unsigned32BitValue();
        const int32_t signedValue = static_cast<int32_t>(value);
        // Preserve signed 16.16 blanking requests. A zero milli-nits slider
        // value is the SDR minimum, not a request to power off the panel.
        const int pct = ((n || level) && signedValue <= 0) ? 0 : static_cast<int>(
            n ? pctFromFixedNits(signedValue) :
            level ? pctFromSlider(value) : pctFromMilliNits(value));
        __atomic_add_fetch(&gRequests, 1u, __ATOMIC_RELAXED);
        const uint64_t now = mach_absolute_time();
        IOLockLock(gLock);
        bool enterWork = false;
        maybePromotePendingDropLocked(now);
        if (pct == 0) {
            const uint32_t offNow = __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE);
            if ((!offNow && now < gWakeIgnoreDimUntil) || (offNow && gPendingOff != 0 && opd2515_buttons_wake_in_progress())) {
                // Possibly a stale pct==0 from before the wake: do not blank now, look again later.
                // The same while the panel is still coming up: "off" is about to become untrue.
                __atomic_store_n(&gUiLit, 0u, __ATOMIC_RELEASE);
                if (!gBlankDeferred && gBlankRecheckCall) {
                    gBlankDeferred = true;
                    uint64_t deadline = 0;
                    clock_interval_to_deadline(kBlankRecheckMs, NSEC_PER_MSEC, &deadline);
                    (void)thread_call_enter_delayed(gBlankRecheckCall, deadline);
                }
                IOLockUnlock(gLock);
                return kIOReturnSuccess;
            }
            __atomic_store_n(&gUiLit, 0u, __ATOMIC_RELEASE);
            if (offNow == 0u || gPendingOff == 0) {
                scheduleScreenStateLocked(1);
                enterWork = true;
            }
        } else {
            const uint32_t off = __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE);
            if (!off || now >= gManualOffUntil) {
                if (!off && now < gWakeIgnoreDimUntil && pct <= 5 && gSteadyPct >= 15) {
                    // Ignore CoreBrightness stale 5% tail immediately after wake.
                    IOLockUnlock(gLock);
                    return kIOReturnSuccess;
                }
                __atomic_store_n(&gUiLit, 1u, __ATOMIC_RELEASE);
                gBlankDeferred = false;
                trackSteadyPctLocked(pct, now);
                if (off || gPendingOff == 1 || gFadeInProgress) {
                    gManualOffUntil = 0;
                    // Override any queued or in-progress OFF fade and wake through the unified
                    // screen-state owner so DPU ULPS, Goodix touch, and backlight come up together.
                    scheduleScreenStateLocked(0);
                    enterWork = true;
                } else {
                    gPendingOff = -1;
                    opd2515_dpu_set_backlight(pct);
                    // Keep synchronous reads consistent while the DMA worker coalesces a drag.
                    if (opd2515_dpu_get_backlight_pct() == pct) publish(this, pct);
                }
            }
        }
        IOLockUnlock(gLock);
        if (enterWork && gScreenCall) {
            thread_call_enter(gScreenCall);
        }
        return kIOReturnSuccess;
    }
};

Opd2515Backlight27::MetaClass Opd2515Backlight27::gMetaClass;
const OSMetaClass * const Opd2515Backlight27::metaClass = &gMetaClass;
const OSMetaClass * const Opd2515Backlight27::superClass = &IOService::gMetaClass;
Opd2515Backlight27::Opd2515Backlight27(const OSMetaClass *meta) : IOService(meta) {}
Opd2515Backlight27::~Opd2515Backlight27() {}
const OSMetaClass *Opd2515Backlight27::getMetaClass() const {
    const OSMetaClass *base = __atomic_load_n(&apple, __ATOMIC_ACQUIRE);
    return base ? base : &gMetaClass;
}
OSMetaClassConstructorInit(Opd2515Backlight27, IOService, )
OSDefineDefaultStructors(Opd2515Backlight27, IOService)

extern "C" void opd2515_backlight_publish(int pct) {
    if (!gLock) return;
    const uint64_t now = mach_absolute_time();
    IOLockLock(gLock);
    maybePromotePendingDropLocked(now);
    if (gService && !__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) &&
        pct == opd2515_dpu_get_backlight_pct() && pct > 0 && gPendingOff != 1 && !gFadeInProgress) {
        trackSteadyPctLocked(pct, now);
        publish(gService, pct);
    }
    IOLockUnlock(gLock);
}

extern "C" void opd2515_backlight_prepare_wake_pct(void) {
    if (!gLock) return;
    IOLockLock(gLock);
    if (gPendingOff == 1) gPendingOff = -1; // queued before this wake; one that comes in from here on is newer and stays
    const int restore = gSteadyPct >= 5 ? gSteadyPct : 55;
    gLastPct = restore;
    gPendingDropPct = 0;
    gPendingDropAbs = 0ULL;
    IOLockUnlock(gLock);
    opd2515_dpu_set_restore_backlight_pct(restore);
}

extern "C" void opd2515_backlight_request_lock_fade(void) {
    if (!gLock || !gScreenCall) return;
    const uint64_t now = mach_absolute_time();
    IOLockLock(gLock);
    bool enterWork = false;
    maybePromotePendingDropLocked(now);
    if (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) == 0u && gPendingOff != 1) {
        scheduleScreenStateLocked(1);
        enterWork = true;
    }
    IOLockUnlock(gLock);
    if (enterWork) thread_call_enter(gScreenCall);
}

extern "C" void opd2515_backlight_set_screen_off(int off) {
    if (!gLock) return;
    const uint64_t now = mach_absolute_time();
    IOLockLock(gLock);
    if (off) gBlankDeferred = false; // A wake keeps it: the blank may have come in while the panel was coming up.
    // A blank by the driver (cover, fallback) supersedes a queued wake. Not when this is SpringBoard's own blank: a wake
    // queued by now is newer. For a wake the stale opposite request is dropped at its start, in prepare_wake_pct.
    if (off && gPendingOff == 0 && !gOwnOff) {
        gPendingOff = -1;
    }
    int targetPct = 0;
    if (off) {
        maybePromotePendingDropLocked(now);
        uint64_t grace = 0;
        nanoseconds_to_absolutetime(250000000ULL, &grace);
        // The grace time is for a blank the driver did on its own (cover, fallback), while brightness values of the lit
        // screen may still arrive. After SpringBoard's own 0 the next non-zero value is a real wake and must not be dropped.
        gManualOffUntil = __atomic_load_n(&gUiLit, __ATOMIC_ACQUIRE) ? now + grace : 0ULL;
        gWakeIgnoreDimUntil = 0ULL;
    } else {
        gManualOffUntil = 0ULL;
        const int restore = gSteadyPct >= 5 ? gSteadyPct : 55;
        gLastPct = restore;
        gPendingDropPct = 0;
        gPendingDropAbs = 0ULL;
        uint64_t ignore = 0;
        nanoseconds_to_absolutetime(kWakeIgnoreDimNs, &ignore);
        gWakeIgnoreDimUntil = now + ignore;
        targetPct = restore;
    }
    __atomic_store_n(&native_legacy_panel_off, off ? 1u : 0u, __ATOMIC_RELEASE);
    opd2515_dpu_set_backlight(targetPct);
    if (gService) publish(gService, targetPct);
    IOLockUnlock(gLock);
}

extern "C" uint32_t opd2515_backlight27_requests(void) {
    return __atomic_load_n(&gRequests, __ATOMIC_RELAXED);
}

extern "C" int opd2515_backlight27_is_active(void) {
    return __atomic_load_n(&gService, __ATOMIC_ACQUIRE) != nullptr ? 1 : 0;
}

extern "C" int opd2515_backlight27_ui_lit(void) {
    return __atomic_load_n(&gUiLit, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" void opd2515_backlight27_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("backlight", &enabled, sizeof(enabled)) || !enabled || gLock) return;
    gLock = IOLockAlloc();
    if (!gLock) return;
    if (!gScreenCall) gScreenCall = thread_call_allocate(screenTransitionWork, nullptr);
    if (!gBlankRecheckCall) gBlankRecheckCall = thread_call_allocate(blankRecheckWork, nullptr);
    const int cur = opd2515_dpu_get_backlight_pct();
    gLastPct = cur > 0 ? cur : 55;
    gSteadyPct = gLastPct > 15 ? gLastPct : 55;
    IOService *provider = IOService::getPlatform();
    const OSSymbol *name = OSSymbol::withCStringNoCopy("AppleARMBacklight");
    const OSMetaClass *base = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name && !base) {
        const kern_return_t kr = OSKextLoadKextWithIdentifier("com.apple.driver.AppleARMPlatform");
        base = OSMetaClass::getMetaClassWithName(name);
        IOLog("OPD2515: AppleARMPlatform load=%#x AppleARMBacklight=%s\n", kr, base ? "found" : "MISSING");
    }
    OSSafeReleaseNULL(name);
    if (!base || !provider) {
        IOLog("OPD2515: AppleARMBacklight unavailable, retaining button control only\n");
        return;
    }
    auto *bl = new Opd2515Backlight27;
    bool attached = false, started = false;
    if (bl && bl->init() && (attached = bl->attach(provider)) &&
        (started = bl->start(provider)) && bl->configure(base)) {
        __atomic_store_n(&gService, static_cast<IOService *>(bl), __ATOMIC_RELEASE); // Boot lifetime, like the built-in panel.
        bl->registerService();
        IOLog("OPD2515: Backlight27 registered (pct=%d)\n", gLastPct);
        return;
    }
    if (started) bl->stop(provider);
    if (attached) bl->detach(provider);
    OSSafeReleaseNULL(bl);
}
