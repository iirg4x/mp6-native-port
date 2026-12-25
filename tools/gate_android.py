#!/usr/bin/env python3
"""gate_android.py -- the per-merge Android cross-build gate (docs/TESTING.md).

Both Android artifacts build:
    headless  (build.py --target aarch64-android)            -> build/android/
    windowed  (build.py --target aarch64-android --windowed) -> build/android/aurora/
then Gradle assembles a fresh APK of the selected configuration and the gate
inspects its exact native-library/resource manifest. Catches NDK, bionic, API,
Aurora and Gradle packaging drift. On-device checks stay manual.

Usage:
    python tools/gate_android.py
    python tools/gate_android.py --configuration release

Exit 0 = everything built and the APK inspection passed.
"""
import argparse
import os
import subprocess
import sys

NATIVE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_PY = os.path.join(NATIVE_ROOT, "tools", "build.py")

if NATIVE_ROOT not in sys.path:
    sys.path.insert(0, NATIVE_ROOT)
from setup.lib import common, step_android


def run(cmd):
    print(f"[gate-android] $ {' '.join(str(c) for c in cmd)}")
    sys.stdout.flush()
    return subprocess.run(cmd)


def builds(allow_dirty_decomp=False, configuration="debug"):
    for label, extra in (("headless", []), ("windowed", ["--windowed"])):
        override = ["--allow-dirty-decomp"] if allow_dirty_decomp else []
        proc = run([sys.executable, BUILD_PY, "--target", "aarch64-android",
                    "--configuration", configuration] + extra + override)
        if proc.returncode != 0:
            print(f"[gate-android] FAIL: android {label} build exited {proc.returncode}")
            return False
        print(f"[gate-android] android {label} build OK")
    try:
        apk = step_android.build_apk(NATIVE_ROOT, variant=configuration)
    except common.SetupError as exc:
        print(f"[gate-android] FAIL: {configuration} APK build/inspection: {exc.message}")
        if exc.hint:
            print(f"[gate-android]   {exc.hint}")
        return False
    print(f"[gate-android] fresh {configuration} APK compiled + inspected OK: {apk}")
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--allow-dirty-decomp", action="store_true",
                    help="explicit development-only passthrough to build.py's reproducibility override")
    ap.add_argument("--configuration", choices=("debug", "release"), default="debug",
                    help="native/APK mode: debug=-O0 or release=-O2/-fno-strict-aliasing "
                         "plus lint (default: debug)")
    args = ap.parse_args()
    if not builds(args.allow_dirty_decomp, args.configuration):
        return 1
    print(f"[gate-android] PASS ({args.configuration} native/Gradle/APK inspection)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
