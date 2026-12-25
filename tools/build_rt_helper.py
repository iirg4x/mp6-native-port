#!/usr/bin/env python3
"""Build the x64 Windows DXR helper and stage mp6_rt.dll.

Requires MSVC Build Tools and a Windows SDK with the x64 DirectX Shader
Compiler. The DXIL shader is embedded. Pass the Windows Dawn SDK already
used by Aurora to enable its shared D3D12 graphics queue.

To verify the real GPU path with a DXR 1.1 adapter, run:
    python tools/build_rt_helper.py --out build/rt-helper --smoke-test
"""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tools" / "rt_helper"
BUILD = ROOT / "build" / "rt-helper"


class MissingToolchain(Exception):
    pass


def msvc_environment(scratch):
    if os.name != "nt":
        raise MissingToolchain("an x64 Windows build host is required")
    program_files = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
    vswhere = program_files / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if shutil.which("cl.exe") and os.environ.get("VSCMD_ARG_TGT_ARCH") == "x64":
        return os.environ.copy()
    if not vswhere.is_file():
        raise MissingToolchain("Visual Studio Installer's vswhere.exe was not found")
    path = subprocess.run(
        [str(vswhere), "-latest", "-products", "*", "-requires",
         "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath"],
        capture_output=True, text=True, check=True,
    ).stdout.strip()
    vcvars = Path(path) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not path or not vcvars.is_file():
        raise MissingToolchain("MSVC x64 C++ Build Tools were not found")
    setup = scratch / "msvc-env.cmd"
    setup.write_text(f'@echo off\ncall "{vcvars}" >nul || exit /b 1\nset\n', encoding="utf-8")
    result = subprocess.run(["cmd.exe", "/d", "/u", "/c", str(setup)], cwd=scratch,
                            stdout=subprocess.PIPE, encoding="utf-16-le", errors="replace")
    if result.returncode:
        raise MissingToolchain("MSVC could not initialize its x64 Windows SDK environment")
    env = dict(line.split("=", 1) for line in result.stdout.splitlines()
               if "=" in line and not line.startswith("="))
    return env


def locate_dxc(env):
    path = shutil.which("dxc.exe", path=env.get("Path", env.get("PATH")))
    if path:
        return Path(path)
    sdk = env.get("WindowsSdkDir")
    if sdk:
        bin_dir = Path(sdk) / "bin"
        version = env.get("WindowsSDKVersion", "").rstrip("\\/")
        preferred = bin_dir / version / "x64" / "dxc.exe"
        if preferred.is_file():
            return preferred
        versions = sorted(bin_dir.glob("10.*"), key=lambda folder: tuple(map(int, folder.name.split("."))),
                          reverse=True)
        for folder in versions:
            executable = folder / "x64" / "dxc.exe"
            if executable.is_file():
                return executable
    raise MissingToolchain("Windows SDK x64 DirectX Shader Compiler (dxc.exe) was not found")


def build(scratch, output, smoke_test, dawn_sdk=None, player=False):
    env = msvc_environment(scratch)
    dxc = locate_dxc(env)
    compiler = shutil.which("cl.exe", path=env.get("Path", env.get("PATH")))
    if not compiler:
        raise MissingToolchain("MSVC x64 compiler was not found")
    def compile_shader(filename, entry, header, variable, *defines):
        args = [str(dxc), "-T", "cs_6_5", "-E", entry, "-O3", "-WX"]
        for define in defines:
            args += ["-D", define]
        subprocess.run([*args, "-Fh", header, "-Vn", variable, str(SOURCE / filename)],
                       cwd=scratch, check=True)

    compile_shader("raytracing.hlsl", "main", "raytracing_dxil.h", "kRaytracingDxil")
    compile_shader("raytracing.hlsl", "main", "raytracing_no_wave_dxil.h", "kRaytracingNoWaveDxil",
                   "MP6RT_NO_WAVE_OPS")
    compile_shader("raytracing.hlsl", "main", "raytracing_planar_dxil.h", "kRaytracingPlanarDxil",
                   "MP6RT_PLANAR_VISIBILITY")
    compile_shader("raytracing.hlsl", "main", "raytracing_planar_no_wave_dxil.h", "kRaytracingPlanarNoWaveDxil",
                   "MP6RT_PLANAR_VISIBILITY", "MP6RT_NO_WAVE_OPS")
    compile_shader("planar_grid.hlsl", "buildPlanarGrid", "planar_grid_dxil.h", "kPlanarGridDxil")
    dawn_compile = []
    dawn_link = []
    if dawn_sdk is not None:
        dawn_include = dawn_sdk / "include"
        dawn_lib = dawn_sdk / "lib" / "webgpu_dawn.lib"
        dawn_runtime = dawn_sdk / "bin" / "webgpu_dawn.dll"
        if (dawn_include / "dawn/native/D3D12Backend.h").is_file() and dawn_lib.is_file() and dawn_runtime.is_file():
            dawn_compile = ["/DMP6RT_WITH_DAWN", f"/external:I{dawn_include}", "/external:W0"]
            dawn_link = [str(dawn_lib), "delayimp.lib", "/DELAYLOAD:webgpu_dawn.dll"]
    profile = [] if player else ["/Zi"]
    symbols = [] if player else ["/DEBUG", "/PDB:mp6_rt.pdb"]
    subprocess.run([compiler, "/nologo", "/std:c++20", "/O2", "/MT", "/EHsc", "/W4", "/WX", "/LD", *profile,
                    f"/I{scratch}", *dawn_compile, str(SOURCE / "mp6_rt.cpp"), "/Femp6_rt.dll", "/link", "/NOLOGO",
                    *symbols, "/OPT:REF", "/OPT:ICF",
                    "d3d12.lib", "dxgi.lib", *dawn_link], cwd=scratch, env=env, check=True)
    if smoke_test:
        source = ROOT / "tests" / "native" / "rt_gpu_smoke.cpp"
        test_flags = ["/DMP6RT_TEST_PLAYER"] if player else []
        subprocess.run([compiler, "/nologo", "/std:c++20", "/O2", "/MT", "/EHsc", *test_flags, str(source),
                        "/Fert_gpu_smoke.exe", "/link", "/NOLOGO", "d3d12.lib", "dxgi.lib"],
                       cwd=scratch, env=env, check=True)
        subprocess.run([str(scratch / "rt_gpu_smoke.exe")], cwd=scratch, check=True)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(prefix="mp6_rt.", suffix=".tmp", dir=output, delete=False) as staging:
        staged = Path(staging.name)
    try:
        shutil.copy2(scratch / "mp6_rt.dll", staged)
        staged.replace(output / "mp6_rt.dll")
        if not player:
            shutil.copy2(scratch / "mp6_rt.pdb", staged)
            staged.replace(output / "mp6_rt.pdb")
    finally:
        staged.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", type=Path, default=ROOT / "build" / "release")
    parser.add_argument("--if-available", action="store_true", help="skip if the required toolchain is unavailable")
    parser.add_argument("--smoke-test", action="store_true", help="verify GPU visibility before staging the helper")
    parser.add_argument("--player", action="store_true", help="omit profiling, GPU timing queries and symbols")
    parser.add_argument("--dawn-sdk", type=Path, help="use the Windows Dawn SDK paired with Aurora when available")
    args = parser.parse_args()
    BUILD.mkdir(parents=True, exist_ok=True)
    try:
        with tempfile.TemporaryDirectory(prefix="compile-", dir=BUILD) as scratch:
            dawn_sdk = args.dawn_sdk.resolve() if args.dawn_sdk is not None else None
            build(Path(scratch), args.out.resolve(), args.smoke_test, dawn_sdk, player=args.player)
    except MissingToolchain as error:
        if args.player and (args.out / "mp6_rt.dll").exists():
            print(f"Cannot verify the existing DXR helper for a player build: {error}", file=sys.stderr)
            return 1
        print(f"DXR helper build skipped: {error}", file=sys.stderr)
        return 0 if args.if_available else 1
    print(f"Staged {args.out / 'mp6_rt.dll'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
