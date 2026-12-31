#!/usr/bin/env python3
"""Run board code on a host without XNU, an Apple SDK, a device or network."""
import os
import platform
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FLAGS = ['-O2', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter']


def main():
    with tempfile.TemporaryDirectory() as tmp:
        build = Path(tmp)
        # Types and clock/lock behavior are in pump.cpp. Keep native barriers on ARM64.
        pump = (ROOT / 'package/Opd2515Audio27.cpp').read_text()
        if platform.machine() not in ('arm64', 'aarch64'):
            pump = pump.replace('__asm__ volatile("dmb ish" ::: "memory");',
                                '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
        (build / 'pump-body.inc').write_text(pump)
        for name in ('IOKit/IOBufferMemoryDescriptor.h', 'IOKit/IOLib.h', 'IOKit/IOLocks.h',
                     'libkern/c++/OSMetaClass.h', 'kern/clock.h', 'kern/thread.h', 'mach/kmod.h'):
            path = build / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        # Build the real C callbacks, replacing OS-dependent diagnostics and types only.
        hal = (ROOT / 'hal/ShengAudioPlugIn.c').read_text()
        def part(start, end):
            i = hal.index(start)
            return hal[i:hal.index(end, i)]
        (build / 'callbacks.inc').write_text(
            part('static UInt32 gIoUsers;', 'static Float64 gHostTicksPerFrame;').split(';', 1)[1] +
            part('static AudioStreamBasicDescription format(', '#define REPLY(') +
            part('static const Float32 kMinDb', 'static OSStatus SetPropertyData(') +
            part('static inline int16_t toS16(', 'static OSStatus EndIOOperation('))
        hid = (ROOT / 'package/NativeHidInput.cpp').read_text()
        bridge = (ROOT / 'package/Opd2515InputBridge.cpp').read_text()
        sns = (ROOT / 'package/Opd2515Sensors.cpp').read_text()
        def cut(text, start, end):
            i = text.index(start)
            return text[i:text.index(end, i)]
        # Substitute a host memory barrier for the ARM instruction; no device I/O.
        touch = (cut(hid, '    uint32_t lastSeq=', '    // One finger set') +
                 cut(hid, '    // One finger set', '    // No periodic sender') +
                 cut(hid, '    uint32_t deferTouch()', '    // The button driver') +
                 cut(hid, '    struct SensorSample', '    static void motionNotify(') +
                 cut(hid, '    static void tick(OSObject *owner', '\npublic:'))
        (build / 'hid.inc').write_text(touch.replace('__asm__ volatile("dmb ish":::"memory");',
                                                    '__atomic_thread_fence(__ATOMIC_SEQ_CST);'))
        (build / 'slot.inc').write_text(cut(sns, 'struct SnsSlot {', 'struct SensorState {'))
        (build / 'bridge.inc').write_text(
            cut(sns, 'extern "C" uint32_t opd2515_sensors_get_motion(', 'extern "C" int opd2515_sensors_set_als_enable') +
            cut(bridge, 'volatile uint32_t gAccelGeneration', '// motion-test-29: the sinks') +
            cut(bridge, 'void native_accel_set_sink(', '// All callers are in thread context.') +
            cut(bridge, 'struct LegacyDelivery {', 'static void sensorHidBridgeThread('))
        vt = (ROOT / 'package/qcom_iris/kernel/VtHost.cpp').read_text()
        (build / 'vp9.inc').write_text(cut(vt, 'bool parameterSets(Session *s,', '// --- Messages to the guest'))
        (build / 'encoder-view.inc').write_text(cut(vt, 'struct SurfaceView {', 'constexpr uint32_t LockResultBytes'))
        (build / 'encoder.inc').write_text(cut(vt, '// The oldest frame not yet fed,', '// One SEI message'))
        (build / 'queue.inc').write_text(cut(vt, 'int refuseFrame(Session *s,', '\n}  // namespace'))
        if os.environ.get('UBSAN') == '1':
            FLAGS.extend(['-fsanitize=undefined,float-cast-overflow', '-fno-sanitize-recover=all'])
        failed = []
        for source in sorted((*HERE.glob('*.cpp'), *HERE.glob('*.c'))):
            cpp = source.suffix == '.cpp'
            compiler = os.environ.get('CXX', 'c++') if cpp else os.environ.get('CC', 'cc')
            exe = build / source.stem
            subprocess.run([compiler, '-std=c++17' if cpp else '-std=c11', *FLAGS,
                            '-I', build, '-I', ROOT / 'package', '-I', ROOT / 'hal',
                            source, '-o', exe, '-lm', '-pthread'], check=True)
            if subprocess.run([exe], timeout=20).returncode:
                failed.append(source.name)
        if failed:
            raise SystemExit(f'failed: {failed}')


if __name__ == '__main__':
    main()
