// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): iPadOS 27 Input Bridge.
//
// Bridges:
//   1. Goodix GT9966 20 MHz SPI HBP multi-touch (Opd2515TouchProbe.cpp) + OPPO Pencil 3
//      -> iPadOS 27 NativeHidInput (10-finger normalized 0..32767 + SpringBoard edge gestures)
//   2. Read-Only SPMI PMIC Arbiter v8.0 hardware buttons (Power, VolUp, VolDown)
//      -> iPadOS 27 NativeHidInput Consumer Report 2 (bit1=Power, bit2=VolUp, bit3=VolDown)
//
// Hardware facts verified on live OPD2515 (SM8845P):
//   - SPMI Arbiter v8.0: core=0x0c400000, chnl_map=0x0c403000, chnl_owner=0x0c42a000, obsrvr=0x0c4c0000
//   - Power Key  : PMK8550 SID 0 pon_hlos@1300 (PPID 0x013), INT_RT_STS(0x10) bit 7 (active HIGH)
//   - Volume Up  : PMK8550 SID 0 pon_hlos@1300 (PPID 0x013), INT_RT_STS(0x10) bit 6 (active HIGH)
//   - Volume Down: PM8550  SID 1 pinctrl@8800 gpio6 (PPID 0x18d), INT_RT_STS(0x10) bit 0 (active LOW)

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <stdint.h>
#include <string.h>
#include "Opd2515MotionHid.h"

extern "C" {
// From NativeHidInput.cpp (iPadOS 27 HID digitizer + consumer button provider)
volatile uint32_t native_touch_seq = 0;
volatile uint32_t native_touch_count = 0;
volatile uint32_t native_touch_hid_reports = 0;
volatile int native_touch_xs[12] = {};
volatile int native_touch_ys[12] = {};
volatile int native_touch_ids[12] = {};

// From Opd2515TouchProbe.cpp (Goodix GT9966 HBP)
extern volatile uint32_t opd2515_touch_seq;
extern volatile uint32_t opd2515_touch_count;
extern volatile int32_t  opd2515_touch_x[10];
extern volatile int32_t  opd2515_touch_y[10];
extern volatile int32_t  opd2515_touch_id[10];
extern volatile uint32_t opd2515_touch_cancel_mask;
extern volatile uint32_t opd2515_touch_max_x;
extern volatile uint32_t opd2515_touch_max_y;
void opd2515_touch_set_sink(void (*sink)(void *), void *ctx);
void opd2515_touch_set_sleep(int sleep);
void opd2515_touch_probe(void);
void native_hid_input_probe(void);
void opd2515_backlight_set_screen_off(int off);
void opd2515_backlight_prepare_wake_pct(void);
void opd2515_backlight_request_lock_fade(void);
int  opd2515_backlight27_is_active(void);
int  opd2515_backlight27_ui_lit(void);
bool opd2515_dpu_panel_transition(bool sleepIn, uint64_t epoch);
void opd2515_sensors_set_sleep(int sleep);
void opd2515_penchg_set_screen_on(int on);
void opd2515_flash_set_screen_off(int off);
void opd2515_camera_set_screen_off(int off);
void opd2515_dp_set_screen_off(int off);
void opd2515_audio_sleep_async(int sleeping);
int  opd2515_gpu_park(int on, uint32_t ms);
void opd2515_battery_wake_if_slow(void);
int  opd2515_sleep_screen_later(void);
int  opd2515_lpm_is_sleeping(void);
void opd2515_pmic_irq_init(uint32_t volDownMap, void (*keyWakeCb)(void));
int  opd2515_pmic_keys_armed(void);
volatile uint32_t native_legacy_panel_off = 0;
int  opd2515_buttons_is_screen_off(void);
uint64_t opd2515_buttons_screen_off_ms(void);
void opd2515_buttons_wake_by_touch(void);
int  opd2515_buttons_is_sleep_paced(void);
void opd2515_buttons_set_screen_off(int off, const char *reason);
void opd2515_buttons_screen_off_for_sleep(void);
void opd2515_buttons_sleep_begin(void);
int  opd2515_buttons_sleep_poll(void);
int  opd2515_buttons_sleep_pending(void);
void opd2515_buttons_wake_by_power(void);
int  opd2515_buttons_screen_wait(uint32_t seen, uint32_t timeoutMs, uint32_t *now);
void opd2515_buttons_set_display_rotation(uint32_t rot, int dynamicVol);
uint32_t opd2515_sensors_get_motion(int32_t outAccelMmS2[3], int32_t outGyroMradS[3],
                                    uint32_t outSamples[2], int32_t *outOrient);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
volatile uint64_t opd2515_ui_touch_abs, opd2515_ui_hid_abs;
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

namespace {

void (*volatile gNativeTouchSink)(void *) = nullptr;
void *volatile gNativeTouchCtx = nullptr;

int (*volatile gNativeButtonsSink)(void *, uint32_t) = nullptr;
void *volatile gNativeButtonsCtx = nullptr;
volatile uint32_t gButtonsInFlight = 0u;
volatile uint32_t gSynthPowerPulseReq = 0u;

volatile uint32_t gAccelGeneration = 0u;
int (*volatile gNativeAccelSink)(void *, int16_t, int16_t, int16_t, int32_t) = nullptr;
void *volatile gNativeAccelCtx = nullptr;
volatile uint32_t gAccelInFlight = 0u;
// motion-test-29: the sinks of the three motion devices, by opd2515_motion::Kind. None registered: the single v2 device.
void (*volatile gNativeMotionSink[opd2515_motion::kKinds])(void *, int16_t, int16_t, int16_t, int32_t) = {};
OSObject *gNativeMotionCtx[opd2515_motion::kKinds] = {};
IOLock *gNativeMotionLock = nullptr; // Boot lifetime, allocated only on the split path.

volatile uint32_t gStylusActive = 0;
volatile uint32_t gPenClickMode = 0;
volatile uint32_t gPenPalmMode = 1;
volatile uint32_t gBridgeStarted = 0;

IOLock *gScreenLock = nullptr;
IOLock *gScreenEventLock = nullptr;
volatile uint32_t gScreenSeq = 0;
volatile uint32_t gWakeInProgress = 0; // the panel is being switched on, native_legacy_panel_off still says off
volatile uint64_t gScreenEpoch = 0;
volatile uint64_t gScreenOffSinceAbs = 0;
volatile uint32_t gSwapVol = 0;
volatile uint32_t gDynamicVol = 1;
volatile uint32_t gDisplayRot = 0;

// Platform sleep & PMIC key-IRQ wake state (Opd2515Sleep.cpp + Opd2515PmicIrq.cpp)
volatile int32_t  gPonApid = -1;
volatile uint8_t *gObsVa = nullptr;
volatile uint32_t gWakeByPower = 0;
volatile uint32_t gKeySeq = 0;
volatile uint32_t gKeyDone = 0;
volatile uint32_t gTouchWakeBusy = 0;
thread_call_t     gAsyncWakeCall = nullptr;
thread_call_t     gLockFallbackCall = nullptr;
thread_call_t     gAudioSleepDelayCall = nullptr;
// lock-fallback=1 restores the kernel-side blank 650 ms after a tap. Off by default: it turns the panel
// off behind SpringBoard's back, and every later tap then toggles the two in opposite directions.
uint32_t          gLockFallbackEnabled = 0u;
// Holding Power alone opens the power-off slider. The board runs as an iPad without a Home button, where iPadOS gives
// that hold to Siri and wants Power + a volume key for the slider, so the driver reports both once the hold is long enough.
// SpringBoard only accepts the pair when both keys go down together: Power is therefore held back until it is known
// whether this is a tap (reported on release, as a pulse) or a hold. pwr-hold=<ms>, 0 = report Power as it comes.
uint32_t          gPwrHoldMs = 600u;
volatile uint32_t gPowerPressSeq = 0u;  // physical Power presses seen by the button thread
volatile uint64_t gLockFallbackEpoch = 0ULL;
volatile uint32_t gLockFallbackGen = 0u;
volatile uint64_t gAudioSleepEpoch = 0ULL;
volatile uint64_t gLockFallbackReleaseAbs = 0ULL;
bool              gSleepSeenReleased = false;
uint32_t          gSleepReadErrs = 0;

void asyncWakeWork(thread_call_param_t, thread_call_param_t);
void lockFallbackWork(thread_call_param_t, thread_call_param_t);
void audioSleepDelayWork(thread_call_param_t, thread_call_param_t);

void notifyScreenChanged() {
    if (!gScreenEventLock) return;
    IOLockLock(gScreenEventLock);
    gScreenSeq = gScreenSeq + 1u;
    IOLockWakeup(gScreenEventLock, const_cast<uint32_t *>(&gScreenSeq), false);
    IOLockUnlock(gScreenEventLock);
}

void keyIrqWakeCb(void) {
    __atomic_add_fetch(&gKeySeq, 1u, __ATOMIC_ACQ_REL);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gKeySeq)));
}

int applyScreenOffStateChecked(bool wantOff, const char *reason) {
    if (!gScreenLock) {
        opd2515_backlight_set_screen_off(wantOff ? 1 : 0);
        return 1;
    }
    IOLockLock(gScreenLock);
    const bool wasOff = (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) != 0u);
    if (wantOff == wasOff) {
        IOLockUnlock(gScreenLock);
        return 0;
    }
    if (!wantOff && opd2515_sleep_screen_later() != 0) {
        IOLockUnlock(gScreenLock);
        return -1;
    }
    const uint64_t epoch = __atomic_add_fetch(&gScreenEpoch, 1ull, __ATOMIC_RELEASE);
    const char *src = reason ? reason : "btn";
    if (wantOff) {
        __atomic_add_fetch(&gLockFallbackGen, 1u, __ATOMIC_ACQ_REL);
        if (gLockFallbackCall) (void)thread_call_cancel(gLockFallbackCall);
        __atomic_store_n(&gScreenOffSinceAbs, mach_absolute_time(), __ATOMIC_RELEASE);
        opd2515_backlight_set_screen_off(1);
        opd2515_touch_set_sleep(1);
        (void)opd2515_dpu_panel_transition(true, epoch);
        opd2515_sensors_set_sleep(1);
        opd2515_penchg_set_screen_on(0);
        opd2515_flash_set_screen_off(1);
        opd2515_camera_set_screen_off(1);
        opd2515_dp_set_screen_off(1);
        // Delay audio/amp sleep by 600 ms so the screen-lock sound (lock.caf) finishes playing crisply.
        if (gAudioSleepDelayCall) {
            __atomic_store_n(&gAudioSleepEpoch, epoch, __ATOMIC_RELEASE);
            uint64_t deadline = 0;
            clock_interval_to_deadline(600u, NSEC_PER_MSEC, &deadline);
            (void)thread_call_enter_delayed(gAudioSleepDelayCall, deadline);
        } else {
            opd2515_audio_sleep_async(1);
        }
        notifyScreenChanged();
        sm8845_usbcon_printf("[btn27:%s] SCREEN OFF (epoch=%llu)\r\n", src, static_cast<unsigned long long>(epoch));
        IOLockUnlock(gScreenLock);
        return 1;
    }
    __atomic_add_fetch(&gLockFallbackGen, 1u, __ATOMIC_ACQ_REL);
    if (gLockFallbackCall) (void)thread_call_cancel(gLockFallbackCall);
    if (gAudioSleepDelayCall) (void)thread_call_cancel(gAudioSleepDelayCall);
    opd2515_audio_sleep_async(0);
    __atomic_store_n(&gWakeInProgress, 1u, __ATOMIC_RELEASE);
    opd2515_backlight_prepare_wake_pct();
    bool panelOk = opd2515_dpu_panel_transition(false, epoch);
    if (!panelOk) {
        IOSleep(30);
        panelOk = opd2515_dpu_panel_transition(false, epoch);
    }
    if (!panelOk) {
        opd2515_audio_sleep_async(1);
        __atomic_store_n(&gWakeInProgress, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[btn27:%s] SCREEN ON failed (epoch=%llu)\r\n", src, static_cast<unsigned long long>(epoch));
        IOLockUnlock(gScreenLock);
        return -1;
    }
    opd2515_backlight_set_screen_off(0);
    __atomic_store_n(&gWakeInProgress, 0u, __ATOMIC_RELEASE);
    opd2515_battery_wake_if_slow();
    opd2515_touch_set_sleep(0);
    opd2515_sensors_set_sleep(0);
    opd2515_penchg_set_screen_on(1);
    opd2515_flash_set_screen_off(0);
    opd2515_dp_set_screen_off(0);
    notifyScreenChanged();
    sm8845_usbcon_printf("[btn27:%s] SCREEN ON (epoch=%llu)\r\n", src, static_cast<unsigned long long>(epoch));
    IOLockUnlock(gScreenLock);
    return 1;
}

void applyScreenOffState(bool wantOff, const char *reason) {
    (void)applyScreenOffStateChecked(wantOff, reason);
}

void asyncWakeWork(thread_call_param_t, thread_call_param_t) {
    applyScreenOffState(false, "pwr-wake");
}

void lockFallbackWork(thread_call_param_t /*param0*/, thread_call_param_t param1) {
    const uint32_t expectedGen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param1));
    const uint64_t expectedEpoch = __atomic_load_n(&gLockFallbackEpoch, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&gLockFallbackGen, __ATOMIC_ACQUIRE) != expectedGen) return;
    if (opd2515_buttons_is_screen_off() != 0) return;
    if (__atomic_load_n(&gScreenEpoch, __ATOMIC_ACQUIRE) != expectedEpoch) return;
    sm8845_usbcon_printf("[btn27] lock fallback triggered (epoch=%llu gen=%u)\r\n",
                         static_cast<unsigned long long>(expectedEpoch), expectedGen);
    opd2515_backlight_request_lock_fade();
}

void audioSleepDelayWork(thread_call_param_t, thread_call_param_t) {
    if (!gScreenLock) return;
    IOLockLock(gScreenLock);
    const bool stillOff = (opd2515_buttons_is_screen_off() != 0);
    const uint64_t curEpoch = __atomic_load_n(&gScreenEpoch, __ATOMIC_ACQUIRE);
    const uint64_t schedEpoch = __atomic_load_n(&gAudioSleepEpoch, __ATOMIC_ACQUIRE);
    if (stillOff && curEpoch == schedEpoch) {
        opd2515_audio_sleep_async(1);
    }
    IOLockUnlock(gScreenLock);
}

inline int normCoord(int32_t px, uint32_t maxDim) {
    if (maxDim <= 1u) return 0;
    if (px < 0) px = 0;
    const int32_t hi = static_cast<int32_t>(maxDim - 1u);
    if (px > hi) px = hi;
    return static_cast<int>((static_cast<int64_t>(px) * 32767LL) / hi);
}

void publishTouchFrame(uint32_t n, const int *xs, const int *ys, const int *ids) {
    if (n > 10u) n = 10u;
    const uint32_t seq = native_touch_seq;
    native_touch_seq = seq + 1u;
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&opd2515_ui_touch_abs, mach_absolute_time(), __ATOMIC_RELEASE);
    native_touch_count = n;
    for (uint32_t i = 0; i < n; ++i) {
        native_touch_xs[i] = xs[i];
        native_touch_ys[i] = ys[i];
        native_touch_ids[i] = ids[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");
    native_touch_seq = seq + 2u;
    if (void (*sink)(void *) = __atomic_load_n(&gNativeTouchSink, __ATOMIC_ACQUIRE)) {
        sink(gNativeTouchCtx);
    }
}

void onGoodixTouchFrame(void *) {
    if (__atomic_load_n(&gStylusActive, __ATOMIC_ACQUIRE) != 0u) {
        return; // Stylus tip has priority while down
    }
    int xs[10], ys[10], ids[10];
    uint32_t count = 0;
    uint32_t cancelMask = 0;
    const uint32_t maxX = opd2515_touch_max_x ? opd2515_touch_max_x : 1680u;
    const uint32_t maxY = opd2515_touch_max_y ? opd2515_touch_max_y : 2520u;

    for (unsigned tries = 0; tries < 4u; ++tries) {
        const uint32_t s1 = opd2515_touch_seq;
        if (s1 & 1u) continue;
        __asm__ volatile("dmb ish" ::: "memory");
        uint32_t n = opd2515_touch_count;
        if (n > 10u) n = 10u;
        cancelMask = opd2515_touch_cancel_mask;
        uint32_t out = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const int32_t id = opd2515_touch_id[i];
            if (id >= 0 && id < 32 && (cancelMask & (1u << id)) != 0u) continue;
            ids[out] = static_cast<int>((id & 0xff) + 1);
            xs[out] = normCoord(opd2515_touch_x[i], maxX);
            ys[out] = normCoord(opd2515_touch_y[i], maxY);
            ++out;
        }
        __asm__ volatile("dmb ish" ::: "memory");
        if (opd2515_touch_seq == s1) {
            count = out;
            publishTouchFrame(count, xs, ys, ids);
            return;
        }
    }
}

// ---- Read-only SPMI PMIC Arbiter v8.0 hardware button poller ----
constexpr uint64_t kSpmiCorePhys   = 0x0c400000ULL;
constexpr uint64_t kSpmiMapPhys    = 0x0c403000ULL;
constexpr uint64_t kSpmiOwnerPhys  = 0x0c42a000ULL;
constexpr uint64_t kSpmiObsPhys    = 0x0c4c0000ULL;
constexpr uint32_t kPonPpid        = 0x013u; // SID 0 PMK8550 pon_hlos@1300
constexpr uint32_t kVolDownPpid    = 0x18du; // SID 1 PM8550 pinctrl@8800 gpio6
constexpr uint32_t kObsStrideV8    = 0x20u;
constexpr uint8_t  kRegIntRtSts    = 0x10u;
constexpr uint8_t  kBitPower       = 1u << 7;
constexpr uint8_t  kBitResin       = 1u << 6;
constexpr uint8_t  kBitGpio        = 1u << 0;

__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    uint32_t v = 0;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

bool spmiObsRead8(volatile uint8_t *obs, uint32_t apid, uint8_t reg, uint8_t &out) {
    const uint64_t base = static_cast<uint64_t>(apid) * kObsStrideV8;
    const uint32_t cmd = (1u << 27) | (static_cast<uint32_t>(reg) << 4); // OP_EXT_READL, 1 byte
    mmioWr32(obs, base + 0x00u, cmd);
    for (unsigned i = 0; i < 1000u; ++i) {
        const uint32_t st = mmioRd32(obs, base + 0x08u);
        if (st & 1u) {
            if (st & 0x0eu) return false;
            out = static_cast<uint8_t>(mmioRd32(obs, base + 0x18u) & 0xffu);
            return true;
        }
        IODelay(5);
    }
    return false;
}

void spmiButtonPollThread(void *, wait_result_t) {
    IODeviceMemory *mCore = IODeviceMemory::withRange(kSpmiCorePhys, 0x3000ULL);
    IODeviceMemory *mMap  = IODeviceMemory::withRange(kSpmiMapPhys,  0x8000ULL);
    IODeviceMemory *mOwner = IODeviceMemory::withRange(kSpmiOwnerPhys, 0x8000ULL);
    IOMemoryMap *ownerMap = mOwner ? mOwner->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(mOwner);
    IODeviceMemory *mObs  = IODeviceMemory::withRange(kSpmiObsPhys,  0x40000ULL);
    IOMemoryMap *coreMap = mCore ? mCore->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    IOMemoryMap *mapMap  = mMap  ? mMap->map(kIOMapAnywhere | kIOMapInhibitCache)  : nullptr;
    IOMemoryMap *obsMap  = mObs  ? mObs->map(kIOMapAnywhere | kIOMapInhibitCache)  : nullptr;
    OSSafeReleaseNULL(mCore);
    OSSafeReleaseNULL(mMap);
    OSSafeReleaseNULL(mObs);
    if (!coreMap || !mapMap || !obsMap || !ownerMap) {
        OSSafeReleaseNULL(ownerMap);
        OSSafeReleaseNULL(coreMap); OSSafeReleaseNULL(mapMap); OSSafeReleaseNULL(obsMap);
        return;
    }

    auto *owner = reinterpret_cast<volatile uint8_t *>(ownerMap->getVirtualAddress());
    auto *core = reinterpret_cast<volatile uint8_t *>(coreMap->getVirtualAddress());
    auto *cmap = reinterpret_cast<volatile uint8_t *>(mapMap->getVirtualAddress());
    auto *obs  = reinterpret_cast<volatile uint8_t *>(obsMap->getVirtualAddress());
    const uint32_t ver = mmioRd32(core, 0x00u);
    const uint32_t feat = mmioRd32(core, 0x04u);
    const bool v8 = ((ver >> 28) & 0xfu) >= 8u;
    uint32_t maxApids = v8 ? (feat & 0x1fffu) : (feat & 0x7ffu);
    if (maxApids == 0u || maxApids > 4096u) maxApids = 2048u;
    int ponApid = -1, volDnApid = -1;
    int ponScore = -1, volScore = -1;
    uint32_t volDnMap = 0;
    for (uint32_t apid = 0; apid < maxApids; ++apid) {
        const uint32_t entry = mmioRd32(cmap, static_cast<uint64_t>(apid) * 4u);
        if (entry == 0u || entry == 0xffffffffu) continue;
        const uint32_t ppid = v8 ? (entry & 0xfffu) : ((entry >> 8) & 0xfffu);
        if (ppid != kPonPpid && ppid != kVolDownPpid) continue;
        const uint32_t ee = mmioRd32(owner, apid * 4u) & 7u;
        const bool irqOwn = v8 ? (entry >> 31) != 0 : (entry & (1u << 24)) != 0;
        const int score = (ee == 0u ? 2 : 0) + (irqOwn ? 1 : 0);
        if (ppid == kPonPpid) {
            if (ponApid >= 0) {
                IOLog("OPD2515-BTN: duplicate PON APID %u score=%d (best %d score=%d)\n",
                      apid, score, ponApid, ponScore);
            }
            if (score > ponScore) {
                ponApid = static_cast<int>(apid);
                ponScore = score;
            }
        } else {
            if (volDnApid >= 0) {
                IOLog("OPD2515-BTN: duplicate VOL APID %u score=%d (best %d score=%d)\n",
                      apid, score, volDnApid, volScore);
            }
            if (score > volScore) {
                volDnApid = static_cast<int>(apid);
                volScore = score;
                volDnMap = entry;
            }
        }
    }
    ownerMap->release();
    coreMap->release();
    mapMap->release();
    IOLog("OPD2515-BTN: SPMI ver=0x%08x v8=%u maxApids=%u ponApid=%d volDnApid=%d\n",
          ver, v8 ? 1u : 0u, maxApids, ponApid, volDnApid);
    if (ponApid < 0 && volDnApid < 0) {
        obsMap->release();
        return;
    }
    gObsVa = obs;
    __atomic_store_n(&gPonApid, ponApid, __ATOMIC_RELEASE);
    if (ponApid >= 0) {
        opd2515_pmic_irq_init(volDnApid >= 0 ? volDnMap : 0u, keyIrqWakeCb);
    }

    uint32_t prevRawMask = 0;
    uint32_t stableRawMask = 0;
    uint32_t debounceCand[4] = {};
    uint32_t debounceCnt[4] = {};
    uint32_t latchedSwapVol = 0;
    uint32_t prevMask = 0;
    uint32_t prevSentMask = 0;
    uint64_t synthHoldUntil = 0;
    uint64_t synthHoldTicks = 0;
    nanoseconds_to_absolutetime(50000000ULL, &synthHoldTicks);
    bool synthAwaitAck = false;
    uint32_t sendTargetMask = 0;
    uint32_t sendRetryCnt = 0;
    uint32_t sendErrLogCnt = 0;
    uint64_t sendBackoffUntil = 0;
    uint64_t sendBackoffTicks = 0;
    nanoseconds_to_absolutetime(250000000ULL, &sendBackoffTicks);
    uint32_t pwrLogCount = 0;
    uint64_t pressedAt = 0;
    uint64_t minPowerHoldUntil = 0;
    uint64_t minPowerHoldTicks = 0;
    nanoseconds_to_absolutetime(45000000ULL, &minPowerHoldTicks);
    bool longPress = false;
    bool hadChord = false;
    bool suppressReleaseToggle = false;
    bool pwrDeferred = false;      // Power is down but not reported yet
    bool pwrChord = false;         // Power + VolUp is being reported for a hold
    uint64_t chordUntil = 0;
    uint64_t tapPulseTicks = 0, chordMinTicks = 0, pwrHoldTicks = 0;
    nanoseconds_to_absolutetime(150000000ULL, &tapPulseTicks);
    nanoseconds_to_absolutetime(1700000000ULL, &chordMinTicks);
    nanoseconds_to_absolutetime(static_cast<uint64_t>(gPwrHoldMs) * 1000000ULL, &pwrHoldTicks);
    for (;;) {
        const uint32_t keySeq = __atomic_load_n(&gKeySeq, __ATOMIC_ACQUIRE);
        // Failed observer reads are not button releases; track physical mask separately from swapped mask.
        uint32_t rawMask = prevRawMask;
        uint8_t sts = 0;
        bool ponOk = ponApid < 0;
        bool volOk = volDnApid < 0;
        if (ponApid >= 0 && spmiObsRead8(obs, static_cast<uint32_t>(ponApid), kRegIntRtSts, sts)) {
            rawMask &= ~6u;
            if (sts & kBitPower) rawMask |= (1u << 1); // Consumer Power
            if (sts & kBitResin) rawMask |= (1u << 2); // Consumer Volume Increment
            ponOk = true;
        }
        if (volDnApid >= 0 && spmiObsRead8(obs, static_cast<uint32_t>(volDnApid), kRegIntRtSts, sts)) {
            rawMask &= ~8u;
            if ((sts & kBitGpio) == 0u) rawMask |= (1u << 3); // Active LOW -> Consumer Volume Decrement
            volOk = true;
        }
        prevRawMask = rawMask;
        bool pendingChange = false;
        auto debounceBit = [&](uint32_t bit, bool sampleOk) {
            if (!sampleOk) return;
            const uint32_t sample = (rawMask >> bit) & 1u;
            if (sample == debounceCand[bit]) {
                if (debounceCnt[bit] < 2u) ++debounceCnt[bit];
            } else {
                debounceCand[bit] = sample;
                debounceCnt[bit] = 1u;
            }
            if (debounceCnt[bit] >= 2u) {
                if (sample) stableRawMask |= (1u << bit);
                else stableRawMask &= ~(1u << bit);
            } else if (sample != ((stableRawMask >> bit) & 1u)) {
                pendingChange = true;
            }
        };
        debounceBit(1u, ponOk);
        debounceBit(2u, ponOk);
        debounceBit(3u, volOk);
        if ((stableRawMask & 0xcu) == 0u) {
            latchedSwapVol = __atomic_load_n(&gSwapVol, __ATOMIC_ACQUIRE);
        }
        uint32_t mask = stableRawMask;
        if (latchedSwapVol != 0u) {
            const uint32_t vu = (mask >> 2) & 1u;
            const uint32_t vd = (mask >> 3) & 1u;
            mask = (mask & ~0xcu) | (vd << 2) | (vu << 3);
        }
        if (__atomic_exchange_n(&gWakeByPower, 0u, __ATOMIC_ACQ_REL) != 0u) {
            suppressReleaseToggle = (mask & 2u) != 0u;
            if (gAsyncWakeCall) thread_call_enter(gAsyncWakeCall);
            else applyScreenOffState(false, "wake");
        }
        const uint64_t now = mach_absolute_time();
        if ((mask & 2u) && !(prevMask & 2u)) {
            __atomic_add_fetch(&gPowerPressSeq, 1u, __ATOMIC_ACQ_REL);
            // Invalidate any pending lock fallback from a previous Power tap.
            __atomic_add_fetch(&gLockFallbackGen, 1u, __ATOMIC_ACQ_REL);
            if (gLockFallbackCall) (void)thread_call_cancel(gLockFallbackCall);
            // If a second physical press arrives while the 45 ms artificial hold is still
            // asserted, emit an observable release edge first so SpringBoard sees two taps.
            if (prevSentMask & 2u) {
                const uint32_t relMask = prevSentMask & ~(pwrChord ? 6u : 2u);
                __atomic_store_n(&opd2515_ui_hid_abs, now, __ATOMIC_RELEASE);
                __atomic_add_fetch(&gButtonsInFlight, 1u, __ATOMIC_ACQ_REL);
                if (int (*sink)(void *, uint32_t) = __atomic_load_n(&gNativeButtonsSink, __ATOMIC_ACQUIRE)) {
                    if (sink(gNativeButtonsCtx, relMask) == 0) {
                        prevSentMask = relMask;
                    }
                }
                __atomic_sub_fetch(&gButtonsInFlight, 1u, __ATOMIC_ACQ_REL);
                IOSleep(10u);
            }
            pressedAt = now;
            pwrChord = false;
            synthAwaitAck = false;
            synthHoldUntil = 0;
            minPowerHoldUntil = now + minPowerHoldTicks;
            longPress = false;
            hadChord = (mask & 0xcu) != 0u;
            const int curOff = opd2515_buttons_is_screen_off();
            if (pwrLogCount < 20u) {
                ++pwrLogCount;
                sm8845_usbcon_printf("[btn27] pwr PRESS off=%d mask=0x%x\r\n", curOff, mask);
            }
            // If panel is currently asleep/off, wake DPU + touch + backlight asynchronously
            // so the button thread never blocks for ~260 ms and SpringBoard gets the event immediately.
            if (curOff != 0) {
                suppressReleaseToggle = true;
                if (gAsyncWakeCall) thread_call_enter(gAsyncWakeCall);
                else applyScreenOffState(false, "pwr-wake");
            } else if (gPwrHoldMs != 0u && !hadChord && opd2515_backlight27_is_active() && opd2515_backlight27_ui_lit()) {
                // Only with the screen in use: a press that wakes the tablet is reported at once, as before.
                pwrDeferred = true;
                minPowerHoldUntil = 0;
            }
        }
        if (pwrDeferred) {
            if (mask & 0xcu) {
                pwrDeferred = false;            // a real pair (screenshot, slider): both keys go out together, unchanged
            } else if (!(mask & 2u)) {
                pwrDeferred = false;            // a tap; dropped if SpringBoard locked by itself in the meantime
                if (opd2515_buttons_is_screen_off() == 0 && opd2515_backlight27_ui_lit()) minPowerHoldUntil = now + tapPulseTicks;
            } else if (now - pressedAt >= pwrHoldTicks) {
                pwrDeferred = false;
                pwrChord = true;
                chordUntil = now + chordMinTicks;
                if (pwrLogCount < 20u) {
                    ++pwrLogCount;
                    sm8845_usbcon_printf("[btn27] pwr HOLD -> power-off slider\r\n");
                }
            }
        }
        if (prevMask & 2u) {
            if (mask & 0xcu) hadChord = true;
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(now - pressedAt, &ns);
            if (ns >= 600000000ULL) longPress = true;
            if (!(mask & 2u)) {
                if (pwrLogCount < 20u) {
                    ++pwrLogCount;
                    sm8845_usbcon_printf("[btn27] pwr RELEASE dur=%llums long=%u chord=%u supp=%u off=%d\r\n",
                                         static_cast<unsigned long long>(ns / 1000000ULL),
                                         longPress ? 1u : 0u, hadChord ? 1u : 0u,
                                         suppressReleaseToggle ? 1u : 0u,
                                         opd2515_buttons_is_screen_off());
                }
                if (suppressReleaseToggle) {
                    suppressReleaseToggle = false;
                } else if (!longPress && !hadChord) {
                    if (!opd2515_backlight27_is_active()) {
                        applyScreenOffState(opd2515_buttons_is_screen_off() == 0, "btn");
                    } else if (gLockFallbackEnabled != 0u && opd2515_buttons_is_screen_off() == 0 && gLockFallbackCall) {
                        // SpringBoard usually locks via CoreBrightness in 80-250 ms.
                        // If it drops a quick press, trigger the fade cleanly after 650 ms.
                        const uint32_t gen = __atomic_add_fetch(&gLockFallbackGen, 1u, __ATOMIC_ACQ_REL);
                        __atomic_store_n(&gLockFallbackEpoch, __atomic_load_n(&gScreenEpoch, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
                        __atomic_store_n(&gLockFallbackReleaseAbs, now, __ATOMIC_RELEASE);
                        uint64_t deadline = 0;
                        clock_interval_to_deadline(650u, NSEC_PER_MSEC, &deadline);
                        (void)thread_call_enter_delayed_with_leeway(
                            gLockFallbackCall,
                            reinterpret_cast<thread_call_param_t>(static_cast<uintptr_t>(gen)),
                            deadline, 0ULL, 0u);
                    }
                }
            }
        }
        prevMask = mask;
        if (__atomic_exchange_n(&gSynthPowerPulseReq, 0u, __ATOMIC_ACQ_REL) != 0u) {
            // With the real key down its own press wakes SpringBoard; a pulse on top would wait for its edge forever.
            if (!(prevSentMask & 2u) && !(mask & 2u)) {
                synthAwaitAck = true;
                synthHoldUntil = 0;
            }
        }
        // Guarantee a minimum 45 ms HID Consumer Power pulse so SpringBoard never drops quick taps.
        uint32_t sentMask = mask;
        if (now < minPowerHoldUntil) {
            sentMask |= (1u << 1);
        }
        if (synthAwaitAck || (synthHoldUntil != 0 && now < synthHoldUntil)) {
            sentMask |= (1u << 1); // OR power without stomping volume bits
        }
        if (pwrDeferred) sentMask &= ~2u;
        if (pwrChord) {
            if ((mask & 2u) || now < chordUntil) sentMask |= 6u;
            else pwrChord = false;
        }
        // Forward both edges unchanged, including a shutdown hold and volume chords.
        // Only update prevSentMask on confirmed delivery; after 5 rapid retries, back off
        // to 250 ms intervals so a failed release never leaves a button stuck pressed.
        if (sentMask != prevSentMask) {
            if (sentMask != sendTargetMask) {
                sendTargetMask = sentMask;
                sendRetryCnt = 0u;
                sendBackoffUntil = 0ULL;
            }
            if (now >= sendBackoffUntil) {
                __atomic_add_fetch(&gButtonsInFlight, 1u, __ATOMIC_ACQ_REL);
                if (int (*sink)(void *, uint32_t) = __atomic_load_n(&gNativeButtonsSink, __ATOMIC_ACQUIRE)) {
                    __atomic_store_n(&opd2515_ui_hid_abs, now, __ATOMIC_RELEASE);
                    const int rc = sink(gNativeButtonsCtx, sentMask);
                    if (rc == 0) {
                        prevSentMask = sentMask;
                        sendRetryCnt = 0u;
                        sendBackoffUntil = 0ULL;
                        if (synthAwaitAck && (sentMask & 2u)) {
                            synthAwaitAck = false;
                            synthHoldUntil = now + synthHoldTicks;
                            pressedAt = now;
                            minPowerHoldUntil = now + minPowerHoldTicks;
                        }
                    } else {
                        ++sendRetryCnt;
                        if (sendErrLogCnt < 10u) {
                            ++sendErrLogCnt;
                            sm8845_usbcon_printf("[btn27] hid send mask=0x%x rc=0x%x try=%u\r\n",
                                                 sentMask, static_cast<unsigned>(rc), sendRetryCnt);
                        }
                        if (sendRetryCnt >= 5u) {
                            sendBackoffUntil = now + sendBackoffTicks;
                        }
                    }
                }
                __atomic_sub_fetch(&gButtonsInFlight, 1u, __ATOMIC_ACQ_REL);
            }
        }
        // pendingChange: take the confirming sample after 8 ms, not after the 25 ms dark-screen wait, or a quick tap is missed.
        const bool anyHeld = (mask != 0u) || (sentMask != 0u) || synthAwaitAck || pendingChange ||
                             (synthHoldUntil != 0 && now < synthHoldUntil);
        if (!anyHeld) __atomic_store_n(&gKeyDone, keySeq, __ATOMIC_RELEASE);
        if (!anyHeld && opd2515_buttons_is_screen_off() != 0 && opd2515_pmic_keys_armed()) {
            uint64_t deadline = 0;
            clock_interval_to_deadline(25u, NSEC_PER_MSEC, &deadline);
            (void)assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gKeySeq)),
                                       THREAD_UNINT, deadline);
            if (__atomic_load_n(&gKeySeq, __ATOMIC_ACQUIRE) != keySeq ||
                __atomic_load_n(&gWakeByPower, __ATOMIC_ACQUIRE) != 0u ||
                __atomic_load_n(&gSynthPowerPulseReq, __ATOMIC_ACQUIRE) != 0u) {
                (void)clear_wait(current_thread(), THREAD_AWAKENED);
            }
            (void)thread_block(THREAD_CONTINUE_NULL);
        } else {
            const bool fastPoll = pendingChange || prevSentMask != 0u || synthAwaitAck;
            IOSleep((!anyHeld && opd2515_buttons_is_screen_off() != 0 && !fastPoll) ? 25u : 8u);
        }
    }
}

} // namespace

extern "C" {

void native_touch_set_sink(void (*sink)(void *), void *ctx) {
    gNativeTouchCtx = ctx;
    __atomic_store_n(&gNativeTouchSink, sink, __ATOMIC_RELEASE);
}

void native_buttons_set_sink(int (*sink)(void *, uint32_t), void *ctx) {
    if (!sink) {
        if (ctx != nullptr && ctx != gNativeButtonsCtx) return;
        __atomic_store_n(&gNativeButtonsSink, nullptr, __ATOMIC_RELEASE);
        for (uint32_t ms = 0u; ms < 200u && __atomic_load_n(&gButtonsInFlight, __ATOMIC_ACQUIRE) != 0u; ++ms) {
            IOSleep(1);
        }
        gNativeButtonsCtx = nullptr;
        return;
    }
    gNativeButtonsCtx = ctx;
    __atomic_store_n(&gNativeButtonsSink, sink, __ATOMIC_RELEASE);
}

void native_accel_set_sink(int (*sink)(void *, int16_t, int16_t, int16_t, int32_t), void *ctx) {
    if (!sink) {
        __atomic_store_n(&gNativeAccelSink, nullptr, __ATOMIC_RELEASE);
        for (uint32_t ms = 0u; ms < 200u && __atomic_load_n(&gAccelInFlight, __ATOMIC_ACQUIRE) != 0u; ++ms) {
            IOSleep(1);
        }
        gNativeAccelCtx = nullptr;
        return;
    }
    gNativeAccelCtx = ctx;
    __atomic_store_n(&gNativeAccelSink, sink, __ATOMIC_RELEASE);
    (void)__atomic_add_fetch(&gAccelGeneration, 1u, __ATOMIC_RELEASE);
}

// All callers are in thread context. Do not wait for a workloop while
// holding the registry lock. A stop must match the registered owner.
int native_motion_set_sink(unsigned kind, void (*sink)(void *, int16_t, int16_t, int16_t, int32_t), void *ctx) {
    if (kind == opd2515_motion::kNone || kind >= opd2515_motion::kKinds || !ctx) return 0;
    IOLock *lock = __atomic_load_n(&gNativeMotionLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        if (!sink) return 0;
        IOLock *fresh = IOLockAlloc();
        if (!fresh) return 0;
        if (__atomic_compare_exchange_n(&gNativeMotionLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            lock = fresh;
        else
            IOLockFree(fresh);
    }
    IOLockLock(lock);
    OSObject *owner = static_cast<OSObject *>(ctx);
    const bool ok = sink ? !gNativeMotionCtx[kind] : owner == gNativeMotionCtx[kind];
    if (ok) {
        gNativeMotionCtx[kind] = sink ? owner : nullptr;
        __atomic_store_n(&gNativeMotionSink[kind], sink, __ATOMIC_RELEASE);
    }
    IOLockUnlock(lock);
    return ok ? 1 : 0;
}

int opd2515_buttons_is_screen_off(void) {
    return __atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) ? 1 : 0;
}

uint64_t opd2515_buttons_screen_off_ms(void) {
    if (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) == 0u) return 0ULL;
    const uint64_t since = __atomic_load_n(&gScreenOffSinceAbs, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    if (since == 0ULL || now <= since) return 0ULL;
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(now - since, &ns);
    return ns / NSEC_PER_MSEC;
}

void opd2515_buttons_wake_by_touch(void) {
    if (opd2515_buttons_is_screen_off() == 0 ||
        opd2515_lpm_is_sleeping() != 0 ||
        opd2515_buttons_screen_off_ms() < 500ULL) {
        return;
    }
    if (__atomic_exchange_n(&gTouchWakeBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    const uint32_t pressSeq = __atomic_load_n(&gPowerPressSeq, __ATOMIC_ACQUIRE);
    // The Power pulse is a toggle. Skip it when SpringBoard is already awake, or when the user pressed the
    // real key while the panel was coming up: that press has woken it and a second one would lock it again.
    if (applyScreenOffStateChecked(false, "touch-wake") == 1 &&
        opd2515_backlight27_ui_lit() == 0 &&
        __atomic_load_n(&gPowerPressSeq, __ATOMIC_ACQUIRE) == pressSeq) {
        __atomic_store_n(&gSynthPowerPulseReq, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gKeySeq, 1u, __ATOMIC_ACQ_REL);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gKeySeq)));
    }
    __atomic_store_n(&gTouchWakeBusy, 0u, __ATOMIC_RELEASE);
}

int opd2515_buttons_is_sleep_paced(void) {
    if (__atomic_load_n(&native_legacy_panel_off, __ATOMIC_ACQUIRE) == 0u) return 0;
    if (opd2515_lpm_is_sleeping() != 0) return 1;
    const uint64_t since = __atomic_load_n(&gScreenOffSinceAbs, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    if (since == 0ULL || now <= since) return 0;
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(now - since, &ns);
    return (ns >= 3000ULL * NSEC_PER_MSEC) ? 1 : 0;
}

int opd2515_buttons_wake_in_progress(void) {
    return __atomic_load_n(&gWakeInProgress, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
}

void opd2515_buttons_set_screen_off(int off, const char *reason) {
    applyScreenOffState(off != 0, reason);
}

void opd2515_buttons_screen_off_for_sleep(void) {
    applyScreenOffState(true, "sleep");
}

void opd2515_buttons_sleep_begin(void) {
    gSleepSeenReleased = false;
    gSleepReadErrs = 0u;
}

int opd2515_buttons_sleep_pending(void) {
    return (opd2515_pmic_keys_armed() &&
            __atomic_load_n(&gKeySeq, __ATOMIC_ACQUIRE) != __atomic_load_n(&gKeyDone, __ATOMIC_ACQUIRE)) ? 1 : 0;
}

int opd2515_buttons_sleep_poll(void) {
    const int32_t pon = __atomic_load_n(&gPonApid, __ATOMIC_ACQUIRE);
    if (pon < 0 || !gObsVa) return 0;
    uint8_t sts = 0;
    if (!spmiObsRead8(gObsVa, static_cast<uint32_t>(pon), kRegIntRtSts, sts)) {
        return ++gSleepReadErrs >= 50u ? 2 : 0;
    }
    gSleepReadErrs = 0u;
    if ((sts & kBitPower) == 0u) {
        gSleepSeenReleased = true;
        return 0;
    }
    return gSleepSeenReleased ? 1 : 0;
}

void opd2515_buttons_wake_by_power(void) {
    __atomic_store_n(&gWakeByPower, 1u, __ATOMIC_RELEASE);
    keyIrqWakeCb();
}

int opd2515_buttons_screen_wait(uint32_t seen, uint32_t timeoutMs, uint32_t *now) {
    if (!gScreenEventLock) return ENXIO;
    int err = 0;
    AbsoluteTime deadline = 0;
    if (timeoutMs != 0u) clock_interval_to_deadline(timeoutMs, NSEC_PER_MSEC, &deadline);
    IOLockLock(gScreenEventLock);
    while ((((gScreenSeq & 0x7fffffffu) << 1) | (opd2515_buttons_is_screen_off() ? 1u : 0u)) == seen) {
        void *event = const_cast<uint32_t *>(&gScreenSeq);
        const int rc = timeoutMs != 0u
            ? IOLockSleepDeadline(gScreenEventLock, event, deadline, THREAD_ABORTSAFE)
            : IOLockSleep(gScreenEventLock, event, THREAD_ABORTSAFE);
        if (rc == THREAD_TIMED_OUT) break;
        if (rc != THREAD_AWAKENED) { err = EINTR; break; }
    }
    if (now) *now = ((gScreenSeq & 0x7fffffffu) << 1) | (opd2515_buttons_is_screen_off() ? 1u : 0u);
    IOLockUnlock(gScreenEventLock);
    return err;
}

void opd2515_buttons_set_display_rotation(uint32_t rot, int dynamicVol) {
    const uint32_t r = rot & 3u;
    __atomic_store_n(&gDisplayRot, r, __ATOMIC_RELEASE);
    if (dynamicVol >= 0) {
        __atomic_store_n(&gDynamicVol, dynamicVol ? 1u : 0u, __ATOMIC_RELEASE);
    }
    const uint32_t dyn = __atomic_load_n(&gDynamicVol, __ATOMIC_ACQUIRE);
    __atomic_store_n(&gSwapVol, (dyn && (r == 2u || r == 3u)) ? 1u : 0u, __ATOMIC_RELEASE);
}

static void motionSend(uint8_t kind, int16_t x, int16_t y, int16_t z, int32_t orient) {
    IOLock *lock = __atomic_load_n(&gNativeMotionLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    auto sink = __atomic_load_n(&gNativeMotionSink[kind], __ATOMIC_ACQUIRE);
    OSObject *owner = gNativeMotionCtx[kind];
    if (owner) owner->retain();
    IOLockUnlock(lock);
    if (owner) {
        if (sink) sink(owner, x, y, z, orient);
        owner->release();
    }
}

// motion-test-29. New accel and gyro samples only; the orientation every time, as its device decides about replays. The orientation
// does not depend on accel samples, so `s6 sns fake <deg>` drives the whole path without the ADSP.
static void motionBridgeStep(int32_t &lastOrient, uint32_t (&lastSamples)[2]) {
    int32_t accel[3] = {0, 0, 0}, gyro[3] = {0, 0, 0}, orient = -1;
    uint32_t samples[2] = {0u, 0u};
    const uint32_t have = opd2515_sensors_get_motion(accel, gyro, samples, &orient);
    if ((have & 1u) && samples[0] != lastSamples[0]) {
        lastSamples[0] = samples[0];
        motionSend(opd2515_motion::kAccel, opd2515_motion::accelMilliG(accel[0]),
                   opd2515_motion::accelMilliG(accel[1]), opd2515_motion::accelMilliG(accel[2]), orient);
    }
    if ((have & 2u) && samples[1] != lastSamples[1]) {
        lastSamples[1] = samples[1];
        motionSend(opd2515_motion::kGyro, opd2515_motion::gyroMilliRad(gyro[0]),
                   opd2515_motion::gyroMilliRad(gyro[1]), opd2515_motion::gyroMilliRad(gyro[2]), orient);
    }
    if (have & 4u) {
        if (orient != lastOrient) {
            lastOrient = orient;
            opd2515_buttons_set_display_rotation(static_cast<uint32_t>(orient), -1);
            sm8845_usbcon_printf("[hid-sns] bridge orient -> %d\r\n", static_cast<int>(orient));
        }
        motionSend(opd2515_motion::kOrient, 0, 0, 0, orient);
    }
}

// The default (combined) sensor and the split devices see the same coherent
// SSC vectors and the same signed milli-g. Do not turn a stalled sensor into
// a stream of fabricated samples. A changed orientation is an event by itself.
struct LegacyDelivery {
    uint32_t generation = 0, sample = 0;
    int32_t orient = -1;
};

static void legacyBridgeStep(int32_t &lastOrient, LegacyDelivery &sent) {
    int32_t accel[3] = {}, gyro[3] = {}, orient = -1;
    uint32_t samples[2] = {};
    const uint32_t have = opd2515_sensors_get_motion(accel, gyro, samples, &orient);
    if ((have & 4u) && orient != lastOrient) {
        lastOrient = orient;
        opd2515_buttons_set_display_rotation(static_cast<uint32_t>(orient), -1);
        sm8845_usbcon_printf("[hid-sns] bridge orient -> %d\r\n", static_cast<int>(orient));
    }
    if (!(have & 1u) || !__atomic_load_n(&gNativeAccelSink, __ATOMIC_ACQUIRE)) return;
    const uint32_t generation = __atomic_load_n(&gAccelGeneration, __ATOMIC_ACQUIRE);
    if (sent.generation == generation && sent.sample == samples[0] && sent.orient == orient) return;
    __atomic_fetch_add(&gAccelInFlight, 1u, __ATOMIC_ACQ_REL);
    if (auto sink = __atomic_load_n(&gNativeAccelSink, __ATOMIC_ACQUIRE)) {
        const int rc = sink(gNativeAccelCtx, opd2515_motion::accelMilliG(accel[0]),
                            opd2515_motion::accelMilliG(accel[1]), opd2515_motion::accelMilliG(accel[2]), orient);
        if (rc == 0) {
            sent.generation = generation;
            sent.sample = samples[0];
            sent.orient = orient;
        }
    }
    __atomic_fetch_sub(&gAccelInFlight, 1u, __ATOMIC_ACQ_REL);
}

static void sensorHidBridgeThread(void *, wait_result_t) {
    int32_t lastOrient = -1;
    uint32_t lastSamples[2] = {0u, 0u};
    LegacyDelivery sent;
    for (;;) {
        if (opd2515_buttons_is_screen_off()) {
            sent.sample = 0u;
            IOSleep(500);
            continue;
        }
        if (__atomic_load_n(&gNativeMotionSink[opd2515_motion::kOrient], __ATOMIC_ACQUIRE)) {
            sent.sample = 0u;
            motionBridgeStep(lastOrient, lastSamples);
        } else {
            // Dynamic volume direction also depends on rotation before HID attaches.
            legacyBridgeStep(lastOrient, sent);
        }
        IOSleep(100);
    }
}

static int cmdDynVol(const char *line) {
    if (strncmp(line, "dynvol", 6) != 0 || (line[6] != '\0' && line[6] != ' ')) return 0;
    const char *arg = line + 6;
    while (*arg == ' ') ++arg;
    if (strcmp(arg, "on") == 0 || strcmp(arg, "1") == 0) {
        opd2515_buttons_set_display_rotation(__atomic_load_n(&gDisplayRot, __ATOMIC_ACQUIRE), 1);
    } else if (strcmp(arg, "off") == 0 || strcmp(arg, "0") == 0) {
        opd2515_buttons_set_display_rotation(__atomic_load_n(&gDisplayRot, __ATOMIC_ACQUIRE), 0);
    }
    sm8845_usbcon_printf("\r\n[btn] dynvol=%u rot=%u deg swap=%u\r\n",
                         __atomic_load_n(&gDynamicVol, __ATOMIC_ACQUIRE),
                         __atomic_load_n(&gDisplayRot, __ATOMIC_ACQUIRE) * 90u,
                         __atomic_load_n(&gSwapVol, __ATOMIC_ACQUIRE));
    return 1;
}

void opd2515_input_bridge_start(void) {
    if (__atomic_exchange_n(&gBridgeStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    if (!gScreenLock) gScreenLock = IOLockAlloc();
    if (!gScreenEventLock) gScreenEventLock = IOLockAlloc();
    if (!gAsyncWakeCall) gAsyncWakeCall = thread_call_allocate(asyncWakeWork, nullptr);
    if (!gLockFallbackCall) gLockFallbackCall = thread_call_allocate(lockFallbackWork, nullptr);
    if (!gAudioSleepDelayCall) gAudioSleepDelayCall = thread_call_allocate(audioSleepDelayWork, nullptr);
    unsigned lockFallback = 0u;
    (void)PE_parse_boot_argn("lock-fallback", &lockFallback, sizeof(lockFallback));
    gLockFallbackEnabled = lockFallback ? 1u : 0u;
    sm8845_usbcon_printf("[btn27] lockwake-fix-2 active, lock-fallback=%u\r\n", gLockFallbackEnabled);
    unsigned pwrHold = gPwrHoldMs;
    if (PE_parse_boot_argn("pwr-hold", &pwrHold, sizeof(pwrHold))) gPwrHoldMs = pwrHold == 0u ? 0u : pwrHold < 300u ? 300u : pwrHold > 3000u ? 3000u : pwrHold;
    sm8845_usbcon_printf("[btn27] power-fix-2 active, pwr-hold=%u ms\r\n", gPwrHoldMs);
    unsigned dynvol = 1u;
    (void)PE_parse_boot_argn("opd-dynvol", &dynvol, sizeof(dynvol));
    __atomic_store_n(&gDynamicVol, dynvol ? 1u : 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_register_cmd(cmdDynVol);
    opd2515_touch_set_sink(&onGoodixTouchFrame, nullptr);
    native_hid_input_probe();
    opd2515_touch_probe();
    unsigned buttons = 0;
    if (PE_parse_boot_argn("buttons", &buttons, sizeof(buttons)) && buttons != 0u) {
        thread_t th = nullptr;
        if (kernel_thread_start(spmiButtonPollThread, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        }
    }
    {
        thread_t sth = nullptr;
        if (kernel_thread_start(sensorHidBridgeThread, nullptr, &sth) == KERN_SUCCESS) {
            thread_deallocate(sth);
        }
    }
}

// Forward OPPO Pencil 3 stylus tip events directly into iPadOS 27 touch digitizer reports
__attribute__((visibility("hidden")))
void opd2515_touch_hid_stylus(uint8_t flags, uint16_t x, uint16_t y,
                              uint16_t /*pressure*/, int8_t /*tiltX*/, int8_t /*tiltY*/,
                              uint64_t /*captureAbs*/) {
    const bool tipDown = (flags & 1u) != 0u;
    const uint32_t maxX = opd2515_touch_max_x ? opd2515_touch_max_x : 1680u;
    const uint32_t maxY = opd2515_touch_max_y ? opd2515_touch_max_y : 2520u;
    if (tipDown) {
        __atomic_store_n(&gStylusActive, 1u, __ATOMIC_RELEASE);
        int nx = normCoord(static_cast<int32_t>(x), maxX);
        int ny = normCoord(static_cast<int32_t>(y), maxY);
        int id = 12;
        publishTouchFrame(1u, &nx, &ny, &id);
    } else if (__atomic_exchange_n(&gStylusActive, 0u, __ATOMIC_ACQ_REL) != 0u) {
        int zero = 0;
        publishTouchFrame(0u, &zero, &zero, &zero);
    }
}

// Clean stubs for macOS-only trackpad/injector hooks called by Opd2515TouchProbe.cpp
void opd2515_touch_hid_start(void) {}
void opd2515_touch_hid_set_mode(uint32_t) {}
uint32_t opd2515_touch_hid_get_mode(void) { return 1u; }
void opd2515_touch_hid_tick(void) {}
void opd2515_touch_hid_print_status(void) {
    sm8845_usbcon_printf("[hid-bridge] iPadOS 27 native touch active, reports=%u\r\n", native_touch_hid_reports);
}
extern volatile uint32_t native_touch_edge_stats[4], native_touch_hid_multi[3];
void opd2515_touch_hid_print_gesture_status(void) {
    sm8845_usbcon_printf("[touch edge] installed=%u contacts=%u from_edge=%u skipped=%u multi=%u max=%u lifts=%u reports=%u\r\n",
        native_touch_edge_stats[0], native_touch_edge_stats[1], native_touch_edge_stats[2],
        native_touch_edge_stats[3], native_touch_hid_multi[0], native_touch_hid_multi[1],
        native_touch_hid_multi[2], native_touch_hid_reports);
}
void opd2515_touch_hid_get_kbd_perf(uint32_t *p50Us, uint32_t *p95Us, uint32_t *cnt) {
    if (p50Us) *p50Us = 0u;
    if (p95Us) *p95Us = 0u;
    if (cnt) *cnt = 0u;
}
void opd2515_touch_hid_sim_gesture(uint32_t) {}
void opd2515_touch_hid_dump_ioreg(void) {}
void opd2515_touch_hid_sync_uuid(void) {}
void opd2515_touch_hid_inject_tap(int32_t, int32_t) {}
void opd2515_touch_hid_inject_move(int32_t, int32_t) {}
void opd2515_touch_hid_inject_dblclick(int32_t, int32_t) {}
void opd2515_touch_hid_inject_rclick(int32_t, int32_t) {}
void opd2515_touch_hid_inject_drag(int32_t, int32_t, int32_t, int32_t, uint32_t) {}
void opd2515_touch_hid_inject_drag2(int32_t, int32_t, int32_t, int32_t, uint32_t) {}
void opd2515_touch_hid_inject_pinch(int32_t, int32_t, int32_t, int32_t, uint32_t) {}
void opd2515_touch_hid_inject_hold(int32_t, int32_t, uint32_t) {}
void opd2515_touch_hid_inject_scroll(int32_t, int32_t, int32_t, uint32_t, uint32_t) {}
void opd2515_touch_hid_inject_frame(uint32_t, uint32_t, const int32_t *, const int32_t *, const int32_t *) {}
void opd2515_touch_hid_inject_multi(uint32_t, uint32_t, uint32_t, const int32_t *,
                                    const int32_t *, const int32_t *, const int32_t *, const int32_t *) {}
__attribute__((visibility("hidden"))) void opd2515_touch_hid_set_pen_click(uint32_t m) { gPenClickMode = m; }
__attribute__((visibility("hidden"))) uint32_t opd2515_touch_hid_get_pen_click(void) { return gPenClickMode; }
__attribute__((visibility("hidden"))) void opd2515_touch_hid_set_pen_palm(uint32_t m) { gPenPalmMode = m; }
__attribute__((visibility("hidden"))) uint32_t opd2515_touch_hid_get_pen_palm(void) { return gPenPalmMode; }

} // extern "C"
