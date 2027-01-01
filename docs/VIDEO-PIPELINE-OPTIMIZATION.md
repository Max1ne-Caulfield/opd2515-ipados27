# Video and display-pipeline source candidate — 2026-12-31

> Historical checkpoint. The four failure-path follow-ups and stronger archive receipt are addressed by the [2027-01-01 local candidate](DRIVER-FAILURE-PATHS-20270101.md); the target/device gates below remain unpassed. The validation numbers on this page describe the earlier checkpoint.

## Status and scope

Base: `1e1d6dc09992d374943e8080ea5e37f99361658a`. Branch: `perf/opd2515-video-pipeline`.

**Host-tested source candidate, not a target-built or tablet-validated release.** This round does not update fork `main` or upstream PR #3, generate firmware, dispatch a cloud workflow or flash a device. Ordinary video/display I/O only; no authentication, DRM, signing or encrypted-IPA implementation changes.

## Changes

### Decoder: whole-frame publication

`package/qcom_iris/kernel/VtHost.cpp` now preflights every 1–4-byte length-prefixed NAL, rejects zero/truncated NALs and partial trailing prefixes, and computes the exact Annex B size with bounded arithmetic. Conversion rechecks source/destination bounds. Allocation failure, overflow, invalid input and full queues do not publish a prefix of a frame or prematurely commit `parametersSent`. Nonempty raw bitstreams remain passthrough.

Rejecting malformed frames is intentional. Real VideoToolbox stream compatibility, including seeking/resync and supported codecs, still needs target testing.

### Encoder: do not submit stale pixels after a failed copy

A shared `encoderLayout` validator checks recognized NV12/P010 formats, actual encoder depth (including 8→10 widening), plane count, row/height/range arithmetic, aligned OUTPUT capacity and overflow before mapping/copying. The guest entry point validates under the existing session publication lock; the worker validates again against its real OUTPUT buffer.

`copyEncoderSurface` copies active pixels and initializes row, bottom and page padding without an extra whole-frame clear. Failed layout, descriptor preparation or mapping never queues the previous contents as a new frame. Failure emits one error using the original frame ID, reclaims the reserved OUTPUT slot and retires that frame. Valid NV12, P010 and widening retain their active pixel values.

The queue-error retirement assumption was traced through `iris_media_qbuf` → `qcom_iris_session_queue_input` → `queue_buffer` / `command` → `QcomIrisDeviceSend` → `qcom_iris_core_send` → `write_locked` → `qcom_iris_queue_write`. In the checked source, error exits precede command write-index publication; after publication the chain returns success. This is a source-level contract, not firmware fault-injection evidence.

### Surface synchronization: timeout is not completion

`package/Opd2515AgxSurface.h` returns the writer wait result. Operation 9 writes that result and signals its shared event only on success. The bounded CPU-lock wait (operation 2), its timeout behavior and counters remain intact.

**Integration gate:** the consumer of `SignalRequest.result` is outside this repository. Its error/retry and event-wait behavior must be observed on the target before enabling this candidate in a device release. The host test proves only that this side no longer advertises false completion.

### Incremental-build reachability

`driver-inputs.py` now stages/hashes the accelerator source and its three local headers, plus the relevant build/audit scripts. This is an explicit input allowlist, **not a digest of all repository files or external toolchains**.

`incr-compile-drivers.py` now compiles the accelerator, applies the same existing full-build constructor-section handling, checks the exported constructor and supplies `Opd2515AgxAccelerator.late.o` to object audit and archive replacement. The member name matches the full build; merely invalidating the cache would not have replaced the old object.

Host build tests simulate compile/objcopy commands and inspect call ordering/member lists. They do not produce an Apple object, execute the target stack budget, inspect a real archive or establish that the final kernel contains these changes. Existing incremental `-Os` and full-build options are not claimed to yield identical bytes. The kernel-only path's missing receipt remains fail-closed for later cache reuse.

## Validation

The final GCC 14.2, Clang 19 and Clang UBSan runs each passed:

| New fixture | Result | What it establishes |
|---|---:|---|
| Decoder queue | 669 checks, 0 failures | Exact NAL framing, no partial publication, parameter-state commit, raw passthrough |
| Encoder | 735 checks, 0 failures | Reject/copy/drop lifecycle with simulated OS/VPU; 135 layout/reference comparisons; padding/canaries and arithmetic extremes |
| Surface | 9 checks, 0 failures | Successful completion and no signal on timeout; CPU-wait compatibility |

The pre-existing audio, HID, pump and VP9 fixtures also passed all three runs, including 4,096 capture windows and 481 publication lengths. Source/payload/ABI cache negatives, mock accelerator compile/strip and audit-before-archive checks, shell syntax, Python AST and whitespace checks passed.

A bounded subset run against the original encoder used 158 checks and failed 49 assertions. Deliberate invalid-pointer/extreme-geometry cases were excluded from that old unguarded implementation. Red results are not the final result. Repeating deterministic fixtures under three configurations is not three independent hardware validations.

Commands:

```sh
python3 tests/host/run.py
CC=clang CXX=clang++ python3 tests/host/run.py
CC=clang CXX=clang++ UBSAN=1 python3 tests/host/run.py
PYTHONDONTWRITEBYTECODE=1 python3 tests/host/build_inputs.py
bash -n scripts/cloud-build-next.sh scripts/cloud-build-kernel-only.sh
git diff --check
```

ASan could not reserve shadow memory in the earlier iSH run and is not counted as passed. No full XNU/Apple SDK translation-unit build, hardware race test, performance/power measurement or App Store install has been performed.

## Required device gates / remaining work

1. Full affected target compile/link and existing stack/object/segment audits, including the accelerator late member; verify final artifact membership and source revision.
2. Observe real IOSurface timeout/error handling, GPU completion, restart, sleep/wake and sustained display behavior. Previously reported display-wake callback replacement/reentrancy and BO-close allocation-failure risks are not changed or cleared by this round.
3. Exercise real decoder seek/resync and encoder Main 10 fallback, errors and drain/finish; verify no duplicate/late completions or output-slot reuse defects.
4. Measure paired frame pacing, power and app behavior on the same tablet/thermal state. No speedup or new app compatibility is claimed here.
5. Treat [official App Store installation](APP-STORE-DEVICE-GATES.md) as a separate, unpassed device gate. Successful driver tests do not prove account authorization, download, install or launch.

Source rollback: use the base revision or revert this round's commit. This is not a device recovery procedure; no device state was changed.
