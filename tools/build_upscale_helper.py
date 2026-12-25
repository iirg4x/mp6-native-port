#!/usr/bin/env python3
"""Build mp6_upscale.dll (DLSS / XeSS / FSR helper) with MSVC and stage it.

The game links with a MinGW-ABI toolchain, which cannot link NVIDIA's NGX
static library, so the vendor upscalers live in this separate MSVC DLL (see
third_party/aurora/lib/gfx/upscale_helper_api.h). Needs Visual Studio's C++
tools and the SDKs from tools/fetch_upscaler_sdks.py.

Stages into the output folder (default build/release):
  mp6_upscale.dll, nvngx_dlss.dll, libxess.dll,
  amd_fidelityfx_loader_dx12.dll, amd_fidelityfx_upscaler_dx12.dll,
  licenses/upscalers/*  (the vendor licence texts that must ship with them)

  python tools/build_upscale_helper.py [--out build/release]
"""
import argparse
import os
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SDKS = os.path.join(ROOT, "build", "upscaler-sdks")
SRC = os.path.join(ROOT, "tools", "upscale_helper", "mp6_upscale.cpp")
OBJ = os.path.join(ROOT, "build", "upscale-helper")

DLSS = os.path.join(SDKS, "dlss")
XESS = os.path.join(SDKS, "xess")
FFX = os.path.join(SDKS, "ffx", "Kits", "FidelityFX")

RUNTIME = [
    (os.path.join(DLSS, "lib", "Windows_x86_64", "rel", "nvngx_dlss.dll"), "nvngx_dlss.dll"),
    (os.path.join(XESS, "bin", "libxess.dll"), "libxess.dll"),
    (os.path.join(FFX, "signedbin", "amd_fidelityfx_loader_dx12.dll"), "amd_fidelityfx_loader_dx12.dll"),
    (os.path.join(FFX, "signedbin", "amd_fidelityfx_upscaler_dx12.dll"), "amd_fidelityfx_upscaler_dx12.dll"),
]
LICENSES = [
    (os.path.join(DLSS, "LICENSE.txt"), "NVIDIA-DLSS-LICENSE.txt"),
    (os.path.join(XESS, "LICENSE.txt"), "Intel-XeSS-LICENSE.txt"),
    (os.path.join(XESS, "third-party-programs.txt"), "Intel-XeSS-third-party-programs.txt"),
    (os.path.join(FFX, "docs", "license.md"), "AMD-FSR-LICENSE.md"),
]


def vcvars():
    vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                           "Microsoft Visual Studio", "Installer", "vswhere.exe")
    out = subprocess.run([vswhere, "-latest", "-products", "*", "-requires",
                          "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
                         capture_output=True, text=True, check=True).stdout.strip().splitlines()
    if not out:
        sys.exit("Visual Studio C++ tools not found (vswhere)")
    path = os.path.join(out[0], "VC", "Auxiliary", "Build", "vcvars64.bat")
    if not os.path.isfile(path):
        sys.exit(f"missing {path}")
    return path


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", default=os.path.join(ROOT, "build", "release"))
    ap.add_argument("--dawn-sdk", help="the Windows Dawn SDK Aurora uses: the helper then runs on Dawn's own "
                                       "D3D12 device and queue")
    args = ap.parse_args()
    for path, _ in RUNTIME + LICENSES:
        if not os.path.isfile(path):
            sys.exit(f"missing {path}: run tools/fetch_upscaler_sdks.py first")
    os.makedirs(OBJ, exist_ok=True)
    dll = os.path.join(OBJ, "mp6_upscale.dll")
    dawn_compile = []
    dawn_link = []
    if args.dawn_sdk:
        dawn_sdk = os.path.abspath(args.dawn_sdk)
        dawn_include = os.path.join(dawn_sdk, "include")
        dawn_lib = os.path.join(dawn_sdk, "lib", "webgpu_dawn.lib")
        if os.path.isfile(os.path.join(dawn_include, "dawn", "native", "D3D12Backend.h")) and os.path.isfile(dawn_lib):
            dawn_compile = ["/DMP6UP_WITH_DAWN", f"/external:I{dawn_include}", "/external:W0"]
            dawn_link = [dawn_lib, "delayimp.lib", "/DELAYLOAD:webgpu_dawn.dll"]
        else:
            print("  Dawn SDK not found at", dawn_sdk, "- the upscalers keep their own device")
    cl = [
        "cl", "/nologo", "/std:c++20", "/O2", "/MT", "/EHsc", "/W3", "/LD", "/DUNICODE", "/D_UNICODE",
        *dawn_compile,
        f"/I{os.path.join(DLSS, 'include')}",
        f"/I{os.path.join(XESS, 'inc')}",
        f"/I{os.path.join(FFX, 'api', 'include')}",
        f"/I{os.path.join(FFX, 'upscalers', 'include')}",
        f"/Fo{OBJ}\\", f"/Fe{dll}", SRC,
        "/link", "/NOLOGO", f"/LIBPATH:{os.path.join(DLSS, 'lib', 'Windows_x86_64', 'x64')}",
        "nvsdk_ngx_s.lib", "d3d12.lib", "dxgi.lib", "version.lib", "advapi32.lib", "user32.lib",
        *dawn_link,
    ]
    # One cmd line: vcvars64 sets up the environment cl runs in.
    script = os.path.join(OBJ, "build.cmd")
    with open(script, "w", encoding="utf-8") as f:
        f.write("@echo off\n")
        f.write(f'call "{vcvars()}" >nul || exit /b 1\n')
        f.write(subprocess.list2cmdline(cl) + "\n")
    subprocess.run(["cmd", "/c", script], check=True)

    os.makedirs(args.out, exist_ok=True)
    shutil.copy2(dll, os.path.join(args.out, "mp6_upscale.dll"))
    for src, name in RUNTIME:
        shutil.copy2(src, os.path.join(args.out, name))
    lic = os.path.join(args.out, "licenses", "upscalers")
    os.makedirs(lic, exist_ok=True)
    for src, name in LICENSES:
        shutil.copy2(src, os.path.join(lic, name))
    print("staged mp6_upscale.dll and vendor runtimes in", args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
