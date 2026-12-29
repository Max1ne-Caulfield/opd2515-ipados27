#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and sign libunixnu_icon_sw_ci.dylib for iPadOS 27 arm64e."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parent


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--pagesize", type=int, choices=(4096, 16384),
                        default=int(os.environ.get("UNIXNU_PAGE_SIZE", "4096")))
    args = parser.parse_args()

    out = args.output.resolve()
    (out / "lib").mkdir(parents=True, exist_ok=True)
    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    dylib = out / "lib/libunixnu_icon_sw_ci.dylib"
    subprocess.run(
        [
            "xcrun", "--sdk", "iphoneos", "clang",
            "-target", "arm64e-apple-ios27.0",
            "-isysroot", sdk,
            "-dynamiclib",
            "-fobjc-arc",
            "-O2",
            "-Wall", "-Wextra", "-Werror",
            "-install_name", "/usr/lib/libunixnu_icon_sw_ci.dylib",
            "-framework", "Foundation",
            "-framework", "CoreImage",
            str(ROOT / "IconSwCi.m"),
            "-o", str(dylib),
        ],
        check=True,
    )
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-",
            "--pagesize", str(args.pagesize),
            "--identifier", "org.unixnu.icon-sw-ci",
            str(dylib),
        ],
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(dylib)], check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(dylib)],
        check=True, capture_output=True, text=True,
    ).stderr
    match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not match:
        raise SystemExit("signed icon-sw-ci dylib has no CDHash")
    report = {
        "built": True,
        "arch": "arm64e",
        "page_size": args.pagesize,
        "cdhash": match[1],
        "sha256": hashlib.sha256(dylib.read_bytes()).hexdigest(),
    }
    (out / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report))


if __name__ == "__main__":
    main()
