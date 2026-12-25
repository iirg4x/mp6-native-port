#!/usr/bin/env python3
"""
build.py -- the build driver for mp6native.exe.

There is no CMake step for the game itself: CMAKE_C_COMPILER as a "zig;cc"
list does not survive CMake's compiler-detection bootstrap (it mis-splits
the value). This plain Python/subprocess driver compiles every .c file to
a .o via `zig cc`, in parallel, incrementally (a unit rebuilds when its
command or any dependency in its depfile changes), then links everything into
build/mp6native.exe with a fixed low image base and ASLR disabled (see
src/os/arena.c's header comment for why).

Usage:
    python tools/build.py            # build
    python tools/build.py --clean    # remove build/ first
    python tools/build.py --link-only
    python tools/build.py --target aarch64-android --windowed --configuration release
"""
import argparse
import concurrent.futures
import glob
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import apply_patches  # noqa: E402 -- surgical patch queue, see its own docstring
import fetch_nod  # noqa: E402 -- pinned nod artifact verification
import native_overlays  # noqa: E402 -- recovered REL overlays and their namespaces
import host_cpus  # noqa: E402 -- MP6_CPU_EXCLUDE affinity + default job count

NATIVE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))   # .../mp6-native
PORT_ROOT = os.path.dirname(NATIVE_ROOT)                                    # .../port
if NATIVE_ROOT not in sys.path:
    sys.path.insert(0, NATIVE_ROOT)
from setup.lib import common as setup_common  # noqa: E402 -- shared path contract

DECOMP = setup_common.DECOMP_DIR
ZIG = os.path.join(PORT_ROOT, "toolchain", "zig-x86_64-windows-0.16.0", "zig.exe")
BUILD_DIR = os.path.join(NATIVE_ROOT, "build")
OBJ_DIR = os.path.join(BUILD_DIR, "obj")
WINDOWS_CONFIGURATION = "debug"
AURORA_ARTIFACT_STAMP = None
PATCHED_SRC_DIR = os.path.join(BUILD_DIR, "patched-src")

TARGET = "x86_64-windows-gnu"
IMAGE_BASE = "0x10000000"  # see src/os/arena.c: keeps code/static-data pointers <4GB

# ---------------------------------------------------------------------------
# the `--target aarch64-android` row --
# the design's own target-row table, first row beyond Windows. Game
# TUs compile with NDK clang (r27d, port/android-sdk/ndk/<ver>; NOT
# zig-android -- the design's own cross-toolchain-ABI argument) into a
# SEPARATE build tree (build/android/) so the Windows build's objects,
# generated headers and incremental state are bit-for-bit untouched by an
# android build and vice versa (the MSL override headers genuinely differ
# per target -- absolute paths into each toolchain's real libc -- so they
# can never share a directory). Output: build/android/libmp6game.so (ALL
# game/REL TUs + src/os + src/host with host_android.c -- the
# headless TU set; -shared -fPIC, 16KB max-page-size per the design's own risk analysis) +
# build/android/mp6launcher (the probe-shaped loader exe, see
# src/android/mp6launcher.c). Headless-only by design: aurora/SDL for
# Android is the android row.
ANDROID_API_LEVEL = 28  # matches the probe row used during Android bring-up
ANDROID_NDK_VERSION = fetch_nod.ANDROID_NDK_VERSION
ANDROID_TRIPLE = f"aarch64-linux-android{ANDROID_API_LEVEL}"
ANDROID_BUILD_DIR = os.path.join(BUILD_DIR, "android")
ANDROID_OBJ_DIR = os.path.join(ANDROID_BUILD_DIR, "obj")
ANDROID_MSL_OVERRIDE = os.path.join(ANDROID_BUILD_DIR, "msl_override")
ANDROID_PATCHED_INCLUDE = os.path.join(ANDROID_BUILD_DIR, "patched_include")
ANDROID_NATIVE_MANIFEST_VERSION = 2
ANDROID_OPTIMIZATION = {"debug": "-O0", "release": "-O2"}
ANDROID_RELEASE_SAFETY_FLAGS = ("-fno-strict-aliasing", "-DNDEBUG")
# The on-device smoke layout (everything
# under /data/local/tmp/mp6. These bake the DEVICE-side fallback paths into
# the .so the same way MP6_DVD_FILES_ROOT below bakes this repo's absolute
# Windows paths into the exe; at runtime host_android.c's
# mp6_host_disc_root (driven by the launcher's MP6_HOST_BASE) normally
# resolves the same tree anyway, so these are the same belt-and-suspenders
# fallback the Windows build keeps.
ANDROID_DEVICE_BASE = "/data/local/tmp/mp6"
ANDROID_DVD_FILES_ROOT = ANDROID_DEVICE_BASE + "/GP6E01/files"
ANDROID_DVD_FST_PATH = ANDROID_DEVICE_BASE + "/GP6E01/sys/fst.bin"


def _find_ndk_root():
    """Select only the audited r27d NDK; never let "newest" change the ABI."""
    env = os.environ.get("ANDROID_NDK_ROOT")
    candidate = env if env else os.path.join(
        PORT_ROOT, "android-sdk", "ndk", ANDROID_NDK_VERSION
    )
    candidate = os.path.realpath(candidate)
    if (not os.path.isdir(candidate)
            or os.path.basename(candidate) != ANDROID_NDK_VERSION):
        return None
    properties = os.path.join(candidate, "source.properties")
    try:
        with open(properties, "r", encoding="utf-8") as f:
            revisions = [
                line.split("=", 1)[1].strip() for line in f
                if "=" in line and line.split("=", 1)[0].strip() == "Pkg.Revision"
            ]
    except OSError:
        return None
    return candidate if revisions == [ANDROID_NDK_VERSION] else None


def _ndk_clang(ndk_root):
    return os.path.join(ndk_root, "toolchains", "llvm", "prebuilt",
                        "windows-x86_64", "bin", "clang.exe")


def _find_ndk_libc_dir(name):
    """The android analogue of _find_zig_libc_dir (below): where the REAL
    system header lives for the MSL-override shadow files. bionic's libc
    headers are in the NDK sysroot; float.h/stdarg.h/stddef.h are compiler
    headers from clang's own resource dir (lib/clang/<ver>/include)."""
    ndk = _find_ndk_root()
    if not ndk:
        return None
    prebuilt = os.path.join(ndk, "toolchains", "llvm", "prebuilt", "windows-x86_64")
    candidates = [os.path.join(prebuilt, "sysroot", "usr", "include")]
    clang_base = os.path.join(prebuilt, "lib", "clang")
    if os.path.isdir(clang_base):
        for ver in sorted(os.listdir(clang_base)):
            candidates.append(os.path.join(clang_base, ver, "include"))
    for d in candidates:
        if os.path.exists(os.path.join(d, name)):
            return os.path.join(d, name)
    return None

DECOMP_INCLUDE = os.path.join(DECOMP, "include")
# The decomp's SDK headers (dolphin/, musyx/) are the console originals and no
# longer build for a PC target. compat/sdk carries the last revision that did
# (decomp 8d1bfae: TARGET_PC integer types, AT_ADDRESS declarations) and is
# searched first.
SDK_INCLUDE = os.path.join(NATIVE_ROOT, "compat", "sdk")


def _decomp_header(rel):
    """A decomp header by include path, preferring the PC-capable SDK copy."""
    sdk = os.path.join(SDK_INCLUDE, rel.replace("/", os.sep))
    return sdk if os.path.isfile(sdk) else os.path.join(DECOMP_INCLUDE, rel.replace("/", os.sep))
SHIM_INCLUDE = os.path.join(NATIVE_ROOT, "include")  # moved up here: AURORA_FLAGS (below) needs it too
# src/host/host.h -- the OS seam interface. On BOTH flag sets (like
# SHIM_INCLUDE) since seam consumers span both flavors: common-flavor TUs
# (arena/process_native/card/dvd/shims_manual/msm_bridge) AND aurora-flavor
# ones (aurora_bridge.c's tick throttle, main_native.c's crash-install call).
HOST_INCLUDE = os.path.join(NATIVE_ROOT, "src", "host")

# The real, extracted GameCube disc tree -- src/dvd/dvd_files.c reads
# orig/GP6E01/sys/fst.bin (the real File String Table) and serves real
# bytes straight out of orig/GP6E01/files/ at runtime (NOT baked into the
# binary) -- so the RUNNING exe needs these two absolute, forward-slash
# paths (avoids C-string backslash-escaping entirely), baked in as -D's the
# same way DECOMP_INCLUDE etc. are already absolute build-time paths.
# An explicit Port-local extraction keeps the dependency checkout read-only.
MP6_DISC_ROOT = setup_common._workspace_path_override(
    "MP6_DISC_ROOT", os.path.join(DECOMP, "orig", "GP6E01")
)
MP6_DVD_ROOT_EXPLICIT = bool(os.environ.get("MP6_DISC_ROOT", "").strip())
MP6_DVD_FILES_ROOT = os.path.join(MP6_DISC_ROOT, "files").replace("\\", "/")
MP6_DVD_FST_PATH = os.path.join(MP6_DISC_ROOT, "sys", "fst.bin").replace("\\", "/")

# The launcher's bottom-right version line (partyboard shows its git
# describe there). Resolved once per build-driver run; "dev" when git is
# unavailable.
_MP6_PORT_VERSION = None
def mp6_port_version():
    global _MP6_PORT_VERSION
    if _MP6_PORT_VERSION is None:
        try:
            _MP6_PORT_VERSION = subprocess.run(
                ["git", "-C", NATIVE_ROOT, "rev-parse", "--short", "HEAD"],
                capture_output=True, text=True, timeout=10).stdout.strip() or "dev"
        except Exception:
            _MP6_PORT_VERSION = "dev"
    return _MP6_PORT_VERSION


def mp6_port_release_defines():
    """VERSION and VERSION_CODE for the same line, which reads
    "0.5.0-rc7 (40160, <commit>)": the code is what Android compares when a
    dev APK updates itself, so it is the number to read off the screen."""
    out = []
    try:
        with open(os.path.join(NATIVE_ROOT, "VERSION"), encoding="utf-8") as f:
            out.append(f'-DMP6_PORT_RELEASE="{f.read().strip()}"')
        with open(os.path.join(NATIVE_ROOT, "VERSION_CODE"), encoding="utf-8") as f:
            out.append(f"-DMP6_PORT_VERSION_CODE={int(f.read().strip())}")
    except (OSError, ValueError):
        pass
    return out

# game/decode.c's HuDecodeZlib needs REAL zlib -- see src/null/
# shims_manual.c's own comment for why a fake inflate() (never actually
# decompressing anything) is not an option once real disc data is in play.
# Reuses the exact zlib-ng build
# Aurora's own CMake already fetches+builds (build/aurora-debug/
# _deps/zlib-build/) for BOTH build modes now, not just aurora's --
# zlib-ng is plain C with no Aurora/C++ dependency of its own, so linking
# its already-built DLL into --headless too is far simpler than hand-
# building zlib-ng's own SIMD-dispatch machinery from source a second time
# just for this one build mode. (AURORA_DEPS is defined below this point in
# the file currently, so these two are resolved lazily inside main()/the
# link step instead of as flat module-level constants like the DVD paths
# above -- see MP6_ZLIB_LIB_ITEM/MP6_ZLIB_DLL usage further down.)

# ---------------------------------------------------------------------------
# Aurora is vendored in third_party/aurora (see its MP6_PROVENANCE.md); this
# driver only reads the artifacts of its CMake trees under build/.
# AURORA_LEGACY_CHECKOUT, the former shared checkout, is only read as a cache of
# already-fetched third-party sources (_deps) while this workspace has no Debug
# tree of its own.
AURORA_SOURCE = os.path.join(NATIVE_ROOT, "third_party", "aurora")
AURORA_ROOT = AURORA_SOURCE
AURORA_INCLUDE = os.path.join(AURORA_SOURCE, "include")
HEADLESS_MATH_SOURCES = tuple(
    os.path.join(AURORA_SOURCE, "lib", "dolphin", "mtx", name + ".c")
    for name in ("vec", "mtx", "mtxvec", "mtx44", "mtxstack", "quat")
)
AURORA_LEGACY_CHECKOUT = os.path.normpath(os.path.join(PORT_ROOT, "..", "external_refs", "repos", "aurora"))
AURORA_BUILD = os.path.join(BUILD_DIR, "aurora-debug")
AURORA_DEPS = os.path.join(AURORA_BUILD, "_deps")

# ---------------------------------------------------------------------------
# The windowed build links the RmlUi-enabled tree (setup/lib/step_aurora.py has
# the recipe). That tree must be configured with
# CMAKE_CXX_FLAGS="-include include/mp6_host_section.h" and precompiled headers
# off: Aurora, RmlUi and abseil are static archives, so without the carve-out a
# savestate would capture and restore their globals (window, WebGPU device,
# render thread, RmlUi context) like game state. C++ only, because the pragma
# turns C tentative definitions into duplicate symbols; PCH off, because the
# pragma does not reach PCH-using TUs (RmlUi's statics were restored and the
# process died at exit).
AURORA_BUILD_RMLUI = os.path.join(BUILD_DIR, "aurora-debug-rmlui")
AURORA_DEPS_RMLUI = os.path.join(AURORA_BUILD_RMLUI, "_deps")


def main_checkout_root():
    """The repository's primary checkout (this one unless this is a git
    worktree), or None. Worktrees reuse its fetched dependency sources."""
    try:
        common = subprocess.run(["git", "-C", NATIVE_ROOT, "rev-parse", "--path-format=absolute",
                                 "--git-common-dir"], capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return None
    path = native_path(common.stdout.strip())
    if common.returncode != 0 or os.path.basename(path) != ".git":
        return None
    return os.path.dirname(path)


def native_path(path):
    """MSYS2 git (devkitPro's is first on PATH here) prints POSIX paths such as
    /home/... that Windows Python would read as C:\\home\\...; cygpath maps them."""
    if os.name == "nt" and path.startswith("/"):
        try:
            converted = subprocess.run(["cygpath", "-w", path], capture_output=True, text=True,
                                       timeout=10).stdout.strip()
        except (OSError, subprocess.SubprocessError):
            converted = ""
        if converted:
            return converted
    return path


def aurora_deps_cache(android=False):
    """Fetched third-party sources (FetchContent *-src dirs) to configure a
    new Aurora tree from without downloading: this workspace's own tree first,
    then the primary checkout's (for a git worktree), then the legacy shared
    checkout's. tools/aurora_deps.py applies the compat/aurora/deps/ patches
    to the copy it makes."""
    if android:
        main = main_checkout_root()
        candidates = [os.path.join(BUILD_DIR, "android-aurora", "_deps")]
        if main:
            candidates.append(os.path.join(main, "build", "android-aurora", "_deps"))
        candidates.append(os.path.join(AURORA_LEGACY_CHECKOUT, "build-android-rmlui", "_deps"))
    else:
        candidates = [AURORA_DEPS_RMLUI, os.path.join(AURORA_LEGACY_CHECKOUT, "build-rmlui", "_deps")]
    for path in candidates:
        if os.path.isdir(path):
            return path
    return candidates[0]

# See the zlib comment further up -- resolved here (not as a flat constant
# next to MP6_DVD_FILES_ROOT) simply because AURORA_DEPS has to exist
# first. Used by BOTH build modes' link step / DLL-copy step below.
MP6_ZLIB_LIB_ITEM = os.path.join(AURORA_DEPS, "zlib-build", "libzlib.dll.a")
MP6_ZLIB_DLL = os.path.join(AURORA_DEPS, "zlib-build", "libzlib1.dll")

# Mirrors examples/CMakeFiles/simple.dir/simple.c.obj's own `INCLUDES =` line
# in aurora/build/build.ninja. fmt/sdl3/xxhash/imgui/dawn are all transitive
# PUBLIC/INTERFACE include dirs of the aurora_* targets, propagated to any
# consumer by CMake regardless of whether that consumer's OWN code touches
# them directly -- kept here for the same reason (our 2 consuming files
# currently only need aurora/*.h + dolphin/*.h, but this stays a faithful
# mirror of the proven-working example rather than a trimmed guess).
AURORA_COMPILE_INCLUDES = [
    ("-I", AURORA_INCLUDE),
    ("-I", os.path.join(AURORA_DEPS, "fmt-src", "include")),
    ("-I", os.path.join(AURORA_DEPS, "sdl3_prebuilt-src", "include")),
    ("-I", os.path.join(AURORA_DEPS, "xxhash-src", "cmake_unofficial", "..")),
    ("-I", os.path.join(AURORA_DEPS, "imgui-src")),
    ("-isystem", os.path.join(AURORA_DEPS, "dawn_prebuilt-src", "include")),
]
# Mirrors the same compile rule's `DEFINES =` line exactly -- the
# already-proven set, not a trimmed-down guess.
AURORA_DEFINES = [
    "-DAURORA", "-DAURORA_ENABLE_GX",
    "-DIMGUI_ENABLE_FREETYPE", '-DIMGUI_USER_CONFIG="aurora/imgui_config.h"',
    "-DTARGET_PC", "-DWEBGPU_DAWN",
]
# src/main_native.c and src/gx/aurora_bridge.c ONLY -- see
# aurora_bridge.c's own header comment for why these two files deliberately
# do NOT also get COMMON_FLAGS's decomp -I's / -include dolphin_compat.h
# (both header trees have e.g. `dolphin/gx/GXGeometry.h` at the identical
# relative path; mixing both -I roots in one TU would make -I ORDER, not
# authorial intent, decide which tree's copy `#include <dolphin/...>`
# resolves to, for every such header in that one file).
AURORA_FLAGS = [
    "-target", TARGET,
    # See COMMON_FLAGS's own comment on -g/-gcodeview -- kept consistent
    # between both flag sets so an Aurora-only TU (src/gx/aurora_bridge.c,
    # the non-headless src/main_native.c, etc.) resolves symbols just as
    # well as a COMMON_FLAGS one.
    "-g", "-gcodeview",
    "-std=gnu11",
    # mp6_boot.h/mp6_shim_log.h only (both plain-C, no decomp dependency at
    # all -- verified) -- safe to add unconditionally since nothing under
    # include/ is named like anything in AURORA_INCLUDE's own tree.
    "-I", SHIM_INCLUDE,
    # host.h (plain C, stdint/stddef only -- deliberately depends on
    # NEITHER dolphin.h flavor, see its own header comment) for
    # aurora_bridge.c's throttle + main_native.c's crash-install call.
    "-I", HOST_INCLUDE,
] + [x for pair in AURORA_COMPILE_INCLUDES for x in pair] + AURORA_DEFINES

# abseil archives RmlUi pulls in, in the order Aurora's CMake link line emits
# them (static-archive order matters). Shared verbatim by the Windows and
# Android Aurora link lists; Windows alone inserts -ladvapi32 between the
# two halves, exactly where CMake places it.
_RMLUI_ABSEIL_LINK_HEAD = [
    "_deps/abseil-cpp-build/absl/strings/libabsl_cord.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_cordz_info.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_cord_internal.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_cordz_functions.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_cordz_handle.a",
    "_deps/abseil-cpp-build/absl/crc/libabsl_crc_cord_state.a",
    "_deps/abseil-cpp-build/absl/crc/libabsl_crc32c.a",
    "_deps/abseil-cpp-build/absl/crc/libabsl_crc_internal.a",
    "_deps/abseil-cpp-build/absl/crc/libabsl_crc_cpu_detect.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_str_format_internal.a",
    "_deps/abseil-cpp-build/absl/container/libabsl_raw_hash_set.a",
    "_deps/abseil-cpp-build/absl/hash/libabsl_hash.a",
    "_deps/abseil-cpp-build/absl/types/libabsl_bad_optional_access.a",
    "_deps/abseil-cpp-build/absl/hash/libabsl_city.a",
    "_deps/abseil-cpp-build/absl/types/libabsl_bad_variant_access.a",
    "_deps/abseil-cpp-build/absl/hash/libabsl_low_level_hash.a",
    "_deps/abseil-cpp-build/absl/container/libabsl_hashtablez_sampler.a",
    "_deps/abseil-cpp-build/absl/profiling/libabsl_exponential_biased.a",
    "_deps/abseil-cpp-build/absl/synchronization/libabsl_synchronization.a",
    "_deps/abseil-cpp-build/absl/debugging/libabsl_stacktrace.a",
    "_deps/abseil-cpp-build/absl/synchronization/libabsl_graphcycles_internal.a",
    "_deps/abseil-cpp-build/absl/synchronization/libabsl_kernel_timeout_internal.a",
    "_deps/abseil-cpp-build/absl/time/libabsl_time.a",
    "_deps/abseil-cpp-build/absl/time/libabsl_civil_time.a",
    "_deps/abseil-cpp-build/absl/time/libabsl_time_zone.a",
    "_deps/abseil-cpp-build/absl/debugging/libabsl_symbolize.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_strings.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_strings_internal.a",
    "_deps/abseil-cpp-build/absl/strings/libabsl_string_view.a",
    "_deps/abseil-cpp-build/absl/base/libabsl_throw_delegate.a",
    "_deps/abseil-cpp-build/absl/numeric/libabsl_int128.a",
    "_deps/abseil-cpp-build/absl/debugging/libabsl_debugging_internal.a",
    "_deps/abseil-cpp-build/absl/base/libabsl_malloc_internal.a",
    "_deps/abseil-cpp-build/absl/base/libabsl_base.a",
    "_deps/abseil-cpp-build/absl/base/libabsl_raw_logging_internal.a",
    "_deps/abseil-cpp-build/absl/base/libabsl_log_severity.a",
    "_deps/abseil-cpp-build/absl/base/libabsl_spinlock_wait.a",
]
_RMLUI_ABSEIL_LINK_TAIL = [
    "_deps/abseil-cpp-build/absl/debugging/libabsl_demangle_internal.a",
    "_deps/abseil-cpp-build/absl/debugging/libabsl_demangle_rust.a",
    "_deps/abseil-cpp-build/absl/debugging/libabsl_decode_rust_punycode.a",
    "_deps/abseil-cpp-build/absl/debugging/libabsl_utf8_for_code_point.a",
]


# Exact archive list + order from aurora/build/build.ninja's own link line
# for `examples/simple.exe` (`grep -n "simple.exe:" build.ninja`, the
# `LINK_LIBRARIES =` value) -- static-archive link order matters here
# (abseil's own internal deps in particular), so this mirrors that proven
# line verbatim rather than a hand-picked subset. Entries are either a
# path relative to AURORA_BUILD, or a raw `-lxxx` linker flag passed
# through as-is (an already-installed Windows import library, resolved by
# zig's bundled mingw-w64 sysroot).
AURORA_LINK_ITEMS = [
    # aurora::pad (+ its own aurora::si dependency) is NOT part of
    # examples/simple.exe's link line at all (that example never calls any
    # PAD function) -- added here since PAD is in scope for this port.
    # Built directly into the SAME already-configured aurora/build tree via
    # `cmake --build aurora/build --target aurora_pad aurora_si` (PowerShell,
    # not Git Bash -- zig's cache-directory resolution fails under Git
    # Bash's environment). Listed first, before aurora_core, since both
    # depend on it (PUBLIC target_link_libraries in cmake/aurora_{pad,si}.cmake).
    "libaurora_pad.a", "libaurora_si.a",
    # aurora::card (memory-card slot A): full SDK-compatible CARD backend
    # (GCI-folder default) -- built via `cmake --build build --target
    # aurora_card` (PowerShell) after aurora patch 0008 (mingw shlobj.h).
    # Depends PUBLIC on aurora::core, so listed before it like pad/si.
    # Configured at runtime by src/os/card_native.c's mp6_CARDInit
    # interposer.
    "libaurora_card.a",
    # aurora::mtx: a standalone leaf target (cmake/aurora_mtx.cmake has no
    # target_link_libraries at all), so link-order relative to the others
    # doesn't matter; built the same way, `cmake --build aurora/build
    # --target aurora_mtx` (PowerShell). Without it, the game's entire
    # matrix/vector math silently no-ops -- see src/gx/aurora_bridge.c's
    # own header comment for the full story.
    "libaurora_mtx.a",
    "libaurora_core.a", "libaurora_gx.a", "libaurora_main.a", "libaurora_vi.a",
    "_deps/png-build/libpng16d.dll.a",
    "libaurora_core.a",  # CMake emits aurora_core twice; kept to match exactly
    # The RmlUi module archives -- aurora_core's lib/rmlui/* objects
    # reference the SDL platform backend, which references RmlUi core,
    # which references freetype (already below). Order matters for static
    # resolution: backends before core, both after the aurora archives,
    # both before libfreetyped.a. Resolved against AURORA_BUILD_RMLUI like
    # every other entry here (see _resolve_aurora_link_items).
    "extern/librmlui_backends.a",
    "librmlui.a",
    "_deps/fmt-build/libfmtd.a",
    "_deps/xxhash-build/libxxhash.a",
    *_RMLUI_ABSEIL_LINK_HEAD,
    "-ladvapi32",
    *_RMLUI_ABSEIL_LINK_TAIL,
    "-ldbghelp",
    "extern/libsqlite3.a",
    "_deps/tracy-build/libTracyClient.a",
    "-lws2_32",
    "-ldbghelp",
    "-lsecur32",
    "_deps/zstd-build/lib/libzstd.a",
    "-lntdll",
    "-lDXGI",
    "extern/libimgui.a",
    "extern/libimgui_backends.a",
    "extern/libimgui.a",
    "extern/libimgui_backends.a",
    "_deps/freetype-build/libfreetyped.a",
    "_deps/zlib-build/libzlib.dll.a",
    "_deps/sdl3_prebuilt-src/lib/SDL3.lib",
    "_deps/dawn_prebuilt-src/lib/webgpu_dawn.lib",
    "-lkernel32", "-luser32", "-lgdi32", "-lwinspool", "-lshell32",
    "-lole32", "-loleaut32", "-luuid", "-lcomdlg32", "-ladvapi32",
    "-lpsapi",  # the crash/RSS dbghelp+psapi consumers -- src/host/host_win32.c
]

# Runtime DLLs the linked exe needs sitting next to it (examples/CMakeLists.txt
# never calls aurora_copy_runtime_dlls() for the `simple` target either --
# an upstream oversight -- so this driver does the equivalent copy itself,
# there being no CMake step to invoke here).
AURORA_RUNTIME_DLLS = [
    # From the RMLUI tree, matching the archives the windowed exe now
    # links (same pinned prebuilts/fetches as aurora/build's copies).
    os.path.join(AURORA_DEPS_RMLUI, "dawn_prebuilt-src", "bin", "webgpu_dawn.dll"),
    os.path.join(AURORA_DEPS_RMLUI, "dawn_prebuilt-src", "bin", "dxcompiler.dll"),
    os.path.join(AURORA_DEPS_RMLUI, "dawn_prebuilt-src", "bin", "dxil.dll"),
    os.path.join(AURORA_DEPS_RMLUI, "sdl3_prebuilt-src", "bin", "SDL3.dll"),
    os.path.join(AURORA_DEPS_RMLUI, "png-build", "libpng16d.dll"),
    os.path.join(AURORA_DEPS_RMLUI, "zlib-build", "libzlib1.dll"),
    # nod runtime for the launcher's disc-image import (tools/fetch_nod.py).
    os.path.join(PORT_ROOT, "toolchain", "nod", "windows-x86_64", "bin", "nod.dll"),
]
# ---------------------------------------------------------------------------
# Android links Aurora's static archives into libmp6game.so. SDL3 is static
# there too: Aurora's Android window code calls SDL-internal
# Android_Lock/UnlockActivityMutex, which no shared libSDL3.so exports. So SDL's
# JNI_OnLoad lives in the game image and libmain.so (src/android/mp6shell.c)
# chain-calls it after android_dlopen_ext.
ANDROID_AURORA_OUT_DIR = os.path.join(ANDROID_BUILD_DIR, "aurora")  # libmp6game.so + libmain.so

# The Android Aurora tree, RmlUi enabled (tools/build_android_aurora.py).
AURORA_BUILD_ANDROID_RMLUI = os.path.join(BUILD_DIR, "android-aurora")
AURORA_DEPS_ANDROID_RMLUI = os.path.join(AURORA_BUILD_ANDROID_RMLUI, "_deps")

# nod (encounter/nod v2.0.0-alpha.10 -- the exact version aurora's own
# dependency table pins for AURORA_ENABLE_DVD; dual-licensed MIT OR
# Apache-2.0) backs the launcher's disc-image import
# (src/content/content_import.cpp). Machine-local toolchain artifacts
# under port/toolchain/nod (the port/toolchain convention -- zig/rust live
# the same way), populated by `python tools/fetch_nod.py`: the official
# prebuilt Windows package (nod.dll + import lib -- an MSVC DLL is
# ABI-neutral C to consume, exactly like the SDL3.lib/webgpu_dawn.lib
# prebuilts already on the Windows link line) and a cargo cross-build of
# the nod-ffi staticlib for android (no android prebuilt exists upstream).
NOD_DIR = os.path.join(PORT_ROOT, "toolchain", "nod")
NOD_INCLUDE = os.path.join(NOD_DIR, "include")
NOD_WIN_LIB = os.path.join(NOD_DIR, "windows-x86_64", "lib", "nod.lib")
NOD_ANDROID_LIB = os.path.join(NOD_DIR, "android-aarch64", "libnod.a")


def android_aurora_flags():
    """The android row's AURORA_FLAGS -- same deliberate mirror
    discipline as android_common_flags() vs COMMON_FLAGS: identical include
    ORDER and AURORA_DEFINES, with only the target differences (NDK triple,
    -fPIC, plain -g DWARF) plus the include-dir differences that fall
    directly out of the android tree's own providers (verified against
    build-android/build.ninja's simple.c compile rule, the same
    proven-line-mirroring technique the Windows AURORA_COMPILE_INCLUDES
    used): SDL3 is vendor-built from source there (sdl-src/include +
    sdl-build/include-revision, which replace the Windows
    sdl3_prebuilt-src/include), and Dawn is the prebuilt android package
    (dawn_prebuilt-src/include, same dir name as Windows).

    The _deps roots now come from the RmlUi-enabled android tree
    (AURORA_DEPS_ANDROID_RMLUI) so every include stays tree-consistent with
    the archives the windowed link consumes -- the same wholesale switch
    _resolve_aurora_link_items made for Windows. Same third-party
    pins, so header content is identical; only the tree location moves."""
    return [
        "-target", ANDROID_TRIPLE,
        "-g",
        "-fPIC",
        "-std=gnu11",
        "-I", SHIM_INCLUDE,
        "-I", HOST_INCLUDE,
        "-I", AURORA_INCLUDE,
        "-I", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "fmt-src", "include"),
        "-I", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "sdl-build", "include-revision"),
        "-I", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "sdl-src", "include"),
        "-I", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "xxhash-src", "cmake_unofficial", ".."),
        "-I", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "imgui-src"),
        "-isystem", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "dawn_prebuilt-src", "include"),
    ] + AURORA_DEFINES


# Exact archive list + order from build-android/build.ninja's own link
# line for examples/simple (the same verbatim-mirror rule AURORA_LINK_ITEMS
# follows for Windows -- the android tree's RelWithDebInfo names drop the
# Windows Debug 'd' suffixes), with exactly these deliberate deltas:
#   - libaurora_main.a EXCLUDED: lib/main.cpp's wrapper would export an
#     SDL_main from the GAME .so; on android the SDL_main lives in the
#     libmain.so bootstrap shell (src/android/mp6shell.c) instead, and
#     the game .so exports aurora_main directly (main_native.c's renamed
#     main) for the shell to dlsym.
#   - aurora_pad/si/card/mtx PREPENDED, same reasoning+order as the Windows
#     list (they are not part of simple's own link closure).
#   - the sysroot's absolute libz.so path becomes plain -lz (bionic's public
#     libz -- also what the headless .so links for the game's zlib use).
ANDROID_AURORA_LINK_ITEMS = [
    "libaurora_pad.a", "libaurora_si.a",
    "libaurora_card.a",
    "libaurora_mtx.a",
    "libaurora_core.a", "libaurora_gx.a", "libaurora_vi.a",
    "_deps/png-build/libpng16.a",
    "-lm",
    "libaurora_core.a",  # CMake emits aurora_core twice; kept to match exactly
    # the RmlUi module archives, same position
    # and ordering rationale as the Windows AURORA_LINK_ITEMS entries
    # (backends before core, after the aurora archives, before freetype).
    "extern/librmlui_backends.a",
    "librmlui.a",
    "_deps/fmt-build/libfmt.a",
    "_deps/xxhash-build/libxxhash.a",
    *_RMLUI_ABSEIL_LINK_HEAD,
    *_RMLUI_ABSEIL_LINK_TAIL,
    "extern/libsqlite3.a",
    "_deps/tracy-build/libTracyClient.a",
    "_deps/zstd-build/lib/libzstd.a",
    "extern/libimgui.a",
    "extern/libimgui_backends.a",
    "extern/libimgui.a",
    "extern/libimgui_backends.a",
    "_deps/freetype-build/libfreetype.a",
    # zlib-ng with NEON (tools/build_android_aurora.py), not the system libz.
    "_deps/zlibng-build/libz.a",
    "_deps/sdl-build/libSDL3.a",
    "-lm", "-lOpenSLES", "-lGLESv1_CM", "-lGLESv2",
    "_deps/dawn_prebuilt-src/lib/libwebgpu_dawn.a",
    "-ldl", "-llog", "-landroid", "-pthread", "-latomic", "-lm",
]


def _resolve_android_aurora_link_items():
    """Same resolution rule as _resolve_aurora_link_items(), against the
    android tree, against the RmlUi-enabled android tree
    (AURORA_BUILD_ANDROID_RMLUI) -- the wholesale-tree switch made for
    Windows, for the same PUBLIC-define/ODR reason; build-android stays
    reserved for future byte-compare re-runs."""
    out = []
    for item in ANDROID_AURORA_LINK_ITEMS:
        if item.startswith("-"):
            out.append(item)
        else:
            out.append(os.path.normpath(os.path.join(AURORA_BUILD_ANDROID_RMLUI, item)).replace("\\", "/"))
    return out


def _require_aurora_artifact_stamp(profile, items):
    if NATIVE_ROOT not in sys.path:
        sys.path.insert(0, NATIVE_ROOT)
    from setup.lib import step_aurora
    problems = step_aurora.verify_link_inputs(
        profile, build_module=sys.modules[__name__], items=items
    )
    if problems:
        raise RuntimeError("; ".join(problems))

# Disc graphics are resolved at runtime by src/dvd/disc_art.c. Never put
# the split disc data directory on the compiler include path.
PATCHED_INCLUDE = os.path.join(BUILD_DIR, "patched_include")
MSL_OVERRIDE = os.path.join(BUILD_DIR, "msl_override")

# ---------------------------------------------------------------------------
# MSL (Metrowerks Standard Library) override.
#
# include/ (the SAME directory as dolphin/, game/, msm/) ALSO vendors tiny
# MWCC-era stand-ins for ctype.h/float.h/math.h/stdarg.h/stddef.h/stdio.h/
# stdlib.h/string.h -- e.g. include/stdio.h is 12 lines (puts/printf/sprintf/
# vprintf/vsprintf only: no stdout/stderr/fprintf/fopen/fflush/...) and
# include/math.h's sqrtf/sqrt/fabs call __frsqrte/__fabs, MWCC-only PPC
# compiler builtins with no clang equivalent. docs/ARCHITECTURE.md already
# calls for MSL to be "replaced by the host's native libc", so these need to
# resolve to zig's bundled real libc headers instead -- but since they live
# in the SAME directory as headers we genuinely need (dolphin.h, ovl_table.h,
# game/*.h all resolve relative to this same include/ root), we can't just
# drop that -I entry, and neither plain -I ordering nor #include_next can
# selectively skip one file in a directory while keeping the rest (verified
# empirically): whichever of {our override dir, decomp's include/} is
# searched first always wins outright for a given
# filename, for every file in that directory, not just the ones we'd want
# to override. The fix: generate tiny shadow files with an ABSOLUTE #include
# straight to zig's bundled header, sidestepping search-order entirely. The
# one exception is float.h: Zig's MinGW copy uses #include_next, which loops
# back to this shadow when reached through an absolute path, so that wrapper
# includes the compiler's target-aware header with its MinGW fallback disabled.
MSL_OVERRIDE_NAMES = ["ctype.h", "float.h", "math.h", "stdarg.h", "stddef.h", "stdio.h", "stdlib.h", "string.h"]
ZIG_ROOT = os.path.dirname(ZIG)


def _find_zig_libc_dir(name):
    # any-windows-any covers most of libc; a couple of headers are only
    # under the arch+abi-specific dir, so fall back to it.
    candidates = [
        os.path.join(ZIG_ROOT, "lib", "libc", "include", "any-windows-any"),
        os.path.join(ZIG_ROOT, "lib", "libc", "include", "x86_64-windows-gnu"),
    ]
    for d in candidates:
        if os.path.exists(os.path.join(d, name)):
            return os.path.join(d, name)
    return None


def patch_msl_override(dst_dir=None, find_real=None, libc_desc="zig's bundled libc"):
    # Parameterized for the android target row (dst_dir=
    # ANDROID_MSL_OVERRIDE, find_real=_find_ndk_libc_dir) -- the shadow
    # files' CONTENT is normally an absolute path into the toolchain's real
    # libc, so each target needs its own generated set in its own build tree.
    # float.h is the one exception: it includes the compiler's header with
    # its MinGW fallback disabled to avoid the #include_next loop.
    if dst_dir is None:
        dst_dir = MSL_OVERRIDE
    if find_real is None:
        find_real = _find_zig_libc_dir
    os.makedirs(dst_dir, exist_ok=True)
    for name in MSL_OVERRIDE_NAMES:
        real = find_real(name)
        dst = os.path.join(dst_dir, name)
        if not real:
            print(f"[WARN] patch_msl_override: couldn't find the real {name} ({libc_desc}), "
                  f"leaving decomp's MSL stub active")
            continue
        if name == "float.h" and find_real is _find_zig_libc_dir:
            compiler_float = os.path.join(ZIG_ROOT, "lib", "include", "float.h")
            if not os.path.isfile(compiler_float):
                print(f"[WARN] patch_msl_override: couldn't find Zig's compiler float.h "
                      f"({compiler_float}), leaving decomp's MSL stub active")
                continue
            compiler_float_posix = compiler_float.replace("\\", "/")
            content = (
                "/* MP6 native port: use Zig's compiler float.h for the target. Its "
                "MinGW libc float.h uses #include_next; when reached through an "
                "absolute shadow path that loops back to this file. Suppress only "
                "the MinGW branch while including the compiler header, then restore "
                "the target macro for the rest of the translation unit. */\n"
                "#pragma push_macro(\"__MINGW32__\")\n"
                "#undef __MINGW32__\n"
                f'#include "{compiler_float_posix}"\n'
                "#pragma pop_macro(\"__MINGW32__\")\n"
            )
        else:
            real_posix = real.replace("\\", "/")
            content = (
                f"/* MP6 native port: forces the REAL system {name} ({libc_desc}) instead "
                f"of the decomp's own tiny vendored MSL-era include/{name} stub. See "
                f"tools/build.py's patch_msl_override(). */\n"
                f'#include "{real_posix}"\n'
            )
        _write_if_changed(dst, content)

    # include/humath.h -- itself living in include/ (top-level), same as
    # the real include/math.h it does `#include "math.h"` on -- resolves
    # that quote-include to the real (unpatched, __frsqrte/__fabs-using)
    # decomp math.h no matter what's on -I, via the same "includer's own
    # directory first" rule that makes game/msm.h unshadowable (see
    # dolphin_compat.h's old MSMSE comment, now moved to
    # include/selmenu_compat.h). humath.h itself is small enough to
    # just special-case directly instead of adding another generic
    # mechanism for a single file.
    humath_real = find_real("math.h")
    if humath_real:
        src = os.path.join(DECOMP_INCLUDE, "humath.h")
        dst = os.path.join(dst_dir, "humath.h")
        with open(src, "r", encoding="utf-8", errors="replace") as f:
            real_text = f.read()
        real_posix = humath_real.replace("\\", "/")
        patched, n = re.subn(r'#include\s+"math\.h"', f'#include "{real_posix}"', real_text, count=1)
        if n != 1:
            # The decomp's humath.h relies on its own math.h being included
            # first; here the system one stands in for it.
            patched, n = re.subn(r'(#include\s+"dolphin/mtx\.h")', f'#include "{real_posix}"\n' + r'\1', real_text, count=1)
        if n != 1:
            print("[WARN] patch_msl_override: no include to anchor the system math.h on in include/humath.h")
        # FloatAbs is MWCC inline assembly (one fabs instruction).
        patched = re.sub(r'asm\s*\{\s*fabs\s+x\s*,\s*x\s*\}', 'x = __builtin_fabsf(x);', patched)
        header_note = (
            "/* MP6 native port: shadow of include/humath.h -- itself living in "
            "include/ (top-level), same as the real include/math.h it does "
            '`#include "math.h"` on -- resolves that quote-include to the real '
            "(unpatched, __frsqrte/__fabs-using) decomp math.h no matter what's on "
            "-I, via the same \"includer's own directory first\" rule that makes "
            "game/msm.h unshadowable (see include/selmenu_compat.h). Only that "
            "one line is substituted (regex, same technique as patch_headers()'s "
            "AT_ADDRESS fix) -- everything else is byte-identical to the real file, "
            "regenerated fresh every build so it can't silently drift out of sync "
            "(a full-file hand-transcription here once dropped 2 of humath.h's "
            "macros by copy-paste mistake, silently link-breaking 3 unrelated "
            "files). */\n"
        )
        _write_if_changed(dst, header_note + patched)
    else:
        print("[WARN] patch_msl_override: couldn't find the real math.h for the humath.h shadow")

# ---------------------------------------------------------------------------
# AT_ADDRESS(xyz) header patch. include/dolphin/os.h defines
#     #ifdef __MWERKS__
#     #define AT_ADDRESS(xyz) : (xyz)
#     #else
#     #define AT_ADDRESS
#     #endif
# with NO `#ifndef AT_ADDRESS` guard, so a force-included compat header can
# never win: whichever definition is lexically active AT THE USE SITE wins,
# and os.h's own (non-MWERKS) branch always redefines it to an OBJECT-like
# empty macro right before using it. An object-like macro never consumes a
# following `(...)` (that's only a function-like-macro behavior), so
# `u32 __OSBusClock AT_ADDRESS(OS_BASE_CACHED | 0x00F8);` expands to
# `u32 __OSBusClock (OS_BASE_CACHED | 0x00F8);` -- which clang parses as an
# (invalid) function declarator, not a variable declaration. This isn't
# fixable from a force-included header (empirically verified: a
# function-like pre-definition is simply overwritten by os.h's own
# object-like one before the first use). The 5 affected declarations (3 in
# os.h, 2 in OSExec.h) are mechanically patched into a build-generated
# shadow copy that's searched BEFORE the real decomp include dir, so
# `#include <dolphin/os.h>` resolves to the patched copy -- the real file
# under external_refs/repos/marioparty6 is never touched, and the patch is
# regenerated fresh from it on every build (can't silently go stale).
AT_ADDRESS_PATCH_FILES = ["dolphin/os.h", "dolphin/os/OSExec.h"]
_AT_ADDRESS_RE = re.compile(r"^(.*\S)[ \t]+AT_ADDRESS\([^()]*\)([ \t]*;.*)$", re.MULTILINE)

# Two structs decomp's own headers size
# SMALLER than external_refs/repos/aurora's real, always-compiled-with-
# TARGET_PC ABI (Aurora's own build always defines TARGET_PC -- see
# AURORA_DEFINES above -- so its compiled libaurora_gx.a/libaurora_pad.a
# genuinely expect the LARGER size below, regardless of what THIS build
# defines). Both were found by diffing decomp's include/dolphin/gx/
# GXStruct.h and include/dolphin/pad.h against Aurora's own copies
# byte-for-byte:
#   - GXTlutObj: decomp's TARGET_PC branch is `u32 dummy[4]` (16 bytes);
#     Aurora's real ABI is `u32 dummy[10]` (40 bytes). game/hsfdraw.c and
#     game/sprput.c both allocate a GXTlutObj on the stack and pass its
#     address to GXInitTlutObj/GXLoadTlut (confirmed real, non-speculative
#     call sites via grep) -- linking those straight to Aurora's real,
#     40-byte-writing GXInitTlutObj with only a 16-byte decomp allocation
#     backing it is a genuine stack-buffer overflow, not a theoretical one.
#   - PADStatus: decomp's copy has NO `#ifdef TARGET_PC` branch for this
#     struct at all (always the 10-field, ~12-byte-with-padding shape);
#     Aurora's real ABI adds a trailing `u32 extButton` under TARGET_PC
#     (16 bytes total). game/pad.c's PADRead(&status) call passes a
#     decomp-sized PADStatus straight to Aurora's real PADRead, which may
#     write that trailing field -- a 4-byte overflow past decomp's
#     allocation.
# Fixed the SAME way as AT_ADDRESS above (a build-generated shadow copy,
# regenerated fresh from the real header every build) rather than a hand-
# written override in include/dolphin_compat.h, since these are pure
# facts about the header's OWN declared shape, not per-call-site adapters.
# Bumping the two struct sizes is harmless for the --headless build too
# (nothing there ever writes past decomp's own original bounds); all three
# patches are applied unconditionally in both build modes for the same
# reason -- one shadow-header code path instead of two.
#
# A third entry here (GXGeometry.h's GXSetArray) was added only after
# hitting a real compile error: decomp's OWN call sites (game/hsfdraw.c,
# game/hsfanim.c, game/sprput.c, game/printfunc.c -- confirmed via grep,
# every one of them) use the REAL-hardware 3-argument shape
# (GXSetArray(attr, data, stride), no explicit size -- real hardware
# addresses memory directly, no GPU buffer to size) -- NOT the 4-argument
# `#ifdef TARGET_PC` branch this build's -DTARGET_PC would otherwise
# select (decomp's own header still declares a TARGET_PC branch, it's just
# never actually how MP6's own code calls it, unlike GXVert.h/GXBump.h/
# GXTransform.h's TARGET_PC branches, which DO match real MP6 call sites).
# Fixed by making the shadow copy declare the unconditional 3-arg shape
# regardless of TARGET_PC -- matching real usage -- rather than editing
# the decomp's call sites (which would violate "decomp is read-only") or
# leaving the ambient -DTARGET_PC flip this one declaration under it.
# The remaining arity gap against Aurora's real (5-arg) GXSetArray is
# closed via a rename, not a linker trick -- see include/
# dolphin_compat.h's own section-3 comment and src/gx/
# aurora_bridge.c's mp6_GXSetArray3 for why (short version: this
# toolchain's zig cc/c++ rejects -Wl,--wrap outright, and a link-order
# trick was tested and does NOT work either -- lld-link hard-errors with
# "duplicate symbol" once the archive member providing Aurora's real
# GXSetArray gets pulled in for other symbols regardless).
HEADER_CONTENT_PATCHES = [
    (
        "dolphin/gx/GXStruct.h",
        re.compile(
            r"(typedef struct _GXTlutObj \{\s*#ifdef TARGET_PC\s*)u32 dummy\[4\];",
            re.MULTILINE,
        ),
        r"\1u32 dummy[10];",
        "GXTlutObj TARGET_PC size 4 -> 10 u32s (16 -> 40 bytes, matching Aurora's real ABI)",
    ),
    (
        "dolphin/pad.h",
        re.compile(r"(\n\s*s8 err;\s*\n)\} PADStatus;"),
        r"\1#ifdef TARGET_PC\n  u32 extButton;\n#endif\n} PADStatus;",
        "PADStatus: added trailing TARGET_PC-gated u32 extButton (matching Aurora's real ABI)",
    ),
    (
        "dolphin/gx/GXGeometry.h",
        re.compile(
            r"#ifdef TARGET_PC\s*\n"
            r"void GXSetArray\(GXAttr attr, const void\* data, u32 size, u8 stride\);\s*\n"
            r"#else\s*\n"
            r"void GXSetArray\(GXAttr attr, void\* data, u8 stride\);\s*\n"
            r"#endif",
        ),
        "void GXSetArray(GXAttr attr, void* data, u8 stride);",
        "GXSetArray: unconditional real-hardware 3-arg shape (matching decomp's actual call "
        "sites) regardless of TARGET_PC -- see src/gx/aurora_bridge.c for the 5-arg adapter",
    ),
    (
        "game/sprite.h",
        re.compile(
            r"//void HuSprTexLoad\(ANIMDATA \*anim, s16 bmpNo, s16 texMapId, "
            r"GXTexWrapMode wrapS, GXTexWrapMode wrapT, GXTexFilter filter\);"
        ),
        "#ifndef MP6_FILESEL_LOCAL_HUSPRTEXLOAD_PROTO\n"
        "void HuSprTexLoad(ANIMDATA *anim, s16 bmpNo, s16 texMapId, "
        "GXTexWrapMode wrapS, GXTexWrapMode wrapT, GXTexFilter filter);\n"
        "#endif",
        "HuSprTexLoad: restore the exact prototype so native calls cannot use implicit-int ABI rules",
    ),
    (
        "game/hu3d.h",
        re.compile(
            r"(HU3D_ANIMID fn_80030B2C\(void \*dataP, HU3D_MODELID modelId, char \*bmpName\);\n)"
        ),
        r"\1s32 Hu3DAnimSet(HU3D_MODEL *modelP, HSF_ATTRIBUTE *attrP, s16 texSlotNo);\n",
        "Hu3DAnimSet: expose the cross-TU texture-animation helper with its exact host ABI",
    ),
    (
        "game/object.h",
        re.compile(r"(BOOL fn_8003EB94\(u32 cameraBit\);\n)"),
        r"\1s16 omPadErrChk(s16 padNo);\n",
        "omPadErrChk: expose the cross-TU controller-status helper with its exact host ABI",
    ),
    (
        "msm/msmsys.h",
        re.compile(r"void msmSysCheckInit\(void\);"),
        "s32 msmSysCheckInit(void);",
        "msmSysCheckInit: return the installed-state value that live reset callers consume",
    ),
    (
        "game/gamemes.h",
        re.compile(r"GAMEMESID GameMesCreate\(s16 mesNo, \.\.\.\);"),
        "GAMEMESID GameMesCreate(s32 mesNo, ...);",
        "GameMesCreate: use a non-promotable final named parameter so va_start is defined on hosts",
    ),
]

# android-ONLY additions to the shadow-
# header set (applied on top of HEADER_CONTENT_PATCHES, into the android
# tree's own patched_include -- the Windows tree never sees these).
#
# dolphin/types.h's BOOL: the decomp's own header says
#     #if defined(TARGET_PC) && !defined(_WIN32)   -> typedef bool BOOL (1 byte)
#     #else                                        -> typedef int  BOOL (4 bytes)
# On Windows (_WIN32) BOOL has therefore always been the 4-byte int -- which
# is also exactly what MWCC/PPC BOOL was on real hardware, i.e. what every
# decomp struct layout, on-disc overlay and save layout was authored
# against (src/os/save_endian.c's _Static_asserts pin some of them).
# NDK clang defines neither _WIN32 nor anything else in that condition, so
# an unpatched android build would silently flip every BOOL to a 1-byte
# C99 bool -- a whole-image struct-layout divergence from both real
# hardware and the Windows anchor. Forcing the #else branch keeps BOOL the
# 4-byte int everywhere, matching Windows bit-for-bit.
ANDROID_HEADER_CONTENT_PATCHES = [
    (
        "dolphin/types.h",
        re.compile(r"#if defined\(TARGET_PC\) && !defined\(_WIN32\)"),
        "#if 0 /* MP6 native port : forced OFF -- BOOL must stay the 4-byte int of "
        "real hardware and the Windows anchor; see tools/build.py's "
        "ANDROID_HEADER_CONTENT_PATCHES */",
        "BOOL: 4-byte int on android too (decomp's TARGET_PC&&!_WIN32 branch would make it "
        "1-byte C99 bool, diverging every BOOL-bearing struct layout from GC/Windows)",
    ),
    # s64/u64 as literal `long long`: on LP64 (android aarch64) stdint's
    # int64_t/uint64_t are plain `long`, a DIFFERENT type (same width) from
    # the `long long` include/musyx/musyx.h's own MUSY_TARGET_PC branch
    # typedefs for the same u64 name -- C's typedef-redefinition rule then
    # errors in every TU that sees both (all of game/audio.h's ~40
    # includers + msm_bridge/shims). On Windows LLP64 the two spellings
    # were the SAME type, which is the only reason this never bit there
    # (same class as dolphin_compat.h's MUSY_TARGET note). Width/layout
    # unchanged -- this is a C type-identity fix, not an ABI change.
    (
        "dolphin/types.h",
        re.compile(r"typedef int64_t s64;"),
        "typedef signed long long s64; /* 'long long' spelling, see build.py */",
        "s64: long-long spelling so musyx.h's own s64/u64 typedefs stay compatible on LP64",
    ),
    (
        "dolphin/types.h",
        re.compile(r"typedef uint64_t u64;"),
        "typedef unsigned long long u64; /* 'long long' spelling, see build.py */",
        "u64: long-long spelling so musyx.h's own s64/u64 typedefs stay compatible on LP64",
    ),
]


def patch_abi_struct_headers(dst_root=None, extra_patches=()):
    # Parameterized like patch_msl_override -- the android target row
    # writes into its own tree AND appends ANDROID_HEADER_CONTENT_PATCHES
    # (dolphin/types.h, see that table's own comment). The no-arg call is
    # byte-for-byte the original Windows behavior (every Windows entry has
    # a unique rel, so the per-file grouping below degenerates to the old
    # one-patch-one-write flow with an identical header note).
    if dst_root is None:
        dst_root = PATCHED_INCLUDE
    # Group patches by target header: multiple entries may patch the SAME
    # file (the android dolphin/types.h set does) -- each file is read
    # once, every one of its patterns applied in table order, written once.
    # A naive per-entry read-patch-write loop would silently drop all but
    # the last entry for a shared rel (each entry re-reading the ORIGINAL).
    by_rel = {}
    order = []
    for rel, pattern, replacement, desc in list(HEADER_CONTENT_PATCHES) + list(extra_patches):
        if rel not in by_rel:
            by_rel[rel] = []
            order.append(rel)
        by_rel[rel].append((pattern, replacement, desc))
    for rel in order:
        src = _decomp_header(rel)
        dst = os.path.join(dst_root, rel.replace("/", os.sep))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(src, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
        descs = []
        for pattern, replacement, desc in by_rel[rel]:
            text, n = pattern.subn(replacement, text)
            if n != 1:
                print(f"[WARN] patch_abi_struct_headers: expected exactly 1 match ({desc}) in {rel}, found {n} "
                      f"-- decomp header may have changed upstream of the pinned commit")
            descs.append(desc)
        header_note = (
            "/* MP6 native port: build-generated shadow copy of this header with a content fix "
            "applied (see tools/build.py's HEADER_CONTENT_PATCHES for "
            f"why): {'; '.join(descs)}. Regenerated from the real "
            "external_refs/repos/marioparty6/include/" + rel + " on every build -- do not "
            "hand-edit. */\n"
        )
        _write_if_changed(dst, header_note + text)


def patch_headers(dst_root=None):
    # Parameterized like patch_abi_struct_headers; the no-arg call is
    # byte-for-byte the original Windows behavior.
    if dst_root is None:
        dst_root = PATCHED_INCLUDE
    for rel in AT_ADDRESS_PATCH_FILES:
        src = _decomp_header(rel)
        dst = os.path.join(dst_root, rel.replace("/", os.sep))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(src, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
        patched, n = _AT_ADDRESS_RE.subn(r"\1\2", text)
        if n == 0:
            print(f"[WARN] patch_headers: expected >=1 AT_ADDRESS(...) declaration in {rel}, found 0 "
                  f"-- decomp header may have changed upstream of the pinned commit")
        header_note = (
            "/* MP6 native port: build-generated shadow copy of this header with its "
            "AT_ADDRESS(...) absolute-address declarations stripped (see tools/build.py's "
            "patch_headers()/AT_ADDRESS_PATCH_FILES for why). Regenerated from the real "
            "external_refs/repos/marioparty6/include/" + rel + " on every build -- do not "
            "hand-edit. */\n"
        )
        _write_if_changed(dst, header_note + patched)


COMMON_FLAGS = [
    "-target", TARGET,
    # The link already emits build/mp6native.pdb unconditionally (Aurora's
    # own prebuilt .a archives carry CodeView debug info from their own
    # CMake build), but this port's own decomp/platform TUs need their own
    # debug-info flag too -- otherwise every crash address landing inside
    # this port's own code (as opposed to an Aurora-side frame) resolves to
    # a flat "<no symbol>" from both the crash handler's (src/host/
    # host_win32.c) in-process SymFromAddr AND an ad hoc standalone dbghelp
    # script, even though the crash is firmly inside the game's own
    # 0x10000000+ module range. `-gcodeview` (not plain `-g`'s default
    # DWARF) is clang's explicit "emit MSVC/PDB-compatible debug info"
    # flag, supported regardless of the windows-gnu vs windows-msvc target
    # environment (it controls only the debug-info FORMAT, not the
    # CRT/ABI) -- exactly what dbghelp/PDB tooling needs. `-g` alone is
    # required too (it's what actually turns debug-info emission on;
    # `-gcodeview` only selects the format).
    "-g", "-gcodeview",
    "-funsigned-char",
    "-fcommon",
    # zig cc injects its own runtime panics for signed-overflow UB by
    # default (unlike a plain clang/gcc -O0, which just wraps silently) --
    # game/frand.c's Park-Miller RNG (`m = seed - (k * 0x1F31D)`, the
    # classic 16807/127773/2836 minimal-standard-RNG constants) relies on
    # int32 wraparound as NORMAL operation, same as every other compiler
    # this decompiled code has ever actually been built with. -fwrapv
    # makes signed overflow well-defined two's-complement wraparound
    # instead of UB, matching real hardware, and turns off the trap.
    "-fwrapv",
    # Defined globally, for every decomp
    # TU, not just the GX headers. Flips include/dolphin/gx/{GXVert,GXBump,
    # GXGeometry,GXTransform}.h and pad.h/vi.h/types.h onto their "PC" `#ifdef
    # TARGET_PC` branches (real `extern` prototypes instead of raw
    # GXFIFO_ADDR/write-gather-pipe MMIO pokes for the whole GXVert.h vertex-
    # submission family, in particular) -- verified byte-for-byte against
    # external_refs/repos/aurora's OWN copy of every such header (both are
    # independent forks of the same original PC-compat header set) before
    # committing to this: the TARGET_PC branch's declarations match Aurora's
    # exactly wherever both trees declare the same name, which is what lets
    # the game's real GX/VI/PAD calls link straight against Aurora's
    # compiled implementations. The few places they do NOT match (GXSetArray
    # gains a trailing `bool le` parameter; GXTlutObj/PADStatus are smaller
    # in decomp's copy than in Aurora's real, always-TARGET_PC-compiled ABI)
    # are reconciled without editing the decomp: GXSetArray via a
    # preprocessor rename to a uniquely-named bridge function (see
    # include/dolphin_compat.h's own section-3 comment and
    # src/gx/aurora_bridge.c's mp6_GXSetArray3 for why a linker
    # --wrap -- tried first -- doesn't work on this toolchain), the two
    # structs via the SAME build-generated shadow-header technique
    # patch_headers() already used for AT_ADDRESS (see
    # HEADER_CONTENT_PATCHES below).
    "-DTARGET_PC",
    "-w",
    "-Wno-error=implicit-function-declaration",
    "-Wno-error=implicit-int",
    "-Wno-error=int-conversion",
    "-Wno-error=incompatible-pointer-types",
    "-Wno-error=incompatible-function-pointer-types",
    # No -Wno-error=return-type: a valueless `return;` in a non-void function
    # stays the compiler's default error even under -w. Recovered code relied
    # on r3 still holding a useful value there; native code returns 0 or
    # garbage instead (Stamp By Me's players never reached their win poses).
    # missing_return_check() covers non-void functions that fall off the end.
    "-I", MSL_OVERRIDE,
    "-I", os.path.join(PATCHED_SRC_DIR, "include"),
    "-I", PATCHED_INCLUDE,
    "-I", SDK_INCLUDE,
    "-I", DECOMP_INCLUDE,
    "-I", SHIM_INCLUDE,
    "-I", HOST_INCLUDE,  # src/host/host.h (see HOST_INCLUDE's own comment)
    "-include", "dolphin_compat.h",
    # Only src/dvd/dvd_files.c actually uses these, but every
    # other TU ignores an unused -D harmlessly -- simpler than adding a
    # per-file flags mechanism to PLATFORM_SOURCES_COMMON for 2 defines.
    f'-DMP6_DVD_FILES_ROOT="{MP6_DVD_FILES_ROOT}"',
    f'-DMP6_DVD_FST_PATH="{MP6_DVD_FST_PATH}"',
    f"-DMP6_DVD_ROOT_EXPLICIT={int(MP6_DVD_ROOT_EXPLICIT)}",
]


def android_common_flags():
    """The android row's COMMON_FLAGS -- a deliberate flag-for-flag
    mirror of COMMON_FLAGS above (same semantics flags, same -Wno-error
    set, same include order, same force-include; every entry's rationale
    lives with the Windows copy) with exactly these target differences:
      - `-target aarch64-linux-android28` (NDK clang; API level = the
        probe row's) instead of the zig windows-gnu triple;
      - `-fPIC` (the game image is a SHARED library placed low at runtime
        by android_dlopen_ext, not an exe linked at a fixed image base);
      - plain `-g` DWARF (no `-gcodeview`: that is PDB/dbghelp tooling,
        meaningless for ELF -- ndk-stack/llvm-symbolizer read DWARF);
      - the android build tree's own msl_override/patched_include dirs
        (generated content differs per target -- absolute libc paths and
        the ANDROID_HEADER_CONTENT_PATCHES);
      - the on-device MP6_DVD_* fallback paths (see ANDROID_DEVICE_BASE).
    Kept as its own list builder rather than a transform of COMMON_FLAGS so
    the Windows list stays a single untouched literal (a hard rule:
    Windows builds bit-for-bit unaffected)."""
    return [
        "-target", ANDROID_TRIPLE,
        "-g",
        "-fPIC",
        "-funsigned-char",
        "-fcommon",
        "-fwrapv",
        "-DTARGET_PC",
        "-w",
        "-Wno-error=implicit-function-declaration",
        "-Wno-error=implicit-int",
        "-Wno-error=int-conversion",
        "-Wno-error=incompatible-pointer-types",
        "-Wno-error=incompatible-function-pointer-types",
        "-I", ANDROID_MSL_OVERRIDE,
        "-I", os.path.join(PATCHED_SRC_DIR, "include"),
        "-I", ANDROID_PATCHED_INCLUDE,
        "-I", SDK_INCLUDE,
        "-I", DECOMP_INCLUDE,
        "-I", SHIM_INCLUDE,
        "-I", HOST_INCLUDE,
        "-include", "dolphin_compat.h",
        f'-DMP6_DVD_FILES_ROOT="{ANDROID_DVD_FILES_ROOT}"',
        f'-DMP6_DVD_FST_PATH="{ANDROID_DVD_FST_PATH}"',
        # src/game/hsfmotion.c (decomp, read-only) marks 2 functions
        # `__declspec(weak)`. The Windows toolchain accepts that spelling
        # natively (clang enables declspec for Windows triples); for ELF
        # this macro maps it to the GNU attribute -- the exact rewrite
        # MinGW's own _mingw.h historically did -- preserving the same
        # weak-definition semantics (nothing in this link overrides the
        # two symbols; verified by grep, so this is spelling, not
        # resolution). Android-only: the Windows command line is untouched.
        "-D__declspec(x)=__attribute__((x))",
    ]

# (relative-to-DECOMP source path, extra per-file -D flags)
GAME_SKIP_LIST = {
    "src/game/THPSimple.c": "native streaming/codec adapter in src/video",
    "src/game/kerent.c":  "100% MWCC PPC inline asm (REL<->DOL kernel jump table); "
                            "meaningless for a monolithic native link, fake `void NAME(void)` "
                            "prototypes would conflict with real signatures elsewhere.",
    "src/game/jmp.c":     "gcsetjmp/gclongjmp as raw MWCC PPC asm; superseded (see process.c "
                            "entry below -- both replaced together by src/os/process_native.c).",
    "src/game/malloc.c":  "7 functions use unguarded `asm { mflr retaddr }`; replaced by "
                            "src/os/malloc_direct.c (__builtin_return_address(0)).",
    "src/game/process.c": "HuPrcCall's scheduling loop needs "
                            "gcsetjmp(&processjmpbuf) to 'return again', later, with a new "
                            "value, from arbitrary points after HuPrcCall's own subsequent "
                            "calls have reused that exact stack region -- undefined behavior "
                            "per C11 7.13.2.1p3, and empirically broken on this toolchain in "
                            "every form tried (real setjmp/longjmp, __builtin_setjmp/longjmp, "
                            "a manual stack-snapshot-and-restore around the pair). Real "
                            "hardware's gcsetjmp/gclongjmp are raw PPC asm with no such "
                            "constraint (they just poke sp/lr registers). Replaced in full by "
                            "src/os/process_native.c, which reimplements HuPrcCall's "
                            "exact observable behavior (verified line-by-line) using ordinary, "
                            "same-stack C control flow -- 'dispatch a process and wait for it "
                            "to yield' becomes a plain function call/return, so nothing needs "
                            "processjmpbuf's broken resume trick at all. This also removes the "
                            "only caller of gcsetjmp/gclongjmp, so jmp.c's replacement "
                            "(formerly src/os/jmp_native.c + hostjmp.c) is superseded too.",
}

# Resolves a decomp-relative source path (e.g.
# "src/game/decode.c") to build/patched-src/<same path> if apply_patches.py
# produced one (i.e. compat/decomp/<same path>.patch exists), else to the
# real, untouched decomp file. Checked fresh per build (not cached) so a
# patch added/removed between runs is picked up without a --clean.
def resolve_source(rel):
    patched = os.path.join(PATCHED_SRC_DIR, rel.replace("/", os.sep))
    base_patch = apply_patches.patch_file(rel)
    # build/patched-src is an output cache and may retain a file after its
    # owning patch is removed. Never let such stale output shadow the pinned
    # checkout: a generated copy is eligible only while an active patch or a
    # src/rel_state block (apply_patches.with_rel_state) owns it.
    if os.path.exists(patched) and (os.path.exists(base_patch) or
                                    os.path.exists(apply_patches.rel_state_file(rel))):
        return patched
    return os.path.join(DECOMP, rel.replace("/", os.sep))


GAME_NATIVE_ABI_FLAGS = {
    # Native clang cannot safely inherit C89 implicit declarations.  These
    # are the authoritative headers each decomp TU omitted; force-including
    # them preserves the untouched dependency while making host calls use the
    # real return/argument ABI.  Standard headers are deliberately per-file:
    # game/mic.c carries surviving fixed-u32 MSL declarations that would
    # conflict with a blanket host <string.h> include.
    "src/game/audio.c": ["-include", "msm/msmsys.h", "-include", "mp6_msm_sys_compat.h"],
    "src/game/card.c": ["-include", "game/process.h"],
    "src/game/charman.c": ["-include", "stdio.h", "-include", "string.h",
                            "-include", "game/frand.h", "-include", "game/hsfex.h"],
    "src/game/colman.c": ["-include", "string.h"],
    "src/game/data.c": ["-include", "stdio.h", "-include", "stdint.h"],
    "src/game/flag.c": ["-include", "string.h"],
    "src/game/gamework.c": ["-include", "string.h", "-include", "game/object.h"],
    "src/game/hsfanim.c": ["-include", "game/frand.h"],
    "src/game/hsfex.c": ["-include", "game/process.h"],
    "src/game/hsfmotion.c": ["-include", "string.h"],
    "src/game/init.c": ["-include", "game/sreset.h", "-include", "game/memory.h",
                         "-include", "dolphin/demo/DEMOStats.h"],
    "src/game/main.c": ["-include", "game/pad.h", "-include", "game/dvd.h",
                         "-include", "game/msm.h"],
    "src/game/memory.c": ["-include", "stdio.h", "-include", "string.h"],
    "src/game/mggamemes.c": ["-include", "game/frand.h"],
    "src/game/mic.c": ["-include", "dolphin/m2s.h", "-include", "dolphin/mic.h"],
    "src/game/objdll.c": ["-include", "string.h"],
    "src/game/objmain.c": ["-include", "game/gamemes.h", "-include", "game/mg/actman.h",
                            "-include", "game/charman.h"],
    "src/game/objsub.c": ["-include", "game/window.h", "-include", "game/wipe.h"],
    "src/game/objsysobj.c": ["-include", "game/gamemes.h", "-include", "game/wipe.h"],
    "src/game/pad.c": ["-include", "game/msm.h"],
    "src/game/sreset.c": ["-include", "msm/msmsys.h"],
}


def game_sources():
    """Returns (decomp_rel_path, extra_flags) tuples -- rel path, NOT
    abs_path, so collect_units() can both special-case main.c by name and
    resolve_source() the same rel to whichever of {original, patched-src}
    should actually be compiled."""
    game_dir = os.path.join(DECOMP, "src", "game")
    out = []
    for f in sorted(os.listdir(game_dir)):
        if not f.endswith(".c"):
            continue
        rel = f"src/game/{f}"
        if rel in GAME_SKIP_LIST:
            continue
        out.append((rel, list(GAME_NATIVE_ABI_FLAGS.get(rel, ()))))
    return out


# The shared board runtime is one native subsystem, not an overlay. Board
# startup/teardown and turn dispatch cross nearly every file in src/board, so
# link the complete recovered 40-TU closure instead of letting a partial list
# appear viable only because a particular menu path has not called it yet.
BOARD_NATIVE_ABI_FLAGS = {
    # mp6_hwcast.h: mbAudFXPosPanGet converts a projected screen x to int and
    # clamps AFTERWARDS, so an inf/NaN projection (Hu3D3Dto2D divides by
    # camera-space z) trapped instead of saturating the way Gekko's fctiwz
    # did. The patch routes that one expression through MP6_FCTIWZ_S32; this
    # is the force-include that makes the macro visible. Deliberately listed
    # per-TU rather than pulled in by mp6_board_compat.h so that THIS TABLE is
    # the audit surface: exactly the translation units carrying a
    # hardware-cast patch appear here, and nothing else silently acquires the
    # macro.
    "src/board/audio.c": ["-include", "msm.h", "-include", "mp6_hwcast.h"],
    "src/board/capsule.c": ["-include", "msm.h"],
    "src/board/roulette.c": ["-include", "msm.h"],
    "src/board/telop.c": ["-include", "msm.h"],
    # mbCosDeg/mbSinDeg convert (angle * scale) to s32 and then MASK the
    # result into the 2048-entry table (MB_TRIG_BYTE_MASK), so a NaN/huge
    # angle is in-range by construction -- exactly what the console does.
    # zig cc's default float-cast-overflow trap aborts the process on that
    # same conversion instead; W01's own path-marker object (world01.c
    # fn_1_13CC) feeds it a NaN during the board opening, when
    # GwSystem.turnPlayerNo is still -1. Scoped to this TU.
    "src/board/math.c": ["-fno-sanitize=float-cast-overflow"],
    "src/board/camera.c": ["-include", "string.h"],
    # Implicit-declaration fixes. Each of these
    # three TUs called functions with no declaration in scope; the ones that
    # DO have a decomp header get it force-included here, and the ones the
    # decomp never gave a header get a cited prototype in
    # include/mp6_board_compat.h instead (already force-included for
    # every board TU by board_sources()).
    #
    # config.c's is the load-bearing one: `flipScale = fabs(mbCosDeg(180.0f *
    # weight))` (config.c:440) and `work->scale = ... = mbCosDeg(90.0f *
    # weight)` (config.c:375) called a FLOAT-returning function through an
    # implicit `int` declaration, so the returned cosine was read out of the
    # integer return register and truncated. mbSinDeg/mbCosDeg get their
    # prototypes from include/mp6_board_compat.h rather than from
    # game/board/guide.h, which DOES declare them (:80-81) but also carries
    # `int mbObjMotionShiftIDGet(int)` where game/board/object.h:63 has
    # `int mbObjMotionShiftIDGet(MBMODELID)` -- two incompatible declarations
    # of one function that only stay apart because no decomp TU includes both.
    "src/board/capevent.c": ["-include", "string.h", "-include", "stdio.h",
                              "-include", "game/frand.h",
                              "-include", "game/board/audio.h"],
    "src/board/capselect.c": ["-include", "game/board/comchoice.h"],
    # More implicit-declaration fixes in unpatched decomp TUs.
    # last5.c gets mbObjHookReset from include/mp6_board_compat.h, not
    # from game/board/object.h: it already includes game/board/guide.h, and
    # guide.h:71 declares `void mbObjKill(int)` where object.h:12 declares
    # `void mbObjKill(MBMODELID)` -- the same mutually-exclusive pair that
    # keeps guide.h out of config.c.
    "src/board/last5.c": ["-include", "game/board/audio.h"],
    "src/board/scroll.c": ["-include", "string.h",
                            "-include", "game/hsfex.h",
                            "-include", "game/board/effect.h",
                            "-include", "game/board/branch.h"],
    "src/board/tutorial.c": ["-include", "string.h"],
    "src/board/config.c": ["-include", "string.h",
                            "-include", "game/board/audio.h"],
    "src/board/gate.c": ["-include", "string.h"],
    "src/board/opening.c": ["-include", "string.h"],
    # star.c's StarObjEffHook converts `255.0f * (1.0f - weight)` to a u8
    # particle alpha, where weight divides by a possibly-zero activeF -- the
    # sixth hardware-cast site, and the one an extended board drive reaches
    # after the five projection sites. See audio.c's entry above.
    "src/board/star.c": ["-include", "string.h", "-include", "mp6_hwcast.h"],
    # mgcall.c is the real board minigame flow (roulette, battle/duel/DK/
    # Bowser calls, instruction overlay hand-off). Two of its exports were
    # recovered with signatures their callers disagree with: single.c calls
    # mbMgCallSingleOnCheck(u16 ovl) and w10Dll calls `void
    # mbMgCallVsEffCreate(void)`. Harmless on PPC/x86-64, but wasm-ld turns a
    # mismatched direct call into a trap. Rename the definitions here and
    # export caller-typed adapters from src/os/board_mgcall_abi.c.
    # It also calls float-taking mbObj* setters and a few jump-table
    # routines with no declaration in scope; see include/mp6_board_mgcall.h.
    "src/board/mgcall.c": [
        "-include", "mp6_board_mgcall.h",
        "-DmbMgCallSingleOnCheck=mp6_mgcall_single_on_check",
        "-DmbMgCallVsEffCreate=mp6_mgcall_vs_eff_create",
    ],
}


def board_sources():
    board_dir = os.path.join(DECOMP, "src", "board")
    return [
        (f"src/board/{filename}",
         ["-DMP6_NATIVE_PORT=1", "-include", "mp6_board_compat.h"]
         + list(BOARD_NATIVE_ABI_FLAGS.get(f"src/board/{filename}", ())))
        for filename in sorted(os.listdir(board_dir))
        if filename.endswith(".c")
    ]


# Each REL module is its own MWCC-era link unit on real hardware, so
# bootDll/selmenuDll/fileseldll each freely reuse the SAME per-module
# helper-function names (_prolog/_epilog/_ctors/_dtors -- the REL lifecycle
# entry points -- and ObjectSetup, a conventional "set up this module's
# own objects" helper each one's _prolog calls). Statically linking all
# three into one exe makes those genuine duplicate-symbol clashes; -D
# renames each one per-file (verified for ObjectSetup: called only from
# its own file's _prolog in all 3, same as boot.c's other renamed names).
# These REL-local names collide with already-linked menu/board objects.
# Apply the same namespace to both recovered results units: utility.c and
# mdpresult.c share declarations through REL/mdpresultDll.h.
MDPRESULT_NATIVE_FLAGS = [
    "-D" + name + "=mdpresult_" + name
    for name in ("fn_1_0", "fn_1_2CC", "lbl_1_data_C0", "lbl_1_data_15C",
                 "lbl_1_data_0", "fn_1_12D7C", "lbl_1_data_5F4", "ObjectSetup")
]

# m616/m670 are split across several C units that share REL-local labels.
# Keep the source closure declarative here, but scan it only when a build
# collection is requested.  Importing this driver must not require the decomp
# checkout to exist; collect_units() still fails loudly when the checkout is
# unavailable.  The output is sorted by original symbol name; the old m616
# list was hand-ordered, but its mappings are unchanged.
_NATIVE_REL_SOURCE_NAMES = {
    "m616": ("prolog", "m616", "init", "utility", "cpu"),
    "m670": ("prolog", "sequence", "seqparam", "init", "pattern",
             "actor", "pillar", "cpu"),
}


def _native_rel_namespace_flags(module):
    """Scan one recovered REL namespace at collection time.

    This deliberately has no cache: callers may import/reload the build
    driver with a different MP6_DECOMP_DIR, and each collection must bind its
    flags to that invocation's source tree rather than a stale module-global
    scan.
    """
    names = _NATIVE_REL_SOURCE_NAMES[module]
    paths = [os.path.join(DECOMP, "src", "REL", module + "dll", name + ".c")
             for name in names]
    paths.append(os.path.join(DECOMP, "include", "REL", module + "dll.h"))
    return native_overlays.namespace_flags(paths, module, ("ObjectSetup",))

REL_SOURCES = [
    ("src/REL/bootDll/boot.c", ["-D_prolog=bootDll_prolog", "-D_epilog=bootDll_epilog",
                                 "-D_ctors=bootDll_ctors", "-D_dtors=bootDll_dtors",
                                 "-DObjectSetup=bootDll_ObjectSetup",
                                 "-include", "msm/msmsys.h",
                                 "-include", "mp6_msm_sys_compat.h"]),
    ("src/REL/bootDll/data.c", []),
    ("src/REL/bootDll/opening.c", []),
    ("src/REL/selmenuDll/selmenu.c", ["-D_prolog=selmenuDll_prolog", "-D_epilog=selmenuDll_epilog",
                                       "-D_ctors=selmenuDll_ctors", "-D_dtors=selmenuDll_dtors",
                                       "-DObjectSetup=selmenuDll_ObjectSetup",
                                       # see include/selmenu_compat.h for why this is
                                       # per-file rather than in the global dolphin_compat.h
                                       "-include", "selmenu_compat.h",
                                       "-include", "game/charman.h"]),
    ("src/REL/fileseldll/filename.c", []),
    ("src/REL/fileseldll/filesel.c", ["-D_prolog=fileselDll_prolog", "-D_epilog=fileselDll_epilog",
                                        "-D_ctors=fileselDll_ctors", "-D_dtors=fileselDll_dtors",
                                        "-DObjectSetup=fileselDll_ObjectSetup",
                                        # This TU carries an older s32-parameter declaration.
                                        # Integer/enum arguments share the ABI; suppress the
                                        # exact shadow-header prototype here to avoid a C type
                                        # conflict while every other TU receives the safe one.
                                        "-DMP6_FILESEL_LOCAL_HUSPRTEXLOAD_PROTO",
                                        "-include", "game/hsfex.h",
                                        "-include", "stdint.h"]),
    ("src/REL/fileseldll/saveload.c", ["-include", "stdio.h", "-include", "string.h"]),
    # mdseldll (mode select -- the overlay file-select's own no-card flow
    # proceeds to unconditionally, ovl_table.h index 93). The decomp's
    # configure.py marks mdsel.c Matching and the built REL is
    # byte-identical to the disc original.
    # src/REL/mdseldll/runtime.c is deliberately NOT listed -- it's a
    # 1-line #include of src/Runtime.PPCEABI.H/runtime.c (the MWCC/PPC REL
    # runtime: division helpers etc.), which this port replaces with the
    # native toolchain's own runtime by construction -- exactly like the
    # other 3 RELs, whose REL-runtime objects aren't compiled here either.
    ("src/REL/mdseldll/mdsel.c", ["-D_prolog=mdselDll_prolog", "-D_epilog=mdselDll_epilog",
                                    "-D_ctors=mdselDll_ctors", "-D_dtors=mdselDll_dtors",
                                    "-DObjectSetup=mdselDll_ObjectSetup",
                                    # Same duplicate-symbol story as _prolog above, one layer
                                    # deeper: every REL was its own link unit on hardware, so
                                    # the address-derived fn_1_XXXX/lbl_1_* names freely repeat
                                    # across RELs. mdsel.c's set intersects fileseldll's
                                    # (rel_filesel.o) in exactly these 5 (measured from the two
                                    # objects' COFF symbol tables, not guessed; all other
                                    # cross-.o dupes are linker-deduped .refptr COMDATs). All 5
                                    # are REL-internal -- nothing outside mdsel.c links against
                                    # them -- so a TU-local rename reproduces the original
                                    # per-module namespace exactly. The newcomer renames;
                                    # fileseldll's objects stay untouched.
                                    "-Dfn_1_3CC0=mdsel_fn_1_3CC0",
                                    "-Dfn_1_6E54=mdsel_fn_1_6E54",
                                    "-Dfn_1_C8C=mdsel_fn_1_C8C",
                                    "-Dlbl_1_data_0=mdsel_lbl_1_data_0",
                                    "-Dlbl_1_data_154=mdsel_lbl_1_data_154",
                                    "-include", "game/hsfex.h",
                                    "-include", "mp6_mdsel_audio_compat.h",
                                    # mp6_hwcast.h: three `s16 pan = 64.0f +
                                    # (screenPos.x * ...)` sites (fn_1_5BF0,
                                    # fn_1_FDF8, fn_1_FEC0) are the same
                                    # project-then-convert-then-clamp shape as
                                    # board/audio.c's mbAudFXPosPanGet, and
                                    # fn_1_FDF8 is where a retail headless
                                    # Party-Mode drive actually died. See the
                                    # BOARD_NATIVE_ABI_FLAGS entry for audio.c.
                                    "-include", "mp6_hwcast.h",
                                    "-include", "string.h"]),
    # mdpartydll (party-mode setup --
    # mode select's own "Party Mode" confirm proceeds to this overlay,
    # ovl_table.h line 92 = index 91). The decomp's configure.py marks all
    # 3 mdpartydll objects (mdparty.c, stage.c, runtime.c) Matching and the
    # built REL is byte-identical to the disc original (461380 bytes).
    # src/REL/mdpartydll/runtime.c is deliberately NOT listed here -- same
    # reasoning as mdseldll's runtime.c above (a 1-line #include of the
    # MWCC/PPC REL runtime, replaced by the native toolchain's own runtime).
    # fn_1_*/lbl_1_* collision -D renames: measured the same way as
    # mdsel.c's own -- by attempting the link with none, reading the
    # linker's duplicate-symbol errors against every earlier fn_1_-namespace
    # REL object (mdsel/filesel), and renaming only the newcomer side. All
    # 6 are REL-internal (defined and referenced only inside mdparty.c
    # itself); mdsel.c's and filesel.c's own objects stay untouched.
    ("src/REL/mdpartydll/mdparty.c", ["-D_prolog=mdpartyDll_prolog", "-D_epilog=mdpartyDll_epilog",
                                        "-D_ctors=mdpartyDll_ctors", "-D_dtors=mdpartyDll_dtors",
                                        "-DObjectSetup=mdpartyDll_ObjectSetup",
                                        "-Dfn_1_0=mdparty_fn_1_0",
                                        "-Dfn_1_1B4=mdparty_fn_1_1B4",
                                        "-Dlbl_1_data_4=mdparty_lbl_1_data_4",
                                        "-Dfn_1_36C4=mdparty_fn_1_36C4",
                                        "-Dlbl_1_data_1C=mdparty_lbl_1_data_1C",
                                        "-Dlbl_1_data_0=mdparty_lbl_1_data_0",
                                        "-include", "game/hsfex.h",
                                        "-include", "game/audio.h",
                                        # mp6_hwcast.h: fn_1_9F50 casts a
                                        # projected y to s16 for the
                                        # character-select name plates. Same
                                        # trap class; see audio.c's entry.
                                        "-include", "mp6_hwcast.h",
                                        "-include", "game/saveload.h"]),
    ("src/REL/mdpartydll/stage.c", []),
    # Party-results scene and shared utility code recovered on main 5f71cac.
    # The PPC runtime wrapper is supplied by the native toolchain, as above.
    ("src/REL/mdpresultdll/mdpresult.c", ["-D_prolog=mdpresultDll_prolog", "-D_epilog=mdpresultDll_epilog",
                                        "-D_ctors=mdpresultDll_ctors", "-D_dtors=mdpresultDll_dtors"]
                                       + MDPRESULT_NATIVE_FLAGS),
    ("src/REL/mdpresultdll/utility.c", MDPRESULT_NATIVE_FLAGS),
    ("src/REL/m616dll/prolog.c", ["-D_prolog=m616Dll_prolog", "-D_epilog=m616Dll_epilog",
                                  "-D_ctors=m616Dll_ctors", "-D_dtors=m616Dll_dtors"]),
    ("src/REL/m616dll/m616.c", []),
    ("src/REL/m616dll/init.c", []),
    ("src/REL/m616dll/utility.c", []),
    ("src/REL/m616dll/cpu.c", []),
    ("src/REL/m670dll/prolog.c", ["-D_prolog=m670Dll_prolog", "-D_epilog=m670Dll_epilog",
                                  "-D_ctors=m670Dll_ctors", "-D_dtors=m670Dll_dtors"]),
    ("src/REL/m670dll/sequence.c", ["-include", "game/hsfex.h"]),
    ("src/REL/m670dll/seqparam.c", []),
    ("src/REL/m670dll/init.c", ["-include", "game/hsfex.h"]),
    ("src/REL/m670dll/pattern.c", []),
    ("src/REL/m670dll/actor.c", []),
    ("src/REL/m670dll/pillar.c", []),
    ("src/REL/m670dll/cpu.c", []),
    # w01Dll (Towering Treetop, board 1). world01.c is recovered/matching at
    # the pinned decomp revision. Its runtime.c is the same one-line include
    # of Runtime.PPCEABI.H/runtime.c as the menu REL wrappers above; the
    # native compiler runtime supplies those integer helpers, so compiling
    # that PPC runtime wrapper into the monolithic host image would be both
    # redundant and ABI-wrong. Lifecycle/ObjectSetup names are REL-local on
    # hardware and therefore receive the same namespace treatment here.
    ("src/REL/w01Dll/world01.c", ["-D_prolog=w01Dll_prolog", "-D_epilog=w01Dll_epilog",
                                    "-D_ctors=w01Dll_ctors", "-D_dtors=w01Dll_dtors",
                                    "-DObjectSetup=w01Dll_ObjectSetup",
                                    # REL-local data labels may repeat across
                                    # independently linked overlays. These are
                                    # the only two measured W01 intersections
                                    # in the monolithic native COFF link.
                                    "-Dlbl_1_data_48C=w01_lbl_1_data_48C",
                                    "-Dlbl_1_data_0=w01_lbl_1_data_0",
                                    # fn_1_13CC (world01.c:1592) reads
                                    # GwPlayer[GwSystem.turnPlayerNo] on a path
                                    # the function's own `playerNo >= 0` guard
                                    # does NOT cover, and mbMain sets
                                    # turnPlayerNo = -1 for the whole board
                                    # opening -- so GwPlayer[-1] is genuinely
                                    # executed. On GameCube that is a plain
                                    # in-range load of the 4 bytes preceding
                                    # GwPlayer (the value lands in
                                    # work->lastMasuId and is overwritten by the
                                    # first real tile compare below it); under
                                    # zig cc's default UBSan array-bounds trap it
                                    # aborts the process instead, which is the
                                    # only thing standing between MB1_Create and
                                    # a live board frame. Scoped to this one TU
                                    # so every other file keeps the trap.
                                    "-fno-sanitize=array-bounds"]),
]

MAIN_C_FLAGS = ["-Dmain=GameMain"]

# The ripped RmlUi framework TUs under src/gx/ui/ (see PLATFORM_AURORA_ONLY
# for their provenance). Windowed-only C++, and every one of them is in the
# savestate carve-out below, so both lists share this one definition.
RMLUI_UI_SOURCES = [
    "src/gx/ui/event.cpp",
    "src/gx/ui/component.cpp",
    "src/gx/ui/document.cpp",
    "src/gx/ui/button.cpp",
    "src/gx/ui/select_button.cpp",
    "src/gx/ui/bool_button.cpp",
    "src/gx/ui/number_button.cpp",
    "src/gx/ui/pane.cpp",
    "src/gx/ui/tab_bar.cpp",
    "src/gx/ui/window.cpp",
    "src/gx/ui/modal.cpp",
    "src/gx/ui/input.cpp",
    "src/gx/ui/overlay.cpp",
    "src/gx/ui/prelaunch.cpp",
    "src/gx/ui/settings.cpp",
    "src/gx/ui/settings_window.cpp",
    "src/gx/ui/settings_preload.cpp",
]


# Compiled with COMMON_FLAGS (decomp -I's + -include dolphin_compat.h), same
# as every game/REL source, in BOTH build modes.
# Savestate carve-out (include/mp6_host_section.h).
# These TUs' file-scope statics are owned by something other than the game
# thread -- the SDL audio callback thread's mixer, the content-import worker
# threads, the SDL/Dawn handle holders -- or, in savestate.c's own case, must
# refer to the RUNNING process rather than the captured one. Force-including
# the pragma header redirects their statics into a dedicated PE section that
# savestate.c then excludes from both capture and restore BY NAME, so the
# carve-out cannot rot when someone adds a new static to one of these files.
#
# Deliberately NOT listed: src/os/process_native.c and
# src/host/coro_arena.c. Both are port code, but both hold load-bearing
# GAME state (the HuPrc scheduler table, and the coroutine wrappers it points
# at) that a savestate must restore -- the split here is host-owned vs
# game-owned, never port vs decomp.
HOST_STATE_SECTION_SOURCES = {
    "src/host/parallel_for.c",
    "src/os/savestate.c",
    # The Android host backend (the android row's swap for host_win32.c).
    "src/host/host_android.c",
    # The browser host (the web build's swap for host_android.c) and its
    # content provider: caches, paths and the savestate layout table.
    "src/host/host_emscripten.c",
    "src/web/web_content.c",
    # The Unlock All mod's published setting (include/mp6_mods.h): a
    # restored state must not flip the running process's setting.
    "src/mods/unlock_all.c",
    # The Quick Party mod's setting and hold window (include/mp6_mods.h).
    "src/mods/quick_play.c",
    # The Expanded-heaps scale latch (include/mp6_heap_scale.h). Same
    # category as savestate.c's own statics: it must describe the RUNNING
    # process, not the captured one. mp6_arena_size() reads through it, and
    # that value is both the arena region's recorded extent in every capture
    # and the live side of the restore-time extent check -- so a restored copy
    # of a foreign scale would let a state misstate its own arena, which is
    # the one thing a memory-image format may never do.
    "src/os/heap_scale.c",
    # MP6_LOAD_TRACE per-tick totals describe the running process.
    "src/diag/load_trace.c",
    # MP6_GAMEPLAY_TRACE's flags and overlay tick counter.
    "src/diag/gameplay_trace.c",
    # MP6_PERF's open capture file and its tables.
    "src/diag/perf_capture.c",
    # Decode-ahead worker pool and decoded-archive cache (host memory).
    "src/os/decode_ahead.c",
    # The msm audio engine (src/audio/msm_internal.h): mixer/API, sound
    # bank, opt-in diagnostics, savestate shadow and aux effects. All five share the
    # mixer and group state the SDL callback thread owns.
    "src/audio/msm_bridge.c",
    "src/audio/msm_bank.c",
    "src/audio/msm_diag.c",
    "src/audio/msm_savestate.c",
    "src/audio/msm_aux.c",
    "src/audio/audio_out_sdl.c",
    "src/gx/aurora_bridge.c",
    # SDL mouse/touch accumulators and finger/down-edge latches describe the
    # running process's event stream, never deterministic game state. They are
    # also explicitly cleared after restore so pre-load input cannot leak into
    # the restored timeline.
    "src/gx/freecam_input.c",
    "src/android/touch_pad.cpp",
    "src/content/content_import.cpp",
    # The GameCube Microphone's process-owned half and its backends: setting,
    # talk button, recognizer sessions, COM/SDL/JNI handles.
    "src/mic/mic_host.c",
    "src/mic/mic_pcm_sdl.c",
    "src/mic/speech_sapi.c",
    "src/mic/speech_android.c",
    "src/mic/speech_web.c",
    # Android SAF bridge owns JNI global refs and pending picker state. Those
    # handles belong to the running VM/process and must never be restored.
    "src/android/saf_bridge.c",
    # Test-build frame telemetry: a FILE* and its write batch (host-owned).
    "src/android/fi_telemetry.c",
    # Android performance-hint session handle (process-owned).
    "src/android/adpf_hint.c",
    # The DVD layer's whole statics set is host-owned
    # -- the FST blob and its string pool are CRT-heap pointers, g_entryPaths
    # is a heap array of heap strings, and g_resolvedFilesRoot/_FstPath are
    # THIS machine's content paths (restoring those would override the running
    # launcher's content root with the capturing run's). The
    # g_fstLoadAttempted/g_fstOk latch is what makes this unrecoverable
    # without the carve-out: restored as "already loaded", it permanently
    # blocks fst_load_once() from re-deriving the blob, so the dangling
    # pointer can never self-heal. The one thing that stops restoring is
    # g_openReal[]'s open-file identity -- which is empty at every capture
    # point in today's build, asserted at capture time in savestate.c.
    "src/dvd/disc_art.c",
    "src/dvd/dvd_files.c",
    # A GetProcAddress result from winmm.dll plus path caches. No game
    # state (audited: timer-resolution fn ptr/flag and resolved host paths).
    "src/host/host_win32.c",
    # Pure host UI state -- RmlUi document stacks, toasts, picked-path
    # std::string heap pointers, connected-gamepad lists. content_setup.cpp
    # was a plain omission: its near-identically-named sibling
    # content_import.cpp was already listed.
    "src/gx/ui/ui.cpp",
    "src/gx/ui/content_setup.cpp",
    "src/gx/ui/launcher_core.cpp",
    # Review finding (savestate-x1): the list originally covered only 4 of the
    # ~22 aurora-only C++ TUs. The rest hold heap-backed namespace-scope
    # std::strings (R"RML" document sources), per-TU log objects, and mutable
    # UI state -- all host-owned, none of it game state. A restore that
    # reinstalls a capturing process's std::string data pointers into these
    # TUs' statics recreates the exact static-destructor crash class the
    # aurora-archive carve-out fixed, via the port's own files instead.
    # framescope.c additionally holds env-latched arming state and
    # dumped-pointer dedupe tables that must describe the RUNNING process.
    "src/gx/framescope.c",
    *RMLUI_UI_SOURCES,
    # The dev console's RmlUi view (include/mp6_console.h). Same category
    # as its ui/ neighbours -- an R"RML" document source in a namespace-scope
    # std::string plus live element pointers -- and additionally holds the
    # deferred-focus and history cursors of the RUNNING debug session.
    "src/gx/ui/console.cpp",
    # Freecam (include/mp6_freecam.h): the enable flag + fly pose belong
    # to the RUNNING process's UI session -- a restored state must neither
    # re-enable freecam nor teleport the camera the user is flying.
    "src/hsf/mp6_freecam.c",
    # The Enhancements seam's published settings block
    # (include/mp6_enhancements.h). Same category as freecam right above:
    # it describes the RUNNING process's user settings, never game state. A
    # savestate captured with 32 voices must not silently re-point a 16-voice
    # session's settings on restore -- the consumers version their own tables
    # for a size change, and this block is not part of that.
    "src/enh/mp6_enhancements.c",
    # Unlocked FPS identity/camera metadata (include/mp6_fi_model.h): the
    # model-generation/context and camera snapshot buffers are host-owned render state
    # of the RUNNING process, not captured game state -- a restore must not
    # reinstate a pre-restore snapshot (it would interpolate across the state
    # discontinuity). Same carve-out shape as frame_interp.c right below.
    # Compiled in BOTH modes (COMMON_FLAGS), so the section pragma is asserted
    # against both builds; harmless in headless (no interpolation there).
    "src/hsf/mp6_fi_model.c",
    "src/hsf/mp6_rt_scene.c",
    # Water interpolation history belongs to the current renderer.
    "src/hsf/mp6_water.c",
    # Tight particle shapes (include/mp6_particle_hull.h): host allocations
    # holding each pool's polygon draw, rebuilt when a pool is created.
    "src/hsf/mp6_particle_hull.c",
    # Resident model geometry handles are Aurora objects of the RUNNING
    # process; a restore resets them (mp6_native_models_reset).
    "src/hsf/mp6_native_draw.c",
    # MP6_SHADOW_DUMP (include/mp6_diag.h): same shape as
    # framescope.c right above -- an env-latched arming flag and a dump
    # counter that describe the RUNNING process's debug session, not game
    # state.
    "src/gx/shadow_dump.c",
    # MP6_FRAME_DUMP (include/mp6_diag.h): same category again --
    # an env latch, the armed/written burst position, and (worse) the
    # realloc'd readback scratch buffer's heap POINTER. Restoring a capturing
    # process's buffer pointer into the loading one is the exact heap-
    # corruption class this carve-out exists to prevent.
    "src/gx/frame_dump.c",
    # The developer console (include/mp6_console.h). Same category as
    # framescope.c/frame_dump.c right above: an availability/open latch, ring
    # positions, and -- worse -- the command table's registered FUNCTION
    # POINTERS. Restoring a capturing process's function pointers into a
    # loading one is the same class of corruption the carve-out exists for.
    # Both TUs are in PLATFORM_SOURCES_COMMON, so these entries are asserted
    # against BOTH builds.
    "src/gx/console/console_core.c",
    "src/gx/console/console_stats.c",
    # Unlocked FPS presentation layer (include/mp6_unlocked_fps.h): the
    # idle-window pacing statics are monotonic timestamps taken from the RUNNING
    # process's timer plus diagnostic counters -- host state, not captured game
    # state. Restoring a capturing process's timestamps into the loading one
    # would hand the first post-restore window a nonsense alpha and spacing.
    # It also protects the retained stream's realloc'd buffers, whose restored
    # pointer VALUES would corrupt the heap. Aurora-only
    # TU (PLATFORM_AURORA_ONLY); the headless build never compiles it, so this
    # entry is asserted only against the windowed build.
    "src/gx/frame_interp.c",
    "src/gx/ambient_occlusion.cpp",
    "src/gx/mp6_raytracing.cpp",
    "src/gx/scene_post.cpp",
}


def verify_host_section_sources():
    """Fail the build if a carve-out TU lost its section include.

    Why an in-TU include instead of a per-TU -include flag: a force-include
    lands BEFORE the TU's own headers, so the pragma also captured the decomp
    headers' C tentative definitions (dolphin/os.h's `u32 __OSBusClock;` and
    friends) -- common symbols the linker merges; giving them a section turns
    each into a strong definition and the link fails with duplicate symbols.

    The carve-out is a safety property, not an optimization: a TU that
    silently stops being carved out gets its SDL/Dawn handles, live
    std::thread objects, or foreign heap pointers restored over a running
    process. That failure shows up as heap corruption far from the cause, so
    it must be caught at build time, not by a mystery crash later."""
    missing = []
    for rel in sorted(HOST_STATE_SECTION_SOURCES):
        p = os.path.join(NATIVE_ROOT, rel.replace("/", os.sep))
        if not os.path.exists(p):
            missing.append(f"{rel} (file not found)")
            continue
        with open(p, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
        # The include must exist AND sit at preprocessor top level. A raw
        # substring test is NOT enough: this assert once passed while the
        # include sat inside the #else of an #ifdef _WIN32 block in
        # aurora_bridge.c (and inside #ifdef __ANDROID__ in content_setup.cpp),
        # so on Windows -- the only savestate platform -- those TUs silently
        # compiled UNCARVED and a cross-session restore clobbered their live
        # SDL/throttle state. Track #if/#ifdef/#ifndef nesting depth and
        # require the include at depth 0, where no platform condition can
        # preprocess it away.
        found_at_top = False
        found_nested = False
        depth = 0
        for line in text.splitlines():
            s = line.strip()
            if s.startswith("#if"):  # #if, #ifdef, #ifndef
                depth += 1
            elif s.startswith("#endif"):
                depth = max(0, depth - 1)
            elif '#include "mp6_host_section.h"' in s and not s.startswith("//"):
                if depth == 0:
                    found_at_top = True
                else:
                    found_nested = True
        if not found_at_top:
            if found_nested:
                missing.append(f"{rel} (include is NESTED inside a preprocessor conditional -- "
                               f"it must sit at top level or a platform branch silently uncarves the TU)")
            else:
                missing.append(f"{rel} (no #include \"mp6_host_section.h\")")
    if missing:
        print("\n[BUILD] FATAL: savestate carve-out is incomplete. Each TU listed in")
        print("        HOST_STATE_SECTION_SOURCES holds file-scope statics owned by a")
        print("        non-game thread or an OS/driver handle -- not the deterministic")
        print("        game simulation a savestate captures. Without the section include,")
        print("        a restore overwrites this TU's live SDL/thread/heap state with the")
        print("        CAPTURING process's own: corruption, not a clean load. Affected:")
        for m in missing:
            print(f"          - {m}")
        print("        Fix: add `#include \"mp6_host_section.h\"` AFTER that file's own")
        print("        includes, at preprocessor top level (never inside an #if/#ifdef")
        print("        branch, or a platform build silently skips the carve-out) -- or,")
        print("        if this file genuinely holds no host-owned statics, remove it from")
        print("        HOST_STATE_SECTION_SOURCES instead.")
        raise SystemExit(1)


PLATFORM_SOURCES_COMMON = [
    "src/video/thp_player.c",
    "src/video/thp_jpeg.c",
    # The Enhancements seam (include/mp6_enhancements.h): the pure preset
    # table + derivation, and the published settings store every consumer
    # reads. In COMMON -- not with the aurora-only launcher -- for the same
    # reason console_core.c is: it must LINK HEADLESS (the heap-scale and
    # voice-count consumers exist in both builds). Dependency-light: stdlib +
    # string only.
    "src/enh/mp6_enhancements.c",
    "src/mods/unlock_all.c",  # Unlock All mod store (include/mp6_mods.h);
                            # game/gamework.c reads it in both modes. Carved out.
    "src/mods/quick_play.c",  # Quick Party mod (include/mp6_mods.h): store,
                            # scene test and per-tick speed. Patched game/board
                            # code calls it in both modes. Carved out.
    "src/os/arena.c",
    "src/os/heap_scale.c",  # Enhancements "Expanded heaps" (include/
                                   # mp6_heap_scale.h): the process-wide scale latch
                                   # both arena.c and malloc_direct.c read. Dependency-
                                   # free (no decomp/Aurora headers), BOTH modes because
                                   # both of its consumers are in both. Carved out --
                                   # see HOST_STATE_SECTION_SOURCES.
    "src/os/sdk_native.c",  # portable PS-matrix/quaternion SDK names;
                                  # headless-only C_QUAT/GX attribute sinks
    "src/os/process_native.c",  # replaces jmp_native.c + hostjmp.c +
                                       # prc_trace.c (game/jmp.c AND game/process.c
                                       # skipped together, see GAME_SKIP_LIST) --
                                       # gcsetjmp/gclongjmp(&processjmpbuf) had no
                                       # working native equivalent; see its own
                                       # header comment for the full investigation.
    "src/os/malloc_direct.c",
    "src/host/parallel_for.c",
    "src/os/savestate.c",  # cross-session savestate capture/restore
                                  # In BOTH build modes on
                                  # purpose: the headless build is where the
                                  # capture/restore regression gate runs, since
                                  # it is the mode with a byte-identical log.
    "src/os/dll_bridge.c",
    "src/diag/test_capsule_sweep.c",  # MP6_TEST_CAPSULE_SWEEP: computer players use every capsule
    "src/os/board_mgcall_abi.c",  # caller-typed mgcall.c exports (see
                                  # BOARD_NATIVE_ABI_FLAGS["src/board/mgcall.c"])
    "src/os/board_runtime.c",  # board lifecycle marker/state bridge used by W01
    "src/os/log.c",
    "src/diag/load_trace.c",  # MP6_LOAD_TRACE (include/mp6_diag.h)
    "src/diag/gameplay_trace.c",  # MP6_GAMEPLAY_TRACE (include/mp6_diag.h)
    "src/diag/perf_capture.c",  # MP6_PERF (include/mp6_perf.h)
    "src/os/decode_ahead.c",  # include/mp6_decode_ahead.h
    "src/os/heap_index.c",  # include/mp6_heap_index.h
    "src/hsf/name_index.c",  # include/mp6_name_index.h
    "src/os/hwcast.c",  # optional reports for the inline saturating conversion
    "src/os/input_script.c",  # the deterministic --input-script engine
                                     # (spec parser + per-tick state machine +
                                     # the event-bound waitev/pressuntil steps).
                                     # Moved out of aurora_bridge.c: nothing in
                                     # it is windowed, but living there made
                                     # --input-script Aurora-ONLY, so a headless
                                     # A-press route (file-select -> mode-select
                                     # -> party setup -> board) was impossible
                                     # and every board drive had to take the
                                     # shared GPU lock. BOTH modes, and inert
                                     # until an --input-script arms it.
    "src/os/mp6_events.c",  # the game-event bus (include/mp6_events.h):
                                   # typed [EVENT] lines for overlay/DLL/screen state
                                   # changes, so automation can bind input to observed
                                   # state instead of guessed tick offsets. Needs the
                                   # decomp's include/ovl_table.h (COMMON_FLAGS' decomp
                                   # -I's) to name overlays; BOTH modes, since the
                                   # OSReport tap that feeds it (src/null/
                                   # shims_manual.c) is in both.
    "src/os/card_native.c",  # memory-card slot A: CARDInit(void)->aurora
                                    # CARDInit(game,maker) interposer + saves/
                                    # base path; honest no-op under
                                    # MP6_HEADLESS_BUILD (see its header)
    "src/host/host_win32.c",  # the win32 host backend -- the OS seam
                                     # (time/memory/paths/coro/mutex/thread/
                                     # rss/crash). Links in BOTH modes:
                                     # kernel32/dbghelp/psapi are already on
                                     # both link lines.
    "src/host/coro_arena.c",  # the DEFAULT coro backend -- minicoro
                                     # (MCO_USE_ASM) over a low-4GB arena stack
                                     # pool. Self-guarded #ifndef MP6_CORO_FIBERS,
                                     # so it compiles to nothing (and host_win32.c's
                                     # fiber backend takes over) under the
                                     # --coro-fibers A/B lever. Links in BOTH
                                     # modes, like process_native.c.
    "src/os/save_endian.c",  # field-wise BE marshal for the persisted
                                    # GW_COMMON/GW_SYSTEM/GW_PLAYER save-box
                                    # structs -- called only from the patched
                                    # game/saveload.c struct<->saveBuf boundaries
                                    # (see include/mp6_save_endian.h)
    "src/dvd/disc_art.c",
    "src/dvd/dvd_files.c",  # real FST + host-file serving, see dll_bridge.c's own header
    "src/hsf/hsf_load_native.c",  # real HSF (3D scene) deserializer
    "src/hsf/mp6_hsf_dl_dump.c",  # MP6_DL_DUMP diagnostics for game/hsfdraw.c DL builds
    "src/hsf/mp6_native_mesh.c",  # native renderer: display lists -> native geometry (pure data)
    "src/hsf/mp6_native_model.c",  # native renderer: HSF objects -> native geometry
    "src/hsf/mp6_native_draw.c",  # native renderer: resident model draws (MP6_NATIVE_MODELS)
    "src/hsf/mp6_draw_census.c",  # MP6_DRAW_CENSUS diagnostics for game/hsfman.c
    "src/hsf/mp6_particle_hull.c",  # tight particle shapes for game/hsfanim.c (include/mp6_particle_hull.h)
    "src/sprite/anim_native.c",  # bounded 32-bit-BE ANM -> native graph + ownership cache
    "src/hsf/mp6_freecam.c",  # freecam camera override (include/mp6_freecam.h):
                                     # needs game/hu3d.h (COMMON_FLAGS' decomp -I's) like its
                                     # neighbors; BOTH modes because its one caller is the
                                     # shared Hu3DExec patch hook -- a permanently-false
                                     # branch in headless (nothing there can enable it).
    "src/hsf/mp6_ambient_occlusion.c", # optional 3D-camera shading boundary; headless no-op
    "src/hsf/mp6_rt_scene.c",
    "src/hsf/mp6_water.c", # surface lighting for HSF and projected water
    "src/hsf/mp6_water_coast.c", # Castaway Bay island distance map
    "src/hsf/mp6_grounding.c", # AO-gated W01 visual grounding; gameplay positions untouched
    "src/hsf/mp6_fi_model.c",  # Unlocked FPS identity/camera metadata (include/
                                      # mp6_fi_model.h): stable model generations + camera-cut history.
                                      # Needs game/hu3d.h (COMMON_FLAGS' decomp -I's) like mp6_freecam.c;
                                      # BOTH modes because shared hsfman.c records the same real-draw
                                      # identity context even when headless never captures a GX stream.
    "src/hsf/mp6_widescreen_camera.c",  # Native camera coordinates -> live on-screen aspect.
    "src/hsf/mp6_widescreen_sprite.c",  # Native-density tiled screen bands.
    "src/hsf/mp6_widescreen_motion.c",  # Aspect-aware decorative motion, applied only on resize.
    "src/hsf/mp6_widescreen_tile.c",  # Native-density repeating parallax scenery.
    "src/hsf/mp6_garage_conveyor.c",  # Garage: the conveyors' path strip is drawn solid.
    "src/hsf/mp6_widescreen_extrude.c",  # The shared backdrop-extrude helpers:
                                                 # shared backdrop-extrude helper, hoisted out of
                                                 # mdpartydll/mdparty.c's own file-local static so every
                                                 # widescreen-extruded REL calls one definition. Needs
                                                 # game/hu3d.h (COMMON_FLAGS' decomp -I's), same as
                                                 # hsf_load_native.c above; links into BOTH modes since
                                                 # its REL callers are shared between them.
    "src/hsf/mp6_shadow_quality.c",  # Mods-page Shadow Quality (include/
                                             # mp6_shadow_quality.h): mp6_shadow_quality_scale(), the
                                             # Hu3DShadowMultiCreate/Hu3DShadowMultiSizeSet origin-site
                                             # helper. Needs game/memory.h (HEAPID/HuMemMaxMemorySizeGet),
                                             # same COMMON_FLAGS access as its src/hsf/ neighbors;
                                             # links into BOTH modes (its one caller is the shared
                                             # hsfman.c.patch origin site), internally #ifdef
                                             # MP6_HEADLESS_BUILD like shims_manual.c's widescreen stubs.
    "src/gx/gxarray_registry.c",  # GXSetArray real-size registry.
                                         # Dependency-free (no decomp/Aurora headers), so either flavor's
                                         # flags compile it fine; lives in COMMON so it's linked into BOTH
                                         # modes -- hsf_load_native.c (both modes) is the writer,
                                         # aurora_bridge.c (aurora only) is the one real reader.
    "src/gx/shadow_dump.c",  # MP6_SHADOW_DUMP debug lever (include/
                                     # mp6_diag.h): GPU->CPU readback + PNG dump of the
                                     # resolved Hu3DShadow copy texture (aurora-patches/0016).
                                     # Needs game/hu3d.h (Hu3DShadow), same COMMON_FLAGS access as
                                     # its src/gx/framescope.c and src/hsf/ neighbors;
                                     # links into BOTH modes, internally #ifdef MP6_HEADLESS_BUILD
                                     # (headless has no renderer/GPU -- standing no-op there).
    "src/gx/frame_dump.c",  # MP6_FRAME_DUMP debug lever (include/
                                    # mp6_diag.h): per-present GPU->CPU capture of
                                    # aurora's present source (aurora-patches/0025). In COMMON
                                    # for the same reason shadow_dump.c is -- its trigger entry
                                    # point is called from src/os/mp6_events.c, which links
                                    # into BOTH modes -- and split internally by #ifdef
                                    # MP6_HEADLESS_BUILD/__ANDROID__ (no renderer there, and the
                                    # Android aurora archive has no 0025 symbol to link against).
    # The developer console (include/mp6_console.h). console_core.c is
    # the registry/ring/lever state and is deliberately dependency-light
    # (stdio/string/stdarg + the header-only strict parser) exactly like
    # mp6_events.c above -- it is in COMMON so it LINKS HEADLESS, which is what
    # lets tools/console_selftest.c drive the real code with no window, no GPU
    # and no aurora (tools/test_console_contract.py).
    "src/gx/console/console_core.c",
    # console_stats.c is the sampler + every stat panel's text. In COMMON for
    # the same reason frame_dump.c is, and split internally by #ifdef
    # MP6_HEADLESS_BUILD the same way: the memory/audio/board panels read
    # probes that exist in both builds, while fps/unit/scenerendering need
    # aurora and the GX bridge and report that plainly when asked headless.
    "src/gx/console/console_stats.c",
    # src/null/shims_generated{,_aurora}.c is NOT in this list -- see
    # collect_units() below, it's the one PLATFORM_SOURCES_COMMON entry
    # whose SOURCE FILE (not just its compile flags) differs per mode. See
    # shims_generated_aurora.c's header for why a real content difference
    # (not weak symbols, not #ifdef) is what this split needs.
    "src/null/shims_manual.c",  # VIInit/VIWaitForRetrace/VIGetRetraceCount/
                                       # VIGetNextField/GXInit inside are now
                                       # `#ifdef MP6_HEADLESS_BUILD`-guarded; harmless
                                       # to always compile this file in both modes.
    # Real streamed-music playback -- see src/audio/msm_bridge.c's own
    # header comment for the full design. All three compile with COMMON_FLAGS
    # in BOTH build modes
    # (dspadpcm.c/wav_writer.c are plain dependency-free C that happens to
    # tolerate the decomp -I's/-include harmlessly; msm_bridge.c genuinely
    # needs them for the real dolphin.h/msm.h types its taken-over msm*/AI*
    # symbols must match exactly). The live-playback SDL3 backend
    # (src/audio/audio_out_sdl.c) is Aurora-only -- see
    # PLATFORM_AURORA_ONLY below, same split as aurora_bridge.c's own.
    "src/audio/dspadpcm.c",
    "src/audio/wav_writer.c",
    "src/audio/msm_bridge.c",
    "src/audio/msm_bank.c",
    "src/audio/msm_diag.c",
    "src/audio/msm_savestate.c",
    "src/audio/msm_aux.c",
    "src/audio/msm_3d.c",
    # The GameCube Microphone (include/mp6_mic.h): the MIC/M2S/gsapi engine
    # game/mic.c drives (game state, decomp flags for the SDK types) and the
    # process-owned host half (setting, talk button, backend queue, pump).
    # BOTH modes: headless links the weak no-recognizer backend, and
    # MP6_MIC_SCRIPT drives the engine there for automated runs.
    "src/mic/mic_engine.c",
    "src/mic/mic_host.c",
]

# Compiled with AURORA_FLAGS instead of
# COMMON_FLAGS (Aurora's own -I's, no decomp -I/-include at all -- see
# AURORA_FLAGS's own comment for why), and ONLY for the non-headless build.
# src/main_native.c is the one file compiled in BOTH modes but with
# DIFFERENT flags per mode (its own #ifdef MP6_HEADLESS_BUILD chooses which
# half of the file is even reachable) -- see PLATFORM_AURORA_ONLY below for
# the file that exists in the aurora build alone.
MAIN_NATIVE = "src/main_native.c"
PLATFORM_AURORA_ONLY = [
    "src/gx/aurora_bridge.c", "src/gx/framescope.c",
    "src/gx/frame_interp.c",  # Unlocked FPS presentation layer
    "src/gx/ambient_occlusion.cpp", # public Aurora depth snapshot/custom GPU passes
    "src/gx/mp6_raytracing.cpp",
    "src/gx/scene_post.cpp", # depth of field + motion blur at the AO camera-end point
                                     # (include/mp6_unlocked_fps.h): the frame-boundary
                                     # hooks + retained-FIFO rewrite/submission and pacing.
                                     # Aurora headers only (AURORA_FLAGS), same split as
                                     # aurora_bridge.c -- headless untouched by construction.
    "src/gx/freecam_input.c",  # freecam host-input collector (SDL keyboard/
                                      # mouse/touch/gamepad -> per-tick camera deltas;
                                      # include/mp6_freecam.h's windowed-only half)
    # Real-time SDL3 playback for the msm stream mixer -- Aurora-only (needs
    # Aurora's own AURORA_FLAGS for SDL3's real headers/include path;
    # --headless has no live device to feed at all, see
    # src/audio/msm_bridge.c's msmSysRegularProc for its own
    # from-the-tick-pump verification path instead).
    "src/audio/audio_out_sdl.c",
    # Read-only linked-disc shuffle for the launcher and in-game settings.
    "src/audio/menu_music.cpp",
    # The pre-boot launcher menu: partyboard's own RmlUi launcher
    # implementation, ripped at explicit user direction
    # (docs/PARTYBOARD_PROVENANCE.md) into src/gx/ui/ and adapted to
    # our settings content. launcher_core.cpp is OURS (the config model /
    # mode decision / HSF wordmark decode behind the same six-function C
    # seam main_native.c always consumed); the rest are the ripped
    # framework files. All C++
    # (compile_one() swaps the -std flag and adds the RmlUi include/define
    # set for .cpp sources); aurora-only by construction, and excluded from
    # every android unit set (collect_units skips .cpp entries on android
    # rows).
    "src/gx/ui/launcher_core.cpp",
    "src/gx/ui/ui.cpp",
    *RMLUI_UI_SOURCES,
    "src/gx/ui/console.cpp",
    # first-run content onboarding -- the
    # ContentSetup dialog (ripped-framework idiom, ours) + the nod-backed
    # import engine it drives. Aurora-flavor .cpp like the rest of ui/;
    # compiled on BOTH the Windows windowed row and the android --windowed
    # row (collect_units no longer skips .cpp on android -- an earlier
    # "windows-windowed only" rule this lane retires).
    "src/gx/ui/content_setup.cpp",
    "src/content/content_import.cpp",
    # GameCube Microphone backends (include/mp6_mic.h): SDL recording for the
    # volume meter everywhere, and each platform's speech recognizer. Every
    # recognizer TU is guarded by its own platform test, so each windowed
    # target links exactly one and the rest compile to nothing.
    "src/mic/mic_pcm_sdl.c",
    "src/mic/speech_sapi.c",
    "src/mic/speech_android.c",
    "src/mic/speech_web.c",
]


def mode_suffix_for_stamp(args):
    """Distinct stamp TU per build mode so headless/windowed (and the fiber
    A/B lever) never share a cached stamp object."""
    return ("_headless" if args.headless else "_aurora") + ("_corofib" if getattr(args, "coro_fibers", False) else "")


def _ar_has_section(archive_path, section_name, max_objects=40):
    """True if any of the first `max_objects` COFF members of a .a archive
    contains a section named `section_name` (8 bytes max, e.g. .mp6hbss)."""
    want = section_name.encode()[:8].ljust(8, b"\0")
    try:
        with open(archive_path, "rb") as f:
            if f.read(8) != b"!<arch>\n":
                return False
            checked = 0
            while checked < max_objects:
                hdr = f.read(60)
                if len(hdr) < 60:
                    return False
                try:
                    size = int(hdr[48:58].decode().strip())
                except ValueError:
                    return False
                body_start = f.tell()
                name = hdr[0:16].decode(errors="replace").strip()
                if not name.startswith("/") and size > 20:  # skip symbol/string tables
                    data = f.read(min(size, 1 << 20))
                    if len(data) >= 20:
                        nsec = int.from_bytes(data[2:4], "little")
                        optsz = int.from_bytes(data[16:18], "little")
                        off = 20 + optsz
                        for i in range(min(nsec, 96)):
                            e = off + i * 40
                            if e + 8 <= len(data) and data[e:e + 8] == want:
                                return True
                    checked += 1
                f.seek(body_start + size + (size & 1))
    except OSError:
        return False
    return False


def verify_aurora_carveout():
    """Fail the WINDOWED build if the aurora tree was rebuilt without the
    savestate carve-out flags (a review finding).

    The port TUs' carve-out is asserted by verify_host_section_sources(),
    but the aurora/RmlUi/sqlite archives come from an out-of-band CMake tree
    whose required flags (-include mp6_host_section.h on C AND CXX, PCH off
    -- see the recipe comment above AURORA_BUILD_RMLUI) existed only as
    documentation. A tree regenerated without them links cleanly and every
    other gate passes (headless never links aurora), while a windowed
    restore reinstalls the capturing process's SDL/WebGPU/sqlite handles
    over a live render loop. So check the actual invariant at its source:
    the archives' own objects must carry the carve-out sections.
      - libaurora_gx.a  proves the CXX flag reached aurora's own TUs
      - librmlui.a      proves PCH is off (PCH-compiled TUs drop the pragma)
      - libsqlite3.a    proves the C flag reached the C dependencies
    """
    checks = [
        (os.path.join(AURORA_BUILD_RMLUI, "libaurora_gx.a"), ".mp6hbss",
         "aurora's own C++ TUs (CMAKE_CXX_FLAGS -include missing?)"),
        (os.path.join(AURORA_BUILD_RMLUI, "librmlui.a"), ".mp6hbss",
         "RmlUi's TUs (CMAKE_DISABLE_PRECOMPILE_HEADERS=ON missing? PCH drops the pragma)"),
        (os.path.join(AURORA_BUILD_RMLUI, "extern", "libsqlite3.a"), ".mp6hdat",
         "the C dependencies (CMAKE_C_FLAGS -include missing?)"),
    ]
    bad = []
    for path, section, hint in checks:
        if not os.path.exists(path):
            bad.append(f"{os.path.basename(path)}: archive not found at {path}")
        elif not _ar_has_section(path, section):
            bad.append(f"{os.path.basename(path)}: no {section} section in its objects -- {hint}")
    if bad:
        print("\n[BUILD] FATAL: the aurora build-rmlui tree was built WITHOUT the savestate")
        print("        carve-out. A windowed savestate restore against this link would")
        print("        reinstall a dead process's SDL/WebGPU/sqlite handles over a live one.")
        for b in bad:
            print(f"          - {b}")
        print("        Reconfigure the tree with the flags in the AURORA_BUILD_RMLUI recipe")
        print("        comment (tools/build.py) and rebuild the aurora targets.")
        raise SystemExit(1)


def rel_object_names(sources):
    """Keep legacy unique names, but isolate shared filenames by overlay.

    Two utility.c files must not race to overwrite one rel_utility.o in a
    parallel build. Compare names case-insensitively for Windows as well.
    """
    basenames = [os.path.splitext(os.path.basename(rel))[0] for rel, _ in sources]
    counts = {}
    for (rel, flags), name in zip(sources, basenames):
        if not any(flag.startswith("-DMP6_CPP_MODULE=") for flag in flags):
            counts[name.casefold()] = counts.get(name.casefold(), 0) + 1
    names = []
    for (rel, flags), name in zip(sources, basenames):
        cpp_module = next((flag.split("=", 1)[1] for flag in flags
                           if flag.startswith("-DMP6_CPP_MODULE=")), None)
        if cpp_module:
            # Framework sources are compiled separately for each owning REL.
            stem = os.path.splitext(rel.replace("\\", "/"))[0]
            name = cpp_module + "_" + stem.removeprefix("src/REL/").replace("/", "_")
        elif counts[name.casefold()] > 1:
            # Nested shared/prolog.c units still belong to their REL module.
            # Keep the full module-relative directory so two "shared" folders
            # cannot overwrite the same object during a parallel build.
            directory = os.path.dirname(rel).replace("\\", "/")
            owner = (directory.removeprefix("src/REL/")
                     if directory.startswith("src/REL/") else os.path.basename(directory))
            name = owner.replace("/", "_") + "_" + name
        names.append("rel_" + name + ".o")
    if len(set(name.casefold() for name in names)) != len(names):
        raise RuntimeError("REL sources have colliding object filenames")
    return names


def native_rel_sources():
    """Single lazy REL source inventory for compilation and coverage audits."""
    m616_native_flags = _native_rel_namespace_flags("m616")
    m670_native_flags = _native_rel_namespace_flags("m670")
    sources = []
    for rel, flags in REL_SOURCES:
        local_flags = list(flags)
        if rel.startswith("src/REL/m616dll/"):
            local_flags.extend(m616_native_flags)
        elif rel.startswith("src/REL/m670dll/"):
            if rel.endswith("/prolog.c"):
                local_flags.extend(m670_native_flags)
            else:
                local_flags = m670_native_flags + local_flags
        sources.append((rel, local_flags))
    for overlays in native_overlays.ALL:
        sources.extend(overlays.sources(DECOMP))
    return sources


def collect_units(headless, coro_fibers=False, android=False):
    """Returns a list of (abs_src_path, extra_flags, obj_name, flavor) --
    `flavor` picks the BASE flag set in compile_one(): "common" ->
    COMMON_FLAGS (decomp -I's, -include dolphin_compat.h -- game/REL
    sources and most of src/), "aurora" -> AURORA_FLAGS (Aurora's own
    -I's only -- src/main_native.c in the default build, and
    src/gx/aurora_bridge.c, see that file's own header comment).

    android=True is the headless TU set with exactly ONE swap --
    src/host/host_win32.c -> src/host/host_android.c (the host-seam
    seam's second backend; everything else in the set is portable C, the
    the design's own 'already-portable' census + coro_arena.c). Callers pass
    headless=True with it (the android row is headless-only on Android)."""
    verify_host_section_sources()  # savestate carve-out completeness
    units = []
    for rel, flags in game_sources():
        abs_path = resolve_source(rel)
        f = list(flags)
        source = rel.replace("\\", "/")
        if source == "src/game/main.c":
            f = f + MAIN_C_FLAGS
        obj_name = "game_" + os.path.basename(abs_path).replace(".c", ".o")
        if headless and not android and source == "src/game/hsfdraw.c":
            # The Windows material replay calls graphics-only RT and frame
            # interpolation code. Compile the existing null-renderer path
            # without replacing the graphical object in the shared cache.
            f += ["-DMP6_HEADLESS_BUILD"]
            obj_name = "game_hsfdraw_headless.o"
        units.append((abs_path, f, obj_name, "common"))
    for rel, flags in board_sources():
        abs_path = resolve_source(rel)
        obj_name = "board_" + os.path.basename(abs_path).replace(".c", ".o")
        units.append((abs_path, flags, obj_name, "common"))
    rel_sources = native_rel_sources()
    for (rel, flags), obj_name in zip(rel_sources, rel_object_names(rel_sources)):
        if any(flag.startswith("-DMP6_CPP_MODULE=") for flag in flags):
            import native_cpp_overlays
            abs_path = native_cpp_overlays.prepare_source(rel, flags, decomp=DECOMP, patched=PATCHED_SRC_DIR)
            flavor = "rel_cpp"
        else:
            abs_path = resolve_source(rel)
            flavor = "rel_cpp" if rel.endswith(".cpp") else "common"
        units.append((abs_path, flags, obj_name, flavor))

    # Platform sources: mode-suffixed obj names (NOT shared with the other
    # mode's build) since their CONTENT depends on which flags/macros this
    # invocation passes -- unlike most game/REL sources, which compile to
    # byte-identical objects in both modes (TARGET_PC, the patched headers,
    # and dolphin_compat.h are all unconditional now) and so keep sharing
    # plain "plat_"-prefixed names safely. Using distinct names for the
    # mode-dependent files is what lets needs_rebuild()'s plain mtime check
    # stay correct even when switching between `--headless` and the default
    # build back and forth without a --clean in between.
    # The coro backend is a compile-time choice. Default = the arena-backed
    # minicoro backend (src/host/coro_arena.c); --coro-fibers = the
    # Win32 fiber backend (host_win32.c), an A/B lever. The define reaches
    # every PLATFORM_SOURCES_COMMON/shims TU via headless_flags (only host_win32.c
    # and coro_arena.c actually read it; the rest ignore it harmlessly), and
    # the "_corofib" obj/exe suffix keeps the two backends' objects from
    # ever aliasing when switching without a --clean. The DEFAULT build's
    # object names are unchanged (coro_suffix=""), so it is the minicoro
    # backend that ships.
    coro_suffix = "_corofib" if coro_fibers else ""
    coro_flags = ["-DMP6_CORO_FIBERS"] if coro_fibers else []
    mode_suffix = ("_headless" if headless else "_aurora") + coro_suffix
    headless_flags = (["-DMP6_HEADLESS_BUILD"] if headless else []) + coro_flags
    # Exclude entire translation units. A player link must not be able to
    # enable a recorder, stat console or test run through a launch option.
    diagnostics = False
    tools_only = {
        "src/diag/test_capsule_sweep.c", "src/diag/load_trace.c",
        "src/diag/gameplay_trace.c", "src/diag/perf_capture.c",
        "src/hsf/mp6_draw_census.c", "src/gx/shadow_dump.c", "src/gx/frame_dump.c",
        "src/os/log.c", "src/os/hwcast.c", "src/hsf/mp6_hsf_dl_dump.c",
        "src/audio/msm_diag.c", "src/audio/wav_writer.c",
        "src/gx/console/console_core.c", "src/gx/console/console_stats.c",
        "src/gx/ui/console.cpp",
    }
    if not headless:
        tools_only.update({"src/os/board_runtime.c", "src/os/input_script.c"})
    for rel in PLATFORM_SOURCES_COMMON:
        if not diagnostics and rel in tools_only:
            continue
        if android and rel == "src/host/host_win32.c":
            rel = "src/host/host_android.c"  # the one backend swap (see docstring)
        abs_path = os.path.join(NATIVE_ROOT, rel.replace("/", os.sep))
        base = os.path.basename(abs_path).replace(".c", "")
        flags = list(headless_flags)
        if not headless and rel == "src/gx/console/console_stats.c":
            # The pure-C stats view consumes Aurora's public timestamp ABI.
            # Keep original SDK headers first; only this TU needs this include.
            flags += ["-idirafter", AURORA_INCLUDE]
        units.append((abs_path, flags, f"plat_{base}{mode_suffix}.o", "common"))

    if headless:
        # The null GX surface still drives game simulation with the same CPU math
        # as the graphical SDK. These vendor sources need no graphical libraries.
        for source in HEADLESS_MATH_SOURCES:
            stem = os.path.basename(source).removesuffix(".c")
            units.append((source, [], f"plat_sdk_math_{stem}{mode_suffix}.o", "headless_math"))

    # shims_generated.c (--headless) vs shims_generated_aurora.c (default) --
    # see shims_generated_aurora.c's header: a real source-file
    # difference, not just a flag, because the aurora variant must not even
    # DEFINE the ~100+ symbols Aurora's own linked libraries provide.
    shims_rel = "src/null/shims_generated.c" if headless else "src/null/shims_generated_aurora.c"
    shims_abs = os.path.join(NATIVE_ROOT, shims_rel.replace("/", os.sep))
    units.append((shims_abs, headless_flags, f"plat_shims_generated{mode_suffix}.o", "common"))

    main_abs = os.path.join(NATIVE_ROOT, MAIN_NATIVE.replace("/", os.sep))
    if headless:
        units.append((main_abs, headless_flags, f"plat_main_native{mode_suffix}.o", "common"))
    else:
        units.append((main_abs, [], f"plat_main_native{mode_suffix}.o", "aurora"))

    if not headless:
        for rel in PLATFORM_AURORA_ONLY:
            if not diagnostics and rel in tools_only:
                continue
            # the .cpp launcher/onboarding TUs
            # now compile on the android --windowed row too (an earlier
            # "windows-windowed only" exclusion is retired) -- as the
            # "aurora_cpp_rmlui" flavor: NDK clang++ with the same RmlUi
            # include/define set the Windows .cpp branch adds, RTTI ON
            # (ui.cpp's dynamic_cast needs it -- unlike the touch-overlay
            # TU's exception/RTTI-free "aurora_cpp" flavor, which stays
            # byte-untouched).
            flavor = "aurora"
            if rel.endswith(".cpp") and android:
                flavor = "aurora_cpp_rmlui"
            # The import engine reads nod's C FFI header; nod include
            # dir is per-unit so no other TU sees it (tools/fetch_nod.py
            # populates port/toolchain/nod).
            flags = ["-I", NOD_INCLUDE] if rel.endswith("content_import.cpp") else []
            abs_path = os.path.join(NATIVE_ROOT, rel.replace("/", os.sep))
            # splitext, not .replace(".c",""), so a .cpp entry gets a clean
            # obj name too; identical result for every .c entry.
            base = os.path.splitext(os.path.basename(abs_path))[0]
            units.append((abs_path, flags, f"plat_{base}{mode_suffix}.o", flavor))

    return units


_COMPILE_CONTRACT_VERSION = 5
_COMPILER_ID_CACHE = {}
_COMPILER_ID_LOCK = threading.Lock()
_CONTENT_HASH_CACHE = {}
_CONTENT_HASH_LOCK = threading.Lock()
_VERIFIED_ZIG_TREE_IDENTITY = None


def _reset_fingerprint_caches():
    """Start a new build-invocation content snapshot.

    Windows exposes creation time as st_ctime, so an in-place same-size edit
    can restore every reusable stat field. Clearing once before each compile
    scan keeps cross-TU deduplication while ensuring no previous invocation's
    metadata cache can hide changed bytes.
    """
    with _COMPILER_ID_LOCK:
        _COMPILER_ID_CACHE.clear()
    with _CONTENT_HASH_LOCK:
        _CONTENT_HASH_CACHE.clear()


def _sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _zig_tree_identity(path):
    if os.path.basename(path).lower() != "zig.exe":
        return None
    if (os.path.normcase(os.path.realpath(path)) == os.path.normcase(os.path.realpath(ZIG))
            and _VERIFIED_ZIG_TREE_IDENTITY is not None):
        return _VERIFIED_ZIG_TREE_IDENTITY
    if NATIVE_ROOT not in sys.path:
        sys.path.insert(0, NATIVE_ROOT)
    from setup.lib import step_toolchain
    return step_toolchain.zig_tree_fingerprint(os.path.dirname(path))


def _compiler_identity(path):
    """Return an identity that changes when the compiler binary changes.

    Exact command lines catch flag/tool selection changes; hashing the actual
    executable also catches in-place Zig/NDK upgrades whose path stayed put.
    The cache is process-local because every TU in a row uses the same driver.
    """
    real = os.path.realpath(path)
    st = os.stat(real)
    key = (real, st.st_size, st.st_mtime_ns, st.st_ctime_ns)
    with _COMPILER_ID_LOCK:
        cached = _COMPILER_ID_CACHE.get(key)
        if cached is not None:
            return cached
        identity = {
            "path": real,
            "size": st.st_size,
            "mtime_ns": st.st_mtime_ns,
            "sha256": _sha256_file(real),
        }
        tree = _zig_tree_identity(real)
        if tree is not None:
            identity["toolchain_tree"] = tree
        _COMPILER_ID_CACHE.clear()
        _COMPILER_ID_CACHE[key] = identity
        return identity


def _content_hash(path):
    """Hash a dependency once per observed filesystem identity this run."""
    real = os.path.realpath(path)
    st = os.stat(real)
    # ctime changes even when a test/editor deliberately restores an older
    # mtime, so the cache cannot hide the very replacement case this content
    # fingerprint exists to catch. The persisted decision is the SHA itself.
    key = (real, st.st_size, st.st_mtime_ns, st.st_ctime_ns)
    with _CONTENT_HASH_LOCK:
        cached = _CONTENT_HASH_CACHE.get(key)
    if cached is not None:
        return cached
    digest = _sha256_file(real)
    with _CONTENT_HASH_LOCK:
        _CONTENT_HASH_CACHE[key] = digest
    return digest


def _compat_header_set(root):
    paths = sorted(glob.glob(os.path.join(root, "compat", "decomp", "include__*.patch")))
    names = "\0".join(os.path.basename(path) for path in paths)
    return paths, hashlib.sha256(names.encode("utf-8")).hexdigest()


def _command_record(cmd):
    payload = {
        "contract": _COMPILE_CONTRACT_VERSION,
        "command": cmd,
        "compiler": _compiler_identity(cmd[0]),
        # A newly added header shadow changes include resolution even though
        # the old depfile still names the unchanged upstream header.
        "compat_headers": [
            [os.path.relpath(path, NATIVE_ROOT).replace("\\", "/"), _content_hash(path)]
            for path in _compat_header_set(NATIVE_ROOT)[0]
        ],
    }
    encoded = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
    payload["fingerprint"] = hashlib.sha256(encoded).hexdigest()
    return payload


def _dependency_record(depfile):
    unique = {}
    for dep in _parse_depfile(depfile):
        path = dep if os.path.isabs(dep) else os.path.join(NATIVE_ROOT, dep)
        real = os.path.realpath(path)
        unique[os.path.normcase(real)] = real
    return [{"path": path, "sha256": _content_hash(path)}
            for path in sorted(unique.values(), key=os.path.normcase)]


def _parse_depfile(path):
    """Parse the single-target Make depfiles emitted by Zig/clang.

    Drive-letter colons are not target separators, and backslashes only act
    as Make escapes for whitespace and other escapable characters. This lets
    the same parser handle clang's forward-slash paths and escaped spaces on
    Windows without corrupting literal path separators.
    """
    with open(path, "r", encoding="utf-8", errors="surrogateescape") as f:
        body = f.read()
    body = re.sub(r"\\\r?\n", "", body)
    separator = re.search(r":\s", body)
    if separator is None:
        raise ValueError(f"malformed depfile (missing target separator): {path}")
    text = body[separator.end():]
    deps = []
    token = []
    i = 0
    while i < len(text):
        ch = text[i]
        if ch.isspace():
            if token:
                deps.append("".join(token))
                token = []
            i += 1
            continue
        if ch == "\\" and i + 1 < len(text) and text[i + 1] in " \\#:$\t":
            token.append(text[i + 1])
            i += 2
            continue
        token.append(ch)
        i += 1
    if token:
        deps.append("".join(token))
    if not deps:
        raise ValueError(f"malformed depfile (no prerequisites): {path}")
    return deps


def needs_rebuild(src, obj, cmd):
    depfile = obj + ".d"
    stamp = obj + ".cmd.json"
    if not os.path.exists(obj) or not os.path.exists(depfile) or not os.path.exists(stamp):
        return True
    try:
        with open(stamp, "r", encoding="utf-8") as f:
            old_record = json.load(f)
        command_record = _command_record(cmd)
        if any(old_record.get(key) != value for key, value in command_record.items()):
            return True
        dependencies = old_record.get("dependencies")
        if not isinstance(dependencies, list) or dependencies != _dependency_record(depfile):
            return True
    except (OSError, ValueError, TypeError, json.JSONDecodeError):
        return True
    return False


def _write_command_record(path, record):
    content = json.dumps(record, indent=2, sort_keys=True) + "\n"
    tmp = f"{path}.tmp-{os.getpid()}-{threading.get_ident()}"
    try:
        with open(tmp, "w", encoding="utf-8", newline="\n") as f:
            f.write(content)
        os.replace(tmp, path)
    finally:
        try:
            os.remove(tmp)
        except FileNotFoundError:
            pass


_OPTIMIZATION_FLAG_RE = re.compile(r"-O(?:0|1|2|3|g|s|z|fast)")


def _verified_android_compile_profile(units, expected_flag, required_flags=()):
    """Prove every Android game/platform TU was compiled at one exact mode."""
    aggregate = hashlib.sha256()
    count = 0
    for _src, _flags, obj_name, _flavor in sorted(units, key=lambda unit: unit[2]):
        obj = os.path.join(OBJ_DIR, obj_name)
        record_path = obj + ".cmd.json"
        if not os.path.isfile(obj):
            raise RuntimeError(f"Android object is missing: {obj}")
        try:
            with open(record_path, "rb") as f:
                raw = f.read()
            record = json.loads(raw.decode("utf-8"))
        except (OSError, UnicodeDecodeError, ValueError) as exc:
            raise RuntimeError(f"cannot verify Android compile record {record_path}: {exc}") from exc
        command = record.get("command")
        if record.get("contract") != _COMPILE_CONTRACT_VERSION or not isinstance(command, list):
            raise RuntimeError(f"obsolete/malformed Android compile record: {record_path}")
        optimization = [arg for arg in command
                        if isinstance(arg, str) and _OPTIMIZATION_FLAG_RE.fullmatch(arg)]
        if optimization != [expected_flag]:
            raise RuntimeError(
                f"Android compile profile mismatch for {obj_name}: expected exactly "
                f"{expected_flag}, found {optimization}"
            )
        for required in required_flags:
            if command.count(required) != 1:
                raise RuntimeError(
                    f"Android compile profile mismatch for {obj_name}: expected exactly one "
                    f"{required}, found {command.count(required)}"
                )
        name = obj_name.replace("\\", "/").encode("utf-8")
        aggregate.update(len(name).to_bytes(4, "big"))
        aggregate.update(name)
        aggregate.update(hashlib.sha256(raw).digest())
        count += 1
    if count != len(units):
        raise RuntimeError(f"Android compile-profile count mismatch: {count} != {len(units)}")
    return {"units": count, "required_flags": [expected_flag, *required_flags],
            "command_records_sha256": aggregate.hexdigest()}


def _verified_android_helper_profile(label, command, expected_flag, required_flags=()):
    """Record and validate the compile/link command for a standalone helper.

    libmain.so and mp6launcher do not pass through compile_one(), so their
    optimization mode cannot be proven from the per-object command records.
    Keep the complete command in the ephemeral build manifest and validate it
    here; the APK gate independently rechecks the command and its digest.
    """
    optimization = [arg for arg in command
                    if isinstance(arg, str) and _OPTIMIZATION_FLAG_RE.fullmatch(arg)]
    if optimization != [expected_flag]:
        raise RuntimeError(
            f"Android helper profile mismatch for {label}: expected exactly "
            f"{expected_flag}, found {optimization}"
        )
    for required in required_flags:
        if command.count(required) != 1:
            raise RuntimeError(
                f"Android helper profile mismatch for {label}: expected exactly one "
                f"{required}, found {command.count(required)}"
            )
    encoded = json.dumps(command, separators=(",", ":")).encode("utf-8")
    return {
        "required_flags": [expected_flag, *required_flags],
        "command": list(command),
        "command_sha256": hashlib.sha256(encoded).hexdigest(),
    }


def _artifact_identity(path):
    return {"bytes": os.path.getsize(path), "sha256": _sha256_file(path)}


def _write_android_native_manifest(configuration, optimization, compile_flags, windowed,
                                   compile_profile, link_cmd, helper_profiles, artifacts,
                                   staged=None):
    out_dir = ANDROID_AURORA_OUT_DIR if windowed else ANDROID_BUILD_DIR
    path = os.path.join(out_dir, "native-build-manifest.json")
    data = {
        "manifest_version": ANDROID_NATIVE_MANIFEST_VERSION,
        "target": ANDROID_TRIPLE,
        "ndk_version": ANDROID_NDK_VERSION,
        "configuration": configuration,
        "game_optimization": optimization,
        "game_compile_flags": list(compile_flags),
        "windowed": bool(windowed),
        "compile_profile": compile_profile,
        "helper_profiles": helper_profiles,
        "link_command_sha256": hashlib.sha256(
            json.dumps(link_cmd, separators=(",", ":")).encode("utf-8")
        ).hexdigest(),
        "artifacts": {name: _artifact_identity(value) for name, value in sorted(artifacts.items())},
        "staged": ({name: _artifact_identity(value) for name, value in sorted(staged.items())}
                   if staged is not None else {}),
    }
    _write_command_record(path, data)
    return path, data


def _write_if_changed(path, content):
    if os.path.exists(path):
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            if f.read() == content:
                return
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)


# Set (only) by build_android() before compilation -- {"clang": <NDK
# clang path>, "flags": android_common_flags()}. None = the Windows flow,
# untouched. compile_one/needs_rebuild read module globals, so the android
# build redirects OBJ_DIR/MSL_OVERRIDE/PATCHED_INCLUDE the same way (see
# build_android's own comment); a single build.py invocation only ever
# builds one target.
_ANDROID_CC = None


# Zig re-spawns clang with its own arguments added, so a response file does
# not avoid Windows' 32767-character limit for compiles. Every existing unit
# stays below this bound and keeps its exact command line.
LONG_DEFINES_LIMIT = 22000
_ALIAS_DEFINE_RE = re.compile(r"-D([A-Za-z_]\w*)=([A-Za-z_]\w*)\Z")


def transport_long_defines(cmd, obj):
    """Move identifier aliases from an overlong command into a forced include.

    Large overlays carry hundreds of REL-local namespace aliases. Command-line
    macros are defined before any -include file is read, so the generated
    header goes ahead of the first existing -include to keep that order.
    """
    if len(subprocess.list2cmdline(cmd)) <= LONG_DEFINES_LIMIT:
        return cmd
    aliases = [arg for arg in cmd if _ALIAS_DEFINE_RE.match(arg)]
    if not aliases:
        return cmd
    header = obj + ".defines.h"
    _write_if_changed(header, "".join(
        "#define {} {}\n".format(*_ALIAS_DEFINE_RE.match(arg).groups()) for arg in aliases))
    kept = [arg for arg in cmd if not _ALIAS_DEFINE_RE.match(arg)]
    position = kept.index("-include") if "-include" in kept else len(kept) - 4
    return kept[:position] + ["-include", header] + kept[position:]


# ---------------------------------------------------------------------------
# Savestate layout table. On Windows the game's statics are the exe's own
# writable sections (its libraries are DLLs or carved-out Aurora). The
# Android .so and the wasm module link their libraries -- libc's allocator,
# SDL, Aurora, libc++ -- statically into one image, so their savestate
# regions are the data and bss of the port's own objects instead, read from
# the link map and written into the host's table (g_stateRanges in
# src/host/host_android.c and host_emscripten.c) in the linked binary.
STATE_RANGES_KEY = bytes.fromhex("4d36535341424c45")  # "M6SSABLE", the table's first two words
STATE_RANGES_MAX = 32
STATE_RANGES_OK = 0x7AB1E000


def state_ranges(link_map, obj_dir):
    """The game's own statics as [start, end) addresses (image-relative for
    an ELF .so) from a wasm-ld or lld -Map file: data/bss chunks of objects
    in obj_dir, minus the savestate carve-out (include/mp6_host_section.h:
    an unnamed wasm segment, or its own ELF output section), plus common
    symbols (decomp globals). Archive members are libraries and left out."""
    obj_dir = os.path.abspath(obj_dir).replace("\\", "/").lower() + "/"
    cols = None
    section, chunks = None, []
    with open(link_map, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if cols is None:
                if " Out " in line and " In " in line:
                    cols = (line.index(" Out ") + 1, line.index(" In ") + 1)
                continue
            if len(line) <= cols[0]:
                continue
            fields = line.split()
            if line[cols[0]] != " ":  # an output section
                section = fields[-1]
                continue
            if line[cols[1]] == " " or ":(" not in line or section not in (".data", ".bss", ".tdata", ".tbss"):
                continue
            try:
                start, size = int(fields[0], 16), int(fields[2], 16)
            except ValueError:
                continue
            owner, _, rest = line[cols[1]:].strip().rpartition(":(")
            chunks.append((start, size, re.sub(r"[\\/]+", "/", owner), rest[:-1]))
    ranges = []
    for start, size, owner, sec in sorted(chunks):
        if size == 0:
            continue
        if owner == "<internal>":
            game = sec in (".bss.common", "COMMON")
        else:
            game = owner.lower().startswith(obj_dir) and "(" not in owner and sec not in ("", ".mp6hbss", ".mp6hdat")
        if ranges and ranges[-1][2] == game:
            ranges[-1][1] = max(ranges[-1][1], start + size)  # only alignment padding between
        else:
            ranges.append([start, start + size, game])
    return [(a, b) for a, b, game in ranges if game]


def patch_state_ranges(binary, ranges):
    """Write `ranges` into the host's g_stateRanges table in a linked binary."""
    import struct
    if not ranges or len(ranges) > STATE_RANGES_MAX:
        raise SystemExit(f"[FATAL] savestate layout: {len(ranges)} ranges (1..{STATE_RANGES_MAX} supported)")
    with open(binary, "rb") as f:
        data = bytearray(f.read())
    at = data.find(STATE_RANGES_KEY)
    if at < 0 or data.find(STATE_RANGES_KEY, at + 1) >= 0:
        raise SystemExit("[FATAL] savestate layout: table not found exactly once in " + binary)
    table = struct.pack("<II", len(ranges), STATE_RANGES_OK)
    table += b"".join(struct.pack("<II", a, b) for a, b in ranges)
    data[at + 8:at + 8 + len(table)] = table
    with open(binary, "wb") as f:
        f.write(data)




def is_recovered_source(src):
    """Decomp sources, patched or as pinned."""
    path = os.path.normcase(os.path.abspath(src))
    return any(path.startswith(os.path.normcase(os.path.abspath(root)) + os.sep)
               for root in (DECOMP, PATCHED_SRC_DIR))


def missing_return_check(cmd, src):
    """Front-end-only pass that fails a recovered C source when a non-void
    function can reach its end without a result. -w hides that warning in
    the real compile and cannot be overridden there, so this re-parses the
    unit with every other warning off. `cmd` is the compile command up to
    its trailing `-c src -o obj`. Returns the diagnostics, or None.

    Unoptimized IR to a scratch file, not -fsyntax-only: `zig cc` fails
    every -fsyntax-only run that has no errors, reading a dependency file
    clang never wrote, and given os.devnull it writes a real file "nul"."""
    if src.endswith(".cpp") or not is_recovered_source(src):
        return None
    handle, scratch = tempfile.mkstemp(suffix=".ll")
    os.close(handle)
    lint = [arg for arg in cmd if arg != "-w"]
    lint += ["-Wno-everything", "-Werror=return-type",
             "-O0", "-g0", "-S", "-emit-llvm", "-o", scratch, src]
    try:
        proc = subprocess.run(lint, capture_output=True, text=True)
    finally:
        if os.path.exists(scratch):  # zig deletes it on failure
            os.remove(scratch)
    if proc.returncode == 0:
        return None
    return (proc.stdout + proc.stderr
            + "\nA non-void function can end without a result. Give it an explicit "
              "return in its compat/decomp patch (hardware returned whatever r3 held).\n")


def rel_cpp_flags(base_flags, msl_override=None):
    """Compile recovered C++ with the game ABI, without launcher dependencies.

    Keep warnings visible for pointer-width and return-type review. C++ REL
    sources use the host compiler's runtime and standard library headers;
    their overlay-local allocation policy lives in the source adaptations.
    """
    roots = {os.path.normcase(os.path.abspath(p)) for p in
             (msl_override or MSL_OVERRIDE, ANDROID_MSL_OVERRIDE, DECOMP_INCLUDE)}
    result = []
    for index, flag in enumerate(base_flags):
        if flag in ("-w", "-std=gnu11"):
            continue
        # libc++ must find its C wrapper headers before the recovered MSL
        # stubs. The generated MSL directory still supplies humath.h, after
        # the host standard library has had first choice of standard names.
        if flag == "-I" and index + 1 < len(base_flags):
            directory = os.path.normcase(os.path.abspath(base_flags[index + 1]))
            if directory in roots:
                flag = "-idirafter"
        result.append(flag)
    return result + ["-std=gnu++14", "-fno-exceptions", "-Wno-register"]


def headless_math_flags(base_flags):
    """Keep target and optimization flags, isolate the vendor headers from the game SDK."""
    flags = []
    args = iter(base_flags)
    for arg in args:
        if arg in ("-I", "-isystem", "-idirafter", "-include"):
            next(args)
        else:
            flags.append(arg)
    return flags + ["-I", AURORA_INCLUDE]


def compile_one(unit):
    src, flags, obj_name, flavor = unit
    obj = os.path.join(OBJ_DIR, obj_name)
    if _ANDROID_CC is not None:
        # android row. Headless: every unit is "common" flavor by
        # construction. The android --windowed row adds the aurora-flavor TUs
        # (aurora_bridge/framescope/audio_out_sdl/main_native), compiled
        # against android_aurora_flags() exactly like the Windows split.
        # "aurora_cpp": the touch-overlay
        # TU (src/android/touch_pad.cpp) draws through aurora's ImGui
        # pass, whose API is C++ -- same aurora include set with the C
        # -std swapped for aurora's own C++20 (its CMAKE_CXX_STANDARD),
        # compiled by NDK clang++ so the C++ driver defaults apply.
        # Exceptions/RTTI off: nothing here uses them and the game image's
        # other TUs are all plain C. This flavor exists only on the
        # android --windowed row; the Windows flow never constructs it.
        if flavor == "rel_cpp":
            cxx = _ANDROID_CC["clang"].replace("clang.exe", "clang++.exe")
            cmd = [cxx] + rel_cpp_flags(_ANDROID_CC["flags"]) + flags + ["-c", src, "-o", obj]
        elif flavor == "aurora_cpp":
            cxx = _ANDROID_CC["clang"].replace("clang.exe", "clang++.exe")
            cxxflags = ["-std=c++20" if f == "-std=gnu11" else f
                        for f in _ANDROID_CC["aurora_flags"]]
            cmd = [cxx] + cxxflags + ["-fno-exceptions", "-fno-rtti"] + flags + ["-c", src, "-o", obj]
        elif flavor == "aurora_cpp_rmlui":
            # the launcher/onboarding .cpp TUs
            # on android -- NDK clang++ with the exact RmlUi include/define
            # set the Windows .cpp branch (below) adds, resolved against
            # the RmlUi-enabled android tree. Differences from the Windows
            # list, both principled: no zlib-build -I (bionic's NDK sysroot
            # provides the real <zlib.h> -- the same -lz the link uses) and
            # no -fno-exceptions/-fno-rtti (ui.cpp's dynamic_cast needs
            # RTTI; aurora's own android C++ compiles with both on).
            cxx = _ANDROID_CC["clang"].replace("clang.exe", "clang++.exe")
            cxxflags = ["-std=c++20" if f == "-std=gnu11" else f
                        for f in _ANDROID_CC["aurora_flags"]]
            cxxflags = cxxflags + [f'-DMP6_PORT_VERSION="{mp6_port_version()}"', *mp6_port_release_defines(),
                                   "-DAURORA_ENABLE_RMLUI",
                                   "-DRMLUI_STATIC_LIB",
                                   "-I", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "rmlui-src", "Include"),
                                   "-I", os.path.join(AURORA_DEPS_ANDROID_RMLUI, "abseil-cpp-src"),
                                   "-I", AURORA_ROOT]
            cmd = [cxx] + cxxflags + flags + ["-c", src, "-o", obj]
        else:
            base_flags = _ANDROID_CC["aurora_flags"] if flavor == "aurora" else _ANDROID_CC["flags"]
            if flavor == "headless_math":
                base_flags = headless_math_flags(base_flags)
            cmd = [_ANDROID_CC["clang"]] + base_flags + flags + ["-c", src, "-o", obj]
    else:
        base_flags = AURORA_FLAGS if flavor == "aurora" else COMMON_FLAGS
        zig_lang = "cc"
        if flavor == "headless_math":
            base_flags = headless_math_flags(base_flags)
        elif flavor == "rel_cpp":
            base_flags = rel_cpp_flags(base_flags)
            zig_lang = "c++"
        elif src.endswith(".cpp"):
            # The platform .cpp TUs are part of the ripped RmlUi launcher UI
            # (src/gx/ui/). Same AURORA_FLAGS
            # base with the C -std swapped for C++20 (the ripped framework
            # and aurora's RmlUi glue both use ranges/concepts/span),
            # compiled via `zig c++` (plain `zig cc` does not add the
            # libc++ include paths). The final link is already `zig c++`.
            base_flags = [f for f in base_flags if f != "-std=gnu11"] + ["-std=gnu++20"]
            # The launcher decodes the game's own title wordmark at runtime
            # (title.bin entries are zlib-compressed) -- zlib-ng's compat
            # header from the RMLUI dep tree (same pinned fetch as
            # aurora/build's). These additions are scoped to the .cpp
            # branch so AURORA_FLAGS stays byte-identical for the C TUs:
            #   - -DAURORA_ENABLE_RMLUI + -DRMLUI_STATIC_LIB mirror the
            #     DEFINES line of build-rmlui/build.ninja's own aurora_core
            #     compile rule (the proven-line-mirroring discipline this
            #     file already uses; RMLUI_STATIC_LIB is load-bearing on
            #     MinGW -- without it RmlUi headers declare dllimport);
            #   - rmlui-src Include/ for <RmlUi/Core.h>;
            #   - abseil-cpp-src for ui.cpp's absl::flat_hash_set;
            #   - AURORA_ROOT itself for the ripped files' "lib/window.hpp"
            #     aurora-internal includes.
            base_flags = base_flags + ["-I", os.path.join(AURORA_DEPS_RMLUI, "zlib-build"),
                                       f'-DMP6_PORT_VERSION="{mp6_port_version()}"',
                                       *mp6_port_release_defines(),
                                       "-DAURORA_ENABLE_RMLUI",
                                       "-DRMLUI_STATIC_LIB",
                                       "-I", os.path.join(AURORA_DEPS_RMLUI, "rmlui-src", "Include"),
                                       "-I", os.path.join(AURORA_DEPS_RMLUI, "abseil-cpp-src"),
                                       # Internal inline methods and class layouts must
                                       # match the selected backend archive, including
                                       # the isolated, patched release source tree.
                                       "-I", os.path.dirname(AURORA_INCLUDE)]
            zig_lang = "c++"
        # A new shadow can take precedence over an unchanged upstream header.
        # Zig's own object cache only tracks headers found by the old search.
        _, header_set = _compat_header_set(NATIVE_ROOT)
        cmd = [ZIG, zig_lang, "-DMP6_COMPAT_HEADER_SET_" + header_set] + base_flags + flags + ["-c", src, "-o", obj]
    cmd = transport_long_defines(cmd, obj)
    depfile = obj + ".d"
    plain_cmd = cmd
    # Keep the compile tail intact while asking the compiler for the exact
    # transitive header graph, including toolchain/system headers.
    cmd = cmd[:-4] + ["-MD", "-MF", depfile, "-MT", obj] + cmd[-4:]
    if not needs_rebuild(src, obj, cmd):
        return (src, obj, True, "", True)  # skipped=True
    missing_return = missing_return_check(plain_cmd[:-4], src)
    if missing_return:
        return (src, obj, False, missing_return, False)
    proc = subprocess.run(cmd, capture_output=True, text=True)
    ok = proc.returncode == 0 and os.path.exists(obj)
    if ok:
        try:
            if not os.path.exists(depfile):
                raise OSError(f"compiler did not produce dependency file {depfile}")
            record = _command_record(cmd)
            record["dependencies"] = _dependency_record(depfile)
            _write_command_record(obj + ".cmd.json", record)
        except OSError as exc:
            return (src, obj, False, proc.stdout + proc.stderr + f"\n{exc}\n", False)
    return (src, obj, ok, proc.stdout + proc.stderr, False)  # actually invoked the compiler


def windows_portable_flags(flags):
    """Keep local disc and compiler paths out of a redistributable player."""
    dvd = ("-DMP6_DVD_FILES_ROOT=", "-DMP6_DVD_FST_PATH=", "-DMP6_DVD_ROOT_EXPLICIT=")
    result = [flag for flag in flags if not flag.startswith(dvd)]
    result += [
        "-DMP6_PORTABLE_PLAYER=1",
        '-DMP6_DVD_FILES_ROOT="content/GP6E01/files"',
        '-DMP6_DVD_FST_PATH="content/GP6E01/sys/fst.bin"',
        "-DMP6_DVD_ROOT_EXPLICIT=0",
    ]
    return result + player_source_paths()


def player_source_paths(*dependencies):
    """Remove build-machine directories from __FILE__ in release objects."""
    flags = []
    for directory in (NATIVE_ROOT, DECOMP, PATCHED_SRC_DIR, *dependencies):
        for path in dict.fromkeys((directory, directory.replace("\\", "/"))):
            flags.append(f"-fmacro-prefix-map={path}=.")
    return flags


def player_link_items(items):
    """Keep profiler and UI debugger archives out of player link commands."""
    return [item for item in items
            if os.path.basename(item) not in ("libTracyClient.a", "librmlui_debugger.a")]


def windows_portable_link_items(items):
    """Omit the sampler. The image check still uses PSAPI."""
    return [item for item in player_link_items(items) if item != "-ldbghelp"]


def configure_windows(configuration, *, portable=False):
    """Keep optimized objects/backend/executable separate from debug saves.

    Decomp code relies on aliasing across its original SDK representations;
    use the same conservative O2 contract as Android, never fast-math.
    """
    global WINDOWS_CONFIGURATION, OBJ_DIR, COMMON_FLAGS, AURORA_FLAGS
    global AURORA_BUILD_RMLUI, AURORA_DEPS_RMLUI, AURORA_RUNTIME_DLLS
    global AURORA_LINK_ITEMS, AURORA_ARTIFACT_STAMP, MP6_ZLIB_LIB_ITEM, MP6_ZLIB_DLL
    if portable and configuration != "release":
        raise ValueError("portable builds require the Windows release profile")
    if configuration not in ("debug", "release"):
        raise ValueError(f"unknown Windows configuration: {configuration}")
    if WINDOWS_CONFIGURATION != "debug":
        raise RuntimeError("Windows configuration must be selected once per build")
    if configuration == "debug":
        return
    WINDOWS_CONFIGURATION = configuration
    OBJ_DIR = os.path.join(BUILD_DIR, "obj-release-portable" if portable else "obj-release")
    old_tree = AURORA_BUILD_RMLUI
    AURORA_BUILD_RMLUI = os.path.join(BUILD_DIR, "aurora-release")
    AURORA_DEPS_RMLUI = os.path.join(AURORA_BUILD_RMLUI, "_deps")
    AURORA_ARTIFACT_STAMP = os.path.join(AURORA_BUILD_RMLUI, "mp6-artifact-stamp.json")
    # Every third-party header and the zlib runtime come from the optimized
    # tree too, so a release build never needs the Debug trees.
    old_plain_deps = AURORA_DEPS

    def release_path(value):
        return (value.replace(old_tree, AURORA_BUILD_RMLUI).replace(old_plain_deps, AURORA_DEPS_RMLUI)
                .replace("libpng16d.", "libpng16.")
                .replace("libfmtd.a", "libfmt.a")
                .replace("libfreetyped.a", "libfreetype.a"))

    # MP6_AURORA_RETAINED_REPLAY: Aurora's retained replay
    # (aurora_gx_replay_stream); other configurations replay through the FIFO.
    # MP6_FRAME_THREAD: frames can be built on a second thread
    # (src/gx/frame_interp.c, MP6_FT_THREAD=1 at run time).
    flags = ["-O2", "-fno-strict-aliasing", "-DNDEBUG", "-DMP6_AURORA_LIVE_AA=1",
             "-DMP6_AURORA_RETAINED_REPLAY=1", "-DMP6_FRAME_THREAD=1", "-DAURORA_PLAYER_BUILD=1"]
    COMMON_FLAGS = [release_path(f) for f in COMMON_FLAGS] + flags
    AURORA_FLAGS = [release_path(f) for f in AURORA_FLAGS] + flags
    if portable:
        COMMON_FLAGS = windows_portable_flags(COMMON_FLAGS)
        AURORA_FLAGS = windows_portable_flags(AURORA_FLAGS)
    AURORA_RUNTIME_DLLS = [release_path(p) for p in AURORA_RUNTIME_DLLS]
    AURORA_LINK_ITEMS = [release_path(p) for p in AURORA_LINK_ITEMS]
    MP6_ZLIB_LIB_ITEM = release_path(MP6_ZLIB_LIB_ITEM)
    MP6_ZLIB_DLL = release_path(MP6_ZLIB_DLL)


def run_link_command(command, response_path, driver_args=1):
    """Clang/Zig response files avoid Windows' 32767-character argv limit.

    Keep the expanded command for provenance; only transport uses a response
    file. Quote every argument with LLVM's GNU response-file escaping, including
    backslashes, so spaces in a workspace or toolchain path remain literal.
    """
    _write_if_changed(response_path, '\n'.join(
        '"' + arg.replace('\\', '\\\\').replace('"', '\\"') + '"'
        for arg in command[driver_args:]) + '\n')
    return subprocess.run(command[:driver_args] + ['@' + response_path],
                          capture_output=True, text=True)


def windows_subsystem_flags(headless):
    """Only the player-facing release is a GUI application (no console)."""
    return ["-Wl,--subsystem,windows"] if WINDOWS_CONFIGURATION == "release" and not headless else []


def _resolve_aurora_link_items():
    """AURORA_LINK_ITEMS entries are either a raw `-lxxx` linker flag (passed
    through as-is) or a path relative to the aurora build tree (resolved to
    an absolute, forward-slash path -- see patch_headers()'s own header
    comment on the CMakeRCCompiler.cmake backslash-escaping bug for why
    forward slashes specifically matter to this toolchain).

    The WINDOWED link resolves against AURORA_BUILD_RMLUI -- the
    RmlUi-enabled tree (see its comment block up top). Same aurora pin,
    same third-party pins, same Debug config; the aurora_core/aurora_gx
    archives differ only by the AURORA_ENABLE_RMLUI module being compiled
    in. The canonical aurora/build tree stays byte-untouched; --headless
    still consumes it (zlib) unchanged."""
    out = []
    for item in AURORA_LINK_ITEMS:
        if item.startswith("-l"):
            out.append(item)
        else:
            out.append(os.path.normpath(os.path.join(AURORA_BUILD_RMLUI, item)).replace("\\", "/"))
    return out


def copy_aurora_runtime_dlls(dst_dir):
    """examples/CMakeLists.txt never calls aurora_copy_runtime_dlls() for
    the `simple` target either -- there being no CMake step to invoke here,
    this driver copies the same runtime DLLs itself, next to
    build/mp6native.exe."""
    for src in AURORA_RUNTIME_DLLS:
        dst = os.path.join(dst_dir, os.path.basename(src))
        if _copy_required_file(src, dst, "Aurora runtime DLL"):
            print(f"  copied {os.path.basename(src)}")


UPSCALER_SDKS = os.path.join(NATIVE_ROOT, "build", "upscaler-sdks")


def stage_upscalers(dst_dir):
    """DLSS / XeSS / FSR: build mp6_upscale.dll with MSVC and stage the vendor
    runtimes plus their licences next to the exe. Optional: without the SDKs
    (tools/fetch_upscaler_sdks.py) the game runs with FSR 1 only, and the
    selector hides the rest."""
    if not os.path.isdir(UPSCALER_SDKS):
        print("  upscaler SDKs not fetched (tools/fetch_upscaler_sdks.py): FSR 1 only")
        return
    dawn_sdk = os.path.join(AURORA_BUILD_RMLUI, "_deps", "dawn_prebuilt-src")
    subprocess.run([sys.executable, os.path.join(NATIVE_ROOT, "tools", "build_upscale_helper.py"),
                    "--out", dst_dir, "--dawn-sdk", dawn_sdk], check=True)


def stage_raytracing_helper(dst_dir):
    """Build and deploy the optional D3D12 ray tracing helper."""
    dawn_sdk = os.path.join(AURORA_BUILD_RMLUI, "_deps", "dawn_prebuilt-src")
    player = True
    profile = ["--player"] if player else []
    subprocess.run([sys.executable, os.path.join(NATIVE_ROOT, "tools", "build_rt_helper.py"),
                    "--out", dst_dir, "--if-available", "--dawn-sdk", dawn_sdk, *profile], check=True)


def _copy_required_file(src, dst, label):
    """Install one runtime artifact by content, never by timestamps."""
    if not os.path.isfile(src):
        raise RuntimeError(f"required {label} is missing: {src}")
    source_hash = _sha256_file(src)
    if os.path.isfile(dst) and _sha256_file(dst) == source_hash:
        return False
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    tmp = f"{dst}.staging-{os.getpid()}-{threading.get_ident()}"
    try:
        shutil.copy2(src, tmp)
        if _sha256_file(tmp) != source_hash:
            raise RuntimeError(f"copied {label} failed verification: {src} -> {dst}")
        os.replace(tmp, dst)
        if _sha256_file(dst) != source_hash:
            raise RuntimeError(f"installed {label} is stale or corrupt: {dst}")
    finally:
        try:
            os.remove(tmp)
        except FileNotFoundError:
            pass
    return True


def _remove_private_tree(path, destination):
    """Remove only a staging/backup sibling created for *destination*."""
    path_abs = os.path.abspath(path)
    destination_abs = os.path.abspath(destination)
    if not (path_abs.startswith(destination_abs + ".staging-")
            or path_abs.startswith(destination_abs + ".previous-")):
        raise RuntimeError(f"refusing to remove non-staging directory: {path}")
    shutil.rmtree(path_abs, ignore_errors=True)


def _install_staged_tree(stage, destination):
    """Replace a directory atomically enough to preserve the old tree on failure."""
    previous = f"{destination}.previous-{os.getpid()}"
    _remove_private_tree(previous, destination)
    moved_old = False
    try:
        if os.path.exists(destination):
            os.replace(destination, previous)
            moved_old = True
        os.replace(stage, destination)
    except Exception:
        if moved_old and not os.path.exists(destination) and os.path.exists(previous):
            os.replace(previous, destination)
        raise
    if moved_old:
        _remove_private_tree(previous, destination)


def _sync_tree_exact(source, destination):
    """Mirror *source* exactly, removing files deleted from the source tree."""
    if not os.path.isdir(source):
        raise RuntimeError(f"required resource tree is missing: {source}")
    stage = f"{destination}.staging-{os.getpid()}"
    _remove_private_tree(stage, destination)
    try:
        shutil.copytree(source, stage)
        _install_staged_tree(stage, destination)
    finally:
        if os.path.exists(stage):
            _remove_private_tree(stage, destination)


def android_game_link_flags(windowed, *, player_release=False):
    # Keep the normal weak and data binding policy for exported symbols.
    # Development images still expose the game to the dladdr sampler.
    flags = ["-Wl,-soname,libmp6game.so", "-Wl,-z,max-page-size=16384",
             "-Wl,-Bsymbolic-non-weak-functions"]
    if windowed:
        flags += ["-static-libstdc++", "-Wl,--build-id=sha1",
                  "-Wl,--no-undefined", "-Wl,--gc-sections", "-Wl,-u,JNI_OnLoad"]
        if player_release:
            exports = os.path.join(NATIVE_ROOT, "src", "android", "player.exports")
            flags += ["-Xlinker", "--version-script=" + exports, "-Wl,--no-undefined-version"]
            # Android 9 and 10 use the Android-specific tags for RELR.
            # Leave imports in the normal RELA table on every version.
            if ANDROID_API_LEVEL >= 28:
                flags.append("-Wl,--pack-dyn-relocs=relr")
                if ANDROID_API_LEVEL < 30:
                    flags.append("-Wl,--use-android-relr-tags")
    return flags


def check_android_game_exports(symbols, player_release):
    """Check defined, dynamic symbols on the exact stripped image Gradle gets."""
    required = {"JNI_OnLoad", "mp6_android_main",
                "Java_org_libsdl_app_SDLActivity_nativeRunMain",
                "Java_org_libsdl_app_SDLSurface_auroraNativeSetSurfaceReady"}
    if not player_release:
        required.add("GameMain")
    missing = required - symbols
    if missing:
        raise RuntimeError(f"Missing Android game exports: {sorted(missing)}")
    if player_release:
        unexpected = sorted(name for name in symbols - required if not name.startswith("Java_"))
        if unexpected:
            raise RuntimeError(f"Unexpected Android player exports ({len(unexpected)}): {unexpected[:5]}")


def android_link_stamp(driver, objects, flags, items):
    # A link-policy change can move functions without changing any object.
    # Preserve command order (archive order affects extraction) and include
    # nod as well as the renderer archives, not just sorted game objects.
    digest = hashlib.sha1()
    policy = [driver, "-target", ANDROID_TRIPLE, "-shared", *objects, *flags, *items]
    digest.update(b"mp6-android-link-v2\0")
    digest.update(json.dumps(policy, separators=(",", ":")).encode("utf-8"))
    # Editing the script can change the set of live sections without
    # changing its path or any compiled object. Include its contents too.
    scripts = [arg.split("=", 1)[1] for arg in flags if arg.startswith("--version-script=")]
    for path in [*objects, *scripts, *(item for item in items if os.path.isfile(item))]:
        digest.update(os.path.getsize(path).to_bytes(8, "little"))
        with open(path, "rb") as source:
            for chunk in iter(lambda: source.read(1 << 20), b""):
                digest.update(chunk)
    return digest.hexdigest()


def compile_units(units, args, objs):
    """Compile `units` with compile_one() on args.j workers (or, with
    --link-only, just name their existing objects) and append every object
    path to `objs` in unit order. Prints the summary and any compiler logs;
    returns False when a unit failed, so the caller stops before linking.
    Shared by the Windows and Android build rows."""
    failures = []
    skipped = 0
    compiled = 0
    if not args.link_only:
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.j) as ex:
            results = list(ex.map(compile_one, units))
        for src, obj, ok, log, was_skipped in results:
            objs.append(obj)
            if not ok:
                failures.append((src, log))
            elif was_skipped:
                skipped += 1
            else:
                compiled += 1
    else:
        objs.extend(os.path.join(OBJ_DIR, u[2]) for u in units)

    print(f"Compiled: {compiled}  Skipped(up-to-date): {skipped}  Failed: {len(failures)}")
    if failures:
        print("\n===== COMPILE FAILURES =====")
        for src, log in failures:
            print(f"\n--- {os.path.relpath(src, DECOMP if src.startswith(DECOMP) else NATIVE_ROOT)} ---")
            print(log.strip())
        print(f"\n{len(failures)} file(s) failed to compile. Not linking.")
        return False
    return True


def _has_aurora_mode(cache, mode):
    with open(cache, encoding="utf-8", errors="replace") as f:
        return any(line.strip() == f"AURORA_PLAYER_BUILD:BOOL={mode}" for line in f)


def build_android(args):
    """the whole `--target
    aarch64-android` flow, kept as its own function (ending in its own
    link) so the Windows flow in main() is textually untouched. Redirects
    the generated-tree globals (OBJ_DIR/MSL_OVERRIDE/PATCHED_INCLUDE) into
    build/android/ -- the Windows build's own trees and incremental state
    are never read or written by an android build. build/patched-src
    (apply_patches) IS shared deliberately: its content is
    target-independent decomp source and its writer is
    _write_if_changed-idempotent, so sharing costs no mtime churn."""
    global OBJ_DIR, MSL_OVERRIDE, PATCHED_INCLUDE, _ANDROID_CC, _VERIFIED_ZIG_TREE_IDENTITY
    _reset_fingerprint_caches()

    ndk_root = _find_ndk_root()
    clang = _ndk_clang(ndk_root) if ndk_root else None
    if not clang or not os.path.exists(clang):
        print("[FATAL] --target aarch64-android: NDK clang not found "
              f"({clang or 'no NDK under port/android-sdk/ndk/'}) -- set ANDROID_NDK_ROOT "
              "or install the NDK per port/android-probe/README.md")
        return 1
    configuration = getattr(args, "configuration", "debug")
    optimization = ANDROID_OPTIMIZATION.get(configuration)
    if optimization is None:
        print(f"[FATAL] unsupported Android configuration: {configuration!r}")
        return 1
    configuration_flags = [optimization]
    if configuration == "release":
        configuration_flags += list(ANDROID_RELEASE_SAFETY_FLAGS)
        # Unlocked FPS replays through Aurora's retained replay
        # (aurora_gx_replay_stream), as the Windows release does; without it
        # every replay re-decodes the whole FIFO on the phone's CPU.
        configuration_flags.append("-DMP6_AURORA_RETAINED_REPLAY=1")
        # The frame thread (src/gx/frame_interp.c), the same one the Windows
        # release builds its frames on.
        configuration_flags.append("-DMP6_FRAME_THREAD=1")
        configuration_flags.append("-DAURORA_PLAYER_BUILD=1")
    # Prefix maps vary with the checkout. They are part of each command
    # fingerprint, separate from the portable optimization/feature contract.
    source_flags = player_source_paths(ndk_root) if configuration == "release" else []
    print(f"Mode: --target aarch64-android (headless .so + launcher; NDK {os.path.basename(ndk_root)})")
    print(f"Android configuration: {configuration} (all game/platform TUs: "
          f"{' '.join(configuration_flags)})")

    if args.coro_fibers:
        # The fiber backend is win32-only (host_win32.c); android always
        # runs the shared arena/minicoro backend -- same default as Windows.
        print("[FATAL] --coro-fibers is a win32-only A/B lever; the android row always uses "
              "the arena/minicoro backend")
        return 1

    OBJ_DIR = ANDROID_OBJ_DIR
    MSL_OVERRIDE = ANDROID_MSL_OVERRIDE
    PATCHED_INCLUDE = ANDROID_PATCHED_INCLUDE
    _ANDROID_CC = {"clang": clang, "flags": android_common_flags() + configuration_flags + source_flags,
                   "aurora_flags": android_aurora_flags() + configuration_flags + source_flags}

    # --windowed = the aurora/SDL3/Dawn
    # graphics build as libmp6game.so for the APK shell. Default (no flag)
    # stays byte-for-byte the headless row.
    windowed = getattr(args, "windowed", False)
    if windowed and not os.path.isdir(AURORA_BUILD_ANDROID_RMLUI):
        print(f"[FATAL] --windowed: {AURORA_BUILD_ANDROID_RMLUI} not configured/built -- "
              "run `python tools/build_android_aurora.py` first")
        return 1
    if windowed:
        # Refuse an older or differently configured renderer. Its static
        # archives may otherwise bring profiling back into a player link.
        cache = os.path.join(AURORA_BUILD_ANDROID_RMLUI, "CMakeCache.txt")
        player_renderer = True
        mode = "ON" if player_renderer else "OFF"
        if not os.path.isfile(cache) or not _has_aurora_mode(cache, mode):
            option = "" if player_renderer else " --diagnostics"
            print(f"[FATAL] mismatched Android renderer. Run tools/build_android_aurora.py{option} first")
            return 1
        if NATIVE_ROOT not in sys.path:
            sys.path.insert(0, NATIVE_ROOT)
        from setup.lib import step_toolchain
        try:
            _VERIFIED_ZIG_TREE_IDENTITY = step_toolchain.verified_required_zig_tree()
        except step_toolchain.common.SetupError as exc:
            print(f"[FATAL] --windowed: Zig toolchain integrity check failed: {exc.message}")
            return 1
        nod_ok, nod_problem = fetch_nod.check_android_install()
        if not nod_ok:
            print(f"[FATAL] --windowed: Android nod toolchain is missing/stale: {nod_problem} -- "
                  "run `python tools/fetch_nod.py --android`")
            return 1
        try:
            _require_aurora_artifact_stamp("android", _resolve_android_aurora_link_items())
        except RuntimeError as exc:
            print(f"[FATAL] --windowed: Aurora Android artifact provenance failed: {exc}")
            return 1

    os.makedirs(OBJ_DIR, exist_ok=True)
    if args.clean:
        shutil.rmtree(ANDROID_BUILD_DIR, ignore_errors=True)
        os.makedirs(OBJ_DIR, exist_ok=True)

    patch_headers(dst_root=ANDROID_PATCHED_INCLUDE)
    patch_msl_override(dst_dir=ANDROID_MSL_OVERRIDE, find_real=_find_ndk_libc_dir,
                       libc_desc="the NDK sysroot/clang-resource headers")
    patch_abi_struct_headers(dst_root=ANDROID_PATCHED_INCLUDE,
                             extra_patches=ANDROID_HEADER_CONTENT_PATCHES)
    apply_patches.apply_all(decomp_root=DECOMP)  # shared patched-src, see docstring

    units = collect_units(headless=not windowed, coro_fibers=False, android=True)
    if windowed:
        # the touch-overlay TU -- android
        # --windowed ONLY (appended here, not in collect_units, so neither
        # the Windows aurora build nor the headless rows ever see it). C++
        # because it draws through aurora's ImGui pass ("aurora_cpp" flavor,
        # see compile_one). IMGUI_USER_CONFIG must byte-match what aurora's
        # own libimgui.a was compiled with (extern/CMakeLists.txt declares
        # it PUBLIC) -- imgui.h #includes the config header, so an
        # unmatched TU would be an ODR/ABI hazard by construction.
        units.append((os.path.join(NATIVE_ROOT, "src", "android", "touch_pad.cpp"),
                      ['-DIMGUI_USER_CONFIG="aurora/imgui_config.h"'],
                      "plat_touch_pad_aurora.o", "aurora_cpp"))
        # the SAF bridge -- the JNI poll surface
        # between the launcher's onboarding dialog and Mp6Activity's
        # ACTION_OPEN_DOCUMENT_TREE flow. Plain C, aurora flavor (jni.h
        # comes from the NDK sysroot; no SDL/aurora headers needed, but the
        # flavor keeps its flags in the windowed family). Android-only by
        # construction, like the touch overlay.
        units.append((os.path.join(NATIVE_ROOT, "src", "android", "saf_bridge.c"),
                      [], "plat_saf_bridge_aurora.o", "aurora"))
        # Android performance hints (ADPF) for the game thread.
        units.append((os.path.join(NATIVE_ROOT, "src", "android", "adpf_hint.c"),
                      [], "plat_adpf_hint_aurora.o", "aurora"))
    print(f"Total translation units: {len(units)}")

    objs = []
    if not compile_units(units, args, objs):
        return 1

    try:
        compile_profile = _verified_android_compile_profile(
            units, optimization, configuration_flags[1:]
        )
    except RuntimeError as exc:
        print(f"[FATAL] Android {configuration} compile-profile verification failed: {exc}")
        return 1
    print(f"Verified Android compile profile: {compile_profile['units']} TUs, "
          f"exactly one {optimization} each")

    # ---- savestate link stamp (android) ------------------------------------
    # Same contract as the desktop stamp above (see that block's comment):
    # savestate.c references `extern const char mp6_link_stamp[]`, and the
    # stamp must be a function of the LINKED IMAGE. The desktop link path
    # generates it; this android path compiles savestate.c too, so it must
    # generate its own stamp TU or the .so link fails with an undefined
    # symbol -- which is exactly how this block's absence was discovered.
    # Distinct per android mode so aurora/headless never share a cached obj.
    has_rel_cpp = any(unit[3] == "rel_cpp" for unit in units)
    link_driver = clang.replace("clang.exe", "clang++.exe") if windowed or has_rel_cpp else clang
    player_release = windowed and configuration == "release" and player_renderer
    link_flags = android_game_link_flags(windowed, player_release=player_release)
    if has_rel_cpp and not windowed:
        link_flags += ["-static-libstdc++"]
    if windowed:
        link_items = _resolve_android_aurora_link_items() + [NOD_ANDROID_LIB.replace("\\", "/")]
    else:
        link_items = ["-lz", "-ldl", "-lm"]
    if player_release:
        link_items = player_link_items(link_items)
    stamp_hex = android_link_stamp(link_driver, objs, link_flags, link_items)
    stamp_mode = "_android_aurora" if windowed else "_android_headless"
    stamp_src = os.path.join(BUILD_DIR, f"mp6_link_stamp{stamp_mode}.c")
    stamp_obj = stamp_src[:-2] + ".o"
    stamp_body = (
        "/* AUTOGENERATED by tools/build.py -- the savestate link stamp\n"
        " * (android). sha1 over link policy and inputs; see build.py. */\n"
        f"const char mp6_link_stamp[] = \"{stamp_hex}\";\n")
    old_body = ""
    if os.path.exists(stamp_src):
        with open(stamp_src, "r", encoding="utf-8") as f:
            old_body = f.read()
    if old_body != stamp_body or not os.path.exists(stamp_obj):
        with open(stamp_src, "w", encoding="utf-8") as f:
            f.write(stamp_body)
        proc = subprocess.run([clang, "-target", ANDROID_TRIPLE, "-fPIC",
                               "-c", stamp_src, "-o", stamp_obj],
                              capture_output=True, text=True)
        if proc.returncode != 0:
            print("[BUILD] FATAL: android link-stamp TU failed to compile:\n" + proc.stderr)
            return 1
    objs = objs + [stamp_obj]

    # ---- link libmp6game.so ------------------------------------------------
    # -shared -fPIC: the image is placed low at RUNTIME by the launcher's
    # android_dlopen_ext(ANDROID_DLEXT_RESERVED_ADDRESS) -- the proven
    # equivalent of the Windows --image-base/--no-dynamicbase pair; the
    # in-.so startup assert (mp6_assert_image_low -> dl_iterate_phdr)
    # enforces it. 16KB max-page-size on every android link from day one
    # (per the design's own risk analysis). -lz = bionic's PUBLIC libz, ABI-compatible with the
    # decomp's vendored zlib.h exactly like zlib-ng's compat build on
    # Windows (z_stream layout unchanged since 1.1.x; version check
    # compares major only). -lm/-ldl are separate libs on bionic.
    if windowed:
        # The aurora graphics .so, kept in its own subdir so the
        # headless artifact (and its byte-compare re-runs) are never
        # clobbered. clang++ (not clang) for the same reason the Windows
        # aurora link uses `zig c++`: aurora's archives are C++ and need
        # libc++ -- linked STATIC (-static-libstdc++, mirroring the android
        # tree's own CMake link line) so the APK ships no libc++_shared.so.
        # --no-undefined turns any missed symbol into a LINK error here
        # rather than a dlopen failure on the phone.
        os.makedirs(ANDROID_AURORA_OUT_DIR, exist_ok=True)
        so_path = os.path.join(ANDROID_AURORA_OUT_DIR, "libmp6game.so")
    else:
        so_path = os.path.join(ANDROID_BUILD_DIR, "libmp6game.so")
    # Use exactly the policy hashed into the save-state identity above.
    link_map = os.path.join(OBJ_DIR, "game-link.map")
    link_cmd = [link_driver, "-target", ANDROID_TRIPLE, "-shared"] + objs + [
        "-o", so_path,
    ] + link_flags + link_items + ["-Wl,-Map=" + link_map]
    print(f"\nLinking {so_path}...")
    proc = run_link_command(link_cmd, os.path.join(OBJ_DIR, "game-link.rsp"))
    print(proc.stdout)
    print(proc.stderr)
    if proc.returncode != 0:
        print("LINK FAILED")
        return 1
    state_layout = state_ranges(link_map, OBJ_DIR)
    patch_state_ranges(so_path, state_layout)
    print(f"Savestate layout: {len(state_layout)} game data range(s)")

    if windowed:
        # ---- libmain.so (the APK bootstrap shell) + staging ----------------
        # src/android/mp6shell.c: pure-JNI bootstrap --
        # System.loadLibrary("main") fires its JNI_OnLoad, which reuses mp6launcher.c's
        # reserve+dlext shape verbatim to place libmp6game.so low, then
        # chain-calls the game image's own (SDL3-static) JNI_OnLoad so SDL
        # RegisterNatives binds the org.libsdl.app classes to the low
        # image. No SDL on this link line by design.
        shell_src = os.path.join(NATIVE_ROOT, "src", "android", "mp6shell.c")
        shell_path = os.path.join(ANDROID_AURORA_OUT_DIR, "libmain.so")
        shell_cmd = [clang, "-target", ANDROID_TRIPLE] + configuration_flags + source_flags + [
                     "-g", "-Wall", "-Wextra",
                     # The two standalone android helpers are plain C with no
                     # game/Aurora headers, but they do share the port's own
                     # header-only seam helpers (include/mp6_path.h's
                     # checked path construction). SHIM_INCLUDE is the only
                     # -I either of them needs.
                     "-I", SHIM_INCLUDE,
                     "-shared", "-fPIC", shell_src, "-o", shell_path,
                     "-Wl,-soname,libmain.so",
                     "-Wl,-z,max-page-size=16384",
                     "-Wl,--no-undefined",
                     "-llog", "-ldl"]
        try:
            shell_profile = _verified_android_helper_profile(
                "libmain.so", shell_cmd, optimization, configuration_flags[1:]
            )
        except RuntimeError as exc:
            print(f"[FATAL] {exc}")
            return 1
        print("Building libmain.so (APK bootstrap shell)...")
        proc = subprocess.run(shell_cmd, capture_output=True, text=True)
        print(proc.stdout)
        print(proc.stderr)
        if proc.returncode != 0:
            print("SHELL BUILD FAILED")
            return 1

        # Stage both .so into the gradle project's jniLibs (the partyboard
        # decoupling: gradle never runs the NDK; this driver is the only
        # build brain and gradle only packages what it stages).
        #
        # Keep full symbols in build/android/aurora/. Stage stripped copies
        # with only the dynamic exports required by the selected profile.
        llvm_strip = os.path.join(os.path.dirname(clang), "llvm-strip.exe")
        llvm_nm = os.path.join(os.path.dirname(clang), "llvm-nm.exe")
        jni_dir = os.path.join(NATIVE_ROOT, "packaging", "android", "app", "src",
                               "main", "jniLibs", "arm64-v8a")
        jni_stage = f"{jni_dir}.staging-{os.getpid()}"
        _remove_private_tree(jni_stage, jni_dir)
        if not os.path.isfile(llvm_strip) or not os.path.isfile(llvm_nm):
            print(f"[FATAL] the selected NDK is missing llvm-strip/llvm-nm beside {clang}; "
                  "cannot validate APK native libraries")
            return 1
        os.makedirs(jni_stage, exist_ok=False)
        for src in (so_path, shell_path):
            if not os.path.isfile(src):
                print(f"[FATAL] native library was not produced by this build: {src}")
                _remove_private_tree(jni_stage, jni_dir)
                return 1
            dst = os.path.join(jni_stage, os.path.basename(src))
            proc = subprocess.run([llvm_strip, "--strip-unneeded", "-o", dst, src],
                                  capture_output=True, text=True)
            if proc.returncode != 0 or not os.path.isfile(dst):
                print(f"[FATAL] llvm-strip failed on {src}:\n{proc.stderr}")
                _remove_private_tree(jni_stage, jni_dir)
                return 1
            shutil.copystat(src, dst)
            print(f"  prepared {os.path.basename(src)} for APK staging "
                  f"(stripped {os.path.getsize(src) / 1e6:.1f}MB -> {os.path.getsize(dst) / 1e6:.1f}MB; "
                  f"unstripped kept at {os.path.relpath(src, NATIVE_ROOT)})")
        staged_names = {name for name in os.listdir(jni_stage)
                        if os.path.isfile(os.path.join(jni_stage, name))}
        expected_names = {"libmp6game.so", "libmain.so"}
        if staged_names != expected_names:
            print(f"[FATAL] native staging manifest mismatch: expected {sorted(expected_names)}, "
                  f"found {sorted(staged_names)}")
            _remove_private_tree(jni_stage, jni_dir)
            return 1
        probe = subprocess.run([llvm_nm, "-D", "--defined-only", "-j",
                                os.path.join(jni_stage, "libmp6game.so")],
                               capture_output=True, text=True)
        symbols = set(probe.stdout.splitlines())
        try:
            if probe.returncode != 0:
                raise RuntimeError(f"Cannot read Android game exports: {probe.stderr}")
            check_android_game_exports(symbols, player_release)
        except RuntimeError as exc:
            print(f"[FATAL] {exc}")
            _remove_private_tree(jni_stage, jni_dir)
            return 1
        print(f"  Verified {len(symbols)} Android game exports after stripping")
        try:
            _install_staged_tree(jni_stage, jni_dir)
        except OSError as exc:
            print(f"[FATAL] failed to install APK native libraries transactionally: {exc}")
            if os.path.exists(jni_stage):
                _remove_private_tree(jni_stage, jni_dir)
            return 1
        print(f"  staged exact native manifest -> {os.path.relpath(jni_dir, NATIVE_ROOT)}")

        staged = {name: os.path.join(jni_dir, name) for name in sorted(expected_names)}
        manifest_path, _manifest = _write_android_native_manifest(
            configuration, optimization, configuration_flags, True, compile_profile, link_cmd,
            {"libmain.so": shell_profile},
            {"libmp6game.so": so_path, "libmain.so": shell_path}, staged,
        )
        print(f"  recorded authenticated {configuration}/{optimization} native build -> "
              f"{os.path.relpath(manifest_path, NATIVE_ROOT)}")

        print(f"\nBuilt {so_path}")
        print(f"Built {shell_path}")
        print("APK: cd packaging/android && gradlew assembleDebug (or tools/apk_package.py "
              "for the gradle-free path)")
        return 0

    # ---- build mp6launcher (single-TU exe, plain C, no game headers) -------
    launcher_src = os.path.join(NATIVE_ROOT, "src", "android", "mp6launcher.c")
    launcher_path = os.path.join(ANDROID_BUILD_DIR, "mp6launcher")
    launcher_cmd = [clang, "-target", ANDROID_TRIPLE] + configuration_flags + source_flags + [
                    "-g", "-Wall", "-Wextra",
                    "-I", SHIM_INCLUDE,  # include/mp6_path.h -- see libmain.so above
                    "-fPIE", "-pie", launcher_src, "-o", launcher_path,
                    "-ldl", "-Wl,-z,max-page-size=16384"]
    try:
        launcher_profile = _verified_android_helper_profile(
            "mp6launcher", launcher_cmd, optimization, configuration_flags[1:]
        )
    except RuntimeError as exc:
        print(f"[FATAL] {exc}")
        return 1
    print("Building mp6launcher...")
    proc = subprocess.run(launcher_cmd, capture_output=True, text=True)
    print(proc.stdout)
    print(proc.stderr)
    if proc.returncode != 0:
        print("LAUNCHER BUILD FAILED")
        return 1

    manifest_path, _manifest = _write_android_native_manifest(
        configuration, optimization, configuration_flags, False, compile_profile, link_cmd,
        {"mp6launcher": launcher_profile},
        {"libmp6game.so": so_path, "mp6launcher": launcher_path},
    )
    print(f"Recorded authenticated {configuration}/{optimization} native build -> "
          f"{os.path.relpath(manifest_path, NATIVE_ROOT)}")

    print(f"\nBuilt {so_path}")
    print(f"Built {launcher_path}")
    print("\nOn-device smoke:")
    print(f"  adb push {launcher_path} {so_path} {ANDROID_DEVICE_BASE}/")
    print(f"  adb push <disc>/sys/fst.bin {ANDROID_DEVICE_BASE}/GP6E01/sys/")
    print(f"  adb push <disc>/files/sound {ANDROID_DEVICE_BASE}/GP6E01/files/sound")
    print(f"  adb shell chmod 755 {ANDROID_DEVICE_BASE}/mp6launcher")
    print(f"  adb shell {ANDROID_DEVICE_BASE}/mp6launcher 600")
    return 0


def main():
    global _VERIFIED_ZIG_TREE_IDENTITY
    host_cpus.apply_cpu_exclusion()
    ap = argparse.ArgumentParser()
    ap.add_argument("--clean", action="store_true")
    ap.add_argument("--link-only", action="store_true")
    ap.add_argument("--portable", action="store_true",
                    help="Build a Windows release player that uses the launcher's content "
                         "folder instead of a disc path from the build machine.")
    ap.add_argument("--output-dir",
                    help="Stage the Windows executable and its runtime files in this directory.")
    ap.add_argument(
        "--configuration", choices=sorted(ANDROID_OPTIMIZATION), default="debug",
        help="Native compile mode: debug=-O0 (default), "
             "release=-O2/-fno-strict-aliasing. "
             "Windows release uses build/obj-release, build/release and "
             "the Port-local build/aurora-release backend.",
    )
    ap.add_argument(
        "--allow-dirty-decomp", action="store_true",
        help="Explicit development-only override for a decomp checkout that differs from the "
             "documented pin. Default builds fail closed for reproducibility.",
    )
    ap.add_argument("-j", type=int, default=host_cpus.allowed_cpu_count())
    # the design's own target-row table.
    # Default = today's Windows behavior, byte-for-byte (the whole Windows
    # flow below is untouched; the android row branches out immediately).
    ap.add_argument("--target", choices=["win-x86_64", "aarch64-android"],
                     default="win-x86_64",
                     help="Build target row (the design's own target-row table). Default: the Windows "
                          "build exactly as before. aarch64-android: NDK-clang headless "
                          "build/android/{libmp6game.so,mp6launcher} (implies "
                          "--headless semantics, aurora/SDL excluded).")
    # A BUILD-time (not run-time) choice, deliberately -- see
    # src/main_native.c's own header comment for why a run-time flag
    # alone (linking Aurora unconditionally, just skipping
    # aurora_initialize()) is not an option: Aurora's GX layer is a
    # software FIFO only ever drained by aurora_end_frame(), and every
    # other GX call the game makes would still link straight to Aurora's
    # real, strong symbols regardless of a run-time flag -- an unbounded-
    # accumulation risk over a long CI run with nothing ever draining it.
    ap.add_argument("--headless", action="store_true",
                     help="Build the null-platform-only executable (no Aurora "
                          "anywhere in the link) as build/mp6native_headless.exe, for CI-style "
                          "runs with no display. Default (no flag): links Aurora in for a real "
                          "window, as build/mp6native.exe.")
    # android-row-only. The default
    # android row stays byte-for-byte the headless build (so its
    # committed-log byte-compare re-runs keep working unchanged).
    ap.add_argument("--windowed", action="store_true",
                     help="With --target aarch64-android only: build the aurora/SDL3/Dawn "
                          "graphics libmp6game.so + the libmain.so APK bootstrap shell into "
                          "build/android/aurora/, and stage jniLibs for packaging/android. "
                          "Requires the Android Aurora tree (tools/build_android_aurora.py, "
                          "see docs/BUILDING.md). Ignored on the Windows rows.")
    ap.add_argument("--coro-fibers", action="store_true",
                     help="A/B lever: build the Win32 FIBER "
                          "coroutine backend (src/host/host_win32.c) instead of the DEFAULT "
                          "arena-backed minicoro backend (src/host/coro_arena.c). Fibers "
                          "self-allocate an OS stack not guaranteed below 4GB; the minicoro backend "
                          "puts every HuPrc process stack in the low-4GB arena. Emits a separate "
                          "'_corofib'-suffixed exe/objects so both backends can be A/B'd side by side.")
    args = ap.parse_args()
    if args.portable and (args.target != "win-x86_64" or args.headless or args.configuration != "release"):
        ap.error("--portable requires a windowed Windows --configuration release build")
    if args.output_dir and args.target != "win-x86_64":
        ap.error("--output-dir is only available for Windows builds")

    if NATIVE_ROOT not in sys.path:
        sys.path.insert(0, NATIVE_ROOT)
    from setup.lib import step_decomp, step_toolchain
    try:
        step_decomp.validate_decomp_checkout(
            DECOMP,
            step_decomp.read_pinned_commit(),
            allow_dirty=(args.allow_dirty_decomp
                         or os.environ.get("MP6_ALLOW_DIRTY_DECOMP") == "1"),
        )
    except step_decomp.common.SetupError as exc:
        print(f"[FATAL] unsupported decomp build inputs: {exc.message}")
        if exc.hint:
            print(f"        {exc.hint}")
        return 1

    if args.target == "aarch64-android":
        return build_android(args)  # self-contained; never touches the flow below

    configure_windows(args.configuration, portable=args.portable)

    try:
        _VERIFIED_ZIG_TREE_IDENTITY = step_toolchain.verified_required_zig_tree()
    except step_toolchain.common.SetupError as exc:
        print(f"[FATAL] Zig toolchain integrity check failed: {exc.message}")
        print("        run `python setup/setup.py` to restore the pinned complete toolchain")
        return 1

    # Canonical single-workspace checkout: plain exe names.
    coro_exe_suffix = "_corofib" if args.coro_fibers else ""
    output_dir = BUILD_DIR
    if args.configuration == "release":
        output_dir = os.path.join(BUILD_DIR, "release-headless" if args.headless else "release")
    if args.output_dir:
        output_dir = os.path.abspath(args.output_dir)
    out_exe = os.path.join(
        output_dir,
        (f"mp6native_headless{coro_exe_suffix}.exe" if args.headless
         else f"mp6native{coro_exe_suffix}.exe"))

    if args.clean:
        # The local release backend and disc cache are prepared independently;
        # deleting build/ here would destroy the inputs this profile needs.
        shutil.rmtree(OBJ_DIR if args.configuration == "release" else BUILD_DIR,
                      ignore_errors=True)
    os.makedirs(OBJ_DIR, exist_ok=True)
    os.makedirs(os.path.dirname(out_exe), exist_ok=True)

    patch_headers()
    patch_msl_override()
    patch_abi_struct_headers()
    apply_patches.apply_all(decomp_root=DECOMP)  # build/patched-src/* for the be16/be32 fixes

    # the windowed build now links nod (the
    # launcher's disc-image import backend). Fail fast with the recipe
    # rather than dying later on a missing include/import-lib.
    if not args.headless:
        nod_ok, nod_problem = fetch_nod.check_host_install("Windows", "x86_64")
        if not nod_ok:
            print(f"[FATAL] pinned nod toolchain is missing/stale ({nod_problem}) -- "
                  "run `python tools/fetch_nod.py --host`")
            return 1
        try:
            windows_links = _resolve_aurora_link_items()
            _require_aurora_artifact_stamp("windows", windows_links)
            if args.portable:
                windows_links = windows_portable_link_items(windows_links)
        except RuntimeError as exc:
            print(f"[FATAL] Aurora artifact provenance failed: {exc}")
            return 1

    units = collect_units(args.headless, args.coro_fibers)
    _reset_fingerprint_caches()
    print(f"Mode: {'--headless (null platform only)' if args.headless else 'aurora (default)'}"
          f"{' [coro=fibers]' if args.coro_fibers else ' [coro=arena/minicoro]'}")
    print(f"Total translation units: {len(units)}")

    objs = []
    if not compile_units(units, args, objs):
        return 1

    # ------------------------------------------------------------------
    # Savestate link stamp (review finding, savestate-x1). The old guard was
    # savestate.c's own __DATE__/__TIME__, which needs_rebuild() only refreshes
    # when savestate.c ITSELF recompiles -- so any edit to another .c relinked
    # a new exe carrying the old stamp, and the "same exact binary" check that
    # savestates depend on silently passed on a stale state whose coroutine
    # return addresses pointed into moved code. The stamp must be a function of
    # the LINKED IMAGE, so compute it here as a hash over every link input:
    # all objects, plus (windowed) the aurora archives and import libs. A
    # no-op rebuild reproduces the same hash, keeping old states valid -- the
    # per-TU __DATE__ approach would have invalidated them for nothing.
    # The stamp TU is rewritten/recompiled only when the hash changes.
    stamp_hash = hashlib.sha1()
    stamp_inputs = sorted(objs)
    if not args.headless:
        stamp_inputs = stamp_inputs + sorted(
            [it for it in windows_links if os.path.isfile(it)]
            + [NOD_WIN_LIB]
        )
    else:
        stamp_inputs = stamp_inputs + [MP6_ZLIB_LIB_ITEM]
    for it in stamp_inputs:
        try:
            with open(it, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    stamp_hash.update(chunk)
        except OSError:
            stamp_hash.update(it.encode())  # missing input: still deterministic
    stamp_hex = stamp_hash.hexdigest()  # 40 chars, fits buildStamp[48]
    stamp_src = os.path.join(BUILD_DIR, f"mp6_link_stamp{mode_suffix_for_stamp(args)}.c")
    stamp_obj = os.path.join(OBJ_DIR, f"mp6_link_stamp{mode_suffix_for_stamp(args)}.o")
    stamp_body = (
        "/* AUTOGENERATED by tools/build.py -- the savestate link stamp.\n"
        " * sha1 over every link input; see build.py's stamp comment. */\n"
        f"const char mp6_link_stamp[] = \"{stamp_hex}\";\n")
    old_body = ""
    if os.path.exists(stamp_src):
        with open(stamp_src, "r", encoding="utf-8") as f:
            old_body = f.read()
    if old_body != stamp_body or not os.path.exists(stamp_obj):
        with open(stamp_src, "w", encoding="utf-8") as f:
            f.write(stamp_body)
        proc = subprocess.run([ZIG, "cc", "-target", TARGET, "-c", stamp_src, "-o", stamp_obj],
                              capture_output=True, text=True)
        if proc.returncode != 0:
            print("[BUILD] FATAL: link-stamp TU failed to compile:\n" + proc.stderr)
            return 1
    objs = objs + [stamp_obj]

    if not args.headless:
        verify_aurora_carveout()  # the archives must carry the carve-out sections

    if args.headless:
        # The null-platform link recipe -- no AURORA anywhere -- plus real
        # zlib (see MP6_ZLIB_LIB_ITEM's own comment above).
        link_lang = "c++" if any(unit[3] == "rel_cpp" for unit in units) else "cc"
        link_cmd = [ZIG, link_lang, "-target", TARGET] + objs + [
            "-o", out_exe,
            f"-Wl,--image-base={IMAGE_BASE}",
            "-Wl,--no-dynamicbase",
            "-lkernel32",
            "-ldbghelp", "-lpsapi",  # the crash/RSS dbghelp+psapi consumers -- src/host/host_win32.c
            MP6_ZLIB_LIB_ITEM.replace("\\", "/"),
        ]
    else:
        # `zig c++` (not `zig cc`): Aurora's static libs are compiled C++
        # (STL, exceptions) and need libc++/libc++abi/libunwind auto-linked,
        # which only the C++ driver adds automatically -- linking Aurora
        # this way keeps it sharing one C++ ABI/CRT with the rest of the port.
        link_cmd = [ZIG, "c++", "-target", TARGET] + objs + [
            "-o", out_exe,
            f"-Wl,--image-base={IMAGE_BASE}",
            "-Wl,--no-dynamicbase",
        ] + windows_links + [
            # nod import lib (disc-image import). An MSVC import lib is
            # ABI-neutral to consume -- the same class of prebuilt as
            # SDL3.lib/webgpu_dawn.lib already on this line; nod.dll rides
            # AURORA_RUNTIME_DLLS next to the exe.
            NOD_WIN_LIB.replace("\\", "/"),
            # App icon (Explorer/taskbar/window); zig compiles the .rc itself.
            os.path.join(NATIVE_ROOT, "packaging", "windows", "mp6.rc").replace("\\", "/"),
        ]

    print("\nLinking...")
    link_cmd += windows_subsystem_flags(args.headless)
    proc = run_link_command(link_cmd, os.path.join(OBJ_DIR, "game-link.rsp"), driver_args=2)
    print(proc.stdout)
    print(proc.stderr)
    if proc.returncode != 0:
        print("LINK FAILED")
        return 1

    if not args.headless:
        print("\nCopying Aurora runtime DLLs next to the exe...")
        try:
            copy_aurora_runtime_dlls(os.path.dirname(out_exe))
            if args.target == "win-x86_64":
                stage_upscalers(os.path.dirname(out_exe))
                stage_raytracing_helper(os.path.dirname(out_exe))
        except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
            print(f"[FATAL] runtime deployment failed: {exc}")
            return 1
        # Stage the ripped launcher resources
        # (res/rml stylesheets + res/fonts) next to the exe. The launcher
        # resolves res/ under the CWD first (the documented run-from-repo-
        # root workflow reads the repo's own res/ directly), exe-relative
        # second (double-click runs) -- see launcher_core.cpp's
        # mp6_resource_base(). Launcher mode only ever READS these;
        # automation runs never touch them.
        res_src = os.path.join(NATIVE_ROOT, "res")
        res_dst = os.path.join(os.path.dirname(out_exe), "res")
        try:
            _sync_tree_exact(res_src, res_dst)
        except (OSError, RuntimeError) as exc:
            print(f"[FATAL] launcher resource deployment failed: {exc}")
            return 1
        print(f"  staged exact launcher resource tree -> {res_dst}")
    else:
        # --headless links real zlib too (MP6_ZLIB_LIB_ITEM above) -- needs
        # its DLL alongside the exe same as any other dynamically-linked
        # import library, headless or not.
        dst_dir = os.path.dirname(out_exe)
        dst = os.path.join(dst_dir, os.path.basename(MP6_ZLIB_DLL))
        try:
            if _copy_required_file(MP6_ZLIB_DLL, dst, "headless zlib runtime DLL"):
                print(f"  copied {os.path.basename(MP6_ZLIB_DLL)}")
        except (OSError, RuntimeError) as exc:
            print(f"[FATAL] runtime deployment failed: {exc}")
            return 1

    print(f"\nBuilt {out_exe}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
