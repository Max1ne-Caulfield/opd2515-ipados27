#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the OPD2515 iPadOS 27 (24A446) Wave 4+5 All-In-One driver archive.

Compiles, ABI-verifies, late-strips, audits, and archives:
  1. GopFramebuffer (NativeLegacyDisplay + NativeGOPPresenter + LegacyDisplayProbe)
  2. AppleKeyStoreState (NativeKeyStoreEvents + KeyStoreProbe)
  3. NativeHidInput (10-finger touch + edge gestures + consumer buttons + accel/orientation)
     + Goodix GT9966 SPI HBP + SPMI Buttons & Sensor Bridge
  4. SoftwareAES (NativeAES + SoftwareAesProbe against software-aes-24A446.json)
  5. AppleUSBXHCI Host (Opd2515XhciHost against usb-xhci-24A446.json)
  6. ArmSmmu4K + QcomIris HFI Gen2 VPU + VideoToolbox Paravirtualization (VtParavirt)
  7. SM8845P Board Suite: Adreno 829 GPU/AGX, DPU 13.0 + Backlight27, Rproc/Stage6,
     WCN7750 Wi-Fi 7 (`en0`) + AWDL (`awdl0`) + `Opd2515WifiIfnet27`,
     WCN7750 Bluetooth + `QcaBluetooth` Skywalk (`qbt_transport.c`),
     ShengAudio27 + `ShengAudioService`, PMIC-GLINK Battery + FastChg + PenChg + SMC,
     ThermalPower + HwMon + LPM + Sleep + DispCold + PcieIdle + UfsPark + PmicIrq + RTC,
     Sensors + Camera + CameraService + Flash + VideoProbe + USB + DP + VfsFw + FairPlayPager.
"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import threading

from kernel_target import ARCH, IOS_VERSION, TRIPLE, check_object

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
MACOS = os.environ.get('UNIXNU_XNU_TARGET') == 'macosx'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446' or MACOS:
    raise SystemExit('build-opd2515-legacy-display-27.py supports arm64e iPadOS 27 (24A446).')

ROOT = Path(__file__).resolve().parents[1]
KITS = ROOT / 'kits/opd2515'
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))

SCRIPT_DIR = Path(__file__).resolve().parent
ABI_PATH = SCRIPT_DIR / f'legacy-display-{BUILD}.json'
HID_ABI_PATH = SCRIPT_DIR / f'hid-device-{BUILD}.json'
AES_ABI_PATH = SCRIPT_DIR / f'software-aes-{BUILD}.json'
XHCI_ABI_PATH = SCRIPT_DIR / f'usb-xhci-{BUILD}.json'

abi = json.loads(ABI_PATH.read_text())
BASE = abi.get('base_slots', 168)
slide = int(abi['collection_slide'], 16)
slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
D, R = abi['display'], abi['request']
_MAX_WORKERS = min(8, os.cpu_count() or 4)
_LOCK = threading.Lock()


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(v, why):
    if not v:
        raise SystemExit(why)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def archive_manifest(path):
    """Return ordered [member, sha256] entries of a BSD/GNU ar archive."""
    path = Path(path)
    data = path.read_bytes()
    require(data.startswith(b'!<arch>\n'), f'Not an ar archive: {path}')
    entries, pos = [], 8
    while pos < len(data):
        require(pos + 60 <= len(data), f'Truncated ar header: {path}')
        header = data[pos:pos + 60]
        require(header[58:60] == b'`\n', f'Bad ar header: {path}')
        try:
            size = int(header[48:58].decode('ascii').strip())
        except ValueError:
            raise SystemExit(f'Bad ar member size: {path}')
        body = data[pos + 60:pos + 60 + size]
        require(len(body) == size, f'Truncated ar member: {path}')
        pos += 60 + size + (size & 1)
        name = header[:16].decode('ascii', 'replace').rstrip()
        if name.startswith('#1/'):
            try:
                name_len = int(name[3:])
            except ValueError:
                raise SystemExit(f'Bad ar long name: {path}')
            require(name_len <= len(body), f'Truncated ar long name: {path}')
            name = body[:name_len].rstrip(b'\0').decode('ascii')
            body = body[name_len:]
        elif name in ('/', '//'):
            continue
        else:
            name = name.rstrip('/')
        if name.startswith('__.SYMDEF'):
            continue
        require(name, f'Empty ar member name: {path}')
        entries.append([name, hashlib.sha256(body).hexdigest()])
    return entries


def run_parallel(tasks):
    with ThreadPoolExecutor(max_workers=_MAX_WORKERS) as ex:
        futs = [ex.submit(fn, *a) for fn, *a in tasks]
        for fut in futs:
            fut.result()


def discriminator(name):
    """clang ptrauth_string_discriminator: SipHash-2-4 with fixed key, modulo 0xffff, plus one."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)
    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = len(data) << 56 & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64 Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    commands = macho(data)['commands']
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec['va'] + offset] = (
                            found[bits & 0xffffff][0],
                            struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)]


# ---------------------------------------------------------------------------
# Compiler helpers (matched to exact XNU 12377.121.6 iokit / osfmk / bsd flags)
# ---------------------------------------------------------------------------
OBJ_ROOT = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
r_cpp = json.loads((OBJ_ROOT / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
r_c = json.loads((OBJ_ROOT / 'osfmk/DEVELOPMENT/startup.o.json').read_text().strip().rstrip(','))
bsd_json = OBJ_ROOT / 'bsd/DEVELOPMENT/kern_exec.o.json'
if not bsd_json.is_file():
    bsd_json = OBJ_ROOT / 'bsd/DEVELOPMENT/audit.o.json'
r_bsd = json.loads(bsd_json.read_text().strip().rstrip(','))


def _compile(record, src, dst, extra=(), prepend=(), werror=True, check=True):
    cmd, args, i = [], record['arguments'], 0
    while i < len(args):
        value = args[i]
        if i == 0:
            cmd.append(value)
            cmd.extend(prepend)
        elif value == record['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 1
        elif value in ('-MD', '-MMD', '-MP'):
            pass
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Wall', '-Wextra']
    if werror:
        cmd.append('-Werror')
    cmd += [
        '-Wno-unknown-warning-option', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier',
        '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-deprecated-anon-enum-enum-conversion',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-mgeneral-regs-only', '-I', str(KITS), '-I', str(KITS / 'qcom'), '-I', str(OUT), *extra,
    ]
    run(cmd, cwd=record['directory'])
    if check:
        check_object(Path(dst).read_bytes(), Path(src).name)


def compile_cpp(src, dst, extra=(), prepend=(), werror=True, check=True):
    _compile(r_cpp, src, dst, extra=extra, prepend=prepend, werror=werror, check=check)


def compile_c(src, dst, extra=(), prepend=(), werror=True, check=True):
    _compile(r_c, src, dst, extra=extra, prepend=prepend, werror=werror, check=check)


def compile_bsd_c(src, dst, extra=(), prepend=(), werror=True, check=True):
    _compile(r_bsd, src, dst, extra=extra, prepend=prepend, werror=werror, check=check)


def strip_late_ctor(llvm_bin, obj_path, src_name, dst_path=None):
    dst = Path(dst_path) if dst_path else Path(obj_path).with_suffix('.late.o')
    ctor = '__GLOBAL__sub_I_' + src_name
    run([llvm_bin / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=' + ctor, obj_path, dst])
    require(any(n == ctor and k & 1 and k & 14 for n, _, k in object_symbols(dst.read_bytes())),
            f'Missing late initializer {ctor} in {dst.name}')
    return dst


sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
macos_sdk = Path(run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], text=True).strip())
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'


# ---------------------------------------------------------------------------
# 1. GopFramebuffer (NativeLegacyDisplay + LegacyDisplayProbe + NativeGOPPresenter)
# ---------------------------------------------------------------------------
PROTOTYPES = abi.get('prototypes', {
    'isMainDisplay': 'bool isMainDisplay()', 'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
    'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
    'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)', 'startHardware': 'bool startHardware()',
    'kickSwapQueue': 'void kickSwapQueue()', 'completeCurrentSwap': 'void completeCurrentSwap()',
    'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
    'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
    'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
    'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
    'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
    'create_default_fb_surface': 'void create_default_fb_surface()',
})
by_slot = {slot: name for name, slot in abi['methods'].items()}
PURE_TARGET = int(abi['pure_target'], 16) if 'pure_target' in abi else slots[214][0]
pure = {i for i, (t, _) in enumerate(slots) if t == PURE_TARGET}
renames = []
for base, (name, suffix) in abi['names'].items():
    mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
    slot = abi['methods'].get(base) or int(base[len('opaque'):])
    require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has the diversity of slot {slot}')
    renames.append(f'#define {base} {name}\n')
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])

header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated from {ABI_PATH.name} for arm64e iPadOS 27 (24A446).
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)


def stage_display(original):
    """Adapt the pinned GopFramebuffer in OUT. Never map SM8550 MDP registers on SM8845P."""
    text = original

    def replace(old, new, until=None):
        nonlocal text
        require(text.count(old) == 1, f'GopFramebuffer anchor changed: {old[:80]}')
        if until:
            start = text.index(old)
            old = text[start:text.index(until, start)]
        text = text.replace(old, new, 1)

    replace('extern "C" void native_adreno_register_display_wake(void (*cb)(void *ctx),void *ctx) __attribute__((weak_import));',
            'extern "C" bool native_adreno_register_display_wake(void (*cb)(void *ctx),void *ctx);\n'
            'extern "C" bool native_adreno_teardown_display_watch(void *ctx);')
    replace('        auto *d=static_cast<NativeLegacyDisplay *>(ctx);\n'
            '        if(d && d->fenceWakeSource)d->fenceWakeSource->interruptOccurred(nullptr,nullptr,0);',
            '        auto *irq=static_cast<IOInterruptEventSource *>(ctx);\n'
            '        if(irq)irq->interruptOccurred(nullptr,nullptr,0);')
    replace('        if(gopFenceIrq && &native_adreno_register_display_wake) {', '        if(gopFenceIrq) {')
    replace('                    native_adreno_register_display_wake(&NativeLegacyDisplay::fenceWakeCallback,this);',
            '                    if(!native_adreno_register_display_wake(&NativeLegacyDisplay::fenceWakeCallback,fenceWakeSource)) {\n'
            '                        fenceWakeSource->disable();loop->removeEventSource(fenceWakeSource);\n'
            '                        OSSafeReleaseNULL(fenceWakeSource);\n'
            '                    }')
    replace('    bool presentNotDue(const OriginalLegacySwapRequest *request)', '''    void stopFenceWake() {
        auto *irq=fenceWakeSource;
        if(!irq)return;
        // Contract: the watch callback is the fixed non-sleeping fenceWakeCallback
        // notification, run under the watch lock. Teardown takes that lock, so it
        // returns only after the in-flight notification has drained and the
        // callback/context are cleared. Callback ctx is this event source, never
        // the display owner, so removeEventSource below drains owner actions
        // before the owner is freed.
        const bool detached=native_adreno_teardown_display_watch(irq);
        auto *loop=getWorkLoop();
        if(loop)loop->retain(); // Remove may drop the work loop's last reference.
        irq->disable();
        if(loop)loop->removeEventSource(irq);
        if(detached){irq->release();if(loop)loop->release();}
        else IOLog("opd2515: display teardown mismatch; detached source/workloop retained\\n");
        // A refused teardown is not a successful drain. Both objects stay pinned
        // on that fail-closed path; no spin loop or freed-owner access.
        fenceWakeSource=nullptr;
    }
    bool presentNotDue(const OriginalLegacySwapRequest *request)''')
    replace('        if(&native_adreno_register_display_wake)native_adreno_register_display_wake(nullptr,nullptr);\n'
            '        if(fenceWakeSource){fenceWakeSource->disable();if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(fenceWakeSource);OSSafeReleaseNULL(fenceWakeSource);}',
            '        stopFenceWake();')
    replace('    void free() override {stopVsync();', '    void free() override {stopFenceWake();stopVsync();')
    replace('extern "C" __attribute__((weak)) unsigned native_legacy_refresh_hz', '''extern "C" {
unsigned native_legacy_refresh_hz(void);
bool opd2515_scanout_start(void);
bool opd2515_dpu_flip(uint32_t, uint32_t);
bool opd2515_dpu_flushed(void);
void opd2515_dpu_direct_undo(void);
int opd2515_dpu_vblank_register(void (*)(void *), void *);
void opd2515_dpu_vblank_arm(bool);
bool opd2515_dpu_vblank_teardown(void);
bool opd2515_gpu_agx_up(void);
}
''', '// The unchanged original setDisplayRefreshProperties')
    replace('    // Direct scanout state, used on the work loop only.', '', '    struct DirectSlot')
    replace('    IOMemoryMap *mdpMap=', '', '    uint64_t *directPages')
    replace('        if(!directBoot && mdp &&', '', '        if(entry==shownSlot)')
    replace('    static constexpr uint32_t kVig[2]', '''    static constexpr uint32_t kBootIova=0xfc800000U,kBootStride=6720;
    IOInterruptEventSource *panelIrq=nullptr;
    uint64_t lastTick=0;
    static void panelWake(void *ctx) {
        static_cast<IOInterruptEventSource *>(ctx)->interruptOccurred(nullptr,nullptr,0);
    }
    static void panelFired(OSObject *owner,IOInterruptEventSource *,int) {
        auto *d=static_cast<NativeLegacyDisplay *>(owner);
        if(!d->vsyncArmed || !d->vsyncTimer || !d->panelIrq)return;
        if(mach_absolute_time()-d->lastTick<d->vsyncInterval/2)return;
        d->vsyncTimer->cancelTimeout();
        d->vsyncTick();
    }
    void startPanelIrq(IOWorkLoop *loop) {
        unsigned enabled=0;
        if(!vsyncTimer || !PE_parse_boot_argn("dpu-hw-vblank",&enabled,sizeof(enabled)) || !enabled)return;
        auto *irq=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::panelFired);
        if(!irq)return;
        if(loop->addEventSource(irq)!=kIOReturnSuccess){irq->release();return;}
        if(opd2515_dpu_vblank_register(&NativeLegacyDisplay::panelWake,irq)!=0){
            loop->removeEventSource(irq);irq->release();return;
        }
        panelIrq=irq;
        irq->enable();
        if(vsyncArmed)opd2515_dpu_vblank_arm(true);
    }
    void stopPanelIrq() {
        if(!panelIrq)return;
        opd2515_dpu_vblank_arm(false);
        // Phase 1 clears the notify under the vblank IRQ lock, so the callback
        // context (panelIrq) is no longer reachable even if the full ISR tail
        // (inFlightIsr) has not drained within the bounded Phase 2 wait.
        const bool tailDrained=opd2515_dpu_vblank_teardown();
        panelIrq->disable();
        if(auto *loop=getWorkLoop())loop->removeEventSource(panelIrq);
        if(!tailDrained)IOLog("opd2515: vblank ISR tail undrained; notify context safe to detach\\n");
        panelIrq->release();
        panelIrq=nullptr;
    }
''', '    static void fenceWakeCallback')
    replace('        if(mode<2 || !&native_ufs_dpu_map', '''        if(mode<2 || !primary || !bootMapping || bootMapping->getPhysicalAddress()!=kBootIova ||
           !&native_ufs_dpu_map || !&native_ufs_dpu_state)return;
''', '        directPages=static_cast')
    replace('        if(!mdpMap || !directPages', '''        const bool fenceAdded=fenceTimer && loop->addEventSource(fenceTimer)==kIOReturnSuccess;
        const bool latchAdded=latchTimer && loop->addEventSource(latchTimer)==kIOReturnSuccess;
        if(!directPages || !fenceAdded || !latchAdded || !opd2515_scanout_start()) {
            if(latchAdded)loop->removeEventSource(latchTimer);
            if(fenceAdded)loop->removeEventSource(fenceTimer);
            OSSafeReleaseNULL(latchTimer);OSSafeReleaseNULL(fenceTimer);
''', '            if(directPages){IOFreeData')
    replace('        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());',
            '        startPanelIrq(loop);\n'
            '        // Wipe early DarwinBoot / kernel text in 0xfc800000 to solid OLED black once DPU direct scanout takes over\n'
            '        // so lock/wake blank transitions can never flash stale boot console text.\n'
            '        // IMPORTANT: bootMapping maps IODeviceMemory (Device-nGnRE / uncached). Never call bzero()/memset() here:\n'
            '        // XNU arm64 _bzero executes `dc zva` which raises an Unaligned kernel data abort (DFSC=0x21) on Device memory.\n'
            '        if(bootMapping && bootMapping->getVirtualAddress() && bootMapping->getLength()>=uint64_t(kBootStride)*2520u) {\n'
            '            const uintptr_t va=static_cast<uintptr_t>(bootMapping->getVirtualAddress());\n'
            '            const size_t bytes=size_t(kBootStride)*2520u;\n'
            '            if((va&7u)==0 && (bytes&7u)==0) {\n'
            '                auto *p=reinterpret_cast<volatile uint64_t *>(va);\n'
            '                for(size_t i=0,n=bytes/sizeof(uint64_t);i<n;++i)p[i]=0;\n'
            '            } else if((va&3u)==0 && (bytes&3u)==0) {\n'
            '                auto *p=reinterpret_cast<volatile uint32_t *>(va);\n'
            '                for(size_t i=0,n=bytes/sizeof(uint32_t);i<n;++i)p[i]=0;\n'
            '            }\n'
            '            __asm__ volatile("dsb sy" ::: "memory");\n'
            '        }')
    replace('        for(uint32_t vig:kVig)', '''        if(!opd2515_dpu_flip(iova,stride)){directOn=false;stopPanelIrq();}
    }
''', '    // The slot that holds this surface')
    replace('        // Preserve the CPU-only backend when no GPU fence interface is linked.\n'
            '        if(!&native_adreno_surface_fence && !&native_adreno_fences_detail && !&native_adreno_fences) {\n'
            '            *outE1={};\n'
            '            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);return true;\n'
            '        }',
            '        // Preserve the CPU-only backend when no GPU fence interface is linked or before A829 is up.\n'
            '        if((!&native_adreno_surface_fence && !&native_adreno_fences_detail && !&native_adreno_fences) || !opd2515_gpu_agx_up()) {\n'
            '            disarmFenceWatch();\n'
            '            if(fenceTimer)fenceTimer->cancelTimeout();\n'
            '            *outE1={};\n'
            '            fenceFor=nullptr;\n'
            '            gpuTraceEvent(GpuTraceDisplayFence,0,traceId(request),0,0,0,0,0,0,0,4);return true;\n'
            '        }')
    replace('const uint32_t flush=mdp[kCtlFlush/4];', 'const uint32_t flush=opd2515_dpu_flushed()?0u:3u;')
    replace('        ++directClock;', '''        const uint64_t pitch=native_legacy_surface_stride(surface);
        if(pitch<kBootStride || pitch>16384 || memory->getLength()<pitch*2520)return -1;
        ++directClock;''')
    replace('if(!pa || (pa&0xfff) || !length)', 'if(!pa || (pa&0xfff) || !length || (length&0xfff))')
    replace('        vsyncArmed=true;vsyncNext=', '''        if(panelIrq)opd2515_dpu_vblank_arm(true);
        vsyncArmed=true;vsyncNext=''')
    replace('if(!vsyncWanted()){native_legacy_vsync_observed', 'if(!vsyncWanted()){if(panelIrq)opd2515_dpu_vblank_arm(false);native_legacy_vsync_observed')
    replace('        native_legacy_vsync_notify(this,now,', '''        lastTick=now;
        if(panelIrq)vsyncNext=now;
        native_legacy_vsync_notify(this,now,''')
    replace('vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);',
            'vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext+(panelIrq?vsyncInterval/2:0));')
    replace('    void stopVsync() {', '    void stopVsync() {\n        stopPanelIrq();')
    replace('            d->directOn=false;', '''            if(d->directOn)opd2515_dpu_direct_undo();
            d->directOn=false;''')
    replace('        if(logicalPM){PMstop();logicalPM=false;}\n        primary=false;', '''        if(directPages){
            for(auto &slot:directSlots)if(slot.memory){
                slot.memory->complete();OSSafeReleaseNULL(slot.memory);OSSafeReleaseNULL(slot.surface);
            }
            IOFreeData(directPages,8192*sizeof(uint64_t));directPages=nullptr;
        }
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;''')
    require('mdp[' not in text and 'mdpMap' not in text and '0xae01000' not in text, 'SM8550 display access remains')
    return text


gop_sources = ROOT / 'drivers/GopFramebuffer'
display_src = OUT / 'NativeLegacyDisplay.cpp'
display_src.write_text(stage_display((gop_sources / display_src.name).read_text()))
compile_cpp(display_src, OUT / 'NativeLegacyDisplay.o', extra=('-I', str(gop_sources)))

obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
symbols = object_symbols(raw)
compiled = object_vtable(raw, symbols, '__ZTV19NativeLegacyDisplay', len(slots))
require(all(compiled), f'Exact owned {len(slots)}-entry vtable')
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi['family_text'])) if 'family_text' in abi else range(0xfffffe000a27c000, 0xfffffe000a29a000)
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned, native = [], []
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by original family')
        native.append(i)
require(pure <= set(owned), 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
text, addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(bindings.items()):
    if name in DATA:
        addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(OUT / 'original-bindings.S').write_text(text)
(OUT / 'original-addresses.S').write_text(addresses)
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-bindings.S', '-o', OUT / 'original-bindings.o'])
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / 'original-addresses.S', '-o', OUT / 'original-addresses.o'])
late = strip_late_ctor(llvm, obj, 'NativeLegacyDisplay.cpp')

support = OUT / 'LegacyDisplaySupport27.cpp'
support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated by build-opd2515-legacy-display-27.py.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("opd2515-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("opd2515-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
extern "C" {char boot_progress_ext[8][48];}
extern "C" int boot_progress_prepare_scanout(void) {return 1;}
extern "C" void boot_progress_cancel_scanout(void) {}
extern "C" void boot_progress_stage(const char *) {}
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) {return 0;}

''' + f'''extern "C" const unsigned native_legacy_request_layout[6] = {{
    {R['rect0']}, {R['rect1']}, {R['masks']}, {R['options']}, {R['dims']}, {R['surfaces']}
}};
''')

source = KITS / 'LegacyDisplayProbe.cpp'
keystore_source = KITS / 'KeyStoreProbe.cpp'
run_parallel([
    (compile_cpp, source, OUT / 'LegacyDisplayProbe.o'),
    (compile_cpp, support, OUT / 'LegacyDisplaySupport27.o'),
    (compile_cpp, keystore_source, OUT / 'KeyStoreProbe.o'),
])
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeKeyStoreEvents'], text=True), end='')
keyevents = ROOT / 'build/apple-key-store-state'
keyevents_late = strip_late_ctor(llvm, keyevents / 'NativeKeyStoreEvents.o', 'NativeKeyStoreEvents.cpp')

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop = ROOT / 'build/native-gop-presenter'
gop_late = strip_late_ctor(llvm, gop / 'NativeGOPPresenter.o', 'NativeGOPPresenter.cpp')


# ---------------------------------------------------------------------------
# 2. NativeHidInput (Touch + Buttons + Accelerometer3D/DeviceOrientation)
# ---------------------------------------------------------------------------
hid_src = KITS / 'NativeHidInput.cpp'
require(hid_src.is_file() and HID_ABI_PATH.is_file(), 'Requires NativeHidInput.cpp and 24A446 HID ABI')
hid_ref = ROOT / 'refer/IOHIDFamily'
hid_inc = OUT / 'hid-headers/include'
for src_dir, rel in ((hid_ref / 'IOHIDFamily', 'IOKit/hid'),
                     (hid_ref / 'IOHIDSystem/IOKit/hidsystem', 'IOKit/hidsystem')):
    dst_dir = hid_inc / rel
    dst_dir.mkdir(parents=True, exist_ok=True)
    for p in sorted(src_dir.glob('*.h')):
        shutil.copyfile(p, dst_dir / p.name)
shutil.copyfile(macos_sdk / 'usr/include/TargetConditionals.h', hid_inc / 'TargetConditionals.h')
sdk_kernel = macos_sdk / 'System/Library/Frameworks/Kernel.framework/Versions/A/Headers'
hid_obj = OUT / 'NativeHidInput.o'
compile_cpp(hid_src, hid_obj,
            extra=('-DNATIVE_HID_SOURCE_API=1',),
            prepend=('-I', str(hid_inc), '-idirafter', str(sdk_kernel)))

hid_abi = json.loads(HID_ABI_PATH.read_text())
hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == PURE_TARGET}
hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
by_diversity = {}
for i, (_, d) in enumerate(hid_slots):
    by_diversity.setdefault(d, []).append(i)
slot_of = {}
hid_raw = hid_obj.read_bytes()
hid_found = object_symbols(hid_raw)
vtables = [n for n, _, k in hid_found if n.startswith('__ZTV') and k != 1 and '9MetaClassE' not in n]
for vt_name in vtables:
    for i, entry in enumerate(object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))):
        if entry and '11IOHIDDevice' in entry[0]:
            require(slot_of.setdefault(entry[0], i) == i, f'{entry[0]}: one slot in every owned vtable')
for name in sorted({n for n, _, k in hid_found if k == 1 and ('11IOHIDDevice' in n)} - set(hid_bindings)):
    if name in slot_of:
        slot = slot_of[name]
    else:
        matches = by_diversity.get(discriminator(name[1:]), [])
        require(len(matches) == 1, f'{name}: one original IOHIDDevice slot with its discriminator')
        slot = matches[0]
    require(slot not in hid_pure, f'{name}: not an abstract original slot')
    hid_bindings[name] = hid_slots[slot][0] + slide
for vt_name in vtables:
    entries = object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))
    require(all(entries), f'{vt_name}: at least the {len(hid_slots)} IOHIDDevice entries')
    for i, (name, word) in enumerate(entries):
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == hid_slots[i][1],
                f'{vt_name} slot {i} ({name}) signed with the original diversity {hid_slots[i][1]:#x}')
        if '11IOHIDDevice' in name:
            require(hid_bindings.get(name) == hid_slots[i][0] + slide, f'{vt_name} slot {i} ({name}) is the original entry')
hid_data = {'__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice'}
hid_text, hid_addresses = '.text\n.p2align 2\n', ''
for name, va in sorted(hid_bindings.items()):
    if name in hid_data:
        hid_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        hid_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        hid_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(OUT / 'hid-bindings.S').write_text(hid_text)
(OUT / 'hid-addresses.S').write_text(hid_addresses)
for stem in ('hid-bindings', 'hid-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])
hid_late = strip_late_ctor(llvm, hid_obj, 'NativeHidInput.cpp')

run_parallel([
    (compile_cpp, KITS / 'HidInputProbe.cpp', OUT / 'HidInputProbe.o'),
    (compile_c, ROOT / 'drivers/QcomGeniSpi/GeniSpi.c', OUT / 'GeniSpi.o', ('-I', str(ROOT / 'drivers/QcomGeniSpi'))),
    (compile_cpp, KITS / 'Opd2515TouchProbe.cpp', OUT / 'Opd2515TouchProbe.o', ('-I', str(ROOT / 'drivers/QcomGeniSpi'))),
    (compile_cpp, KITS / 'Opd2515InputBridge.cpp', OUT / 'Opd2515InputBridge.o'),
])
input_objects = [
    hid_late, OUT / 'hid-bindings.o', OUT / 'hid-addresses.o', OUT / 'HidInputProbe.o',
    OUT / 'GeniSpi.o', OUT / 'Opd2515TouchProbe.o', OUT / 'Opd2515InputBridge.o',
]
print(f'HID (OPD2515 iPadOS 27): {len(hid_bindings)} IOHIDDevice bindings, vtables {vtables} verified + GT9966 SPI + SPMI/Accel bridge')


# ---------------------------------------------------------------------------
# 3. SoftwareAES (NativeAES + SoftwareAesProbe against software-aes-24A446.json)
# ---------------------------------------------------------------------------
AES_OUT = OUT / 'software-aes'
AES_OUT.mkdir(parents=True, exist_ok=True)
aes_abi = json.loads(AES_ABI_PATH.read_text())
require(aes_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'AES fixture matches kernelcache')
require(int(aes_abi['instance_size'], 16) == 0x120, 'IOAESAccelerator instance size 0x120')
aes_src = KITS / 'software-aes/NativeAES.cpp'
aes_probe_src = KITS / 'SoftwareAesProbe.cpp'
run_parallel([
    (compile_cpp, aes_src, AES_OUT / 'NativeAES.o', ('-I', str(KITS / 'software-aes'), '-DNATIVE_AES_DARWIN26=1')),
    (compile_cpp, aes_probe_src, AES_OUT / 'SoftwareAesProbe.o'),
])
aes_raw = (AES_OUT / 'NativeAES.o').read_bytes()
aes_found = object_symbols(aes_raw)
aes_slots = [(int(t, 16), int(d, 16)) for t, d in aes_abi['slots']]
aes_pure = int(aes_abi.get('pure_target', '0x0'), 16)
aes_bindings = {n: int(v, 16) + slide for n, v in aes_abi['bindings'].items()}
aes_vt = '__ZTV9NativeAES'
aes_family = ('19IOCryptoAccelerator', '16IOAESAccelerator')
aes_entries = object_vtable(aes_raw, aes_found, aes_vt, len(aes_slots) + 1)
require(all(aes_entries[:len(aes_slots)]) and aes_entries[len(aes_slots)] is None,
        f'{aes_vt}: exactly the {len(aes_slots)} IOAESAccelerator entries')
aes_own = ('__ZN9NativeAES', '__ZNK9NativeAES')
for i, (name, word) in enumerate(aes_entries[:len(aes_slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == aes_slots[i][1],
            f'{aes_vt} slot {i} ({name}) signed with original diversity {aes_slots[i][1]:#x}')
    if name.startswith(aes_own):
        continue
    if any(c in name for c in aes_family):
        require(aes_slots[i][0] != aes_pure, f'{aes_vt} slot {i}: abstract original slot is implemented')
        require(aes_bindings.setdefault(name, aes_slots[i][0] + slide) == aes_slots[i][0] + slide,
                f'{aes_vt} slot {i} ({name}) is the original entry')
    else:
        require(i < BASE, f'{aes_vt} slot {i} ({name}) is a kernel method within IOService slots')
aes_used = {n for n, _, k in aes_found if k == 1 and any(c in n for c in aes_family)}
aes_used |= {e[0] for e in aes_entries[:len(aes_slots)] if not e[0].startswith(aes_own) and any(c in e[0] for c in aes_family)}
require(not (aes_used - set(aes_bindings)), f'AES imports bound: {sorted(aes_used - set(aes_bindings))}')
aes_text, aes_addresses = '.text\n.p2align 2\n', ''
for name in sorted(aes_used):
    va = aes_bindings[name]
    if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
        aes_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        aes_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        aes_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(AES_OUT / 'aes-bindings.S').write_text(aes_text)
(AES_OUT / 'aes-addresses.S').write_text(aes_addresses)
for stem in ('aes-bindings', 'aes-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', AES_OUT / f'{stem}.S', '-o', AES_OUT / f'{stem}.o'])
aes_late = strip_late_ctor(llvm, AES_OUT / 'NativeAES.o', 'NativeAES.cpp')
aes_objects = [aes_late, AES_OUT / 'aes-bindings.o', AES_OUT / 'aes-addresses.o', AES_OUT / 'SoftwareAesProbe.o']
print(f'SoftwareAES (24A446): {len(aes_used)} bindings, {aes_vt} matches {len(aes_slots)} diversities')


# ---------------------------------------------------------------------------
# 4. AppleUSBXHCI Host (Opd2515XhciHost against usb-xhci-24A446.json)
# ---------------------------------------------------------------------------
XHCI_OUT = OUT / 'usb-xhci'
XHCI_OUT.mkdir(parents=True, exist_ok=True)
xhci_abi = json.loads(XHCI_ABI_PATH.read_text())
require(xhci_abi['kernelcache_sha256'] == abi['kernelcache_sha256'], 'XHCI ABI matches kernelcache')
xhci_slots = [(int(t, 16), int(d, 16)) for t, d in xhci_abi['slots']]
xhci_methods = xhci_abi['methods']
xhci_size = int(xhci_abi['instance_size'], 16)

# Locate the three hardware override methods by signature in usb-xhci-24A446.json.
xhci_desired_power = next(m['name'] for _, m in sorted(xhci_methods.items(), key=lambda kv: int(kv[0]))
                          if m['returns'] == 'uint32_t' and m['parameters'] == '')
xhci_read64 = next(m['name'] for _, m in sorted(xhci_methods.items(), key=lambda kv: int(kv[0]))
                   if m['returns'] == 'uint64_t' and m['parameters'] == 'void *,uint32_t')
xhci_write64 = next(m['name'] for _, m in sorted(xhci_methods.items(), key=lambda kv: int(kv[0]))
                    if m['returns'] == 'void' and m['parameters'] == 'void *,uint32_t,uint64_t')

xhci_hdr = [
    '// SPDX-License-Identifier: BSD-2-Clause-Patent',
    f'// Generated from {XHCI_ABI_PATH.name} for arm64e iPadOS 27 ({BUILD}).',
    '#pragma once',
    '#include <IOKit/IOService.h>',
    f'#define XHCI_DESIRED_POWER {xhci_desired_power}',
    f'#define XHCI_READ64 {xhci_read64}',
    f'#define XHCI_WRITE64 {xhci_write64}',
    'class AppleUSBXHCI : public IOService {',
    ' OSDeclareAbstractStructors(AppleUSBXHCI)',
    f' unsigned char originalPrivate[{xhci_size:#x}-sizeof(IOService)];',
    'public:',
    ' void free() override;',
    ' bool init(OSDictionary *properties=nullptr) override;',
    ' IOReturn setProperties(OSObject *) override;',
    ' bool didTerminate(IOService *,IOOptionBits,bool *) override;',
    ' void systemWillShutdown(IOOptionBits) override;',
    ' void registerService(IOOptionBits options=0) override;',
    ' bool start(IOService *) override;',
    ' void stop(IOService *) override;',
    ' bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;',
    ' void close(IOService *,IOOptionBits options=0) override;',
    ' bool handleOpen(IOService *,IOOptionBits,void *) override;',
    ' void handleClose(IOService *,IOOptionBits) override;',
    ' bool handleIsOpen(const IOService *) const override;',
    ' bool terminate(IOOptionBits options=0) override;',
    ' bool matchPropertyTable(OSDictionary *,SInt32 *) override;',
    ' bool attach(IOService *) override;',
    ' IOWorkLoop *getWorkLoop() const override;',
    ' IOReturn message(UInt32,IOService *,void *arg=nullptr) override;',
    ' void PMstop() override;',
    ' IOReturn setPowerState(unsigned long,IOService *) override;',
    ' unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;',
    ' unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;',
    ' IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;',
    ' IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;',
]
for idx in range(BASE, len(xhci_slots)):
    m = xhci_methods[str(idx)]
    xhci_hdr.append(f' virtual {m["returns"]} {m["name"]}({m["parameters"]});')
xhci_hdr.append('};')
xhci_hdr.append(f'static_assert(sizeof(AppleUSBXHCI)=={xhci_size:#x},"Original controller instance size");')
(XHCI_OUT / 'OriginalUsbXhciABI.h').write_text('\n'.join(xhci_hdr) + '\n')

xhci_src = KITS / 'Opd2515XhciHost.cpp'
compile_cpp(xhci_src, XHCI_OUT / 'Opd2515XhciHost.o', extra=('-I', str(XHCI_OUT)))
xhci_raw = (XHCI_OUT / 'Opd2515XhciHost.o').read_bytes()
xhci_found = object_symbols(xhci_raw)
xhci_pure = int(xhci_abi['pure_target'], 16) if xhci_abi.get('pure_target') else -1
xhci_bindings = {n: int(v, 16) + slide for n, v in xhci_abi['bindings'].items()}
xhci_family = ('12AppleUSBXHCI',)
xhci_used = {n for n, _, k in xhci_found if k == 1 and any(c in n for c in xhci_family)}
xhci_vt = '__ZTV15Opd2515XhciHost'
xhci_own = ('__ZN15Opd2515XhciHost', '__ZNK15Opd2515XhciHost')
xhci_entries = object_vtable(xhci_raw, xhci_found, xhci_vt, len(xhci_slots) + 1)
require(all(xhci_entries[:len(xhci_slots)]) and xhci_entries[len(xhci_slots)] is None,
        f'{xhci_vt}: exactly the {len(xhci_slots)} AppleUSBXHCI entries')
xhci_by_div = {}
for idx, (_, div) in enumerate(xhci_slots):
    xhci_by_div.setdefault(div, []).append(idx)
xhci_override_slot = {}
for i, (name, word) in enumerate(xhci_entries[:len(xhci_slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == xhci_slots[i][1],
            f'{xhci_vt} slot {i} ({name}) signed with original diversity {xhci_slots[i][1]:#x}')
    if name.startswith(xhci_own):
        xhci_override_slot[name[len(xhci_own[0]) if name.startswith(xhci_own[0]) else len(xhci_own[1]):]] = i
    elif any(c in name for c in xhci_family):
        require(xhci_slots[i][0] != xhci_pure, f'{xhci_vt} slot {i}: abstract original slot is implemented')
        require(xhci_bindings.setdefault(name, xhci_slots[i][0] + slide) == xhci_slots[i][0] + slide,
                f'{xhci_vt} slot {i} ({name}) is the original entry')
    else:
        require(i < BASE, f'{xhci_vt} slot {i} ({name}) is a kernel method within IOService slots')
for name in sorted(xhci_used - set(xhci_bindings)):
    tail = next((name[len(q):] for q in ('__ZN12AppleUSBXHCI', '__ZNK12AppleUSBXHCI') if name.startswith(q)), None)
    if tail in xhci_override_slot:
        xhci_bindings[name] = xhci_slots[xhci_override_slot[tail]][0] + slide
    else:
        matches = xhci_by_div.get(discriminator(name[1:]), [])
        if len(matches) == 1:
            xhci_bindings[name] = xhci_slots[matches[0]][0] + slide
xhci_used.update(e[0] for e in xhci_entries[:len(xhci_slots)]
                 if not e[0].startswith(xhci_own) and any(c in e[0] for c in xhci_family))
require(not (xhci_used - set(xhci_bindings)), f'XHCI imports bound: {sorted(xhci_used - set(xhci_bindings))}')
xhci_text, xhci_addresses = '.text\n.p2align 2\n', ''
for name in sorted(xhci_used):
    va = xhci_bindings[name]
    if name.endswith('10gMetaClassE') or name.startswith('__ZTV'):
        xhci_addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
    else:
        xhci_addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        xhci_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
(XHCI_OUT / 'xhci-bindings.S').write_text(xhci_text)
(XHCI_OUT / 'xhci-addresses.S').write_text(xhci_addresses)
for stem in ('xhci-bindings', 'xhci-addresses'):
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', XHCI_OUT / f'{stem}.S', '-o', XHCI_OUT / f'{stem}.o'])
xhci_late = strip_late_ctor(llvm, XHCI_OUT / 'Opd2515XhciHost.o', 'Opd2515XhciHost.cpp')
xhci_objects = [xhci_late, XHCI_OUT / 'xhci-bindings.o', XHCI_OUT / 'xhci-addresses.o']
print(f'XHCI (24A446): {len(xhci_used)} bindings, {xhci_vt} matches {len(xhci_slots)} diversities')


# ---------------------------------------------------------------------------
# 5. ArmSmmu4K + QcomIris VPU + QcaBluetooth + All Wave 4+5 SM8845P Drivers
# ---------------------------------------------------------------------------
panel_script = KITS / 'panel_mask.py'
runpy.run_path(str(panel_script))['write_header'](OUT / 'Opd2515PanelMask.h')


def _detect_build_identity():
    env_sha = os.environ.get('OPD_BUILD_SHA', '').strip()
    env_rel = os.environ.get('OPD_BUILD_RELEASE', '').strip()
    env_bid = os.environ.get('OPD_BUILD_ID', '').strip()
    sha_val, rel_val = env_sha, env_rel
    candidates = []
    try:
        kr = KITS.resolve()
        if len(kr.parents) >= 2:
            candidates.append(kr.parents[1])
    except OSError:
        pass
    repo_used = next((r for r in candidates if (r / '.git').exists()), None)
    if repo_used is not None:
        if not sha_val:
            try:
                sha_val = subprocess.check_output(['git', '-C', str(repo_used), 'rev-parse', '--short=8', 'HEAD'],
                                                  stderr=subprocess.DEVNULL, text=True, timeout=5).strip()
            except Exception:
                pass
        if not rel_val:
            try:
                rel_val = subprocess.check_output(['git', '-C', str(repo_used), 'describe', '--tags', '--abbrev=0'],
                                                  stderr=subprocess.DEVNULL, text=True, timeout=5).strip()
            except Exception:
                pass
    sha_val = sha_val or 'wave45'
    rel_val = rel_val or 'ipados27-24A446'
    bid_val = env_bid or f'{sha_val}-ipados27'
    return sha_val, rel_val, bid_val


OPD_BUILD_SHA, OPD_BUILD_RELEASE, OPD_BUILD_ID = _detect_build_identity()

armcpu_cpp = ROOT / 'drivers/ArmCpu/ArmCpu.cpp'
sleep_flags = ('-DOPD_ARMCPU_SLEEP_POLL=1',) if armcpu_cpp.is_file() and 'armcpu_sleep_register_poll' in armcpu_cpp.read_text() else ()

SMMU4K_DIR = ROOT / 'kits/ArmSmmu4K'
if not SMMU4K_DIR.is_dir():
    SMMU4K_DIR = ROOT / 'drivers/ArmSmmu4K'
require(SMMU4K_DIR.is_dir(), f'ArmSmmu4K component missing under {ROOT}')

QCA_BT_DIR = ROOT / 'drivers/QcaBluetooth'
require((QCA_BT_DIR / 'src/qbt_transport.c').is_file(), f'QcaBluetooth component missing under {QCA_BT_DIR}')

IRIS_DIR = KITS / 'qcom_iris'
IRIS_LINUX_DIR = IRIS_DIR / 'deps/linux/drivers/media/platform/qcom/iris'
iris_c_incs = (
    '-I', str(IRIS_DIR / 'include'),
    '-I', str(IRIS_DIR / 'src'),
    '-I', str(IRIS_DIR / 'shim'),
    '-I', str(IRIS_LINUX_DIR),
    '-I', str(SMMU4K_DIR),
    '-Os',
)
iris_cpp_incs = (
    '-I', str(IRIS_DIR / 'include'),
    '-I', str(IRIS_DIR / 'kernel'),
    '-I', str(IRIS_DIR / 'shim'),
    '-I', str(IRIS_LINUX_DIR),
    '-I', str(SMMU4K_DIR),
    '-Os',
)

QCOM_DIR = KITS / 'qcom'
qcom_c_names = (
    'FatVolume.c', 'QcomMdt.c', 'QcomSmem.c', 'QcomSmp2p.c',
    'QcomQmp.c', 'QcomGlink.c', 'QcomRpmh.c', 'ShengGpr.c',
    'ShengAudioReach.c', 'GeniI2c.c',
)
smmu4k_c_names = (
    'ArmSmmu4K.c', 'ArmSmmu4KAudit.c', 'ArmSmmu4KContext.c', 'ArmSmmu4KLive.c',
    'ArmSmmu4KMmio.c', 'ArmSmmu4KProgram.c', 'ArmSmmu4KStreams.c', 'ArmSmmu4KTableMemory.c',
)
iris_c_srcs = sorted((IRIS_DIR / 'src').glob('*.c')) + [IRIS_LINUX_DIR / 'iris_vpu_buffer.c']

board_tasks = []
qcom_objs = []
for qname in qcom_c_names:
    qsrc = QCOM_DIR / qname
    qobj = OUT / f'qcom_{qsrc.stem}.o'
    board_tasks.append((compile_c, qsrc, qobj, (), (), True, True))
    qcom_objs.append(qobj)

smmu4k_objs = []
for sname in smmu4k_c_names:
    ssrc = SMMU4K_DIR / sname
    sobj = OUT / f'smmu4k_{ssrc.stem}.o'
    board_tasks.append((compile_c, ssrc, sobj, ('-I', str(SMMU4K_DIR), '-Os'), (), False, True))
    smmu4k_objs.append(sobj)

iris_objs = []
for isrc in iris_c_srcs:
    iobj = OUT / f'iris_{isrc.stem}.o'
    board_tasks.append((compile_c, isrc, iobj, iris_c_incs, (), False, True))
    iris_objs.append(iobj)

qbt_transport_src = QCA_BT_DIR / 'src/qbt_transport.c'
qbt_transport_obj = OUT / 'qbt_transport.o'
fairplay_pager_src = KITS / 'apple-auth-store/FairPlayPager.c'
fairplay_pager_obj = OUT / 'FairPlayPager.o'

board_specs = [
    # (compiler, src, dst, extra, werror)
    (compile_c, KITS / 'Opd2515Firmware.c', OUT / 'Opd2515Firmware.o', (), True),
    (compile_cpp, KITS / 'Opd2515DpuProbe.cpp', OUT / 'Opd2515DpuProbe.o', (), True),
    (compile_cpp, KITS / 'Opd2515Backlight27.cpp', OUT / 'Opd2515Backlight27.o', (), True),
    (compile_cpp, KITS / 'Opd2515GpuProbe.cpp', OUT / 'Opd2515GpuProbe.o', (), True),
    (compile_cpp, KITS / 'Opd2515AgxAccelerator.cpp', OUT / 'Opd2515AgxAccelerator.o', (), False),
    (compile_cpp, KITS / 'Opd2515Dog.cpp', OUT / 'Opd2515Dog.o', (), True),
    (compile_cpp, KITS / 'Opd2515Rproc.cpp', OUT / 'Opd2515Rproc.o', (), True),
    (compile_cpp, KITS / 'Opd2515Stage6.cpp', OUT / 'Opd2515Stage6.o', (), True),
    (compile_cpp, KITS / 'Opd2515Wifi.cpp', OUT / 'Opd2515Wifi.o', (), True),
    (compile_cpp, KITS / 'Opd2515WifiNet.cpp', OUT / 'Opd2515WifiNet.o', (), True),
    (compile_cpp, KITS / 'Opd2515WifiAwdl.cpp', OUT / 'Opd2515WifiAwdl.o', ('-Os',), True),
    (compile_cpp, KITS / 'Opd2515WifiIfnet27.cpp', OUT / 'Opd2515WifiIfnet27.o', (), True),
    (compile_cpp, KITS / 'Opd2515BtService.cpp', OUT / 'Opd2515BtService.o', (), True),
    (compile_bsd_c, KITS / 'Opd2515Bluetooth.c', OUT / 'Opd2515Bluetooth.o', ('-I', str(QCA_BT_DIR / 'include')), True),
    (compile_bsd_c, qbt_transport_src, qbt_transport_obj,
     ('-I', str(QCA_BT_DIR / 'include'), '-I', str(QCA_BT_DIR / 'src'), '-Wno-sign-compare'), False),
    (compile_cpp, KITS / 'Opd2515Audio27.cpp', OUT / 'Opd2515Audio27.o', (), True),
    (compile_cpp, KITS / 'ShengAudioService.cpp', OUT / 'ShengAudioService.o', (), True),
    (compile_cpp, KITS / 'Opd2515Battery.cpp', OUT / 'Opd2515Battery.o', (), True),
    (compile_cpp, KITS / 'Opd2515FastChg.cpp', OUT / 'Opd2515FastChg.o', (), True),
    (compile_cpp, KITS / 'Opd2515PenChg.cpp', OUT / 'Opd2515PenChg.o', (), True),
    (compile_cpp, KITS / 'Opd2515Smc.cpp', OUT / 'Opd2515Smc.o', (), True),
    (compile_cpp, KITS / 'Opd2515ThermalPower.cpp', OUT / 'Opd2515ThermalPower.o', (), True),
    (compile_cpp, KITS / 'Opd2515IdleDisplay.cpp', OUT / 'Opd2515IdleDisplay.o', (), True),
    (compile_cpp, KITS / 'Opd2515HwMon.cpp', OUT / 'Opd2515HwMon.o',
     (f'-DOPD2515_BUILD_SHA="{OPD_BUILD_SHA}"',
      f'-DOPD2515_BUILD_RELEASE="{OPD_BUILD_RELEASE}"',
      f'-DOPD2515_BUILD_ID="{OPD_BUILD_ID}"'), True),
    (compile_cpp, KITS / 'Opd2515Lpm.cpp', OUT / 'Opd2515Lpm.o', (), True),
    (compile_cpp, KITS / 'Opd2515Sleep.cpp', OUT / 'Opd2515Sleep.o', sleep_flags, True),
    (compile_cpp, KITS / 'Opd2515DispCold.cpp', OUT / 'Opd2515DispCold.o', (), True),
    (compile_cpp, KITS / 'Opd2515PcieIdle.cpp', OUT / 'Opd2515PcieIdle.o', (), True),
    (compile_cpp, KITS / 'Opd2515UfsPark.cpp', OUT / 'Opd2515UfsPark.o', (), True),
    (compile_cpp, KITS / 'Opd2515PmicIrq.cpp', OUT / 'Opd2515PmicIrq.o', (), True),
    (compile_cpp, KITS / 'Opd2515Rtc.cpp', OUT / 'Opd2515Rtc.o', (), True),
    (compile_cpp, KITS / 'Opd2515Sensors.cpp', OUT / 'Opd2515Sensors.o', (), True),
    (compile_cpp, KITS / 'Opd2515Camera.cpp', OUT / 'Opd2515Camera.o', (), True),
    (compile_cpp, KITS / 'Opd2515CameraService.cpp', OUT / 'Opd2515CameraService.o', (), True),
    (compile_cpp, KITS / 'Opd2515Flash.cpp', OUT / 'Opd2515Flash.o', (), True),
    (compile_cpp, KITS / 'Opd2515VideoProbe.cpp', OUT / 'Opd2515VideoProbe.o', iris_cpp_incs, True),
    (compile_cpp, KITS / 'Opd2515Usb.cpp', OUT / 'Opd2515Usb.o', (), True),
    (compile_cpp, KITS / 'Opd2515Dp.cpp', OUT / 'Opd2515Dp.o', (), True),
    (compile_bsd_c, KITS / 'Opd2515VfsFw.c', OUT / 'Opd2515VfsFw.o', (), True),
    (compile_bsd_c, fairplay_pager_src, fairplay_pager_obj, ('-I', str(KITS / 'apple-auth-store')), False),
    (compile_cpp, IRIS_DIR / 'kernel/IrisMedia.cpp', OUT / 'iris_IrisMedia.o', iris_cpp_incs, False),
    (compile_cpp, IRIS_DIR / 'kernel/VtHost.cpp', OUT / 'iris_VtHost.o', iris_cpp_incs, False),
    (compile_cpp, IRIS_DIR / 'kernel/VtParavirt.cpp', OUT / 'iris_VtParavirt.o', iris_cpp_incs, False),
]

for compiler, src, dst, extra, werr in board_specs:
    board_tasks.append((compiler, src, dst, extra, (), werr, True))

run_parallel(board_tasks)

# Strip __DATA,__mod_init_func and globalize __GLOBAL__sub_I_* for every OSDefineMetaClass TU.
LATE_STRIP_TARGETS = {
    'Opd2515AgxAccelerator.o': 'Opd2515AgxAccelerator.cpp',
    'Opd2515Backlight27.o': 'Opd2515Backlight27.cpp',
    'Opd2515Battery.o': 'Opd2515Battery.cpp',
    'Opd2515CameraService.o': 'Opd2515CameraService.cpp',
    'Opd2515Smc.o': 'Opd2515Smc.cpp',
    'ShengAudioService.o': 'ShengAudioService.cpp',
    'Opd2515WifiIfnet27.o': 'Opd2515WifiIfnet27.cpp',
    'iris_VtParavirt.o': 'VtParavirt.cpp',
}
late_map = {}
for obj_name, src_name in LATE_STRIP_TARGETS.items():
    late_map[obj_name] = strip_late_ctor(llvm, OUT / obj_name, src_name)

board_objects = [*qcom_objs, *smmu4k_objs, *iris_objs]
for _, _, dst, _, _ in board_specs:
    board_objects.append(late_map.get(dst.name, dst))


# ---------------------------------------------------------------------------
# 6. Pre-Archive Hard Safety Gate (driver_obj_audit.py) + Archive + Symbol Audit
# ---------------------------------------------------------------------------
def audit_driver_objects(objs):
    audit_path = SCRIPT_DIR / 'driver_obj_audit.py'
    require(audit_path.is_file(), f'Missing {audit_path}')
    spec = importlib.util.spec_from_file_location('driver_obj_audit', audit_path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    _, mmio_count, errors = mod.audit_objects(
        objs,
        llvm_nm=str(llvm / 'llvm-nm'),
        llvm_objdump=str(llvm / 'llvm-objdump'),
        max_workers=_MAX_WORKERS,
    )
    if errors:
        print('FATAL: OPD2515 Wave 4+5 pre-archive safety gate FAILED:', file=sys.stderr)
        for e in errors:
            print(f'  - {e}', file=sys.stderr)
        raise SystemExit(1)
    print(f'OPD2515 safety gate PASS: {len(objs)} objects checked, {mmio_count} MMIO helpers ISV=1 OK')


# Audit all OPD2515-owned & Qcom/Iris/SMMU4K/XHCI/Audio objects (exclude external upstream
# NativeHidInput / qbt_transport / FairPlayPager from the strict 512 B OPD stack rule; they
# already passed check_object() for arm64e general-regs-only & Mach-O invariants).
UPSTREAM_EXEMPT = {'qbt_transport.o', 'FairPlayPager.o'}
audit_targets = [
    late,  # audit the exact stripped caller bytes that enter the archive
    OUT / 'LegacyDisplayProbe.o',
    OUT / 'Opd2515TouchProbe.o',
    OUT / 'Opd2515InputBridge.o',
    OUT / 'GeniSpi.o',
    AES_OUT / 'SoftwareAesProbe.o',
    xhci_late,
    *(o for o in board_objects if o.name not in UPSTREAM_EXEMPT),
]
audit_driver_objects(audit_targets)

archive_objects = [
    late, OUT / 'original-bindings.o', OUT / 'original-addresses.o',
    OUT / 'LegacyDisplayProbe.o', OUT / 'LegacyDisplaySupport27.o', gop_late,
    OUT / 'KeyStoreProbe.o', keyevents_late,
    *input_objects,
    *aes_objects,
    *xhci_objects,
    *board_objects,
]
archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, *archive_objects])


def audit_wave45(storage, display):
    """Check C exports and imports across storage + display Wave 4+5 archives."""
    required = {
        'opd2515_fw_read_part_file', 'opd2515_fw_free_buf', 'opd2515_gpu_probe',
        'opd2515_agx_static_init', 'opd2515_agx_publish', 'opd2515_agx_withdraw',
        'agx_accelerator_boot', 'opd2515_agx_usbcon_dump', 'opd2515_agx_cpulock',
        'opd2515_agx_get_rt_nc', 'opd2515_agx_set_rt_nc', 'opd2515_dog_init',
        'opd2515_backlight27_probe', 'opd2515_backlight_publish', 'opd2515_backlight_set_screen_off',
        'opd2515_backlight27_is_active', 'opd2515_buttons_is_screen_off',
        'opd2515_buttons_set_display_rotation', 'native_accel_set_sink',
        'native_ufs_dpu_map', 'native_ufs_dpu_state',
        'opd2515_software_aes_probe', 'opd2515_wifi_ifnet27_static_init',
        'opd2515_audio_init', 'opd2515_audio_sleep', 'opd2515_rproc_init',
        'opd2515_xhci_enter', 'opd2515_xhci_leave',
        'qbt_transport_init', 'qbt_transport_receive', 'unixnu_fairplay_pager_init',
    }
    required.update('opd2515_dpu_' + name for name in (
        'probe_init', 'direct_start', 'direct_undo', 'flip', 'flushed', 'set_fps', 'get_fps',
        'idle_tick', 'vblank_register', 'vblank_arm', 'vblank_teardown', 'set_backlight'))
    # XNU kernel symbols patched into mach_kernel (not provided by these archives).
    kernel_provided = {
        'opd2515_ramoops_printf', 'opd2515_pm_set_usb_host_active', 'opd2515_usb_dwc3_set_host',
        'opd2515_sleep_ready', 'opd2515_cluster_qos_mask', 'opd2515_sched_get_amp_status',
        'opd2515_cpu_idle_mach', 'opd2515_idle_enqueue', 'opd2515_idle_mode', 'opd2515_idle_set_mode',
        'opd2515_amp_busy',
        'opd2515_psci_idle_get_ext', 'opd2515_psci_idle_get_mode', 'opd2515_psci_idle_get_stats',
        'opd2515_psci_idle_probe', 'opd2515_psci_idle_set_mode', 'opd2515_psci_idle_set_ui_until',
        'opd2515_usb_console_sleep',
    }
    local = ('opd2515_', 'agx_', 'fat_', 'qcom_mdt_', 'sheng_audio_', 'qbt_transport_',
             'unixnu_fairplay_', 'native_ufs_', 'native_adreno_',
             'native_legacy_panel_off', 'native_touch_report_', 'native_accel_')

    def macho_symbols(path):
        # llvm-nm posix format reports Mach-O weak defs as T/D/S on this toolchain.
        # Darwin -m format keeps the documented weak-fallback rule enforceable.
        output = run([llvm / 'llvm-nm', '--extern-only', '-m', path], text=True)
        entries = []
        for line in output.splitlines():
            parts = line.split()
            if len(parts) < 2 or not parts[-1].startswith('_'):
                continue
            name = parts[-1][1:]
            if not name.startswith(local):
                continue
            undefined = 'undefined' in parts or '(undefined)' in line
            weak = 'weak' in parts
            entries.append((name, undefined, weak))
        return entries

    definitions, imports = set(), set()
    for path in (storage, display):
        for name, undefined, weak in macho_symbols(path):
            if undefined:
                imports.add(name)
            else:
                # Weak fallback definitions (BootLogDefaults / Opd2515WeakDefaults)
                # satisfy imports without duplicating strong defs.
                definitions.add(name)
    # Re-check strong-only duplicates accurately across both archives.
    strong_seen, strong_dups = set(), set()
    for path in (storage, display):
        for name, undefined, weak in macho_symbols(path):
            if undefined or weak:
                continue
            if name in strong_seen:
                strong_dups.add(name)
            strong_seen.add(name)
    missing = ((required | imports) - definitions) - kernel_provided
    require(not strong_dups and not missing,
            f'Wave 4+5 archive symbols: missing={sorted(missing)}, duplicates={sorted(strong_dups)}')
    return dict(definitions=len(definitions), imports=len(imports), required=len(required),
                missing=[], duplicates=[])


storage_archive = ROOT / 'build/sheng-source-storage/libShengSourceStorage.a'
wave45_symbols = audit_wave45(storage_archive, archive)
print(f'Wave 4+5 archive symbols: {wave45_symbols}')


def tree_source_name(path):
    path = Path(path)
    try:
        return path.relative_to(ROOT).as_posix()
    except ValueError:
        resolved = path.resolve()
        kits_real = KITS.resolve()
        if resolved == kits_real or kits_real in resolved.parents:
            return (Path('kits/opd2515') / resolved.relative_to(kits_real)).as_posix()
        raise SystemExit(f'Archive source is outside the tree: {path}')


compiled_sources = [
    Path(__file__).resolve(),
    SCRIPT_DIR / 'driver_obj_audit.py',
    ABI_PATH, HID_ABI_PATH, AES_ABI_PATH, XHCI_ABI_PATH,
    gop_sources / 'NativeLegacyDisplay.cpp',
    gop_sources / 'NativeGOPPresenter.cpp',
    display_src, support,
    OUT / 'original-bindings.S', OUT / 'original-addresses.S',
    source, keystore_source,
    ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
    hid_src, OUT / 'hid-bindings.S', OUT / 'hid-addresses.S',
    KITS / 'HidInputProbe.cpp',
    ROOT / 'drivers/QcomGeniSpi/GeniSpi.c',
    KITS / 'Opd2515TouchProbe.cpp', KITS / 'Opd2515InputBridge.cpp',
    aes_src, aes_probe_src, AES_OUT / 'aes-bindings.S', AES_OUT / 'aes-addresses.S',
    xhci_src, XHCI_OUT / 'xhci-bindings.S', XHCI_OUT / 'xhci-addresses.S',
    *[QCOM_DIR / name for name in qcom_c_names],
    *[SMMU4K_DIR / name for name in smmu4k_c_names],
    *iris_c_srcs,
    *[src for _, src, _, _, _ in board_specs],
]
source_sha256 = {}
for src in compiled_sources:
    require(src.is_file(), f'Missing archive source {src}')
    source_sha256[tree_source_name(src)] = sha(src)

(OUT / 'build-report.json').write_text(json.dumps(dict(
    generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    xhci_abi_sha256=sha(XHCI_OUT / 'OriginalUsbXhciABI.h'),
    kernelcache_sha256=abi['kernelcache_sha256'],
    compiled_object_sha256=sha(obj),
    archive_sha256=sha(archive),
    source_sha256=source_sha256,
    storage_archive_sha256=sha(storage_archive),
    archive_object_count=len(archive_objects),
    wave45_symbols=wave45_symbols,
    bindings={n: hex(v) for n, v in bindings.items()},
    virtual_entries=len(slots),
    owned_entries=owned,
    inherited_native_entries=native,
    aes_bindings=len(aes_used),
    xhci_bindings=len(xhci_used),
    hid_bindings=len(hid_bindings),
    original_bindings='fixed-collection-addresses',
    original_instructions_modified=False,
), indent=2) + '\n')
# Warm builds do not regenerate the external display, its GPU bridge or the DPU
# vblank helper. Publish this receipt only after the full compile, strip, audit
# and archive succeeded, binding every input, loose object, force_load archive,
# optional compatibility archive and the exact archive member manifest.
display_watch_inputs = {
    'Opd2515GpuProbe.cpp': sha(KITS / 'Opd2515GpuProbe.cpp'),
    'LegacyDisplayProbe.cpp': sha(KITS / 'LegacyDisplayProbe.cpp'),
    'Opd2515DisplayWatch.h': sha(KITS / 'Opd2515DisplayWatch.h'),
    'Opd2515DpuProbe.cpp': sha(KITS / 'Opd2515DpuProbe.cpp'),
    'Opd2515DisplayProto.h': sha(KITS / 'Opd2515DisplayProto.h'),
}
display_watch_objects = (late.name, 'LegacyDisplayProbe.o',
                         'Opd2515GpuProbe.o', 'Opd2515DpuProbe.o')
display_watch_archives = {archive.name: sha(archive)}
compat_archive = OUT / 'libNativeLegacyDisplay.a'
if compat_archive.is_file():
    display_watch_archives[compat_archive.name] = sha(compat_archive)
(KITS / 'display-watch-build.json').write_text(json.dumps(dict(
    version=2, inputs=display_watch_inputs, recipe_sha256=sha(Path(__file__)),
    objects={name: sha(OUT / name) for name in display_watch_objects},
    archives=display_watch_archives,
    archive_manifest={name: archive_manifest(OUT / name) for name in display_watch_archives},
), sort_keys=True) + '\n')
print(f'Built OPD2515 Wave 4+5 All-In-One ({BUILD}): {len(archive_objects)} objects, '
      f'{len(owned)} display owned, {len(aes_used)} AES, {len(xhci_used)} XHCI, {len(hid_bindings)} HID bindings')
