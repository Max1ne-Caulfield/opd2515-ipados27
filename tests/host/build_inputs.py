#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the actual warm cache script with a synthetic tree and payload."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main(root):
    names = ('BootWatchdogPolicy.c', 'HidInputProbe.cpp', 'NativeHidInput.cpp', 'Opd2515InputBridge.cpp',
             'Opd2515MotionHid.h', 'Opd2515Sensors.cpp', 'Opd2515Audio27.cpp', 'ShengAudioAbi.h',
             'qcom_iris/kernel/VtHost.cpp', 'Opd2515AgxAccelerator.cpp', 'Opd2515AgxSurface.h',
             'Opd2515AgxBoHold.h', 'Opd2515AgxNmFallback.h')
    with tempfile.TemporaryDirectory() as tmp:
        t = Path(tmp)
        for name in ('board.toml', 'scripts/cloud-build-next.sh', 'scripts/driver-inputs.py',
                     'scripts/apply-incremental-xnu-fixes.py', 'scripts/incr-compile-drivers.py',
                     'scripts/cloud-build-kernel-only.sh', 'scripts/build-opd2515-legacy-display-27.py',
                     'scripts/driver_obj_audit.py',
                     *('package/' + name for name in names)):
            out = t / name
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes((root / name).read_bytes())
        cli = [sys.executable, str(t / 'scripts/driver-inputs.py')]

        def call(*args, good=True):
            proc = subprocess.run([*cli, *args], capture_output=True, text=True, timeout=5)
            assert (proc.returncode == 0) == good, (args, proc.stdout, proc.stderr)
            return proc.stdout.strip()

        kits = t / 'kits/opd2515'
        for name in names:
            out = kits / name
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes((t / 'package' / name).read_bytes() if name.endswith('.h') else b'warm old')
        audio = kits / 'Opd2515Audio27.cpp'
        video = kits / 'qcom_iris/kernel/VtHost.cpp'
        audio.write_bytes(b'warm old')
        video.unlink()
        call('stage', kits, good=False)
        assert audio.read_bytes() == b'warm old'  # verify all inputs before writing any
        video.touch()
        abi = kits / 'ShengAudioAbi.h'
        abi.write_bytes(b'incompatible ABI')
        call('stage', kits, good=False)
        assert audio.read_bytes() == b'warm old'
        abi.write_bytes((t / 'package/ShengAudioAbi.h').read_bytes())
        call('stage', kits)
        assert audio.read_bytes() == (t / 'package/Opd2515Audio27.cpp').read_bytes()
        assert video.read_bytes() == (t / 'package/qcom_iris/kernel/VtHost.cpp').read_bytes()
        os.utime(video, (1, 1))
        call('stage', kits)
        assert video.stat().st_mtime == 1  # do not dirty exact matches

        kernel = t / 'out/kernel/kernel-staged.macho'
        kernel.parent.mkdir(parents=True)
        kernel.write_bytes(b'fixture never booted')
        key = call('key')
        call('check', kernel, key, good=False)
        call('record', kernel, key)
        call('check', kernel, key)
        assert list(kernel.parent.iterdir()) == [kernel]
        payload = kernel.read_bytes()
        kernel.write_bytes(payload + b'changed')
        call('check', kernel, key, good=False)
        kernel.write_bytes(payload)
        for name in ('board.toml', 'scripts/incr-compile-drivers.py',
                     'scripts/cloud-build-kernel-only.sh', 'scripts/build-opd2515-legacy-display-27.py',
                     'scripts/driver_obj_audit.py',
                     'package/NativeHidInput.cpp', 'package/Opd2515Audio27.cpp',
                     'package/Opd2515AgxAccelerator.cpp', 'package/Opd2515AgxSurface.h',
                     'package/Opd2515AgxBoHold.h', 'package/Opd2515AgxNmFallback.h',
                     'package/qcom_iris/kernel/VtHost.cpp'):
            p = t / name
            original = p.read_bytes()
            p.write_bytes(original+b'\nmodified')
            new_key = call('key')
            assert key != new_key
            call('check', kernel, key, good=False)
            call('check', kernel, new_key, good=False)
            p.write_bytes(original)
        call('check', kernel, key)
    print('warm build: no stale reuse; source, payload and ABI mismatch cases passed')
    from surface_build import main as surface_build
    surface_build(root)


if __name__ == '__main__':
    main(Path(__file__).resolve().parents[2])
