#!/usr/bin/env python3
"""Run board code on a host without XNU, an Apple SDK, a device or network."""
import ast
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
        (build / 'encoder-delivery.inc').write_text(
            cut(vt, '__attribute__((noinline)) bool plistLeaf(', '// Efds:') +
            cut(vt, '// One entry of an atom dictionary', '// Eemt: one coded frame') +
            cut(vt, '// Eemt: one coded frame', 'int setEncControl(Session *s, uint32_t cid') +
            cut(vt, 'Session::Frame *findFrame(Session *s, int64_t frame)', 'int encoderCommand(Session *s, uint32_t command)') +
            cut(vt, '// Encoder frame ring admission', '// efrm: the frame') +
            cut(vt, "// ecfr's answer", '// A CAPTURE buffer left the device.') +
            cut(vt, '// Reopening must not erase frames', "// The encoder's iris media session") +
            cut(vt, '// A CAPTURE buffer left the device.', 'void encoderWorkerMain(') +
            cut(vt, '// Frames still in the encoder ring when the session is torn down', 'void teardown(Session *s)'))
        acc = (ROOT / 'package/Opd2515AgxAccelerator.cpp').read_text()
        (build / 'gpu_cleanup_bo.inc').write_text(
            cut(acc, 'void\nAGXDeviceUserClient::unmapAll(bool wait)', "/* the GPU's way down (agx_clients_lock held)") +
            cut(acc, 'bool\nAGXDeviceUserClient::shut(void)', 'IOReturn\nAGXDeviceUserClient::clientClose') +
            cut(acc, 'void\nAGXDeviceUserClient::free(void)', "/* a CPU-map token's buffer") +
            cut(acc, 'AGXBo *\nAGXDeviceUserClient::find(uint64_t handle)', '/* a free slot, the table grown when full') +
            cut(acc, 'IOReturn\nAGXDeviceUserClient::clientMemoryForType(', 'IOReturn\nAGXDeviceUserClient::run(uint32_t'))
        (build / 'gpu_cleanup_watch.inc').write_text(cut(acc, 'static uint32_t\nagx_surface_watch(', '/* `gpu cpulock'))
        # Compile the exact stop method emitted for the pinned external display.
        stage_tree = ast.parse((ROOT / 'scripts/build-opd2515-legacy-display-27.py').read_text())
        stop_methods = [node.args[1].value for node in ast.walk(stage_tree)
                        if isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
                        and node.func.id == 'replace' and len(node.args) > 1
                        and isinstance(node.args[1], ast.Constant) and isinstance(node.args[1].value, str)
                        and 'void stopFenceWake()' in node.args[1].value]
        assert len(stop_methods) == 1
        (build / 'display-stop.inc').write_text(stop_methods[0].split('    bool presentNotDue(')[0])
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
