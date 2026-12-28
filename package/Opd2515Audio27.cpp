// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): iPadOS 27 (24A446) Audio Ring & Sink Bridge.
//
// Bridges ShengAudioService.cpp (`ShengAudio` IOService <-> iPadOS 27 mediaserverd/audiomxd
// `ShengAudio.driver` AudioServerPlugIn with 19.2 MHz CoreAudio clock correction) to the
// SM8845P ADSP AudioReach dual TFA9866 stereo speaker sink and DP Alt-Mode HDMI audio sink
// in Opd2515Rproc.cpp, plus the WCD9378 microphone capture path.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <stdint.h>
#include <string.h>

#include "ShengAudioAbi.h"

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sheng_audio_service_ctors(void) __asm__("__GLOBAL__sub_I_ShengAudioService.cpp");
void sheng_audio_service_start(void);
IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type);
int sheng_audio_request(uint32_t selector);

void opd2515_audio_init(void);
void opd2515_audio_set_sink(void (*fn)(const int16_t *frames, uint32_t count));
void opd2515_audio_set_dp_sink(void (*fn)(const int16_t *frames, uint32_t count));
void opd2515_audio_dp_set_present(int present, const char *name);
int  opd2515_audio_dp_is_running(void);
void opd2515_audio_push_mic(const int16_t *samples, uint32_t count);
void opd2515_audio_get_hwmon(uint32_t *outClients, uint32_t *outRunning,
                             uint32_t *outSpk, uint32_t *outMic,
                             uint32_t *outRate, uint32_t *outBad);
const ShengAudioDiag *sheng_audio_diag(void);
}

namespace {

using SinkFn = void (*)(const int16_t *frames, uint32_t count);

constexpr uint32_t kRate          = SHENG_AUDIO_RATE;          // 48000 Hz
constexpr uint32_t kPeriodFrames  = SHENG_AUDIO_PERIOD_FRAMES; // 480 frames (10 ms)
constexpr uint32_t kRingFrames    = SHENG_AUDIO_RING_FRAMES;   // 65536 frames
constexpr uint32_t kLeadFrames    = 2880u;                     // 60 ms lead (6 periods; crisp lock/keyboard clicks)
constexpr uint32_t kOutRingBytes  = kRingFrames * SHENG_AUDIO_OUT_CHANNELS * sizeof(int16_t);
constexpr uint32_t kInRingBytes   = kRingFrames * SHENG_AUDIO_IN_CHANNELS * sizeof(int16_t);

const IOOptionBits kSharedOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                 static_cast<IOOptionBits>(kIOMemoryKernelUserShared);

IOBufferMemoryDescriptor *gCtrlDesc = nullptr;
IOBufferMemoryDescriptor *gOutDesc  = nullptr;
IOBufferMemoryDescriptor *gInDesc   = nullptr;
ShengAudioControl        *gCtrl     = nullptr;
int16_t                  *gOutRing  = nullptr;
int16_t                  *gInRing   = nullptr;
IOLock                   *gLock     = nullptr;

SinkFn volatile  gSpeakerSink = nullptr;
SinkFn volatile  gDpSink      = nullptr;
volatile uint32_t gDpPresent  = 0u;
volatile uint32_t gOutRunning = 0u;
volatile uint32_t gStopPending = 0u;
volatile uint64_t gStopDrainUntilFrame = 0ULL;
volatile uint32_t gStartOutCnt = 0u;
volatile uint32_t gInRunning  = 0u;
volatile uint32_t gInited     = 0u;
volatile uint32_t gSpkFrames  = 0u;
volatile uint32_t gMicFrames  = 0u;
volatile uint32_t gBadFrames  = 0u;

uint64_t gTicksPerFrameQ32 = 0;
int16_t  gPeriodBuf[kPeriodFrames * SHENG_AUDIO_OUT_CHANNELS]; // BSS, keeps thread stack < 512 B
static_assert(sizeof(gPeriodBuf) == kPeriodFrames * SHENG_AUDIO_OUT_CHANNELS * sizeof(int16_t),
              "gPeriodBuf size mismatch");

uint64_t framesNow() {
    if (!gCtrl || !gTicksPerFrameQ32) return 0ULL;
    const uint64_t anchor = __atomic_load_n(&gCtrl->out_anchor_host, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    if (now <= anchor) return 0ULL;
    return static_cast<uint64_t>((static_cast<unsigned __int128>(now - anchor) << 32) / gTicksPerFrameQ32);
}

void updateStateLocked() {
    if (!gCtrl) return;
    uint32_t st = 0u;
    if (__atomic_load_n(&gSpeakerSink, __ATOMIC_ACQUIRE) ||
        (__atomic_load_n(&gDpPresent, __ATOMIC_ACQUIRE) && __atomic_load_n(&gDpSink, __ATOMIC_ACQUIRE))) {
        st |= ShengAudioOutputReady;
    }
    st |= ShengAudioInputReady;
    if (__atomic_load_n(&gOutRunning, __ATOMIC_ACQUIRE)) st |= ShengAudioOutputRunning;
    if (__atomic_load_n(&gInRunning, __ATOMIC_ACQUIRE))  st |= ShengAudioInputRunning;
    __atomic_store_n(&gCtrl->state, st, __ATOMIC_RELEASE);
}

void audioPumpThread(void *, wait_result_t) {
    uint64_t nextWake = mach_absolute_time();
    uint64_t periodTicks = 0;
    nanoseconds_to_absolutetime(10000000ULL, &periodTicks); // 10 ms = 480 frames @ 48 kHz

    for (;;) {
        const uint64_t now = mach_absolute_time();
        if (nextWake > now) {
            uint64_t waitNs = 0;
            absolutetime_to_nanoseconds(nextWake - now, &waitNs);
            const uint32_t waitMs = static_cast<uint32_t>((waitNs + 500000ULL) / 1000000ULL);
            IOSleep(waitMs ? waitMs : 1u);
        } else {
            nextWake = now;
        }
        nextWake += periodTicks;

        if (!__atomic_load_n(&gOutRunning, __ATOMIC_ACQUIRE) || !gCtrl || !gOutRing) {
            IOSleep(10);
            nextWake = mach_absolute_time();
            continue;
        }

        const uint64_t playFrame = framesNow();
        uint64_t consumed = __atomic_load_n(&gCtrl->out_frames, __ATOMIC_ACQUIRE);
        if (playFrame > consumed + kRingFrames / 2u || consumed > playFrame + kRingFrames / 2u) {
            // Resync consumer cursor to monotonic timeline if thread woke late.
            consumed = playFrame;
            __atomic_store_n(&gCtrl->out_frames, consumed, __ATOMIC_RELEASE);
        }

        while (consumed + kPeriodFrames <= playFrame + kPeriodFrames) {
            const uint64_t written = __atomic_load_n(&gCtrl->out_written, __ATOMIC_ACQUIRE);
            if (written >= consumed + kPeriodFrames) {
                for (uint32_t i = 0u; i < kPeriodFrames; ++i) {
                    const uint32_t idx = static_cast<uint32_t>((consumed + i) & (kRingFrames - 1u));
                    gPeriodBuf[2u * i]      = gOutRing[2u * idx];
                    gPeriodBuf[2u * i + 1u] = gOutRing[2u * idx + 1u];
                    gOutRing[2u * idx]      = 0;
                    gOutRing[2u * idx + 1u] = 0;
                }
            } else if (__atomic_load_n(&gStopPending, __ATOMIC_ACQUIRE) != 0u && written > consumed) {
                // Drain partial final period cleanly so short chimes (lock.caf, Tock.caf) keep their tail.
                const uint32_t avail = static_cast<uint32_t>(written - consumed);
                const uint32_t copyN = avail < kPeriodFrames ? avail : kPeriodFrames;
                for (uint32_t i = 0u; i < copyN; ++i) {
                    const uint32_t idx = static_cast<uint32_t>((consumed + i) & (kRingFrames - 1u));
                    gPeriodBuf[2u * i]      = gOutRing[2u * idx];
                    gPeriodBuf[2u * i + 1u] = gOutRing[2u * idx + 1u];
                    gOutRing[2u * idx]      = 0;
                    gOutRing[2u * idx + 1u] = 0;
                }
                if (copyN < kPeriodFrames) {
                    memset(&gPeriodBuf[2u * copyN], 0,
                           (kPeriodFrames - copyN) * SHENG_AUDIO_OUT_CHANNELS * sizeof(gPeriodBuf[0]));
                }
            } else {
                memset(gPeriodBuf, 0, sizeof(gPeriodBuf));
                if (__atomic_load_n(&gStopPending, __ATOMIC_ACQUIRE) == 0u) {
                    gCtrl->out_late = gCtrl->out_late + 1u;
                    __atomic_fetch_add(&gBadFrames, 1u, __ATOMIC_RELAXED);
                }
            }
            consumed += kPeriodFrames;
            __atomic_store_n(&gCtrl->out_frames, consumed, __ATOMIC_RELEASE);
            __atomic_fetch_add(&gSpkFrames, kPeriodFrames, __ATOMIC_RELAXED);

            SinkFn dpSink = __atomic_load_n(&gDpPresent, __ATOMIC_ACQUIRE)
                ? __atomic_load_n(&gDpSink, __ATOMIC_ACQUIRE) : nullptr;
            SinkFn spkSink = __atomic_load_n(&gSpeakerSink, __ATOMIC_ACQUIRE);
            if (dpSink) {
                dpSink(gPeriodBuf, kPeriodFrames);
            } else if (spkSink) {
                spkSink(gPeriodBuf, kPeriodFrames);
            }
        }

        if (__atomic_load_n(&gStopPending, __ATOMIC_ACQUIRE) != 0u) {
            const uint64_t drainUntil = __atomic_load_n(&gStopDrainUntilFrame, __ATOMIC_ACQUIRE);
            if (consumed >= drainUntil || playFrame >= drainUntil) {
                if (gLock) IOLockLock(gLock);
                if (__atomic_load_n(&gStopPending, __ATOMIC_ACQUIRE) != 0u &&
                    __atomic_load_n(&gStopDrainUntilFrame, __ATOMIC_ACQUIRE) == drainUntil) {
                    __atomic_store_n(&gStopPending, 0u, __ATOMIC_RELEASE);
                    __atomic_store_n(&gOutRunning, 0u, __ATOMIC_RELEASE);
                    updateStateLocked();
                }
                if (gLock) IOLockUnlock(gLock);
            }
        }
    }
}

} // namespace

extern "C" {

IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type) {
    IOBufferMemoryDescriptor *d = nullptr;
    if (type == ShengAudioMemoryControl) d = gCtrlDesc;
    else if (type == ShengAudioMemoryOutput) d = gOutDesc;
    else if (type == ShengAudioMemoryInput) d = gInDesc;
    if (d) d->retain();
    return d;
}

int sheng_audio_request(uint32_t selector) {
    if (!gCtrl || !gLock) return -1;
    IOLockLock(gLock);
    switch (selector) {
    case ShengAudioStartOutput: {
        __atomic_store_n(&gStopPending, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gStopDrainUntilFrame, 0ULL, __ATOMIC_RELEASE);
        const uint32_t sc = __atomic_fetch_add(&gStartOutCnt, 1u, __ATOMIC_RELAXED) + 1u;
        if (sc <= 8u) {
            sm8845_usbcon_printf("[audio27] StartOutput #%u (wasRunning=%u)\r\n",
                                 sc, __atomic_load_n(&gOutRunning, __ATOMIC_ACQUIRE));
        }
        if (!__atomic_load_n(&gOutRunning, __ATOMIC_ACQUIRE)) {
            if (gOutRing) memset(gOutRing, 0, kOutRingBytes);
            // Keep monotonic out_anchor_host unchanged (ShengAudioPlugIn GetZeroTimeStamp uses one shared clock).
            const uint64_t nowFrame = framesNow();
            const uint32_t seq = gCtrl->out_seq;
            gCtrl->out_seq = seq + 1u;
            __asm__ volatile("dmb ish" ::: "memory");
            gCtrl->out_frames = nowFrame;
            gCtrl->out_written = nowFrame;
            __asm__ volatile("dmb ish" ::: "memory");
            gCtrl->out_seq = seq + 2u;
            __atomic_store_n(&gOutRunning, 1u, __ATOMIC_RELEASE);
        }
        break;
    }
    case ShengAudioStopOutput:
        // Drain queued short system sounds (lock.caf, Tock.caf, chimes) up to 500 ms
        // instead of cutting them off immediately when CoreAudio stops IO.
        if (__atomic_load_n(&gOutRunning, __ATOMIC_ACQUIRE)) {
            const uint64_t nowF = framesNow();
            const uint64_t written = __atomic_load_n(&gCtrl->out_written, __ATOMIC_ACQUIRE);
            uint64_t until = written > nowF ? written : (nowF + kPeriodFrames * 2u);
            if (until > nowF + 24000ULL) until = nowF + 24000ULL;
            __atomic_store_n(&gStopDrainUntilFrame, until, __ATOMIC_RELEASE);
            __atomic_store_n(&gStopPending, 1u, __ATOMIC_RELEASE);
        }
        break;
    case ShengAudioStartInput:
        if (!__atomic_load_n(&gInRunning, __ATOMIC_ACQUIRE)) {
            if (gInRing) memset(gInRing, 0, kInRingBytes);
            const uint64_t nowFrame = framesNow();
            const uint32_t seq = gCtrl->in_seq;
            gCtrl->in_seq = seq + 1u;
            __asm__ volatile("dmb ish" ::: "memory");
            gCtrl->in_written = nowFrame;
            gCtrl->in_frames = 0;
            __asm__ volatile("dmb ish" ::: "memory");
            gCtrl->in_seq = seq + 2u;
            __atomic_store_n(&gInRunning, 1u, __ATOMIC_RELEASE);
        }
        break;
    case ShengAudioStopInput:
        __atomic_store_n(&gInRunning, 0u, __ATOMIC_RELEASE);
        break;
    default:
        IOLockUnlock(gLock);
        return -1;
    }
    updateStateLocked();
    IOLockUnlock(gLock);
    return 0;
}

void opd2515_audio_set_sink(void (*fn)(const int16_t *frames, uint32_t count)) {
    __atomic_store_n(&gSpeakerSink, fn, __ATOMIC_RELEASE);
    if (gLock) {
        IOLockLock(gLock);
        updateStateLocked();
        IOLockUnlock(gLock);
    }
}

void opd2515_audio_set_dp_sink(void (*fn)(const int16_t *frames, uint32_t count)) {
    __atomic_store_n(&gDpSink, fn, __ATOMIC_RELEASE);
    if (gLock) {
        IOLockLock(gLock);
        updateStateLocked();
        IOLockUnlock(gLock);
    }
}

void opd2515_audio_dp_set_present(int present, const char *name) {
    __atomic_store_n(&gDpPresent, present ? 1u : 0u, __ATOMIC_RELEASE);
    if (gLock) {
        IOLockLock(gLock);
        updateStateLocked();
        IOLockUnlock(gLock);
    }
    sm8845_usbcon_printf("[audio27] DP audio %s (%s)\r\n", present ? "present" : "removed", name ? name : "-");
}

int opd2515_audio_dp_is_running(void) {
    return (__atomic_load_n(&gDpPresent, __ATOMIC_ACQUIRE) &&
            __atomic_load_n(&gOutRunning, __ATOMIC_ACQUIRE)) ? 1 : 0;
}

void opd2515_audio_push_mic(const int16_t *samples, uint32_t count) {
    if (!samples || !count || !gCtrl || !gInRing || !__atomic_load_n(&gInRunning, __ATOMIC_ACQUIRE)) return;
    uint64_t pos = __atomic_load_n(&gCtrl->in_written, __ATOMIC_ACQUIRE);
    const uint64_t nowFrame = framesNow();
    if (pos + kRingFrames / 2u < nowFrame || pos > nowFrame + kRingFrames / 2u) {
        pos = nowFrame;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        gInRing[(pos + i) & (kRingFrames - 1u)] = samples[i];
    }
    __asm__ volatile("dmb ish" ::: "memory");
    __atomic_store_n(&gCtrl->in_written, pos + count, __ATOMIC_RELEASE);
    gCtrl->in_frames = gCtrl->in_frames + count;
    __atomic_fetch_add(&gMicFrames, count, __ATOMIC_RELAXED);
}

void opd2515_audio_get_hwmon(uint32_t *outClients, uint32_t *outRunning,
                             uint32_t *outSpk, uint32_t *outMic,
                             uint32_t *outRate, uint32_t *outBad) {
    const uint32_t running =
        (__atomic_load_n(&gOutRunning, __ATOMIC_ACQUIRE) ? 1u : 0u) |
        (__atomic_load_n(&gInRunning, __ATOMIC_ACQUIRE) ? 2u : 0u);
    if (outClients) *outClients = gInited ? 1u : 0u;
    if (outRunning) *outRunning = running;
    if (outSpk)     *outSpk     = __atomic_load_n(&gSpkFrames, __ATOMIC_RELAXED);
    if (outMic)     *outMic     = __atomic_load_n(&gMicFrames, __ATOMIC_RELAXED);
    if (outRate)    *outRate    = kRate;
    if (outBad)     *outBad     = __atomic_load_n(&gBadFrames, __ATOMIC_RELAXED);
}

const ShengAudioDiag *sheng_audio_diag(void) {
    // BootLog.c derives ShengAudioControl at (diag - SHENG_AUDIO_DIAG_OFFSET) and
    // ShengAudioTrace at (diag - SHENG_AUDIO_DIAG_OFFSET + SHENG_AUDIO_TRACE_OFFSET).
    // Always return the in-page offset inside the 4 KiB shared control page (gCtrl).
    static_assert(SHENG_AUDIO_DIAG_OFFSET + sizeof(ShengAudioDiag) <= SHENG_AUDIO_TRACE_OFFSET,
                  "ShengAudioDiag overlaps ShengAudioTrace");
    static_assert(SHENG_AUDIO_TRACE_OFFSET + sizeof(ShengAudioTrace) <= 4096u,
                  "ShengAudioTrace exceeds 4 KiB control page");
    ShengAudioControl *ctrl = __atomic_load_n(&gCtrl, __ATOMIC_ACQUIRE);
    if (!ctrl) return nullptr;
    return reinterpret_cast<const ShengAudioDiag *>(
        reinterpret_cast<const uint8_t *>(ctrl) + SHENG_AUDIO_DIAG_OFFSET);
}

void opd2515_audio_init(void) {
    if (__atomic_exchange_n(&gInited, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    gLock = IOLockAlloc();
    gCtrlDesc = IOBufferMemoryDescriptor::withOptions(kSharedOpts, 4096u, 4096u);
    gOutDesc  = IOBufferMemoryDescriptor::withOptions(kSharedOpts, kOutRingBytes, 4096u);
    gInDesc   = IOBufferMemoryDescriptor::withOptions(kSharedOpts, kInRingBytes, 4096u);
    if (!gLock || !gCtrlDesc || !gOutDesc || !gInDesc) {
        sm8845_usbcon_printf("[audio27] shared ring allocation failed\r\n");
        return;
    }
    ShengAudioControl *ctrl = static_cast<ShengAudioControl *>(gCtrlDesc->getBytesNoCopy());
    gOutRing = static_cast<int16_t *>(gOutDesc->getBytesNoCopy());
    gInRing  = static_cast<int16_t *>(gInDesc->getBytesNoCopy());
    memset(ctrl, 0, 4096u);
    memset(gOutRing, 0, kOutRingBytes);
    memset(gInRing, 0, kInRingBytes);

    mach_timebase_info_data_t tb = {};
    clock_timebase_info(&tb);
    const uint64_t hz = tb.numer ? (1000000000ULL * tb.denom / tb.numer) : 19200000ULL;
    gTicksPerFrameQ32 = static_cast<uint64_t>((static_cast<unsigned __int128>(hz) << 32) / kRate);

    ctrl->magic               = SHENG_AUDIO_MAGIC;
    ctrl->version             = SHENG_AUDIO_VERSION;
    ctrl->rate                = kRate;
    ctrl->out_channels        = SHENG_AUDIO_OUT_CHANNELS;
    ctrl->in_channels         = SHENG_AUDIO_IN_CHANNELS;
    ctrl->period_frames       = kPeriodFrames;
    ctrl->ring_frames         = kRingFrames;
    ctrl->lead_frames         = kLeadFrames;
    ctrl->ticks_per_frame_q32 = gTicksPerFrameQ32;
    const uint64_t now = mach_absolute_time();
    ctrl->out_anchor_host = now;
    ctrl->in_anchor_host  = now;
    __atomic_store_n(&gCtrl, ctrl, __ATOMIC_RELEASE);
    updateStateLocked();

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle) {
        sheng_audio_service_ctors();
        if (OSMetaClass::postModLoad(handle) == kOSReturnSuccess) {
            sheng_audio_service_start();
        }
    }

    thread_t th = nullptr;
    if (kernel_thread_start(audioPumpThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
    sm8845_usbcon_printf("[audio27] ShengAudio service published (rate=%u hz=%llu q32=0x%llx)\r\n",
                         kRate, (unsigned long long)hz, (unsigned long long)gTicksPerFrameQ32);
}

} // extern "C"
