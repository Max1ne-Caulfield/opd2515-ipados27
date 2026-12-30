#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Pure XNU kernel & IOKit hardware driver incremental build (~90 seconds) on
# /Users/lume/agent/repos/opd2515-cloud-build (same scope as INCREMENTAL-BUILD.md).
#
# Compiles ONLY:
#   - package/{BootWatchdogPolicy.c, HidInputProbe.cpp, NativeHidInput.cpp,
#              Opd2515InputBridge.cpp, Opd2515Sensors.cpp, Opd2515Wifi.cpp}
#   - 7 XNU BSD/VFS .c files (root-union volume identity & daemon memory limit floor)
# Does NOT compile or package any userland dylib, gpuaddon, or auth/FairPlay component.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export DEVELOPER_DIR=/Applications/Xcode-26.6.app/Contents/Developer
export PATH="$(brew --prefix llvm)/bin:$(brew --prefix lld)/bin:$(brew --prefix bison)/bin:$HOME/.cargo/bin:$PATH"
export UNIXNU_XNU_ARCH=arm64e
export UNIXNU_IOS_VERSION=27.0
export UNIXNU_IPSW_BUILD=24A446

ROOT="${SLOT6_ROOT:?Set SLOT6_ROOT to an absolute disposable warm build root}"
[[ "$ROOT" == /* && "$ROOT" != / ]] || exit 1
TREE="$ROOT/UniXNU/out/opd2515/ipados-27.0.1-24A446/opd2515_ipados27/tree"
OUT_DIR="$(mktemp -d "$ROOT/slot6-kernel.XXXXXXXX")"

if [ ! -d "$TREE/.cache/xnu-work" ]; then
  echo "FATAL: Warm build tree not found at $TREE/.cache/xnu-work" >&2
  exit 1
fi

if [ ! -d "${ROOT}.v2-orig" ]; then
  echo "[0/5] Creating read-only APFS clone backup at ${ROOT}.v2-orig ..."
  cp -cRp "$ROOT" "${ROOT}.v2-orig"
  chmod -R a-w "${ROOT}.v2-orig"
fi

chmod -R u+w "$TREE/kits/opd2515" "$TREE/build/native-legacy-display" "$TREE/build/sheng-source-storage" "$TREE/.cache/xnu-work/bsd" 2>/dev/null || true
echo "Output: $OUT_DIR"
mkdir -p "$OUT_DIR/kernel" /tmp/lockwake-build

echo "[1/5] Installing 7 merged package/* kernel driver sources into $TREE/kits/opd2515 ..."
for f in BootWatchdogPolicy.c HidInputProbe.cpp NativeHidInput.cpp Opd2515InputBridge.cpp Opd2515MotionHid.h Opd2515Sensors.cpp Opd2515Wifi.cpp; do
  python3 -c 'import pathlib, sys; pathlib.Path(sys.argv[2]).write_bytes(pathlib.Path(sys.argv[1]).read_bytes())' \
    "$REPO_DIR/package/$f" "$TREE/kits/opd2515/$f"
done

echo "[2/5] Applying 7-file C-only XNU VFS/memorystatus fixes (0 headers touched) ..."
python3 "$REPO_DIR/scripts/apply-incremental-xnu-fixes.py" "$TREE/.cache/xnu-work"

echo "[3/5] Incrementally compiling BootWatchdogPolicy.o + 5 IOKit HID/sensor/Wi-Fi C++ objects ..."
python3 "$REPO_DIR/scripts/incr-compile-drivers.py" drivers --tree "$TREE"

echo "[4/5] Running recursive XNU dry-run check & incremental kernel link ..."
cat > /tmp/lockwake-build/dry-shell <<'DRYEOF'
#!/bin/bash
if [ "$1" = "-c" ]; then cmd="$2"; else cmd="$*"; fi
log=/tmp/lockwake-build/dry-commands.log
case "$cmd" in
  *"/make "*|*"/make"|make\ *|*/usr/bin/make\ *|/bin/mkdir\ *|mkdir\ *|/usr/bin/xcrun\ *|xcrun\ *|*"/clang -E "*|*"clang -E "*|*"/replacecontents "*|*".mach_kernel.timestamp"*|*".symbolset.timestamp"*)
    printf 'EXEC %s\n' "$cmd" >> "$log"
    exec /bin/sh -c "$cmd"
    ;;
esac
block=0
case "$cmd" in
  *"/clang "*|*"/clang++ "*|clang\ *|clang++\ *|*"/libtool "*|libtool\ *|*"/dsymutil "*|dsymutil\ *|*"/strip "*|*ctfconvert*|*ctfinsert*|*"/ar "*|ar\ *|*"/ranlib "*|ranlib\ *|*"/lipo "*|lipo\ *|/bin/cp\ *|cp\ *|/bin/mv\ *|mv\ *|/bin/rm\ *|rm\ *|/bin/ln\ *|ln\ *|/usr/bin/touch\ *|touch\ *|-*)
    block=1
    ;;
esac
case "$cmd" in
  *">"*)
    case "$cmd" in
      *"> /dev/null"*|*">/dev/null"*|*"2> /dev/null"*|*"2>/dev/null"*) ;;
      *) block=1 ;;
    esac
    ;;
esac
if [ "$block" = 1 ]; then
  printf 'DRY %s\n' "$cmd" >> "$log"
  exit 0
fi
printf 'EXEC %s\n' "$cmd" >> "$log"
exec /bin/sh -c "$cmd"
DRYEOF
chmod +x /tmp/lockwake-build/dry-shell

BUILD_AUX=""
for cand in "$ROOT/build" "$ROOT/opd2515-cloud-archive/build" "/tmp/lockwake-build"; do
  if [ -f "$cand/xnu.env" ] && [ -f "$cand/make-args.txt" ]; then
    BUILD_AUX="$cand"
    break
  fi
done

if [ -n "$BUILD_AUX" ]; then
  set -a
  # shellcheck disable=SC1090
  source "$BUILD_AUX/xnu.env"
  set +a
else
  DATA_UUID="$(sed -n 's/.*"\([0-9A-F-]\{36\}\)".*/\1/p' "$TREE/build/xnu/owner-data-volume.h" | head -n 1)"
  export XNU_BUILD_ARCHIVES=1 XNU_SOURCE_CORECRYPTO14=1 XNU_SOURCE_PTHREAD=1 XNU_ARM_DT_PLATFORM=1
  export XNU_ARMCPU=1 XNU_NATIVE_ARCH_TIMER=1 XNU_NATIVE_PAN=1 XNU_NATIVE_ADRENO=0 XNU_NATIVE_UFS=0
  export XNU_CRYPTO_BOOTSTRAP=source XNU_NATIVE_CS_HASH_CACHE=1 XNU_DT_PANIC_REGION=1 XNU_ARMVIRT_PLATFORM=0
  export XNU_EXTRA_LD_ARCHIVES="-Wl,-force_load,$TREE/build/sheng-source-storage/libShengSourceStorage.a"
  export XNU_KERNEL_CHAINED_FIXUPS=1 XNU_SOURCE_STORAGE_TABLES=userdata XNU_SOURCE_STORAGE=1
  export XNU_OWNER_ROOT_AUDIT=1 XNU_OWNER_ROOT_TRUST=1 XNU_NATIVE_RAM_BLOCK=1
  export XNU_OWNER_CACHE_MOUNT=1 XNU_OWNER_CACHE_STARTUP=1 XNU_OWNER_BOOT_MANIFEST=1
  export XNU_OWNER_DATA_MOUNT=1 XNU_OWNER_UNION_SYSTEMOS=1 XNU_OWNER_DATA_VOLUME_UUID="$DATA_UUID"
  export XNU_NATIVE_LEGACY_DISPLAY=1 XNU_NATIVE_HID_INPUT=0
  export UNIXNU_XNU_ARCH=arm64e UNIXNU_IOS_VERSION=27.0 UNIXNU_XNU_VERSION=12377.121.6
  export UNIXNU_XNU_TAG=xnu-12377.121.6 UNIXNU_XNU_DARWIN=25.5.0 UNIXNU_XNU_TARGET=ios
  export UNIXNU_IPSW_BUILD=24A446 XNU_BOOTSTRAP=0 XNU_BOOT_PROGRESS=0 JOBS=6
fi

export KERNEL_SDKROOT="$TREE/.cache/fakeroot"
export UNIXNU_XNU_ARCH=arm64e
export UNIXNU_IOS_VERSION=27.0
unset MAKEFLAGS || true

MAKE_ARGS_FILE="$OUT_DIR/make-args.used.txt"
if [ -n "$BUILD_AUX" ] && [ -f "$BUILD_AUX/make-args.txt" ]; then
  cp "$BUILD_AUX/make-args.txt" "$MAKE_ARGS_FILE"
else
  cat > "$MAKE_ARGS_FILE" <<EOF
-C
.cache/xnu-work
build
SDKROOT=iphoneos
ARCH_CONFIGS=ARM64
MACHINE_CONFIGS=BCM2837
KERNEL_CONFIGS=DEVELOPMENT
ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e
LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY
ARM64_LINK_ADDR=0xfffffff007004000
ARM64_PLKSEG_ADDR=0xfffffff004004000
DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=27.0 -DXNU_TARGET_OS_IOS
DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,27.0
RC_DARWIN_KERNEL_VERSION=25.5.0
RC_ProjectSourceVersion=12377.121.6
BUILD_LTO=0
BOUND_CHECKS=0
BUILD_WERROR=0
MAKEJOBS=-j6
CFLAGS_EXTRA=-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding -DXNU_NATIVE_PAN=1 -DXNU_SOURCE_CORECRYPTO14=1 -DXNU_BOOT_PROGRESS=0
XNU_KERNEL_CHAINED_FIXUPS=1
prng_random.o_CFLAGS_ADD=
KernelConfigTables.cpo_CFLAGS_ADD=
startup.o_CFLAGS_ADD=-DXNU_NATIVE_TRUST_CACHE=0
vfs_conf.o_CFLAGS_ADD=-DMOCKFS=0
ubc_subr.o_CFLAGS_ADD=-DXNU_NATIVE_CS_HASH_CACHE=1
bsd_init.o_CFLAGS_ADD=-DXNU_SHENG_PMGR=0 -DXNU_VERIFIED_ROOT_PROBE=0 -DXNU_OWNER_ROOT_AUDIT=1 -DXNU_OWNER_ROOT_TRUST=1 -DXNU_ADRENO_FIRMWARE_PROBE=0 -DXNU_ADRENO_PM4_PROBE=0 -DXNU_SMMU4K_PROBE=0 -DXNU_CONSTANT_UPLOADS_PROBE=0 -DXNU_NATIVE_LEGACY_DISPLAY=1 -DXNU_NATIVE_OFFLINE_GPU=0
IOUserClient.cpo_CFLAGS_ADD=-DXNU_NATIVE_MOBILE_DISPLAY=0 -DXNU_NATIVE_LEGACY_DISPLAY=1
IOKitBSDInit.cpo_CFLAGS_ADD=-DXNU_OWNER_BOOT_MANIFEST=1
kern_exec.o_CFLAGS_ADD=-DXNU_NATIVE_AIR_INIT=0 -DXNU_OWNER_CACHE_MOUNT=1 -DXNU_OWNER_CACHE_STARTUP=1 -DXNU_OWNER_BOOT_MANIFEST=1 -DXNU_OWNER_DATA_MOUNT=1 -DXNU_NATIVE_RAM_BLOCK=1 -DXNU_OWNER_CRYPTEX_FILES=0 -DXNU_OWNER_UNION_SYSTEMOS=1 -include $TREE/build/xnu/owner-data-volume.h
vm_unix.o_CFLAGS_ADD=-DVM_UNSAFE_TYPES -DXNU_OWNER_CACHE_CARRIER=0 -DXNU_OWNER_CACHE_CARRIER_WRONG_UUID=0
pe_init.o_CFLAGS_ADD=-DXNU_DT_PANIC_REGION=1
zalloc.o_CFLAGS_ADD=-DXNU_ZONE_PGZ_ALIGNMENT_PROBE=0
start.o_SFLAGS_ADD=-DXNU_NATIVE_ARCH_TIMER=1
copyio.o_CFLAGS_ADD=-march=armv8.1-a
pcb.o_CFLAGS_ADD=-march=armv8.1-a
platform_tests.o_CFLAGS_ADD=-march=armv8.1-a
LD_KERNEL_ARCHIVES=-L$TREE/.cache/fakeroot/usr/local/lib/kernel -lfirehose_kernel $TREE/build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a -Wl,-force_load,$TREE/build/armdt-platform/libArmDTPlatform.a -Wl,-force_load,$TREE/build/armcpu/libArmCpu.a -Wl,-force_load,$TREE/build/native-legacy-display/libNativeLegacyDisplay.late.a -Wl,-force_load,$TREE/build/libpthread-kernel/libpthread_kernel.a -Wl,-force_load,$TREE/build/sheng-source-storage/libShengSourceStorage.a
XNU_EXTERNAL_KERNEL_ARCHIVES=$TREE/build/corecrypto-2023/libcorecrypto_kernel_noasm-namespaced.a $TREE/build/armdt-platform/libArmDTPlatform.a $TREE/build/armcpu/libArmCpu.a $TREE/build/native-legacy-display/libNativeLegacyDisplay.late.a $TREE/build/libpthread-kernel/libpthread_kernel.a
OBJROOT=$TREE/build/xnu/ios-obj
SYMROOT=$TREE/build/xnu/ios-sym
DSTROOT=$TREE/build/xnu/ios-dst
EOF
fi

cd "$TREE"
MAKE_ARGV=()
while IFS= read -r line; do
  [ -n "$line" ] && MAKE_ARGV+=("$line")
done < "$MAKE_ARGS_FILE"

: > /tmp/lockwake-build/dry-commands.log
/usr/bin/make "${MAKE_ARGV[@]}" SHELL=/tmp/lockwake-build/dry-shell
DRY_COMPILES="$(grep -c '^DRY .*\bclang' /tmp/lockwake-build/dry-commands.log || true)"
echo "Recursive dry-run compile count: $DRY_COMPILES (expected <= 10)"
if [ "$DRY_COMPILES" -gt 15 ]; then
  echo "FATAL: Dry-run wants to recompile $DRY_COMPILES files (flag stamp drift)! Aborting." >&2
  exit 1
fi

/usr/bin/make "${MAKE_ARGV[@]}"

echo "[5/5] Sealing, prelinking (41 roots, slide -0x1000000), static gates & encrypting kernel archive ..."
chmod u+w build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped \
          build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf

UNIXNU_XNU_ARCH=arm64e UNIXNU_IOS_VERSION=27.0 \
  python3 scripts/seal-source-crypto-kernel.py \
  build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped

KC="$ROOT/UniXNU/out/ipsw/24A446/kernelcache.decompressed"
KC_SHA="$(shasum -a 256 "$KC" | awk '{print $1}')"
if [ "$KC_SHA" != "38e6d9fa5f789b8228f4617ef4c6d2a3fd8ab564abdc9b62920f1db53fc1780a" ]; then
  echo "FATAL: Unexpected kernelcache.decompressed SHA-256: $KC_SHA" >&2
  exit 1
fi

python3 "$TREE/kits/XnuPrelink/emit_prelink.py" \
  --kernel "$TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf" \
  --prelinked "$KC" \
  --slide=-0x1000000 \
  --root com.apple.AppleFSCompression.AppleFSCompressionTypeZlib \
  --root com.apple.driver.AppleARMPlatform \
  --root com.apple.driver.AppleARMWatchdogTimer \
  --root com.apple.driver.AppleAudioClockLibs \
  --root com.apple.driver.AppleEffaceableStorage \
  --root com.apple.driver.AppleIISController \
  --root com.apple.driver.AppleM2ScalerCSCDriver \
  --root com.apple.driver.AppleMobileFileIntegrity \
  --root com.apple.driver.ApplePMGR \
  --root com.apple.driver.IODARTFamily \
  --root com.apple.filesystems.apfs \
  --root com.apple.iokit.CoreAnalyticsFamily \
  --root com.apple.iokit.IOAVFamily \
  --root com.apple.iokit.IOAudio2Family \
  --root com.apple.iokit.IOCECFamily \
  --root com.apple.iokit.IOCryptoAcceleratorFamily \
  --root com.apple.iokit.IOGPUFamily \
  --root com.apple.iokit.IOHDCPFamily \
  --root com.apple.iokit.IOMobileGraphicsFamily \
  --root com.apple.iokit.IOReportFamily \
  --root com.apple.iokit.IOSlowAdaptiveClockingFamily \
  --root com.apple.iokit.IOStorageFamily \
  --root com.apple.iokit.IOSurface \
  --root com.apple.kec.Libm \
  --root com.apple.kec.corecrypto \
  --root com.apple.kext.AppleMatch \
  --root com.apple.kext.CoreTrust \
  --root com.apple.security.AppleImage4 \
  --root com.apple.security.sandbox \
  --root com.apple.iokit.IOHIDFamily \
  --root com.apple.iokit.IOHIDEventDriver \
  --root com.apple.iokit.IOUSBHostFamily \
  --root com.apple.driver.usb.AppleUSBXHCI \
  --root com.apple.driver.usb.AppleUSBHub \
  --root com.apple.driver.usb.AppleUSBHostCompositeDevice \
  --root com.apple.driver.usb.IOUSBHostHIDDevice \
  --root com.apple.iokit.IOUSBMassStorageDriver \
  --root com.apple.iokit.IOSCSIArchitectureModelFamily \
  --root com.apple.iokit.IOSCSIBlockCommandsDevice \
  --root '!com.apple.driver.AppleOnboardSerial' \
  --root '!com.apple.driver.AppleSMC' \
  --early-security-init com.apple.driver.AppleMobileFileIntegrity=0xfffffe00092551ac \
  --fileset-reference build/xnu/fileset-reference/mach.release.bcm2837.unstripped.noctf \
  --allow-missing \
  --output "$OUT_DIR/kernel/kernel.macho"

cp "$OUT_DIR/kernel/kernel.macho" "$OUT_DIR/kernel/kernel-staged.macho"
KERNEL_ARGS="$(python3 - "$REPO_DIR/board.toml" <<'PY'
import sys, tomllib, pathlib
cfg = tomllib.loads(pathlib.Path(sys.argv[1]).read_text())
print(" ".join(cfg["payload"]["kernel_args"]))
PY
)"
UNIXNU_XNU_ARCH=arm64e UNIXNU_IOS_VERSION=27.0 \
  python3 "$TREE/scripts/seal-source-crypto-kernel.py" \
  "$OUT_DIR/kernel/kernel-staged.macho" --kernel-args "$KERNEL_ARGS"
rm -f "$OUT_DIR/kernel/kernel.macho"

python3 "$REPO_DIR/scripts/incr-compile-drivers.py" gate --kernel "$OUT_DIR/kernel/kernel-staged.macho"
shasum -a 256 "$OUT_DIR/kernel/kernel-staged.macho"
