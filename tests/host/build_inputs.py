#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the actual warm cache script with a synthetic tree and payload."""
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def make_ar(entries):
    """Minimal BSD-style ar writer (always uses #1/ long names)."""
    blob = bytearray(b'!<arch>\n')
    for name, body in entries:
        raw = name.encode()
        pad = (-len(raw)) % 8
        padded = raw + b'\0' * pad
        content = padded + body
        header = (('#1/%d' % len(padded)).ljust(16).encode() +
                  b'0'.ljust(12) + b'0'.ljust(6) + b'0'.ljust(6) +
                  b'100644'.ljust(8) + str(len(content)).encode().ljust(10) + b'`\n')
        assert len(header) == 60 and len(content) < 10 ** 10
        blob += header + content + (b'\n' if len(content) & 1 else b'')
    return bytes(blob)


def manifest_of(entries):
    return [[name, hashlib.sha256(body).hexdigest()] for name, body in entries]


def main(root):
    names = ('BootWatchdogPolicy.c', 'HidInputProbe.cpp', 'NativeHidInput.cpp', 'Opd2515InputBridge.cpp',
             'Opd2515MotionHid.h', 'Opd2515Sensors.cpp', 'Opd2515Audio27.cpp', 'ShengAudioAbi.h',
             'qcom_iris/kernel/VtHost.cpp', 'Opd2515AgxAccelerator.cpp', 'Opd2515AgxSurface.h',
             'Opd2515AgxBoHold.h', 'Opd2515AgxNmFallback.h',
             'Opd2515GpuProbe.cpp', 'LegacyDisplayProbe.cpp', 'Opd2515DisplayWatch.h',
             'Opd2515DpuProbe.cpp', 'Opd2515DisplayProto.h',
             'qcom_iris/kernel/encoder_delivery.h')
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
        full_names = ('Opd2515GpuProbe.cpp', 'LegacyDisplayProbe.cpp', 'Opd2515DisplayWatch.h',
                      'Opd2515DpuProbe.cpp', 'Opd2515DisplayProto.h')
        def digest(p):
            return hashlib.sha256(p.read_bytes()).hexdigest()
        for name in full_names:
            (kits / name).write_bytes((t / 'package' / name).read_bytes())
        objects = t / 'build/native-legacy-display'
        objects.mkdir(parents=True)
        object_names = ('NativeLegacyDisplay.late.o', 'LegacyDisplayProbe.o',
                        'Opd2515GpuProbe.o', 'Opd2515DpuProbe.o')
        object_entries = []
        for name in object_names:
            body = b'synthetic target object ' + name.encode()
            (objects / name).write_bytes(body)
            object_entries.append((name, body))
        # Synthetic ar archive in real BSD ar format, including a skipped symdef.
        late_entries = [('__.SYMDEF SORTED', b'\0' * 12), *object_entries]
        late_path = objects / 'libNativeLegacyDisplay.late.a'
        late_path.write_bytes(make_ar(late_entries))
        compat_path = objects / 'libNativeLegacyDisplay.a'
        receipt_path = kits / 'display-watch-build.json'
        receipt = dict(
            version=2,
            inputs={n: digest(t / 'package' / n) for n in full_names},
            recipe_sha256=digest(t / 'scripts/build-opd2515-legacy-display-27.py'),
            objects={n: digest(objects / n) for n in object_names},
            archives={late_path.name: digest(late_path)},
            archive_manifest={late_path.name: manifest_of(late_entries[1:])},
        )
        audio = kits / 'Opd2515Audio27.cpp'
        video = kits / 'qcom_iris/kernel/VtHost.cpp'

        def rejected(rcpt, why):
            receipt_path.write_text(json.dumps(rcpt))
            call('stage', kits, good=False)
            if audio.read_bytes() != b'warm old':
                raise AssertionError('rejected stage wrote trees: ' + why)

        call('stage', kits, good=False)  # no full-build evidence
        receipt_path.write_text(json.dumps(receipt))
        # Old version-1 schema must no longer pass.
        rejected(dict(copy.deepcopy(receipt), version=1), 'version 1 accepted')
        for key in ('archives', 'archive_manifest'):
            bad = copy.deepcopy(receipt)
            del bad[key]
            rejected(bad, 'missing ' + key)
        bad = copy.deepcopy(receipt); bad['recipe_sha256'] = '0' * 64
        rejected(bad, 'recipe')
        bad = copy.deepcopy(receipt); del bad['inputs'][full_names[-1]]
        rejected(bad, 'missing input key')
        bad = copy.deepcopy(receipt); del bad['objects'][object_names[-1]]
        rejected(bad, 'missing object key')
        for name in full_names:
            bad = copy.deepcopy(receipt); bad['inputs'][name] = '0' * 64
            rejected(bad, 'input digest ' + name)
        for name in object_names:
            bad = copy.deepcopy(receipt); bad['objects'][name] = '0' * 64
            rejected(bad, 'object digest ' + name)
        bad = copy.deepcopy(receipt); bad['objects']['extra.o'] = '0' * 64
        rejected(bad, 'extra object')
        bad = copy.deepcopy(receipt); bad['archives'][late_path.name] = '0' * 64
        rejected(bad, 'archive digest')
        bad = copy.deepcopy(receipt); bad['archives']['extra.a'] = '0' * 64
        rejected(bad, 'extra archive')
        bad = copy.deepcopy(receipt)
        bad['archive_manifest'][late_path.name][0][1] = '0' * 64
        rejected(bad, 'manifest digest')
        bad = copy.deepcopy(receipt)
        bad['archive_manifest'][late_path.name] = bad['archive_manifest'][late_path.name][:-1]
        rejected(bad, 'manifest missing DPU member')
        bad = copy.deepcopy(receipt); bad['archive_manifest']['extra.a'] = []
        rejected(bad, 'extra manifest')
        for name in (*full_names,):
            p = kits / name
            original = p.read_bytes()
            p.write_bytes(original + b'stale')
            call('stage', kits, good=False)
            assert audio.read_bytes() == b'warm old'
            p.write_bytes(original)
        for name in object_names:
            p = objects / name
            original = p.read_bytes()
            p.write_bytes(original + b'corrupt')
            call('stage', kits, good=False)
            assert audio.read_bytes() == b'warm old'
            p.write_bytes(original)
        # Archive file corruption and internally consistent-but-wrong archives.
        original_late = late_path.read_bytes()
        late_path.write_bytes(original_late + b'corrupt')
        rejected(receipt, 'tampered archive bytes')
        late_path.unlink()
        rejected(receipt, 'missing late archive')
        missing_dpu = [e for e in late_entries if e[0] != 'Opd2515DpuProbe.o']
        late_path.write_bytes(make_ar(missing_dpu))
        bad = copy.deepcopy(receipt)
        bad['archives'][late_path.name] = digest(late_path)
        bad['archive_manifest'][late_path.name] = manifest_of(missing_dpu[1:])
        rejected(bad, 'archive missing DPU member')
        stale_entries = [e for e in late_entries if e[0] != 'Opd2515DpuProbe.o']
        stale_entries.append(('Opd2515DpuProbe.o', b'stale DPU object bytes'))
        late_path.write_bytes(make_ar(stale_entries))
        bad = copy.deepcopy(receipt)
        bad['archives'][late_path.name] = digest(late_path)
        bad['archive_manifest'][late_path.name] = manifest_of(stale_entries[1:])
        rejected(bad, 'stale DPU archive member')
        late_path.write_bytes(original_late)

        # Optional compatibility archive: existence must match receipt binding.
        compat_entries = [('__.SYMDEF', b'\0' * 8), *object_entries]
        compat_path.write_bytes(make_ar(compat_entries))
        rejected(receipt, 'unbound compat archive present')
        bound = copy.deepcopy(receipt)
        bound['archives'][compat_path.name] = digest(compat_path)
        bound['archive_manifest'][compat_path.name] = manifest_of(compat_entries[1:])
        receipt_path.write_text(json.dumps(bound))
        call('stage', kits)  # valid late + bound compat archive
        assert audio.read_bytes() == (t / 'package/Opd2515Audio27.cpp').read_bytes()
        original_compat = compat_path.read_bytes()
        compat_path.write_bytes(original_compat + b'corrupt')
        call('stage', kits, good=False)
        compat_path.unlink()
        call('stage', kits, good=False)  # bound but now missing
        compat_path.write_bytes(make_ar(compat_entries))
        bad = copy.deepcopy(bound)
        bad['archive_manifest'][compat_path.name][0][1] = '0' * 64
        receipt_path.write_text(json.dumps(bad))
        call('stage', kits, good=False)
        compat_path.unlink()
        receipt_path.write_text(json.dumps(receipt))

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
                     'package/Opd2515GpuProbe.cpp', 'package/LegacyDisplayProbe.cpp',
                     'package/Opd2515DisplayWatch.h', 'package/Opd2515DpuProbe.cpp',
                     'package/Opd2515DisplayProto.h', 'package/qcom_iris/kernel/encoder_delivery.h',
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
    print('warm build: v2 receipt inputs/objects/archives/manifest, stale reuse, payload and ABI mismatch cases passed (synthetic mock, not target object audit)')
    from surface_build import main as surface_build
    surface_build(root)
    from display_build import main as display_build
    display_build(root)


if __name__ == '__main__':
    main(Path(__file__).resolve().parents[2])
