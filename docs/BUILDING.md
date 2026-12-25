# Building

Everything is driven by `tools/build.py` (no CMake for the game itself;
the top-level `CMakeLists.txt` is a thin historical shim). The compiler
is the workspace's own zig toolchain (`port/toolchain/`) for Windows and
the Android NDK's clang for Android. Build from the pinned decomp checkout
(`build/deps/marioparty6`, see `DECOMP_DEPENDENCY.md`). Players import their
own USA disc. The compiler uses no disc-derived graphics headers.

For local runs, `MP6_DISC_ROOT` selects an extracted directory with `sys/`
and `files/`. Relative paths resolve from the repository root. For example,
in PowerShell

```powershell
$env:MP6_DISC_ROOT = "build/disc-cache/orig/GP6E01"
python tools/build.py --headless
```

The directory must contain the full extraction, including `sys/main.dol`
and `files/dll/bootDll.rel`. It takes precedence over automatic Windows
discovery. Portable builds and Android use player-side imports. Keep your
original disc and any irreplaceable files outside the build directory.

## Windows

For normal play, use the optimized profile. The historical default below is
an unoptimized debug build, including its graphics backend.

```
# Snapshot the verified patched Aurora setup and build it entirely inside Port.
python tools/build_windows_release.py -j 6
python tools/build.py --configuration release -j 6
build\release\mp6native.exe
```

Release uses `-O2 -fno-strict-aliasing` (no fast-math), retains PDB debug
information, and selects Immediate presentation when VSync is off and the
surface supports it. It has separate `build/obj-release` objects and
`build/aurora-release` artifacts, with a release-specific provenance stamp.
The optimized headless executable goes into `build/release-headless/` so its
Debug-setup zlib runtime cannot overwrite the windowed release's optimized DLL.
The decomp checkout and shared Aurora checkout are only read. The release
backend command requires an already verified Debug Aurora setup and reuses
its fetched source dependencies; it does not download or modify the disc.
The Port-local asset overrides above also apply to this profile. Release
`--clean` clears only `build/obj-release`, preserving the prepared backend,
disc cache, settings, and saves; the legacy Debug `--clean` still deletes
the entire `build/` tree.

Settings and memory-card saves may be copied to `build/release/` for portable
play. Save **states** cannot cross builds; retain the original executable
with its state instead of bypassing the compatibility check. With Unlocked
FPS enabled and VSync off, presentation is uncapped while gameplay remains
60 Hz. Transient render-queue pressure is retried against the same absolute
tick deadline, without changing game speed.

```
# windowed (the deliverable) -> build/mp6native.exe
python tools/build.py

# headless (no Aurora/SDL anywhere in the link) -> build/mp6native_headless.exe
python tools/build.py --headless

# run
build\mp6native.exe            # unlimited ticks, launcher menu
build\mp6native.exe 600        # 600-tick bounded run (automation mode)
build\mp6native_headless.exe 600
```

To keep builds off particular logical CPUs (for example a faulty core), set
`MP6_CPU_EXCLUDE` to their indices, e.g. `MP6_CPU_EXCLUDE=8,9`. `build.py`
and `build_windows_release.py` remove them from their own affinity mask, which
every compiler, linker and CMake child inherits, and the default `-j` follows
the remaining CPU count.

Useful flags: `--clean`, `-j N`, `--link-only`, `--coro-fibers` (A/B
lever: win32-fiber coroutine backend instead of the default arena-backed
minicoro; separate `_corofib`-suffixed outputs).

The build pipeline stages everything under `build/`: `patched-src/` (the
decomp sources with `compat/decomp/` applied — the decomp checkout is
read-only), `patched-include/` (shadow ABI headers: `GXTlutObj`,
`PADStatus`, the 3-arg `GXSetArray` pin), and `msl_override/` (below).
The link is fixed at image base `0x10000000` with ASLR off — several
subsystems depend on the image sitting below 4GB (see ARCHITECTURE.md),
and the crash handler symbolizes against the PDB emitted next to the
exe.

**MSL override machinery, in one paragraph:** the decomp's
`include/msl/` headers shadow the C standard library with MWCC-era
declarations that clang cannot use, but decomp sources include them by
the standard names (`stdio.h`, `math.h`, ...). `patch_msl_override()`
generates a `build/msl_override/` directory of same-named headers that
each `#include` the toolchain's REAL libc header by absolute path, and
puts that directory first on the include path — so decomp code gets the
host libc under the names it already uses, without touching the decomp
tree. (`humath.h` gets the same treatment for its `math.h` reference;
the generated files embed absolute toolchain paths, which is why each
target builds its own set.)

**SDK shims:** `src/null/shims_generated.c` (headless) and
`shims_generated_aurora.c` (windowed) hold one weak logging no-op per SDK
symbol nothing else defines. A new SDK call site that fails to link gets a
hand-written shim there, with the prototype copied from the decomp header;
calls that need real behaviour go in `src/null/shims_manual.c`.

## Aurora build trees (one-time per Aurora update)

The windowed build links Aurora archives built from the vendored source
in `third_party/aurora/` (upstream at the pinned commit with every port
change already in the files; see `third_party/aurora/MP6_PROVENANCE.md`).
There is no patch series to apply. Two trees:

- `build/aurora-debug/` — plain Aurora (gx/vi/pad/mtx/si/card + Dawn/SDL3).
- `build/aurora-debug-rmlui/` — the same, built with RmlUi enabled; the
  launcher links these archives. (abseil is fetched into each tree's
  `_deps/` by Aurora's own CMake; the four small dependency fixes in
  `compat/aurora/deps/` are applied there by `tools/aurora_deps.py`.)

The release backend (`tools/build_windows_release.py`), Android
(`tools/build_android_aurora.py`) and web (`tools/build_wasm.py`) configure
the same `third_party/aurora/` source into their own `build/` trees.

Both are ordinary CMake builds using the same zig toolchain; build the
specific target libraries build.py's link line names (it will tell you
what is missing). When invoking CMake from an MSYS2/Git-Bash shell, set
`MSYS2_ARG_CONV_EXCL="*"` so `-D...=path` arguments are not mangled by
path conversion.

## Android

```
# headless .so + on-device launcher -> build/android/
python tools/build.py --target aarch64-android

# Optimized player. Run the first command again after changing the renderer.
python tools/build_android_aurora.py
python tools/release_android.py
```

The release profile excludes developer tools from the native link. Gradle
uses the player activity, even if files from an earlier development build
remain on disk. The APK inspection step checks the native libraries, Java
bytecode, manifest and packaged UI assets. Sign the verified package with
the intended distribution key before installation.

For local profiling, configure the renderer with
`python tools/build_android_aurora.py --diagnostics` and select the debug
configuration for the native build and Gradle. A release build rejects this
renderer until it has been rebuilt in player mode.

Needs an NDK (path resolved via `packaging/android/local.properties` —
create it with `sdk.dir=...` if gradle can't find your SDK). Asset
staging on device: the headless smoke layout lives at
`/data/local/tmp/mp6/GP6E01/...` (build.py prints the exact `adb push`
recipe after an android build); the APK reads the same `GP6E01` tree
from the app's external files dir
(`/sdcard/Android/data/com.mp6.game/files/mp6/`), and for app-private
paths the `run-as` bridge copies staged files into place. The per-merge
android gate is `tools/gate_android.py` (see TESTING.md).

## Troubleshooting

- **`local.properties` missing / gradle can't find SDK** — create
  `packaging/android/local.properties` with `sdk.dir=C:\\...\\Android\\Sdk`.
- **CMake/configure mangles `-D` paths under MSYS2** — export
  `MSYS2_ARG_CONV_EXCL="*"` for the configure step.
- **"couldn't find the real <header>" warnings** — the MSL override
  generator couldn't locate the toolchain libc; check the zig/NDK
  installation the build is pointed at.
- **Disc tree not found at runtime** — the exe resolves the disc
  relative to its own location for this workspace's layout, then falls
  back to the build-time paths; the launcher can also set a content
  root explicitly. The boot log's `[DVD]` lines say which root won.
