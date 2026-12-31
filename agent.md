# OPD2515 driver/app optimization working tree

## Scope and entry points

- Upstream: Max1ne-Caulfield/opd2515-ipados27; baseline `526ec18e09118be53be183c4ce2d06bb3bc7fd2d`.
- Fork: qoomezhu/opd2515-ipados27; current candidate branch `perf/opd2515-video-pipeline` (base `1e1d6dc`).
- Design/evidence and pending gates: `docs/DRIVER-APP-OPTIMIZATION.md`, `docs/VIDEO-PIPELINE-OPTIMIZATION.md`, `docs/APP-STORE-DEVICE-GATES.md`.
- Offline validation: `python3 tests/host/run.py` and `python3 tests/host/build_inputs.py`.
- This candidate is ordinary I/O/color/build work. Do not expand into authentication, DRM or security-bypass changes as part of this task.
- No Apple SDK/full target build or tablet test has been performed. Do not label the candidate bootable or claim measured app/performance results.

## Change ledger

### 2027-01-01 — four failure-path groups, local source candidate

- Base/rollback: `735566461e26627493c84e0e5f18bb9986b318bf`; no remote push, PR update, cloud/firmware build or tablet write. See `docs/DRIVER-FAILURE-PATHS-20270101.md`; prior video checkpoint documentation is retained as historical evidence.
- Modified `package/Opd2515AgxAccelerator.cpp`: zero-allocation close via BO-table ownership transfer and lock-external releases; table/lock all-or-none initialization and rollback, preserving intentional TLB/fence page retention.
- Modified `package/qcom_iris/kernel/VtHost.cpp`; added `encoder_delivery.h`: bounded receipt/failure accounting, stack-backed frame error fallback, no blind retry after unknown sends, metadata OOM propagation, pending-frame/sticky reopen protection and failed drain handling. DPB transaction snapshots moved into Session, and generation-aware ACK commit preserves newer properties.
- Modified `package/{Opd2515GpuProbe.cpp,LegacyDisplayProbe.cpp,Opd2515DisplayProto.h}`; added `Opd2515DisplayWatch.h`: IRQ-safe owner/arm/notify serialization with a fixed non-sleeping callback contract. DPU phase-1 ctx retirement is distinct from whole ISR-tail drain. Generated fixed display caller tears down notification before event-source detach/release.
- Modified `scripts/{build-opd2515-legacy-display-27.py,driver-inputs.py}`: v2 receipt binds five inputs, four final objects, late/compat archives and ordered members. Final stripped `NativeLegacyDisplay.late.o` is the common audit/archive/receipt object; existing budgets unchanged. Warm staging refuses before writes if the full-build receipt is stale/missing.
- Added `tests/host/{gpu_cleanup.cpp,encoder_delivery.cpp,display_watch.cpp,display_teardown.cpp,display_vblank.cpp,display_build.py}`; modified `tests/host/{run.py,encoder.cpp,build_inputs.py}`. Three-config final acceptance is recorded externally in the delivery evidence: GPU107, delivery749, submission735, queue669, surface9, watch37, vblank15; generated teardown and prior regressions pass. Cache/ar/recipe tests use mocks; the real baseline/new receipt probe has 14 baseline failures and zero candidate failures. Source SHA manifests bind the logs; no ASan pass claimed.
- Updated `README.md` and video checkpoint cross-link; added the new failure-path report. Canonical XNU source disproved one suspected post-remove workloop-action race; no speculative fix or claimed exact SDK validation.
- Remaining: full SDK/target object+stack+link audits, exact target macros/API semantics, real IRQ/VPU/transport/IOSurface/VT recovery, tablet performance/power/apps and official Store installation. Local source rollback is not device recovery.


### 2026-12-31 — video/pipeline host-tested source checkpoint

- Base/rollback: `1e1d6dc09992d374943e8080ea5e37f99361658a`; branch `perf/opd2515-video-pipeline`. Previous candidate is in the fork's main and upstream PR #3; neither remote head was changed in this round. A source revert is not device recovery.
- Modified `package/qcom_iris/kernel/VtHost.cpp`: exact whole-NAL validation/all-or-none decoder publication; shared encoder format/plane/capacity/overflow validation; deterministic padding and no VPU submission after failed copies; one error and frame/slot reclamation. Synchronous validation and frame publication share the session lock. Traced ordinary qbuf errors to exits before HFI write-index publication.
- Modified `package/Opd2515AgxSurface.h`: propagate writer timeout to signal result and do not signal false completion; preserve bounded CPU-lock behavior. External IOSurface error consumption remains a target gate.
- Modified `scripts/driver-inputs.py`, `scripts/incr-compile-drivers.py`: stage/hash accelerator source/local headers and build/audit dependencies, compile/strip the existing late member, audit before archive replacement. Explicit input allowlist, not all project/toolchain inputs; no actual target object was generated.
- Added `tests/host/{queue.cpp,encoder.cpp,surface.cpp,surface_build.py}`; modified `tests/host/{run.py,build_inputs.py}`. GCC 14.2, Clang 19 and Clang UBSan each pass decoder 669, encoder 735, surface 9 checks and all previous audio/HID/pump/VP9 regressions. Original encoder safe subset: 158 checks, 49 failures; new API/extreme-pointer cases excluded from that old run. Cache negatives and mock compile/strip/audit-before-archive, shell syntax, AST and whitespace checks pass. ASan not counted.
- Updated `README.md`; added `docs/VIDEO-PIPELINE-OPTIMIZATION.md`, `docs/APP-STORE-DEVICE-GATES.md`. Official App Store flow remains unverified; primary Apple support sources checked 2026-12-31. Inherited login claims conflict. No account action, protected IPA/DRM/signature/authentication implementation changes or secrets collected.
- Not done: full SDK compile/link, target stack/object gates, real archive inspection, IOSurface/VPU/device runtime, wake callback/BO OOM follow-ups, performance/app results or Store installation. No firmware/cloud workflow/flash, remote push/PR update or service mutation performed.

### 2026-12-31 — driver/app candidate

- Modified `hal/ShengAudioPlugIn.c`, `package/Opd2515Audio27.cpp`: idle event wait, clipped capture/output windows, format/activity validation, control-side gain, partial audio periods and bounded mic ring copies. Shared ABI retained.
- Modified `package/NativeHidInput.cpp`, `Opd2515InputBridge.cpp`, `Opd2515Sensors.cpp`: coherent legacy motion/dedup/delivery status, shared conversion and bounded touch retries; preserve matching checkpoints and composite release timer.
- Modified `package/qcom_iris/kernel/VtHost.cpp`: VP9 v1 color/range metadata fallback with explicit colr precedence.
- Modified `scripts/cloud-build-{next,kernel-only}.sh`, `scripts/incr-compile-drivers.py`; added `scripts/driver-inputs.py`: stage/recompile changed audio/video drivers and bind warm output reuse to source+payload digests. External-tree/toolchain changes still require forced rebuild.
- Added `tests/host/{audio.c,pump.cpp,hid.cpp,video.cpp,run.py,build_inputs.py}`; added a manual-only `.github/workflows/host-regressions.yml`. No firmware build or remote workflow dispatched.
- Updated `README.md`; added `docs/DRIVER-APP-OPTIMIZATION.md` to separate inherited upstream claims from this fork's evidence.
- Validation: GCC 14.2, Clang 19 and Clang UBSan all four host programs pass; 4,096 capture windows, 481 period-prefix lengths, motion dedup/retry/reattach, touch lift and shared tick, VP9 fixtures, plus cache/ABI negative cases pass. Shell syntax, Python AST and whitespace checks pass. ASan cannot start in local iSH (shadow mapping failure), not counted as passed.
- Rollback: candidate kept separate from main; original baseline retained in Git. No target install, firmware release, upstream PR or production service mutation. Revert source changes or use the baseline; a source revert is not a device recovery operation.
