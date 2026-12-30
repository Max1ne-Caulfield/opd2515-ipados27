#!/usr/bin/env bash
# Build the OPD2515 AppleAuthStore runtime components on a macOS host with Xcode 26.6 / iOS 27 SDK.
# Source snapshot: JeremyGeeker/AppleAuthStore opd2515-phase2 @ 808f30363e053c0cc85ffdbd89b9cb2bf82c053b
# Outputs: runtime-stage/{lib,bin,daemons}, auth-build-report.json, auth-stage.tar.gz (+ .sha256)
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
cd "$HERE"

if [ "$(uname -s)" != "Darwin" ]; then
  echo "ERROR: run this on macOS." >&2
  exit 1
fi

if [ -d /Applications/Xcode_26.6.app/Contents/Developer ]; then
  export DEVELOPER_DIR=/Applications/Xcode_26.6.app/Contents/Developer
fi
export HOMEBREW_NO_AUTO_UPDATE=1
export HOMEBREW_NO_INSTALL_CLEANUP=1
export HOMEBREW_NO_ENV_HINTS=1

for tool in xcrun codesign plutil python3 git; do
  command -v "$tool" >/dev/null 2>&1 || { echo "ERROR: missing $tool" >&2; exit 1; }
done
if ! command -v cmake >/dev/null 2>&1; then
  command -v brew >/dev/null 2>&1 && brew install cmake || { echo "ERROR: missing cmake" >&2; exit 1; }
fi
if ! command -v ninja >/dev/null 2>&1; then
  command -v brew >/dev/null 2>&1 && brew install ninja || true
fi

echo "=== toolchain ==="
xcodebuild -version 2>&1 || true
xcrun --sdk iphoneos --show-sdk-version
xcrun --sdk iphoneos --show-sdk-path
cmake --version | head -1
if command -v ninja >/dev/null 2>&1; then ninja --version; else echo "ninja: not installed (CMake generator fallback)"; fi

rm -rf src build runtime-stage auth-stage.tar.gz auth-stage.tar.gz.sha256 auth-build-report.json build-compat.log build-anisetted.log build-sapd.log build-nacd.log
mkdir -p build
tar -xzf src.tar.gz -C "$HERE"
if [ ! -d "$HERE/src/compat" ]; then
  echo "ERROR: src.tar.gz did not unpack to ./src" >&2
  exit 1
fi

# Fail fast if the source snapshot is not the GUID-align + fpdec + nacd version.
grep -q "rw_store_align_mode" src/compat/AppleAuthStoreCompat.mm
grep -q "store_guid" src/anisetted/unixnu_anisetted.mm
grep -q "fuxi_fpdec_decrypt_bundle" src/anisetted/unixnu_anisetted.mm
grep -q "/v1/fairplay/decrypt" src/anisetted/unixnu_anisetted.mm
test -f src/nacd/redwood_nacd.mm
test -f src/sapd/unixnu_sapd.mm

TARGET=arm64e-apple-ios27.0
PAGESIZE=4096

echo "=== 1/4 compat ==="
python3 src/scripts/build-compat.py \
  --output "$HERE/build/compat" \
  --target "$TARGET" --pagesize "$PAGESIZE" 2>&1 | tee build-compat.log

echo "=== 2/4 anisetted (apple-auth + fpdec + ldid) ==="
python3 src/scripts/build-anisetted.py \
  --output "$HERE/build/anisetted/unixnu-anisetted" \
  --sign --cache-dir "$HERE/build/anisetted-deps" \
  --target "$TARGET" --pagesize "$PAGESIZE" 2>&1 | tee build-anisetted.log

echo "=== 3/4 sapd (Unicorn + FP engines bridge) ==="
python3 src/sapd/scripts/build-sapd.py \
  --output "$HERE/build/sapd/unixnu-sapd" \
  --cache-dir "$HERE/build/unicorn-ios" \
  --sign --pagesize "$PAGESIZE" 2>&1 | tee build-sapd.log

echo "=== 4/4 nacd (NAC/Absinthe + APNs identity) ==="
python3 src/nacd/scripts/build-nacd.py \
  --output "$HERE/build/nacd/unixnu-nacd" \
  --cache-dir "$HERE/build/nacd" \
  --unicorn-cache-dir "$HERE/build/unicorn-ios" \
  --sign --pagesize "$PAGESIZE" 2>&1 | tee build-nacd.log

STAGE="$HERE/runtime-stage"
mkdir -p "$STAGE/lib" "$STAGE/bin" "$STAGE/daemons"
cp build/compat/lib/libunixnu_apple_auth_store.dylib "$STAGE/lib/"
cp build/anisetted/unixnu-anisetted "$STAGE/bin/"
cp build/sapd/unixnu-sapd "$STAGE/bin/"
cp build/nacd/unixnu-nacd "$STAGE/bin/"
cp src/anisetted/org.unixnu.anisetted.plist "$STAGE/daemons/"
cp src/nacd/org.unixnu.nacd.plist "$STAGE/daemons/"
cp src/sapd/org.unixnu.sapd.plist "$STAGE/daemons/"
chmod 0755 "$STAGE/lib/libunixnu_apple_auth_store.dylib" "$STAGE/bin/unixnu-anisetted" "$STAGE/bin/unixnu-sapd" "$STAGE/bin/unixnu-nacd"
chmod 0644 "$STAGE/daemons/"*.plist

python3 - "$STAGE" "$HERE/auth-build-report.json" <<'PY'
import hashlib, json, re, subprocess, sys
from pathlib import Path
stage = Path(sys.argv[1])
out = Path(sys.argv[2])
expected = {
    "compat": "fe54468104a458ab8f7b1c8aa473553b16cda9fe",
    "anisetted": "78b31e533da9ad363d1c99546a081592c30750c8",
    "nacd": "36e715380f4f8fa121b479ac0f94e346a1519318",
    "sapd": "5426e012a9973069df54d7146237cf4af3763d59",
}
files = {
    "compat": "lib/libunixnu_apple_auth_store.dylib",
    "anisetted": "bin/unixnu-anisetted",
    "nacd": "bin/unixnu-nacd",
    "sapd": "bin/unixnu-sapd",
}
report = {"target": "arm64e-apple-ios27.0", "pagesize": 4096, "source_commit": "808f30363e053c0cc85ffdbd89b9cb2bf82c053b", "components": {}}
for name, rel in files.items():
    path = stage / rel
    data = path.read_bytes()
    detail = subprocess.run(["codesign", "--display", "--verbose=4", str(path)], capture_output=True, text=True, check=True).stderr
    cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    ident = re.search(r"^Identifier=(.+)$", detail, re.M)
    lipo = subprocess.check_output(["lipo", "-info", str(path)], text=True)
    report["components"][name] = {
        "path": rel,
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "cdhash": cdhash.group(1) if cdhash else None,
        "identifier": ident.group(1) if ident else None,
        "lipo": lipo.strip(),
        "expected_cdhash": expected[name],
        "cdhash_match": bool(cdhash and cdhash.group(1) == expected[name]),
    }
out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
print(json.dumps(report, indent=2))
PY

cp auth-build-report.json "$STAGE/build-report.json"
tar -czf auth-stage.tar.gz runtime-stage build-compat.log build-anisetted.log build-sapd.log build-nacd.log
shasum -a 256 auth-stage.tar.gz | tee auth-stage.tar.gz.sha256

echo
echo "=== DONE ==="
echo "Send back: $HERE/auth-stage.tar.gz"
echo "Also send: $HERE/auth-stage.tar.gz.sha256 and $HERE/auth-build-report.json"
echo "Expected reference CDHashes (4 KiB): compat fe544681..., anisetted 78b31e53..., nacd 36e71538..., sapd 5426e012..."
