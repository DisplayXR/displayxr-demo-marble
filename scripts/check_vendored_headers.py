#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify every vendored OpenXR header is byte-identical to its pinned runtime commit.

openxr_includes/VENDORED.json maps each header in openxr_includes/openxr/ to a
displayxr-runtime commit. This script reads the runtime's copy at that commit from
a local clone (git show) and compares bytes. It also fails on a header that has no
pin, and on a pin whose header is missing.

    scripts/check_vendored_headers.py                       # runtime clone at ../displayxr-runtime
    scripts/check_vendored_headers.py --runtime <path>      # another clone

The loader pin follows from the same files: android/build.gradle reads
XR_CURRENT_API_VERSION out of openxr_includes/openxr/openxr.h and uses it as the
org.khronos.openxr:openxr_loader_for_android version, so the loader can never
drift from the headers.
"""
import argparse
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--runtime", default=os.path.join(os.path.dirname(ROOT), "displayxr-runtime"))
    ap.add_argument("--require-runtime", action="store_true",
                    help="fail (instead of skipping) when the runtime clone is absent")
    args = ap.parse_args()
    if not os.path.isdir(os.path.join(args.runtime, ".git")):
        print(f"skip: no displayxr-runtime clone at {args.runtime}")
        return 1 if args.require_runtime else 0

    with open(os.path.join(ROOT, "openxr_includes", "VENDORED.json")) as f:
        meta = json.load(f)
    vdir = os.path.join(ROOT, meta["vendor_dir"])
    pins = meta["pins"]
    on_disk = sorted(n for n in os.listdir(vdir) if n.endswith(".h"))

    bad = 0
    for name in on_disk:
        if name not in pins:
            print(f"UNPINNED  {name}")
            bad += 1
    for name, sha in sorted(pins.items()):
        local = os.path.join(vdir, name)
        if not os.path.exists(local):
            print(f"MISSING   {name} (pinned at {sha[:9]})")
            bad += 1
            continue
        try:
            upstream = subprocess.run(
                ["git", "-C", args.runtime, "show", f"{sha}:{meta['source_path']}{name}"],
                check=True, capture_output=True).stdout
        except subprocess.CalledProcessError as e:
            print(f"NO-SOURCE {name} @ {sha[:9]}: {e.stderr.decode().strip()}")
            bad += 1
            continue
        with open(local, "rb") as f:
            mine = f.read()
        if mine != upstream:
            print(f"DIFFERS   {name} vs runtime {sha[:9]}")
            bad += 1
        else:
            print(f"ok        {name} == runtime {sha[:9]}")
    if bad:
        print(f"{bad} problem(s)")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
