#!/usr/bin/env python3
"""Layer signed OPD2515 iPadOS 27 (24A446) services into an existing runtime."""
import argparse
import importlib.util
import json
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile

CACHE = "xpc/launchd.plist"
ENVIRONMENT = {
    "com.apple.iconservices.iconservicesagent": {
        "FORCE_SOFTWARE_RENDERER": "1",
        "CI_ENABLE_METAL_GPU": "0",
    }
}
REQUIRED_JOBS = (
    "org.unixnu.anisetted",
    "org.unixnu.corefp-helper",
    "org.unixnu.sapd",
)


def load_script(path):
    spec = importlib.util.spec_from_file_location(path.stem.replace("-", "_"), path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def trust_hashes(data):
    if len(data) < 4:
        raise ValueError("truncated trust bundle")
    count, = struct.unpack_from("<I", data)
    header = 4 + count * 4
    if header > len(data):
        raise ValueError("truncated trust offsets")
    offsets = [*struct.unpack_from(f"<{count}I", data, 4), len(data)]
    hashes = set()
    for start, end in zip(offsets, offsets[1:]):
        if not header <= start <= end - 24 or end > len(data):
            raise ValueError("invalid trust module bounds")
        version, _, entries = struct.unpack_from("<I16sI", data, start)
        stride = {0: 20, 1: 22, 2: 24}.get(version)
        if not stride or start + 24 + entries * stride > end:
            raise ValueError(f"invalid trust module version or length at {start}")
        for pos in range(start + 24, start + 24 + entries * stride, stride):
            hashes.add(data[pos:pos + 20].hex())
    return hashes


def run(script, *args):
    subprocess.run([sys.executable, script, *args], check=True)


def build(tools, work, stage, runtime):
    auth = tools / "apple-auth-store"
    compat, music, helper = work / "compat", work / "music", work / "helper"
    icon = work / "icon-sw-ci"
    daemon = work / "anisetted/unixnu-anisetted"
    sapd = work / "sapd/unixnu-sapd"
    daemon.parent.mkdir()
    sapd.parent.mkdir()
    flags = ["--pagesize", "4096"]
    target = ["--target", "arm64e-apple-ios27.0", *flags]
    run(auth / "scripts/build-compat.py", "--output", compat, *target)
    run(auth / "scripts/build-anisetted.py", "--output", daemon, "--sign",
        "--cache-dir", work / "deps", *target)
    run(tools / "music-bridge/build.py", music, "ios27", *flags)
    # The helper's foreign ELF loader explicitly requires the plain arm64 slice.
    run(tools / "corefp-helper/build.py", helper, "ios27", *flags)
    run(tools / "icon-sw-ci/build.py", icon, *flags)
    run(auth / "sapd/scripts/build-sapd.py", "--output", sapd, "--sign",
        "--cache-dir", work / "unicorn", "--pagesize", "4096")

    hashes = {}
    engines = stage / "auth/libexec/unixnu-fp-engines"
    engines.mkdir(parents=True, exist_ok=True)
    run(auth / "sapd/scripts/fetch-fp-engines.py", "--cache-dir", work / "fp-engines",
        "--output", engines)
    run(auth / "sapd/scripts/fetch-aoskit.py", "--cache-dir", work / "aoskit",
        "--output", engines)

    for directory, binary in [
        ("lib", compat / "lib/libunixnu_apple_auth_store.dylib"),
        ("lib", music / "lib/libunixnu_music_bridge.dylib"),
        ("lib", icon / "lib/libunixnu_icon_sw_ci.dylib"),
        ("libexec", daemon),
        ("libexec", helper / "bin/unixnu-corefp-helper"),
        ("libexec", sapd),
    ]:
        dest = stage / "auth" / directory / binary.name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(binary, dest)
        dest.chmod(0o755)
        hashes[dest.relative_to(stage).as_posix()] = runtime.verified_cdhash(dest)

    jobs = work / "daemons"
    jobs.mkdir()
    for name, base in [
        ("anisetted", auth / "anisetted"),
        ("corefp-helper", helper / "daemons"),
        ("sapd", auth / "sapd"),
    ]:
        filename = f"org.unixnu.{name}.plist"
        job = plistlib.loads((base / filename).read_bytes())
        job["ProgramArguments"][0] = f"/usr/libexec/unixnu-{name}"
        (jobs / filename).write_bytes(plistlib.dumps(job, sort_keys=False))
    return hashes


def launchd(args, work, stage, scripts, runtime):
    # Prefer the runtime's already merged cache to retain Wi-Fi and Bluetooth changes.
    existing = next((body for name, _, body in load_script(scripts / "addon-add-dir.py").read(args.addon)
                     if name == CACHE), None)
    source = work / "source.plist"
    if existing is not None:
        source.write_bytes(existing)
    elif args.os_launchd_plist:
        shutil.copyfile(args.os_launchd_plist, source)
    elif args.os_root:
        shutil.copyfile(args.os_root / "System/Library" / CACHE, source)
    elif args.os_image:
        with runtime.os_mount(args.os_image.resolve(), work) as mount:
            shutil.copyfile(mount / "System/Library" / CACHE, source)
    elif args.binaries_only:
        print("No launchd cache supplied or staged; staging binaries only", file=sys.stderr)
        return None
    else:
        raise SystemExit("No launchd cache supplied or staged")

    # UniXNU rejects duplicate owner jobs. Replace only our jobs on reruns.
    data = plistlib.loads(source.read_bytes())
    jobs = work / "daemons"
    for path in jobs.glob("*.plist"):
        data["LaunchDaemons"].pop("/System/Library/LaunchDaemons/" + path.name, None)
    source.write_bytes(plistlib.dumps(data, fmt=plistlib.FMT_BINARY, sort_keys=False))
    cache = stage / CACHE
    report = runtime.merge_launchd_cache(source, jobs, cache, job_environment=ENVIRONMENT)
    report.update(runtime.sign_launchd_cache(cache))
    merged = plistlib.loads(cache.read_bytes())
    labels = {
        job.get("Label")
        for job in merged.get("LaunchDaemons", {}).values()
        if isinstance(job, dict)
    }
    missing = [label for label in REQUIRED_JOBS if label not in labels]
    if missing:
        raise SystemExit(f"merged launchd.plist missing daemons: {missing}")
    env = merged.get("EnvironmentVariables") or merged.get("LaunchDaemons")
    agent_env = None
    for job in merged.get("LaunchDaemons", {}).values():
        if isinstance(job, dict) and job.get("Label") == "com.apple.iconservices.iconservicesagent":
            agent_env = job.get("EnvironmentVariables")
            break
    if not agent_env or agent_env.get("CI_ENABLE_METAL_GPU") != "0":
        # job_environment may land as a top-level or per-job map depending on the merger.
        top = merged.get("EnvironmentVariables", {})
        if not (isinstance(top, dict) and "com.apple.iconservices.iconservicesagent" in str(merged)):
            raise SystemExit("merged launchd.plist missing iconservicesagent environment")
    return report


def stage_runtime(args, work):
    scripts = args.unixnu.resolve() / "scripts"
    runtime = load_script(scripts / "build-boot-runtime.py")
    stage = work / "stage"
    known = trust_hashes(args.trust.read_bytes())
    hashes = build(args.device.resolve() / "tools", work, stage, runtime)
    cache = launchd(args, work, stage, scripts, runtime)
    prefixes = ["auth/lib", "auth/libexec"]
    if cache:
        prefixes.append("xpc")
        # The detached launchd signature has its own CodeDirectory.
        hashes[CACHE] = cache["cdhash"]
    missing = sorted(set(hashes.values()) - known)
    addon, trust = work / "gpuaddon.bin", work / "owner-trust.bundle"
    run(scripts / "addon-add-dir.py", args.addon, addon,
        *(item for prefix in prefixes for item in (prefix, stage / prefix)))
    if missing:
        run(scripts / "trust-append-module.py", args.trust, trust, *missing)
        if trust_hashes(trust.read_bytes()) != known.union(missing):
            raise ValueError("unexpected trust bundle contents")
        shutil.move(trust, args.trust)
    shutil.move(addon, args.addon)
    return dict(build="24A446", addon=str(args.addon), trust=str(args.trust),
                cdhashes=hashes, appended=missing, launchd=cache)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("unixnu", "device", "addon", "trust"):
        parser.add_argument("--" + option, type=Path, required=True)
    source = parser.add_mutually_exclusive_group()
    for option in ("os-image", "os-root", "os-launchd-plist"):
        source.add_argument("--" + option, type=Path)
    parser.add_argument("--work", type=Path)
    parser.add_argument("--report", type=Path)
    parser.add_argument("--binaries-only", action="store_true")
    args = parser.parse_args()
    if args.work:
        args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work, prefix="auth-music-") as tmp:
        result = stage_runtime(args, Path(tmp).resolve())
    output = json.dumps(result, indent=2)
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(output + "\n", encoding="utf-8")
    print(output)


if __name__ == "__main__":
    main()
