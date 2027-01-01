# Driver failure-path repairs — 2027-01-01

## Status

Local candidate on `perf/opd2515-video-pipeline`, based on `735566461e26627493c84e0e5f18bb9986b318bf`. This extends the earlier video/pipeline checkpoint; it does not change fork main or upstream PR #3. No cloud/firmware build, tablet write, remote push or account operation is part of this round. Authentication, DRM, signing, keys and cryptographic implementations were not changed or investigated.

This is **host-tested driver source**, not a bootable/device-certified release. Source rollback is not device recovery.

## Four repair groups

### A. GPU BO close under allocation failure

`AGXDeviceUserClient::shut()` marks the connection closed and transfers ownership of the existing BO table under `lock_`, zeroing `bos_/cap_/count_`. It releases the detached table's entries outside that lock and deletes the table once. Closing no longer needs a second allocation, so allocation failure cannot silently skip BO cleanup. Repeated close is idempotent. Existing TLB/fence-driven intentional page retention is preserved; retained pages must not be freed merely to make a leak counter look better.

Table readers were checked for locking, closed-state checks or capacity-bounded traversal. `nameImport` already calls watch registration outside the connection lock. Global-client-lock -> connection-lock order is unchanged; close does not hold the connection lock when removing the client from the global list. Pre-existing unlocked status/closed boolean observations are not claimed to have been eliminated.

### B. Encoder delivery is not frame retirement

The new `encoder_delivery.h` distinguishes acknowledged receipt, definitely not sent, business rejection and unknown delivery. A definitely-unsent payload can produce one small stack-backed error receipt carrying the original frame ID; accepted chunks, unknown completion and negative ACKs are not blindly retried. Receipt delivery may report a dropped frame and is not counted as successful encoded output.

OOM at payload, configuration record or metadata leaves cannot masquerade as a successful empty atom. Allocation versus invalid-parameter errors propagate accurately. Sticky transport/session failure stops further admission, while each pending frame retires once. ERROR capture buffers acknowledge a known frame once and are requeued. A parameter-only/non-VCL capture under OOM does not retire a picture sharing its timestamp.

DPB changes commit only after the actual payload is acknowledged, not after an error replacement. Two transaction snapshots live in Session storage instead of adding more than 1 KiB of local DPB snapshots to the kernel stack. A SetDPB generation counter preserves even byte-identical new attributes arriving during ACK wait; late DPBRequirements are retained for the next frame. This reduces a source-level stack risk; only the target object audit establishes target stack sizes.

Repeated `esta` cannot teardown and silently erase pending frames or clear sticky failure. Recovery from sticky failure requires destroying and recreating the logical encoder session (`-enc` then `+enc`), not merely restarting `esta`. Whether real VideoToolbox uses this recovery sequence remains a device/protocol gate. Failed/stopping drains do not restart on late LAST/EOS events, and the stopping send path leaves no phantom awaited request.

### C. Display owner and callback lifetime

`Opd2515DisplayWatch.h` uses an IRQ-safe state lock for registration, arming, claim and the one fixed short notification. Its callback contract is deliberately narrow: non-sleeping, non-reentrant, no watch API or IOCommandGate acquisition. The actual callback only signals an IOInterruptEventSource. Teardown taking the same lock therefore serializes with notification, clears owner context and completes before event-source detach/release. This replaces the earlier timeout/quarantine design that could leave the old context permanently registered.

The DPU vblank helper uses the same lock-held short-notify contract. Unregister phase 1 clears cb/ctx under that lock; phase 2 still reports whether the *entire ISR tail* drained. A false tail-drain result is logged, not called a successful ISR drain, but it no longer means the detached notification context is referenced.

Canonical Apple XNU sources establish that interruptOccurred -> signalWorkAvailable only takes the work-to-do spinlock and wakes a thread, without workloop gate acquisition or sleeping. removeEventSource synchronously uses the workloop gate and serializes already-running actions. The earlier suspected action-after-remove UAF was rejected on this evidence rather than patched speculatively. These are reference-source semantics, not validation of the exact 24A446 binary/SDK.

The pinned external GopFramebuffer caller is adapted with exact anchors; source drift fails closed. Its generated stop method is compiled in a host fixture with mock workloop/event-source objects, not the full target class.

### D. Surface table/lock initialization

Watch table and lock are built as a pair under the existing global initialization lock, published only after both succeed, with release/acquire publication. Either allocation failing leaves no partial published state and permits a later retry. Unpublished allocations are rolled back. Both target-macro branches are exercised by host fixtures; the actual OPD2515 target macro remains unverified.

## Build reachability and fail-closed cache reuse

Warm builds do not rebuild the external display/GPU/DPU group. A version-2 full-build receipt must bind five source/header inputs, the build recipe, four actual final objects, the force-loaded late archive, any compatibility archive and ordered per-member digests before warm staging writes anything. Missing, stale, damaged, wrongly named or partially recorded products are refused.

The adapted caller is `NativeLegacyDisplay.late.o` after constructor-section stripping, **not** its pre-strip `.o`. Receipt and strict audit now reference the same stripped bytes entering the archive. Native display audit uses existing limits; no stack ceiling was raised. A source-recipe/mock test exercises the actual strip function/output naming and ensures audit/archive/receipt agree. Synthetic BSD ar parsing/negative tests do not establish that a real Apple archive links correctly. An old warm tree requires a full board build; this is intentional, not a cache-repair workaround.

## Offline validation

Final acceptance runs GCC, Clang and Clang UBSan. Main fixture results per configuration:

- GPU cleanup/watch: 107 checks, zero failures.
- Encoder delivery: 749 checks, zero failures.
- Encoder submission: 735; decoder queue: 669; surface: 9, all zero failures.
- Display watch: 37; DPU vblank: 15; generated caller teardown fixture passes.
- Existing audio, motion/HID, pump and VP9 regressions pass (4,096 capture windows and 481 publication lengths).

A common-invariant probe against real baseline/new emitEncoded slices fails 14 assertions on the baseline and passes the candidate. Its dynamic ACK checks make totals 64 versus 69; the desired invariants themselves are unchanged. GCC and Clang UBSan probes agree. GPU baseline OOM red results and revised green results are retained separately. Repeated deterministic host tests are not independent hardware validations. ASan is not counted.

```sh
python3 tests/host/run.py
CC=clang CXX=clang++ python3 tests/host/run.py
CC=clang CXX=clang++ UBSAN=1 python3 tests/host/run.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/host/build_inputs.py
bash -n scripts/cloud-build-next.sh scripts/cloud-build-kernel-only.sh
git diff --check
```

## Unpassed target gates

1. Full Apple SDK/XNU translation-unit compile/link; exact target macro, object stack/MMIO/segment audits, final archive/kernel membership and source identity. The newly audited display object may reveal an existing target-budget failure; do not weaken the gate without separate evidence.
2. Exact 24A446 lock/interrupt API semantics and actual scheduling/IRQ latency, sleep/wake, repeated display teardown/reprobe under GPU/DPU load.
3. Real transport ACK behavior, partial/disconnected sends, Iris ERROR timestamps/multiple capture buffers, Main 10 fallback, OOM, drain and VideoToolbox session recreation.
4. Real IOSurface consumer timeout/error semantics and intentional retained-page safety.
5. Same-device controlled frame pacing, power, app use and official App Store authorization/download/install/launch. No measured speedup or newly working app is asserted.

Reference source URLs (read 2027-01-01):
- https://github.com/apple-oss-distributions/xnu/blob/main/iokit/Kernel/IOWorkLoop.cpp
- https://github.com/apple-oss-distributions/xnu/blob/main/iokit/Kernel/IOCommandGate.cpp
- https://github.com/apple-oss-distributions/xnu/blob/main/iokit/Kernel/IOInterruptEventSource.cpp
- https://github.com/apple-oss-distributions/xnu/blob/main/iokit/Kernel/IOEventSource.cpp
- https://docs.kernel.org/userspace-api/media/v4l/buffer.html
