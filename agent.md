# OPD2515 driver/app optimization working tree

## Scope and entry points

- Upstream: Max1ne-Caulfield/opd2515-ipados27; baseline `526ec18e09118be53be183c4ce2d06bb3bc7fd2d`.
- Fork: qoomezhu/opd2515-ipados27; candidate branch `perf/opd2515-drivers-apps`.
- Design/evidence and pending gates: `docs/DRIVER-APP-OPTIMIZATION.md`.
- Offline validation: `python3 tests/host/run.py` and `python3 tests/host/build_inputs.py`.
- This candidate is ordinary I/O/color/build work. Do not expand into authentication, DRM or security-bypass changes as part of this task.
- No Apple SDK/full target build or tablet test has been performed. Do not label the candidate bootable or claim measured app/performance results.

## Change ledger

### 2026-12-31 — driver/app candidate

- Modified `hal/ShengAudioPlugIn.c`, `package/Opd2515Audio27.cpp`: idle event wait, clipped capture/output windows, format/activity validation, control-side gain, partial audio periods and bounded mic ring copies. Shared ABI retained.
- Modified `package/NativeHidInput.cpp`, `Opd2515InputBridge.cpp`, `Opd2515Sensors.cpp`: coherent legacy motion/dedup/delivery status, shared conversion and bounded touch retries; preserve matching checkpoints and composite release timer.
- Modified `package/qcom_iris/kernel/VtHost.cpp`: VP9 v1 color/range metadata fallback with explicit colr precedence.
- Modified `scripts/cloud-build-{next,kernel-only}.sh`, `scripts/incr-compile-drivers.py`; added `scripts/driver-inputs.py`: stage/recompile changed audio/video drivers and bind warm output reuse to source+payload digests. External-tree/toolchain changes still require forced rebuild.
- Added `tests/host/{audio.c,pump.cpp,hid.cpp,video.cpp,run.py,build_inputs.py}`; added a manual-only `.github/workflows/host-regressions.yml`. No firmware build or remote workflow dispatched.
- Updated `README.md`; added `docs/DRIVER-APP-OPTIMIZATION.md` to separate inherited upstream claims from this fork's evidence.
- Validation: GCC 14.2, Clang 19 and Clang UBSan all four host programs pass; 4,096 capture windows, 481 period-prefix lengths, motion dedup/retry/reattach, touch lift and shared tick, VP9 fixtures, plus cache/ABI negative cases pass. Shell syntax, Python AST and whitespace checks pass. ASan cannot start in local iSH (shadow mapping failure), not counted as passed.
- Rollback: candidate kept separate from main; original baseline retained in Git. No target install, firmware release, upstream PR or production service mutation. Revert source changes or use the baseline; a source revert is not a device recovery operation.
