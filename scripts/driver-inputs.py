#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Stage the board delta and bind warm kernel reuse to this checkout's inputs.

This is not a cache for arbitrary XNU trees; use FORCE_KERNEL_REBUILD=1 when
changing the external tree or toolchain. No staging, compilation or upload on import.
"""
import argparse
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ('BootWatchdogPolicy.c', 'HidInputProbe.cpp', 'NativeHidInput.cpp',
           'Opd2515InputBridge.cpp', 'Opd2515MotionHid.h', 'Opd2515Sensors.cpp',
           'Opd2515Audio27.cpp', 'ShengAudioAbi.h', 'qcom_iris/kernel/VtHost.cpp',
           'qcom_iris/kernel/encoder_delivery.h',
           'Opd2515AgxAccelerator.cpp', 'Opd2515AgxSurface.h',
           'Opd2515AgxBoHold.h', 'Opd2515AgxNmFallback.h',
           'Opd2515GpuProbe.cpp', 'LegacyDisplayProbe.cpp', 'Opd2515DisplayWatch.h',
           'Opd2515DpuProbe.cpp', 'Opd2515DisplayProto.h')
FULL_BUILD_SOURCES = ('Opd2515GpuProbe.cpp', 'LegacyDisplayProbe.cpp', 'Opd2515DisplayWatch.h',
                      'Opd2515DpuProbe.cpp', 'Opd2515DisplayProto.h')
DISPLAY_OBJECTS = ('NativeLegacyDisplay.late.o', 'LegacyDisplayProbe.o',
                   'Opd2515GpuProbe.o', 'Opd2515DpuProbe.o')
LATE_ARCHIVE = 'libNativeLegacyDisplay.late.a'
COMPAT_ARCHIVE = 'libNativeLegacyDisplay.a'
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


def ar_manifest(path):
    data = path.read_bytes()
    if not data.startswith(b'!<arch>\n'):
        raise ValueError('not an ar archive')
    entries, pos = [], 8
    while pos < len(data):
        if pos + 60 > len(data):
            raise ValueError('truncated ar header')
        header = data[pos:pos + 60]
        if header[58:60] != b'`\n':
            raise ValueError('bad ar header')
        size = int(header[48:58].decode('ascii').strip())
        body = data[pos + 60:pos + 60 + size]
        if len(body) != size:
            raise ValueError('truncated ar member')
        pos += 60 + size + (size & 1)
        name = header[:16].decode('ascii', 'replace').rstrip()
        if name.startswith('#1/'):
            n = int(name[3:])
            if n > len(body):
                raise ValueError('truncated ar long name')
            name = body[:n].rstrip(b'\0').decode('ascii')
            body = body[n:]
        elif name in ('/', '//'):
            continue
        else:
            name = name.rstrip('/')
        if name.startswith('__.SYMDEF'):
            continue
        if not name:
            raise ValueError('empty ar member name')
        entries.append([name, hashlib.sha256(body).hexdigest()])
    return entries


def stage(root, kits):
    # The external display, GPU bridge and DPU vblank helper are not compiled by
    # the warm helper. Refuse before writing anything unless a full-build receipt
    # binds every input, loose object, force_load/optional archive and the exact
    # archive member manifest.
    try:
        receipt = json.loads((kits / 'display-watch-build.json').read_text())
        expected = {name: hashlib.sha256((root / 'package' / name).read_bytes()).hexdigest()
                    for name in FULL_BUILD_SOURCES}
        recipe = hashlib.sha256((root / 'scripts/build-opd2515-legacy-display-27.py').read_bytes()).hexdigest()
        out = kits.parents[1] / 'build/native-legacy-display'
        archives = receipt['archives']
        manifest = receipt['archive_manifest']
        allowed = {LATE_ARCHIVE, COMPAT_ARCHIVE}
        archive_names = set(archives) if isinstance(archives, dict) else set()
        valid = (receipt['version'] == 2 and receipt['inputs'] == expected and
                 receipt['recipe_sha256'] == recipe and
                 set(receipt['objects']) == set(DISPLAY_OBJECTS) and
                 all(hashlib.sha256((out / name).read_bytes()).hexdigest() == receipt['objects'][name]
                     for name in DISPLAY_OBJECTS) and
                 archive_names <= allowed and LATE_ARCHIVE in archive_names and
                 (COMPAT_ARCHIVE in archive_names) == (out / COMPAT_ARCHIVE).is_file() and
                 all(hashlib.sha256((out / name).read_bytes()).hexdigest() == archives[name]
                     for name in archive_names) and
                 set(manifest) == archive_names and
                 all(ar_manifest(out / name) == manifest[name] for name in archive_names) and
                 isinstance(manifest[LATE_ARCHIVE], list) and
                 {entry[0]: entry[1] for entry in manifest[LATE_ARCHIVE]}.items() >= {
                     name: receipt['objects'][name] for name in DISPLAY_OBJECTS}.items() and
                 all((kits / name).read_bytes() == (root / 'package' / name).read_bytes()
                     for name in FULL_BUILD_SOURCES))
    except (OSError, ValueError, KeyError, TypeError, IndexError, AttributeError):
        valid = False
    if not valid:
        raise SystemExit('Display callback inputs/objects/archives lack a matching full-build receipt; use the full board build')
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
