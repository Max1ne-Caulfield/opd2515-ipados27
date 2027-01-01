# Driver and app-compatibility candidate — 2026-12-31

**Status: host-tested SOURCE CANDIDATE. No new boot image or device result.**

- Fork: https://github.com/qoomezhu/opd2515-ipados27
- Branch: `perf/opd2515-drivers-apps`
- Upstream baseline: `526ec18e09118be53be183c4ce2d06bb3bc7fd2d`

This work is restricted to normal audio/input/video handling and incremental-build correctness. It does not modify authentication, DRM, signing, boot security, account services or the display/GPU scheduler. Upstream screenshots, hardware status and benchmark claims remain **upstream reports**, not measurements independently reproduced for this fork.

## Changes and why they matter

### Audio: unnecessary wakeups and incomplete/stale buffers

- The kernel audio worker waits on a lock-protected event while playback is stopped. StartOutput wakes it under the same lock. Active playback retains its original 10 ms cadence; this does not claim lower active latency.
- Each output period copies the available prefix and silences only the unavailable suffix. Previously a partially published normal-playback period could be discarded in full. Ring wrap uses at most two copies/clears rather than per-frame cursor work.
- The HAL computes volume gain when the control changes, not once per output callback. Silent/nonfinite samples do not corrupt previously mixed samples.
- Capture distinguishes samples still in the ring from overwritten history and not-yet-published data. Missing regions become silence instead of stale microphone samples. Discontinuous microphone restart clears old ring contents; oversized pushes preserve the newest ring window.
- Fixed-format streams reject layouts that the callbacks cannot consume (integer PCM, planar stereo, wrong bytes/frame, etc.). `IsActive` now reports and applies its state. Invalid volume/sample-time inputs are bounded.
- Output publication cannot regress when a smaller horizon finishes later. This is **not** proof of concurrent PCM mixing safety: the shared-ring protocol and AudioServer callback serialization still need device examination.

Expected beneficiaries: short UI sounds, recording/voice apps, apps probing stream formats or toggling stream activity. Their actual pass/fail status is pending.

### Input: deliver changes, preserve retries

- The default legacy accelerometer route uses the existing coherent motion snapshot instead of independently read telemetry fields. It shares the split route's axis/unit conversion. This resolves the software inconsistency; physical left/right and gravity direction still need a mounted-device test.
- Legacy motion delivery is deduplicated by successful sample, orientation and sink generation. A failed report is retried rather than marked delivered. Display-rotation state updates even before a sensor sink is registered.
- Odd/changing touch snapshots and an unattached event driver now request bounded retries. Previously a final finger lift could return without arranging another event. Contact identities and explicit tip-up reports remain unchanged.
- Fast retries back off to the regular one-second tick; they must not starve digitizer registration checks or a composite button release. No new always-on 8 ms polling loop.
- Both ends of the internal accelerometer callback change to return delivery status. **Rebuild the matching driver pair together.** No change to the shared audio ABI or motion report descriptors.

Expected beneficiaries: drawing, multi-touch gestures, orientation consumers and motion-aware apps. No CoreMotion or auto-rotation device pass is claimed.

### VP9: preserve declared color information

- For a version-1 `vpcC` record with zero initialization-data length, import its CICP primaries, transfer function, matrix and full-range bit when not already specified by `colr`.
- Explicit `nclx` has precedence, including limited range. An `nclc` declaration retains its color fields; `vpcC` may supply range. Short/legacy records are not read beyond their bounds.
- Uses the existing Iris conversion/decoder path. It does not add codecs, certify HDR output, improve measured decode throughput or enable protected streaming.

Reference: [VP Codec ISO Media File Format Binding](https://www.webmproject.org/vp9/mp4/), accessed 2026-12-31. Fixture literals are from original one-frame FFmpeg `color`/libvpx-vp9 encodes: 8-bit BT.709 full range and 10-bit BT.2020/PQ full range, without depending on an optional `colr` atom.

### Build: prevent silently testing old code

- Both warm build entry points stage all affected kernel sources, including audio and Iris VtHost. The incremental archive update now replaces those objects, not only the previous HID/sensor set.
- `driver-inputs.py` validates the complete stage list and unchanged shared audio ABI before writing. Identical files retain their modification times.
- Reuse requires both a source-input fingerprint and the exact output-kernel digest, as well as the original static gate. A gate-only old artifact, modified source or modified output cannot match.
- This is a **board-delta cache**, not a complete dependency graph for external XNU trees, headers, toolchains or environment flags. Use `FORCE_KERNEL_REBUILD=1` after those change. Interrupted staging is recoverable by rerunning but is not a filesystem transaction.
- The kernel-only entry point intentionally **does not rebuild the HAL**. Applying audio HAL changes requires the existing authorized userland build/deployment path as well. No cloud build was dispatched here.

## Reproduce host validation

From the repository root, with Python 3, GCC or Clang, and a POSIX shell:

```sh
python3 tests/host/run.py
CC=clang CXX=clang++ python3 tests/host/run.py
CC=clang CXX=clang++ UBSAN=1 python3 tests/host/run.py
python3 tests/host/build_inputs.py
bash -n scripts/cloud-build-next.sh scripts/cloud-build-kernel-only.sh
git diff --check
```

The harness extracts the actual changed functions into temporary translation units; it does not substitute reimplemented driver algorithms. OS types, scheduling, matching and reports are simulated. It does **not** compile the complete Apple HAL/XNU translation units. ARM barriers are retained on ARM64; a host barrier substitutes the ARM instruction on other architectures.

Verified locally on Alpine/aarch64: GCC 14.2 and Clang 19, including Clang UBSan (`undefined,float-cast-overflow`). Coverage includes 4,096 capture windows against an independent linear reference, all 481 period-prefix lengths, overflow/underflow boundaries, partial writes, short sounds and stop cancellation; 100 unchanged motion snapshots produce zero extra reports; failed reports, sink reattach, touch lift and timer/checkpoint arbitration; real `vpcC` atom fixtures and `colr` precedence; source/payload/ABI cache mismatch rejection.

ASan could not start in the local iSH address space (shadow-memory mapping unavailable). It is **not** recorded as passed. Simulated locks and time are not a thread-race, PAC, IOKit matching or device power-management proof. A manual host-only GitHub workflow is supplied; local results do not imply that it has run remotely.

## Required next gate — no device results yet

| Area | Device exercise | Status |
|---|---|---|
| Build/link | Matching authorized Mac SDK and warm tree; compile full affected TUs, run existing object/segment gates | Pending |
| Audio | UI clicks; overlap playback/recording; route change; mute/gain; suspend/wake; idle wakeups; underrun counters | Pending |
| Touch | Rapid final lift, 10 contacts, drawing, pinch/edge gestures, lock/wake, attach delay | Pending |
| Motion | Four physical orientations, gravity signs, first/late consumer attach, CoreMotion access | Pending |
| Video | Files/Safari/local player VP9 SDR full/limited range and 10-bit PQ; inspect negotiated metadata and actual rendering | Pending |
| Apps | Record exact app+OS versions, actions, errors/crash logs and old/new paired observations | Pending |
| Performance | Same device, workload, thermal/battery state and repeated baseline/candidate measurements | Pending |

Retain the previous working payload and data backup. Do not overwrite a known-good installation with an unbuilt source candidate. Keep `main` at the upstream baseline while validating this branch. Source rollback is to the baseline above; this does not undo any later device writes. No upstream PR, image release, firmware download, flash, account action or device erase was performed as part of this change.
