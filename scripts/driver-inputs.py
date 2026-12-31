#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage the board delta and bind warm kernel reuse to this checkout's inputs.

This is not a cache for arbitrary XNU trees; use FORCE_KERNEL_REBUILD=1 when
changing the external tree or toolchain. No staging, compilation or upload on import.
"""
import argparse
import hashlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ('BootWatchdogPolicy.c', 'HidInputProbe.cpp', 'NativeHidInput.cpp',
           'Opd2515InputBridge.cpp', 'Opd2515MotionHid.h', 'Opd2515Sensors.cpp',
           'Opd2515Audio27.cpp', 'ShengAudioAbi.h', 'qcom_iris/kernel/VtHost.cpp',
           'Opd2515AgxAccelerator.cpp', 'Opd2515AgxSurface.h',
           'Opd2515AgxBoHold.h', 'Opd2515AgxNmFallback.h')
BUILD = ('board.toml', 'scripts/cloud-build-next.sh', 'scripts/cloud-build-kernel-only.sh',
         'scripts/driver-inputs.py', 'scripts/incr-compile-drivers.py',
         'scripts/apply-incremental-xnu-fixes.py', 'scripts/driver_obj_audit.py',
         'scripts/build-opd2515-legacy-display-27.py')


def fingerprint(root):
    h = hashlib.sha256()
    for name in (*BUILD, *('package/' + item for item in SOURCES)):
        h.update(name.encode() + b'\0')
        h.update(hashlib.sha256((root / name).read_bytes()).digest())
    return h.hexdigest()


def stage(root, kits):
    # Headers shared with non-rebuilt consumers must match the base tree.
    if (kits / 'ShengAudioAbi.h').read_bytes() != (root / 'package/ShengAudioAbi.h').read_bytes():
        raise SystemExit('Warm audio ABI differs; use the full board build')
    inputs = [(kits / name, (root / 'package' / name).read_bytes()) for name in SOURCES]
    for target, data in inputs:
        if not target.is_file():
            raise SystemExit(f'Incomplete warm tree: {target}')
    for target, data in inputs:
        if target.read_bytes() != data:
            target.write_bytes(data)


def stamp(kernel, key):
    digest = hashlib.sha256()
    with kernel.open('rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            digest.update(block)
    return f'{key} {digest.hexdigest()}\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action', choices=('stage', 'key', 'check', 'record'))
    parser.add_argument('path', type=Path, nargs='?')
    parser.add_argument('key', nargs='?')
    args = parser.parse_args()
    if args.action == 'key':
        print(fingerprint(ROOT))
        return
    if not args.path:
        parser.error('missing kits directory or kernel path')
    if args.action == 'stage':
        stage(ROOT, args.path)
        return
    if args.key != fingerprint(ROOT):
        raise SystemExit('Board inputs changed; rebuild required')
    # Keep the receipt outside kernel/: only release payloads go there.
    record = args.path.parent.parent / 'driver-inputs.sha256'
    if args.action == 'check' and not record.is_file():
        raise SystemExit('Missing board receipt')
    expected = stamp(args.path, args.key)
    if args.action == 'record':
        record.write_text(expected)
    elif record.read_text() != expected:
        raise SystemExit('No matching board input/kernel pair')


if __name__ == '__main__':
    main()
