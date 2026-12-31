# OPD2515 driver/app optimization working tree

## Scope and entry points

- Upstream: Max1ne-Caulfield/opd2515-ipados27; baseline `526ec18e09118be53be183c4ce2d06bb3bc7fd2d`.
- Fork: qoomezhu/opd2515-ipados27; current candidate branch `perf/opd2515-video-pipeline` (base `1e1d6dc`).
- Design/evidence and pending gates: `docs/DRIVER-APP-OPTIMIZATION.md`, `docs/VIDEO-PIPELINE-OPTIMIZATION.md`, `docs/APP-STORE-DEVICE-GATES.md`.
- Offline validation: `python3 tests/host/run.py` and `python3 tests/host/build_inputs.py`.
- This candidate is ordinary I/O/color/build work. Do not expand into authentication, DRM or security-bypass changes as part of this task.
- No Apple SDK/full target build or tablet test has been performed. Do not label the candidate bootable or claim measured app/performance results.

## Change ledger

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
