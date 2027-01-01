#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Cloud Mac helper for next-fix-3:
#   Mode 'drivers': incrementally compiles BootWatchdogPolicy.o + the modified C++ files
#                   (NativeHidInput + PAC vtable bindings, HidInputProbe, Opd2515InputBridge,
#                   Opd2515Sensors, audio and Iris video), audits objects, and updates libShengSourceStorage.a and
#                   libNativeLegacyDisplay.late.a in place without touching unrelated objects.
#   Mode 'gate':    verifies kernel-staged.macho static anti-brick invariants.
from concurrent.futures import ThreadPoolExecutor
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def sha256_file(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def rebuild_surface_driver(kits, out, llvm, compile_cpp):
    """Match the existing full-build constructor handling and archive member name."""
    obj = out / "Opd2515AgxAccelerator.o"
    late = out / "Opd2515AgxAccelerator.late.o"
    ctor = "__GLOBAL__sub_I_Opd2515AgxAccelerator.cpp"
    compile_cpp(kits / "Opd2515AgxAccelerator.cpp", obj, werror=False)
    run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
         "--globalize-symbol=" + ctor, obj, late])
    assert any(n == ctor and (k & 1) and (k & 14) for n, _, k in object_symbols(late.read_bytes()))
    return late


def discriminator(name: str) -> int:
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack("<2Q", key)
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
        m = struct.unpack_from("<Q", data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


def macho_parse(data: bytes):
    magic, cpu, _, _, count = struct.unpack_from("<5I", data)
    assert magic == 0xfeedfacf and cpu == 0x100000c, "Expected arm64/arm64e Mach-O"
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from("<2I", data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            segname = data[offset + 8 : offset + 24].rstrip(b"\0").decode("ascii", "replace")
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4Q", data, offset + 24)
            nsects = struct.unpack_from("<I", data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, s_fo = struct.unpack_from("<QQI", data, at + 32)
                sections.append({
                    "name": data[at : at + 16].rstrip(b"\0").decode("ascii", "replace"),
                    "va": va,
                    "size": length,
                    "fileoff": s_fo,
                    "command_offset": at,
                })
            segments.append({
                "segname": segname,
                "vmaddr": vmaddr,
                "vmsize": vmsize,
                "fileoff": fileoff,
                "filesize": filesize,
                "sections": sections,
            })
        offset += size
    return {"commands": commands, "segments": segments}


def object_symbols(data: bytes):
    commands = macho_parse(data)["commands"]
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from("<4I", data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from("<IBBHQ", data, sy + i * 16)
        found.append((data[strings + ix : data.index(b"\0", strings + ix)].decode(), va, kind))
    return found


def object_vtable(data: bytes, found, name: str, count: int):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho_parse(data)["segments"]:
        for sec in segment["sections"]:
            if sec["va"] <= va < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", data, sec["command_offset"] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from("<2I", data, ro + i * 8)
                    if (bits >> 27) & 1 and ((bits >> 25) & 3) == 3 and (bits >> 28) == 11:
                        entries[sec["va"] + offset] = (
                            found[bits & 0xffffff][0],
                            struct.unpack_from("<Q", data, sec["fileoff"] + offset)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def do_drivers(tree: Path):
    os.environ["UNIXNU_XNU_ARCH"] = "arm64e"
    os.environ["UNIXNU_IOS_VERSION"] = "27.0"
    os.environ["UNIXNU_IPSW_BUILD"] = "24A446"
    sys.path.insert(0, str(tree / "scripts"))
    sys.path.insert(0, str(tree / "kits/XnuPrelink"))
    import kernel_target

    llvm = Path(run(["brew", "--prefix", "llvm"], text=True).strip()) / "bin"
    sdk = run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    macos_sdk = Path(run(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())

    # 1. Incremental BootWatchdogPolicy.o -> libShengSourceStorage.a (+ build/sheng-ufs/libShengUfs.a)
    ss_out = tree / "build/sheng-source-storage"
    bw_src = tree / "kits/opd2515/BootWatchdogPolicy.c"
    if (tree / "kits/sheng/BootWatchdogPolicy.c").exists():
        shutil.copyfile(bw_src, tree / "kits/sheng/BootWatchdogPolicy.c")
    bw_obj = ss_out / "BootWatchdogPolicy.o"
    cmd_json = ss_out / "BootWatchdogPolicy.command.json"
    obj_root = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    bsd_rec = json.loads((obj_root / "bsd/DEVELOPMENT/kern_exec.o.json").read_text().strip().rstrip(","))
    if cmd_json.is_file():
        bw_cmd = json.loads(cmd_json.read_text())
        # Ensure source & output point to current bw_src / bw_obj
        for idx, tok in enumerate(bw_cmd):
            if tok.endswith("BootWatchdogPolicy.c"):
                bw_cmd[idx] = str(bw_src)
            elif tok == "-o" and idx + 1 < len(bw_cmd):
                bw_cmd[idx + 1] = str(bw_obj)
    else:
        drv_helper = load_mod("source_compile", tree / "scripts/build-sheng-source-drivers.py")
        includes = [
            "-I", str(ss_out / "headers/include"),
            "-I", str(tree / "kits/VerifiedRoot/include"),
            "-I", str(tree / "drivers/VirtioMmioBlock"),
            "-I", str(tree / ".cache/xnu-work/osfmk"),
        ]
        flags = [
            "-DNATIVE_UFS_SOURCE_API=1", "-DNATIVE_VERIFIED_BLOCK=1",
            "-DNATIVE_VERIFIED_BLOCK_MULTI_POLICY=1", "-DNATIVE_VERIFIED_POLICY_HANDOFF=1",
            "-DNATIVE_BOOT_PROCESS_CAPTURE=1",
        ]
        bw_cmd = drv_helper.compile_command(bsd_rec, bw_src, bw_obj, includes, flags)
    bw_cmd = [*bw_cmd, "-Os"]
    run(bw_cmd, cwd=bsd_rec["directory"])
    kernel_target.check_object(bw_obj.read_bytes(), "BootWatchdogPolicy.c")
    ss_ar = ss_out / "libShengSourceStorage.a"
    env_ar = os.environ.copy()
    env_ar["ZERO_AR_DATE"] = "1"
    run(["xcrun", "ar", "r", ss_ar, bw_obj], env=env_ar)
    run(["xcrun", "ranlib", ss_ar], env=env_ar)
    ufs_ar = tree / "build/sheng-ufs/libShengUfs.a"
    if ufs_ar.parent.is_dir():
        shutil.copyfile(ss_ar, ufs_ar)
    print(f"Updated {ss_ar} (sha256={sha256_file(ss_ar)})")

    # 2. Incremental C++ objects -> libNativeLegacyDisplay.late.a
    kits = tree / "kits/opd2515"
    out = tree / "build/native-legacy-display"
    r_cpp = json.loads((obj_root / "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json").read_text().strip().rstrip(","))

    def compile_cpp(src: Path, dst: Path, extra=(), prepend=(), werror=True):
        cmd, args, i = [], r_cpp["arguments"], 0
        while i < len(args):
            val = args[i]
            if i == 0:
                cmd.append(val)
                cmd.extend(prepend)
            elif val == r_cpp["file"]:
                cmd.append(str(src))
            elif val == "-o":
                cmd += ["-o", str(dst)]
                i += 1
            elif val in ("-MF", "-MT", "-MQ", "-MJ"):
                i += 1
            elif val in ("-MD", "-MMD", "-MP"):
                pass
            elif val == "-Xclang" and args[i + 1].startswith("-W"):
                i += 1
            elif not val.startswith("-W"):
                cmd.append(val)
            i += 1
        cmd += [
            "-Wall", "-Wextra", *(["-Werror"] if werror else []),
            "-Wno-unknown-warning-option", "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
            "-Wno-c99-designator", "-Wno-reorder-init-list",
            "-Wno-deprecated-enum-enum-conversion", "-Wno-deprecated-anon-enum-enum-conversion",
            "-I", str(tree / ".cache/xnu-work/osfmk"),
            "-mgeneral-regs-only",
            "-I", str(kits), "-I", str(kits / "qcom"), "-I", str(out),
            "-Os",
            *extra,
        ]
        run(cmd, cwd=r_cpp["directory"])
        kernel_target.check_object(dst.read_bytes(), src.name)

    # 2a. NativeHidInput.cpp + PAC vtable bindings + late strip
    hid_inc = out / "hid-headers/include"
    hid_ref = tree / "refer/IOHIDFamily"
    for src_dir, rel in ((hid_ref / "IOHIDFamily", "IOKit/hid"),
                         (hid_ref / "IOHIDSystem/IOKit/hidsystem", "IOKit/hidsystem")):
        dst_dir = hid_inc / rel
        dst_dir.mkdir(parents=True, exist_ok=True)
        for p in sorted(src_dir.glob("*.h")):
            shutil.copyfile(p, dst_dir / p.name)
    shutil.copyfile(macos_sdk / "usr/include/TargetConditionals.h", hid_inc / "TargetConditionals.h")
    sdk_kernel = macos_sdk / "System/Library/Frameworks/Kernel.framework/Versions/A/Headers"

    hid_obj = out / "NativeHidInput.o"
    compile_cpp(
        kits / "NativeHidInput.cpp",
        hid_obj,
        extra=("-DNATIVE_HID_SOURCE_API=1",),
        prepend=("-I", str(hid_inc), "-idirafter", str(sdk_kernel)),
    )

    abi = json.loads((tree / "scripts/legacy-display-24A446.json").read_text())
    slide = int(abi["collection_slide"], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi["slots"]]
    pure_target = int(abi["pure_target"], 16) if "pure_target" in abi else slots[214][0]

    hid_abi = json.loads((tree / "scripts/hid-device-24A446.json").read_text())
    hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi["slots"]]
    hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == pure_target}
    hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi["bindings"].items()}
    by_div = {}
    for i, (_, d) in enumerate(hid_slots):
        by_div.setdefault(d, []).append(i)
    slot_of = {}
    hid_raw = hid_obj.read_bytes()
    hid_found = object_symbols(hid_raw)
    vtables = [n for n, _, k in hid_found if n.startswith("__ZTV") and k != 1 and "9MetaClassE" not in n]
    for vt_name in vtables:
        for i, entry in enumerate(object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))):
            if entry and "11IOHIDDevice" in entry[0]:
                assert slot_of.setdefault(entry[0], i) == i
    for name in sorted({n for n, _, k in hid_found if k == 1 and "11IOHIDDevice" in n} - set(hid_bindings)):
        if name in slot_of:
            slot = slot_of[name]
        else:
            matches = by_div.get(discriminator(name[1:]), [])
            assert len(matches) == 1, f"Ambiguous IOHIDDevice slot for {name}"
            slot = matches[0]
        assert slot not in hid_pure
        hid_bindings[name] = hid_slots[slot][0] + slide
    for vt_name in vtables:
        entries = object_vtable(hid_raw, hid_found, vt_name, len(hid_slots))
        assert all(entries)
        for i, (name, word) in enumerate(entries):
            assert (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and ((word >> 32) & 0xffff) == hid_slots[i][1], (
                f"{vt_name} slot {i} ({name}) PAC diversity mismatch"
            )
    hid_data = {"__ZN11IOHIDDevice10gMetaClassE", "__ZTV11IOHIDDevice"}
    hid_text, hid_addr = ".text\n.p2align 2\n", ""
    for name, va in sorted(hid_bindings.items()):
        if name in hid_data:
            hid_addr += f".globl {name}\n.set {name}, {va:#x}\n"
        else:
            hid_addr += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
            hid_text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
    (out / "hid-bindings.S").write_text(hid_text)
    (out / "hid-addresses.S").write_text(hid_addr)
    for stem in ("hid-bindings", "hid-addresses"):
        run(["xcrun", "clang", "-target", kernel_target.TRIPLE, "-isysroot", sdk, "-c", out / f"{stem}.S", "-o", out / f"{stem}.o"])

    hid_late = out / "NativeHidInput.late.o"
    run([
        llvm / "llvm-objcopy",
        "--remove-section=__DATA,__mod_init_func",
        "--globalize-symbol=__GLOBAL__sub_I_NativeHidInput.cpp",
        hid_obj,
        hid_late,
    ])
    assert any(n == "__GLOBAL__sub_I_NativeHidInput.cpp" and (k & 1) and (k & 14) for n, _, k in object_symbols(hid_late.read_bytes()))

    # 2b. HidInputProbe.o, Opd2515InputBridge.o, Opd2515Sensors.o + cold-path board C++ TUs at -Os
    # Recompiling these non-late-stripped cold-path board TUs with -Os recovers ~35-45 KiB of
    # com.apple.kernel __TEXT_EXEC so native code stays comfortably below collection __DATA
    # (0xfffffff00b834000) during XnuPrelink layout.
    modified_stems = ("HidInputProbe", "Opd2515InputBridge", "Opd2515Sensors", "Opd2515Audio27")
    cold_size_stems = tuple(
        stem
        for stem in (
            "Opd2515FastChg",
            "Opd2515PenChg",
            "Opd2515ThermalPower",
            "Opd2515Dp",
            "Opd2515Camera",
            "Opd2515Usb",
        )
        if (kits / f"{stem}.cpp").is_file()
    )
    all_cpp_stems = (*modified_stems, *cold_size_stems)
    iris = kits / "qcom_iris"
    video_obj = out / "iris_VtHost.o"
    smmu = tree / "kits/ArmSmmu4K"
    if not smmu.is_dir():
        smmu = tree / "drivers/ArmSmmu4K"
    if not smmu.is_dir():
        raise SystemExit("ArmSmmu4K component missing from warm tree")
    video_flags = ("-I", str(iris / "include"), "-I", str(iris / "kernel"),
                   "-I", str(iris / "shim"), "-I", str(iris / "deps/linux/drivers/media/platform/qcom/iris"),
                   "-I", str(smmu))
    with ThreadPoolExecutor(max_workers=min(6, len(all_cpp_stems) + 1)) as pool:
        futs = [pool.submit(compile_cpp, kits / f"{stem}.cpp", out / f"{stem}.o") for stem in all_cpp_stems]
        # As in the full build: vendor Iris C++ has existing warnings.
        futs.append(pool.submit(compile_cpp, iris / "kernel/VtHost.cpp", video_obj, video_flags, werror=False))
        for fut in futs:
            fut.result()

    surface_late = rebuild_surface_driver(kits, out, llvm, compile_cpp)

    # Audit stack & MMIO invariants on all recompiled OPD2515-owned objects
    audited_objs = [out / f"{stem}.o" for stem in all_cpp_stems if stem != "HidInputProbe"]
    audited_objs.extend((video_obj, surface_late))
    audit_mod = load_mod("driver_obj_audit", tree / "scripts/driver_obj_audit.py")
    _, mmio_cnt, errs = audit_mod.audit_objects(
        audited_objs,
        llvm_nm=str(llvm / "llvm-nm"),
        llvm_objdump=str(llvm / "llvm-objdump"),
        max_workers=4,
    )
    if errs:
        raise RuntimeError(f"driver_obj_audit FAILED: {errs}")
    print(f"driver_obj_audit PASS ({len(audited_objs)} objects, mmio={mmio_cnt})")

    disp_ar = out / "libNativeLegacyDisplay.late.a"
    replace_objs = [
        hid_late,
        out / "hid-bindings.o",
        out / "hid-addresses.o",
        *(out / f"{stem}.o" for stem in all_cpp_stems),
        video_obj,
        surface_late,
    ]
    run(["xcrun", "ar", "r", disp_ar, *replace_objs], env=env_ar)
    run(["xcrun", "ranlib", disp_ar], env=env_ar)
    print(f"Updated {disp_ar} ({len(hid_bindings)} HID bindings, sha256={sha256_file(disp_ar)})")


def do_gate(kernel_path: Path):
    data = kernel_path.read_bytes()
    assert len(data) > 80_000_000, f"Unexpected kernel size: {len(data)}"
    assert b"__NATIVE_DATA" not in data, "FATAL: __NATIVE_DATA segment present!"
    assert data.count(b"E1099FB1-11C7-43F5-A52C-0A28E53CB027") >= 1, "FATAL: v2 Data UUID E1099FB1 missing!"
    assert data.count(b"4A18CDA0") == 0, "FATAL: wrong Data UUID 4A18CDA0 present!"

    # Check com.apple.kernel __DATA size <= 1952 KiB & arm_vm_init containment inside MH_FILESET
    magic, _, _, filetype, ncmds = struct.unpack_from("<5I", data, 0)
    assert magic == 0xfeedfacf and filetype == 0xc, f"Expected MH_FILESET, got filetype={filetype:#x}"
    off = 32
    outer = {}
    filesets = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", data, off)
        if cmd == 0x19:
            sname = data[off + 8 : off + 24].rstrip(b"\0").decode("ascii", "replace")
            va, vsz = struct.unpack_from("<2Q", data, off + 24)
            outer[sname] = (va, vsz)
        elif cmd == 0x80000035:  # LC_FILESET_ENTRY
            _, foff, entry_id_off = struct.unpack_from("<QQI", data, off + 8)
            eid = data[off + entry_id_off : data.index(b"\0", off + entry_id_off)].decode("ascii", "replace")
            filesets.append((eid, foff))
        off += cmdsize

    kfo = next((fo for eid, fo in filesets if eid == "com.apple.kernel"), None)
    assert kfo is not None and "__DATA" in outer, "FATAL: missing com.apple.kernel or outer __DATA!"

    def seg_map(fo: int):
        km = macho_parse(data[fo : fo + 32_000_000])
        return {s["segname"]: (s["vmaddr"], s["vmsize"]) for s in km["segments"]}

    ksegs = seg_map(kfo)
    kc_va, kc_sz = outer["__DATA"]
    kd_va, kd_sz = ksegs["__DATA"]
    pd_va, pd_sz = ksegs["__PRELINK_DATA"]
    kern_data_kib = kd_sz / 1024.0
    assert kern_data_kib <= 1952.0, f"FATAL: com.apple.kernel __DATA={kern_data_kib} KiB > 1952 KiB!"
    kext_data = []
    for eid, fo in filesets:
        if eid == "com.apple.kernel":
            continue
        sm = seg_map(fo)
        if "__DATA" in sm and sm["__DATA"][1] > 0:
            kext_data.append((sm["__DATA"][0], sm["__DATA"][0] + sm["__DATA"][1], eid))
    kext_data.sort()
    first_kext_va = kext_data[0][0] if kext_data else kc_va + kc_sz
    assert (
        kc_va <= kd_va
        and kd_va + kd_sz <= first_kext_va
        and kd_va + kd_sz <= kc_va + kc_sz
        and kc_va <= pd_va
        and pd_va + pd_sz <= kc_va + kc_sz
    ), "FATAL: arm_vm_init.c:2065-2066 __DATA / __PRELINK_DATA containment violated!"

    prelink_json = kernel_path.parent / "kernel.json"
    if prelink_json.is_file():
        info = json.loads(prelink_json.read_text())
        pslide = int(str(info["collection_slide"]), 0)
        critical = {pslide + addr for addr in (0xfffffe000b4424c4, 0xfffffe000ad94128, 0xfffffe000ad94e9c)}
        stubs = [int(str(addr), 0) for group in info["stubbed"].values() for addr in group]
        missing = sum(map(len, info["missing"].values()))
        hits = sorted(map(hex, critical.intersection(stubs)))
        print(f"Prelink quality gate: {len(stubs)} stubbed, {missing} missing, critical hits {hits}")
        assert not hits and len(stubs) <= 60 and missing <= 4, f"FATAL: Prelink quality gate failed ({hits}, {len(stubs)}, {missing})"

    required_markers = [
        b"[btn27] lockwake-fix-2 active",
        b"[btn27] power-fix-2 active",
        b"[boot] apps-fix-1:",
        b"placeholder-clean",
        b"[app-check]",
        b"sns-hid2",
        b"[hid-mot]",
        b"unixnu-sapd",
        b"icon-cache-reset-6",
    ]
    for m in required_markers:
        assert m in data, f"FATAL: marker missing from kernel-staged.macho: {m!r}"
    assert b"lockwake-fix-1 active" not in data, "FATAL: old lockwake-fix-1 marker found!"
    print(f"KERNEL STATIC GATE PASS: size={len(data)} B, com.apple.kernel __DATA={kern_data_kib:.1f} KiB, sha256={hashlib.sha256(data).hexdigest()}")


def do_userland(unixnu: Path, src_pack: Path, base_addon: Path, out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    # 1. Build libunixnu_apple_auth_store.dylib
    compat_out = out_dir / "compat-build"
    run([
        sys.executable,
        src_pack / "tools/apple-auth-store/scripts/build-compat.py",
        "--output", compat_out,
        "--target", "arm64e-apple-ios27.0",
        "--pagesize", "4096",
    ])
    compat_rep = json.loads((compat_out / "report.json").read_text())
    dylib_src = compat_out / "lib/libunixnu_apple_auth_store.dylib"
    dylib_dst = out_dir / "addon-overlay/auth/lib/libunixnu_apple_auth_store.dylib"
    dylib_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(dylib_src, dylib_dst)
    dylib_dst.chmod(0o755)
    cdhashes = {"auth/lib/libunixnu_apple_auth_store.dylib": compat_rep["cdhashes"]["libunixnu_apple_auth_store.dylib"]}

    # 2. Re-merge & sign xpc/launchd.plist with 512 MiB org.unixnu.sapd.plist
    scripts = unixnu / "scripts"
    addon_mod = load_mod("addon_add_dir", scripts / "addon-add-dir.py")
    runtime_mod = load_mod("build_boot_runtime", scripts / "build-boot-runtime.py")
    existing = next((body for name, _, body in addon_mod.read(base_addon) if name == "xpc/launchd.plist"), None)
    if existing is None:
        raise RuntimeError(f"xpc/launchd.plist not found in {base_addon}")

    work_xpc = out_dir / "xpc-work"
    if work_xpc.exists():
        shutil.rmtree(work_xpc)
    (work_xpc / "daemons").mkdir(parents=True)
    data = plistlib.loads(existing)
    for dname, dbase in (
        ("anisetted", src_pack / "tools/apple-auth-store/anisetted"),
        ("sapd", src_pack / "tools/apple-auth-store/sapd"),
    ):
        fname = f"org.unixnu.{dname}.plist"
        pfile = dbase / fname
        if not pfile.is_file():
            continue
        job = plistlib.loads(pfile.read_bytes())
        job["ProgramArguments"][0] = f"/usr/libexec/unixnu-{dname}"
        if dname == "sapd":
            assert job["JetsamProperties"]["InactiveHardMemoryLimit"] == 512
        (work_xpc / "daemons" / fname).write_bytes(plistlib.dumps(job, sort_keys=False))
        data["LaunchDaemons"].pop("/System/Library/LaunchDaemons/" + fname, None)
    src_plist = work_xpc / "source.plist"
    src_plist.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_BINARY, sort_keys=False))

    cache_dst = out_dir / "addon-overlay/xpc/launchd.plist"
    cache_dst.parent.mkdir(parents=True, exist_ok=True)
    env_map = {
        "com.apple.iconservices.iconservicesagent": {
            "FORCE_SOFTWARE_RENDERER": "1",
            "CI_ENABLE_METAL_GPU": "0",
        }
    }
    rep = runtime_mod.merge_launchd_cache(src_plist, work_xpc / "daemons", cache_dst, job_environment=env_map)
    rep.update(runtime_mod.sign_launchd_cache(cache_dst))
    merged = plistlib.loads(cache_dst.read_bytes())
    for req_label in ("org.unixnu.anisetted", "org.unixnu.corefp-helper", "org.unixnu.sapd"):
        assert f"/System/Library/LaunchDaemons/{req_label}.plist" in merged["LaunchDaemons"], f"Missing {req_label}"
    sapd_merged = merged["LaunchDaemons"]["/System/Library/LaunchDaemons/org.unixnu.sapd.plist"]
    assert sapd_merged["JetsamProperties"]["InactiveHardMemoryLimit"] == 512
    assert (out_dir / "addon-overlay/xpc/launchd.plist.sig").is_file(), "Detached launchd.plist.sig missing!"
    cdhashes["xpc/launchd.plist"] = rep["cdhash"]

    meta = {
        "cdhashes": cdhashes,
        "launchd_report": rep,
        "overlay_files": {
            p.relative_to(out_dir / "addon-overlay").as_posix(): sha256_file(p)
            for p in sorted((out_dir / "addon-overlay").rglob("*"))
            if p.is_file()
        },
    }
    (out_dir / "userland-meta.json").write_text(json.dumps(meta, indent=2) + "\n")
    shutil.rmtree(compat_out, ignore_errors=True)
    shutil.rmtree(work_xpc, ignore_errors=True)
    print(f"Built userland overlay: cdhashes={cdhashes}")


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="mode", required=True)

    p_drv = sub.add_parser("drivers")
    p_drv.add_argument("--tree", type=Path, required=True)

    p_gate = sub.add_parser("gate")
    p_gate.add_argument("--kernel", type=Path, required=True)

    p_usr = sub.add_parser("userland")
    p_usr.add_argument("--unixnu", type=Path, required=True)
    p_usr.add_argument("--src-pack", type=Path, required=True)
    p_usr.add_argument("--base-addon", type=Path, required=True)
    p_usr.add_argument("--out-dir", type=Path, required=True)

    args = ap.parse_args()
    if args.mode == "drivers":
        do_drivers(args.tree.resolve())
    elif args.mode == "gate":
        do_gate(args.kernel.resolve())
    elif args.mode == "userland":
        do_userland(args.unixnu.resolve(), args.src_pack.resolve(), args.base_addon.resolve(), args.out_dir.resolve())


if __name__ == "__main__":
    main()
