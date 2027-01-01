// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// One display owner and one IRQ-safe short lock. Callback contract: callbacks
// are the current fixed, non-sleeping, non-reentrant wake notification (the
// panel/fence IOInterruptEventSource). They run under the state lock and must
// not call watch APIs or take an IOCommandGate. XNU's interruptOccurred path
// only updates its work-to-do count under its own spinlock and wakes a thread,
// so the lock order is watch lock -> work-to-do lock only. Teardown/register
// therefore serialize with notification: once either returns, no callback is
// running and the previous owner's context is no longer referenced.
namespace opd2515_display_watch {
using Callback = void (*)(void *);
struct State {
    volatile uint32_t lock = 0;
    Callback cb = nullptr;
    void *ctx = nullptr;
    uint32_t armed = 0, target = 0;
    uint32_t inFlight = 0; // Diagnostic only; accessed exclusively under lock.
    uint32_t fires = 0;
};
template<class Os> class Guard {
    State &state;
    typename Os::Token token;
public:
    explicit Guard(State &s) : state(s), token(Os::lock(s)) {}
    ~Guard() { Os::unlock(state, token); }
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;
};

template<class Os> bool registerWake(State &s, Callback cb, void *ctx) {
    Guard<Os> guard(s);
    if (s.inFlight || (s.ctx && cb && s.ctx != ctx)) return false;
    s.armed = 0;
    s.ctx = cb ? ctx : nullptr;
    s.cb = cb;
    return true;
}

// Returns only after the watch lock has serialized with any in-flight
// notification. On true the caller owns ctx again and may release it.
// An unrelated display cannot tear down a different owner's registration.
template<class Os> bool teardown(State &s, void *ctx) {
    Guard<Os> guard(s);
    if (s.ctx != ctx) return !s.ctx && !s.cb;
    if (s.inFlight) return false;
    s.armed = 0;
    s.cb = nullptr;
    s.ctx = nullptr;
    return true;
}

template<class Os> void disarm(State &s) {
    Guard<Os> guard(s);
    s.armed = 0;
}
template<class Os> void arm(State &s, uint32_t target) {
    Guard<Os> guard(s);
    s.target = target;
    s.armed = s.cb ? 1u : 0u;
}

template<class Os> void fire(State &s, uint32_t retired, bool force) {
    Guard<Os> guard(s);
    if (!s.armed || !s.cb || (!force && static_cast<int32_t>(retired - s.target) < 0)) return;
    s.armed = 0;
    const Callback cb = s.cb;
    void *ctx = s.ctx;
    s.inFlight = 1;
    __atomic_fetch_add(&s.fires, 1u, __ATOMIC_RELAXED);
    cb(ctx);
    s.inFlight = 0;
}
} // namespace opd2515_display_watch
