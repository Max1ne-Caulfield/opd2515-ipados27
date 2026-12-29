#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Assemble the 208 MiB iPadOS 27.0.1 (24A446, arm64e) BDS boot.img on macOS or Linux:
#   - Compiles dts/opd2515.dts (including soc/sm8845/dts/sm8845.dtsi) -> out/hardware.dtb
#   - Generates Apple Device Tree -> out/kernel.macho.adt (TrustCache, RootPolicies, PackedRAMDisk)
#   - Bundles iPadOS 27.0.1 v2 TrustCache -> out/kernel.macho.trustcache
#   - Seals kernel.macho with source-crypto metadata & verified <1020B iPadOS 27 kernel args
#   - Packs 208 MiB FAT32 payload with [ui] scale = 4, DarwinBoot.efi, kernel.macho, ADT, trustcache, vroot, scratch-data.img
#   - Wraps UniXNU-bds.efi + payload into out/boot-ipados27.img for memory-only `fastboot boot`
set -euo pipefail

DEV=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
UNIXNU=${UNIXNU:-$(cd "$DEV/../UniXNU" && pwd)}
SOC=${SOC:-"$DEV/soc/sm8845"}
OUT_DIR=${OUT_DIR:-"$DEV/out"}
mkdir -p "$OUT_DIR"

KERNEL=${1:-"$OUT_DIR/kernel.macho"}
VROOT=${UNIXNU_VROOT:-"$OUT_DIR/root-policies.bin"}
DATA_SEED=${UNIXNU_DATA_SEED:-"$OUT_DIR/scratch-data.img"}
GPU_ADDON=${UNIXNU_GPU_ADDON:-""}
TRUSTCACHE_IN=${UNIXNU_TRUSTCACHE:-""}
UNIXNU_EFI=${UNIXNU_EFI:-"$OUT_DIR/UniXNU-bds.efi"}
DARWINBOOT_EFI=${DARWINBOOT_EFI:-"$OUT_DIR/DarwinBoot.efi"}
IPSW_DIR=${UNIXNU_IPSW_DIR:-"$UNIXNU/out/ipsw/24A446"}
SEED=${UNIXNU_UNIQUE_CHIP_ID:-""}

if [ -z "$SEED" ]; then
  echo "error: set UNIXNU_UNIQUE_CHIP_ID=<8-hex-digits> (never commit it)" >&2
  exit 1
fi

DEFAULT_ARGS=$(python3 - "$DEV/board.toml" <<'PY'
import sys, tomllib
from pathlib import Path
cfg = tomllib.loads(Path(sys.argv[1]).read_text())
print(" ".join(cfg["payload"]["kernel_args"]))
PY
)
KERNEL_ARGS=${UNIXNU_KERNEL_ARGS:-"$DEFAULT_ARGS"}

python3 - "$KERNEL_ARGS" <<'PY'
import sys
args = sys.argv[1]
raw = args.encode("utf-8")
if len(raw) >= 1020:
    raise SystemExit(f"error: KERNEL_ARGS UTF-8 length ({len(raw)}) exceeds DarwinBoot 1020-byte safety limit")
tokens = args.split()
keys = []
for tok in tokens:
    key = tok.split("=", 1)[0]
    if key in keys:
        raise SystemExit(f"error: duplicate kernel argument key {key}")
    keys.append(key)
if "fb-bgra=1" not in tokens:
    raise SystemExit("error: KERNEL_ARGS must keep fb-bgra=1")
if "tu-cb=0" not in tokens:
    raise SystemExit("error: KERNEL_ARGS must keep tu-cb=0")
if any(tok == "fb-10bit=1" or tok.startswith("fb-10bit=") for tok in tokens):
    raise SystemExit("error: KERNEL_ARGS must not enable fb-10bit")
print(f"KERNEL_ARGS UTF-8 bytes: {len(raw)}")
PY

for req in "$KERNEL" "$UNIXNU_EFI" "$DARWINBOOT_EFI"; do
  if [ ! -f "$req" ]; then
    echo "error: required input missing: $req" >&2
    exit 1
  fi
done

HAS_VROOT=0
[ -f "$VROOT" ] && HAS_VROOT=1
HAS_DATA=0
[ -f "$DATA_SEED" ] && HAS_DATA=1
if [ -n "$GPU_ADDON" ] && [ ! -f "$GPU_ADDON" ]; then
  echo "error: GPU_ADDON was set but is missing: $GPU_ADDON" >&2
  exit 1
fi
if [ -n "$TRUSTCACHE_IN" ] && [ ! -f "$TRUSTCACHE_IN" ]; then
  echo "error: TRUSTCACHE_IN was set but is missing: $TRUSTCACHE_IN" >&2
  exit 1
fi
HAS_ADDON=0
[ -n "$GPU_ADDON" ] && [ -f "$GPU_ADDON" ] && HAS_ADDON=1
if [ "$HAS_ADDON" = "1" ] && [ -z "$TRUSTCACHE_IN" ]; then
  echo "error: HAS_ADDON=1 requires UNIXNU_TRUSTCACHE" >&2
  exit 1
fi
if [ "${ALLOW_INCOMPLETE:-0}" != "1" ]; then
  if [ "$HAS_VROOT" != "1" ] || [ "$HAS_DATA" != "1" ]; then
    echo "error: full native iPadOS 27 bootimg requires both root-policies.bin (found=$HAS_VROOT) and scratch-data.img (found=$HAS_DATA); set ALLOW_INCOMPLETE=1 to override" >&2
    exit 1
  fi
fi

echo "== 1. Compiling hardware.dtb"
dtc -I dts -O dtb -i "$SOC/dts" -o "$OUT_DIR/hardware.dtb" "$DEV/dts/opd2515.dts"

echo "== 2. Generating kernel.macho.adt (vroot=$HAS_VROOT data=$HAS_DATA addon=$HAS_ADDON)"
PYTHONPATH="$UNIXNU/scripts" python3 - "$OUT_DIR/hardware.dtb" \
  "$UNIXNU/profiles/os/ipados-27.0.1-24A446/profile.toml" \
  "$DEV/board.toml" "$SEED" "$HAS_DATA" "$HAS_VROOT" "$HAS_ADDON" "$OUT_DIR/kernel.macho.adt" <<'PY'
import sys, tomllib
from pathlib import Path
from unixnu.devicetree import generate
from unixnu.profiles import merge

dtb, os_prof, board, seed, has_data, has_vroot, has_addon, out = sys.argv[1:]
cfg = merge(tomllib.loads(Path(os_prof).read_text()), tomllib.loads(Path(board).read_text()))
blob = generate(
    Path(dtb), cfg,
    unique_chip_id=seed,
    data=(has_data == "1"),
    trust=True,
    addon=(has_addon == "1"),
    root_policies=(has_vroot == "1"),
)
Path(out).write_bytes(blob)
print(f"ADT: {out} ({len(blob)} bytes, data={has_data}, vroot={has_vroot}, addon={has_addon})")
PY

echo "== 3. Bundling v2 TrustCache"
TC="$OUT_DIR/kernel.macho.trustcache"
if [ -n "$TRUSTCACHE_IN" ] && [ -f "$TRUSTCACHE_IN" ]; then
  cp -f "$TRUSTCACHE_IN" "$TC"
  echo "Using runtime owner trustcache bundle: $TRUSTCACHE_IN ($(stat -f%z "$TC" 2>/dev/null || stat -c%s "$TC") B)"
elif [ ! -f "$TC" ]; then
  TC_FILES=()
  while IFS= read -r f; do
    TC_FILES+=("$f")
  done < <(find "$IPSW_DIR" -maxdepth 2 -type f -name '*.trustcache' | sort)
  if [ "${#TC_FILES[@]}" -eq 0 ]; then
    echo "error: no *.trustcache files found under $IPSW_DIR" >&2
    exit 1
  fi
  echo "Bundling trustcaches: ${TC_FILES[*]}"
  python3 "$UNIXNU/scripts/bundle-ipsw-trust.py" "$TC" "${TC_FILES[@]}"
fi

echo "== 4. Sealing kernel.macho with source-crypto metadata"
STAGE_KERNEL="$OUT_DIR/kernel-staged.macho"
cp -f "$KERNEL" "$STAGE_KERNEL"
UNIXNU_XNU_ARCH=arm64e UNIXNU_IOS_VERSION=27.0 \
  python3 "$UNIXNU/scripts/seal-source-crypto-kernel.py" \
  "$STAGE_KERNEL" --kernel-args "$KERNEL_ARGS"

echo "== 5. Generating unixnu.toml (scale=4, zero Boot Guard keys)"
MENU_TOML="$OUT_DIR/unixnu.toml"
INITRD_LINE=""
if [ "$HAS_DATA" = "1" ]; then
  INITRD_LINE='initrd = "Payloads/scratch-data.img"'
fi
cat > "$MENU_TOML" <<TOML
version = 1

[boot]
timeout = 5
default = "ipados27"

[ui]
scale = 4

[kits]
autoload = false

[[driver]]
path = "Drivers/DarwinBoot.efi"
connect = false

[[entry]]
id = "ipados27"
title = "OPPO Pad Mini (OPD2515) - iPadOS 27.0.1 (arm64e)"
type = "xnu"
path = "Payloads/kernel.macho"
$INITRD_LINE
args = "$KERNEL_ARGS"

[[entry]]
id = "exit"
title = "Return to firmware"
type = "action"
action = "exit"
TOML

echo "== 6. Packing 256 MiB FAT32 payload-ipados27.img"
PAYLOAD="$OUT_DIR/payload-ipados27.img"
rm -f "$PAYLOAD"
python3 - "$PAYLOAD" <<'PY'
import sys
with open(sys.argv[1], "wb") as f:
    f.truncate(256 * 1024 * 1024)
PY
mformat -i "$PAYLOAD" -F -v OPD2515 ::
mmd -i "$PAYLOAD" ::/EFI ::/EFI/UniXNU ::/EFI/UniXNU/Drivers ::/EFI/UniXNU/Payloads
mcopy -i "$PAYLOAD" "$MENU_TOML" ::/EFI/UniXNU/unixnu.toml
mcopy -i "$PAYLOAD" "$DARWINBOOT_EFI" ::/EFI/UniXNU/Drivers/DarwinBoot.efi
mcopy -i "$PAYLOAD" "$STAGE_KERNEL" ::/EFI/UniXNU/Payloads/kernel.macho
mcopy -i "$PAYLOAD" "$OUT_DIR/kernel.macho.adt" ::/EFI/UniXNU/Payloads/kernel.macho.adt
mcopy -i "$PAYLOAD" "$TC" ::/EFI/UniXNU/Payloads/kernel.macho.trustcache
if [ "$HAS_ADDON" = "1" ]; then
  cp -f "$GPU_ADDON" "$OUT_DIR/kernel.macho.gpuaddon"
  mcopy -i "$PAYLOAD" "$OUT_DIR/kernel.macho.gpuaddon" ::/EFI/UniXNU/Payloads/kernel.macho.gpuaddon
fi
if [ "$HAS_VROOT" = "1" ]; then
  mcopy -i "$PAYLOAD" "$VROOT" ::/EFI/UniXNU/Payloads/kernel.macho.vroot
fi
if [ "$HAS_DATA" = "1" ]; then
  mcopy -i "$PAYLOAD" "$DATA_SEED" ::/EFI/UniXNU/Payloads/scratch-data.img
fi
mdir -i "$PAYLOAD" ::/EFI/UniXNU/Payloads

echo "== 7. Packing boot-ipados27.img (Android Boot v0 for GBL/BDS fastboot boot)"
python3 "$DEV/tools/pack-bds-bootimg.py" \
  --efi "$UNIXNU_EFI" \
  --ramdisk "$PAYLOAD" \
  -o "$OUT_DIR/boot-ipados27.img"
