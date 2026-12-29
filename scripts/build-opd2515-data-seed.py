#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Create or reuse an OPD2515 iPadOS 27.0.1 (24A446) DBRDISK1 APFS Data seed.

Requires macOS (hdiutil) to mount the decrypted OS DMG read-only and run
UniXNU/scripts/make-data-seed.py. Emits a JSON summary {data_ramdisk, uuid,
bytes, sha256} on stdout and writes <output>.json alongside the seed so CI
can bind CONFIG_XNU_OWNER_DATA_VOLUME_UUID before building the kernel.
"""
import argparse
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
import uuid
from contextlib import contextmanager
from pathlib import Path

BLOCK = 4096
SEED_SCHEMA_VERSION = 2


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        while chunk := stream.read(8 << 20):
            digest.update(chunk)
    return digest.hexdigest()


@contextmanager
def os_mount(image: Path, work: Path):
    info = plistlib.loads(subprocess.check_output(['hdiutil', 'info', '-plist']))
    for entry in info.get('images', []):
        if Path(entry.get('image-path', '')).resolve() != image.resolve():
            continue
        if entry.get('writeable', True):
            raise SystemExit(f'{image} is already attached writable')
        mounts = [
            Path(item['mount-point'])
            for item in entry.get('system-entities', [])
            if item.get('mount-point') and (Path(item['mount-point']) / 'sbin/launchd').is_file()
        ]
        if len(mounts) == 1:
            yield mounts[0]
            return
    mount = work / 'os-mount'
    mount.mkdir()
    attached = plistlib.loads(subprocess.check_output([
        'hdiutil', 'attach', '-readonly', '-nobrowse', '-mountpoint', str(mount),
        '-plist', str(image),
    ]))
    device = attached['system-entities'][0]['dev-entry']
    try:
        yield mount
    finally:
        subprocess.run(['hdiutil', 'detach', device], check=True, capture_output=True)


def seed_uuid(unixnu: Path, path: Path) -> str:
    packed = unixnu / 'drivers/DarwinBoot/Test/packed_ramdisk.py'
    if not packed.is_file():
        raise SystemExit(f'missing {packed}; run unixnu fetch first')
    sys.path.insert(0, str(packed.parent))
    import packed_ramdisk
    _, extents = packed_ramdisk.regions(path.read_bytes())
    identities = set()
    for _, data in extents:
        for at in range(0, len(data), BLOCK):
            block = data[at:at + BLOCK]
            if block[32:36] == b'APSB':
                identities.add(str(uuid.UUID(bytes=bytes(block[240:256]))).upper())
    if len(identities) != 1:
        raise SystemExit(f'{path}: expected 1 APFS volume UUID, found {sorted(identities)}')
    return identities.pop()


def report(path: Path, identity: str) -> dict:
    result = {
        'data_ramdisk': str(path),
        'uuid': identity,
        'bytes': path.stat().st_size,
        'sha256': sha256_file(path),
        'schema_version': SEED_SCHEMA_VERSION,
    }
    path.with_suffix(path.suffix + '.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result))
    return result


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--unixnu', type=Path, required=True, help='UniXNU checkout')
    parser.add_argument('--os-image', type=Path, help='OS disk image or .aea from unixnu ipsw fetch OS')
    parser.add_argument('--output', type=Path, required=True, help='Output DBRDISK1 file path')
    parser.add_argument('--gib', type=int, default=64, help='APFS Data container size in GiB')
    parser.add_argument('--build', default='24A446', help='Apple iPadOS build ID')
    parser.add_argument('--skip-setup', action='store_true')
    parser.add_argument('--if-missing', action='store_true', help='Reuse existing seed and only emit JSON')
    parser.add_argument('--min-schema', type=int, default=SEED_SCHEMA_VERSION)
    args = parser.parse_args()

    unixnu = args.unixnu.resolve()
    output = args.output.resolve()
    sidecar = output.with_suffix(output.suffix + '.json')
    if output.is_file():
        identity = seed_uuid(unixnu, output)
        digest = sha256_file(output)
        if sidecar.is_file():
            previous = json.loads(sidecar.read_text())
            schema = int(previous.get('schema_version', 0))
            if schema < args.min_schema:
                raise SystemExit(f'{output}: schema_version {schema} < required {args.min_schema}')
            if previous.get('sha256') and previous['sha256'] != digest:
                raise SystemExit(f'{output}: SHA-256 mismatch against {sidecar}')
        elif args.if_missing or args.min_schema > 1:
            raise SystemExit(f'{output}: missing schema sidecar {sidecar}')
        report(output, identity)
        return 0
    if args.if_missing:
        raise SystemExit(f'{output}: missing and --if-missing was given')
    if not args.os_image:
        raise SystemExit('--os-image is required when creating a new Data seed')

    image = args.os_image.resolve()
    if image.suffix == '.aea':
        sys.path.insert(0, str(unixnu / 'scripts'))
        from unixnu.ipsw import decrypt_aea
        image = decrypt_aea(image)

    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='opd2515-data-', dir=output.parent) as td:
        work = Path(td)
        with os_mount(image, work) as mount:
            candidate = work / 'data.dbr'
            command = [
                sys.executable, str(unixnu / 'scripts/make-data-seed.py'),
                str(mount), str(candidate), '--gib', str(args.gib), '--build', args.build,
            ]
            if args.skip_setup:
                command.append('--skip-setup')
            subprocess.run(command, check=True)
        staged = output.with_suffix(output.suffix + '.new')
        shutil.copyfile(candidate, staged)
        os.replace(staged, output)
    report(output, seed_uuid(unixnu, output))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
