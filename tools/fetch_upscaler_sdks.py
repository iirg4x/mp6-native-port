#!/usr/bin/env python3
"""Download the vendor upscaler SDKs the Windows build needs.

Writes build/upscaler-sdks/ (git-ignored):
  dlss/  NVIDIA DLSS SDK (headers, NGX static library, nvngx_dlss.dll)
  xess/  Intel XeSS SDK (headers, libxess.dll)
  ffx/   AMD FidelityFX / FSR SDK (headers, signed DX12 DLLs)

Only the parts the build uses are checked out. The pinned versions below are
the ones the port was tested with; tools/build_upscale_helper.py compiles
mp6_upscale.dll against them and stages the runtime DLLs plus licences.

  python tools/fetch_upscaler_sdks.py [--force]
"""
import argparse
import os
import shutil
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SDKS = os.path.join(ROOT, "build", "upscaler-sdks")

DLSS_REPO = "https://github.com/NVIDIA/DLSS.git"
DLSS_TAG = "v310.9.16"
XESS_REPO = "intel/xess"
XESS_TAG = "v3.0.2"
XESS_ZIP = "XeSS_SDK_3.0.2.zip"
FFX_REPO = "https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git"
FFX_TAG = "v2.4.0"


def run(cmd, cwd=None):
    print("+", " ".join(cmd))
    subprocess.run(cmd, cwd=cwd, check=True)


def sparse_clone(url, tag, dest, paths):
    run(["git", "clone", "--depth", "1", "--branch", tag, "--filter=blob:none", "--sparse", url, dest])
    run(["git", "sparse-checkout", "set", "--no-cone", *paths], cwd=dest)
    run(["git", "lfs", "pull"], cwd=dest)


def fetch_dlss(force):
    dest = os.path.join(SDKS, "dlss")
    if os.path.isfile(os.path.join(dest, "lib", "Windows_x86_64", "rel", "nvngx_dlss.dll")) and not force:
        return
    shutil.rmtree(dest, ignore_errors=True)
    sparse_clone(DLSS_REPO, DLSS_TAG, dest, ["/include/", "/lib/Windows_x86_64/", "/LICENSE.txt"])


def fetch_xess(force):
    dest = os.path.join(SDKS, "xess")
    if os.path.isfile(os.path.join(dest, "bin", "libxess.dll")) and not force:
        return
    shutil.rmtree(dest, ignore_errors=True)
    os.makedirs(dest)
    zip_dir = os.path.join(SDKS, "xess-zip")
    os.makedirs(zip_dir, exist_ok=True)
    run(["gh", "release", "download", XESS_TAG, "-R", XESS_REPO, "-p", XESS_ZIP, "-D", zip_dir, "--clobber"])
    with zipfile.ZipFile(os.path.join(zip_dir, XESS_ZIP)) as z:
        for name in z.namelist():
            # Headers, the runtime DLL and the licence texts; never the samples.
            if name.startswith("inc/") or name in ("bin/libxess.dll", "LICENSE.txt", "third-party-programs.txt"):
                z.extract(name, dest)
    shutil.rmtree(zip_dir, ignore_errors=True)


def fetch_ffx(force):
    dest = os.path.join(SDKS, "ffx")
    if os.path.isfile(os.path.join(dest, "Kits", "FidelityFX", "signedbin", "amd_fidelityfx_upscaler_dx12.dll")) \
            and not force:
        return
    shutil.rmtree(dest, ignore_errors=True)
    sparse_clone(FFX_REPO, FFX_TAG, dest, [
        "/Kits/FidelityFX/api/include/",
        "/Kits/FidelityFX/upscalers/include/",
        "/Kits/FidelityFX/signedbin/amd_fidelityfx_loader_dx12.dll",
        "/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_dx12.dll",
        "/Kits/FidelityFX/docs/license.md",
        "/Kits/FidelityFX/readme.md",
    ])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--force", action="store_true", help="download again even if present")
    args = ap.parse_args()
    os.makedirs(SDKS, exist_ok=True)
    fetch_dlss(args.force)
    fetch_xess(args.force)
    fetch_ffx(args.force)
    print("upscaler SDKs ready in", SDKS)
    return 0


if __name__ == "__main__":
    sys.exit(main())
