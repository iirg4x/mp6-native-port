"""Build the PWA's local-only RVZ decoder, independently of the game.

Reuse the pinned nod source and Cargo archives from fetch_nod. The browser
uses no native filesystem, networking, threads or JS disc decoder service.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

import fetch_nod as nod

ROOT = Path(__file__).resolve().parents[1]
READER = ROOT / "packaging/pwa/reader"
TARGET = "wasm32-unknown-emscripten"
CACHE = ROOT / "build/wasm/reader"
OUTPUTS = ("rvz.js", "rvz.wasm")


def _hash(path):
    return nod._sha256_file(str(path))


def _prepare(directory, archive):
    lock = nod._source_cargo_lock(str(archive))
    records, _ = nod._verified_crate_archives(lock, allow_download=True)
    home = directory / "cargo"
    vendor = home / "vendor"
    vendor.mkdir(parents=True)
    for package, source, _ in records:
        nod._extract_verified_crate(package, source, str(vendor))
    (home / "config.toml").write_text(
        '[source.crates-io]\nreplace-with = "vendored"\n[source.vendored]\n'
        f'directory = {json.dumps(vendor.as_posix())}\n[net]\noffline = true\n',
        encoding="utf-8",
    )
    nod._safe_extract(str(archive), str(directory))
    source = directory / ("nod-" + nod.NOD_VERSION.lstrip("v"))
    # This worker only reads once, sequentially. The desktop preloader
    # retains 64 groups (128 MiB) even with threads disabled. Keep a
    # single group in this private build. The native sources are untouched.
    preloader = source / "nod/src/disc/preloader.rs"
    text = preloader.read_text(encoding="utf-8")
    setting = "lru_cache: LruCache::new(NonZeroUsize::new(64).unwrap()),"
    if text.count(setting) != 1:
        raise RuntimeError("Recheck the web reader's sector cache for the pinned nod revision")
    preloader.write_text(text.replace(setting, setting.replace("(64)", "(1)")), encoding="utf-8")
    manifest = source / "Cargo.toml"
    contents = manifest.read_text(encoding="utf-8")
    members = 'members = ["nod", "nod-ffi", "nodtool"]'
    if contents.count(members) != 1:
        raise RuntimeError("Unexpected nod workspace layout")
    manifest.write_text(contents.replace(members, members[:-1] + ', "web-disc"]'), encoding="utf-8")
    crate = source / "web-disc"
    crate.mkdir()
    for name in ("Cargo.toml", "rvz.rs"):
        shutil.copyfile(READER / name, crate / name)
    return home, crate / "Cargo.toml"


def _environment(work, home, emscripten, jobs):
    env = dict(os.environ)
    env.pop("RUSTFLAGS", None)
    env.pop("EM_LLVM_ROOT", None)  # The game linker wrapper is not used for this module.
    for tool, var in [("emcc", "CC"), ("emar", "AR"), ("emranlib", "RANLIB")]:
        path = shutil.which(tool, path=str(emscripten))
        if not path:
            raise RuntimeError(f"{tool} not found in {emscripten}")
        env[var + "_wasm32_unknown_emscripten"] = path
    env.update(
        PATH=str(emscripten) + os.pathsep + env.get("PATH", ""),
        CARGO_HOME=str(home), CARGO_TARGET_DIR=str(work / "target"),
        CARGO_INCREMENTAL="0", CARGO_BUILD_JOBS=str(jobs), CARGO_PROFILE_RELEASE_PANIC="abort",
        CARGO_PROFILE_RELEASE_OPT_LEVEL="s", CARGO_PROFILE_RELEASE_DEBUG="false",
        CARGO_PROFILE_RELEASE_STRIP="debuginfo", SOURCE_DATE_EPOCH="0",
        CARGO_ENCODED_RUSTFLAGS="--remap-path-prefix=" + str(work) + "=/disc-reader",
        CFLAGS_wasm32_unknown_emscripten=(
            f'-ffile-prefix-map="{work.as_posix()}=/disc-reader" -fno-exceptions -Os'
        ),
        EMCC_CORES=str(jobs), BINARYEN_CORES=str(jobs),
    )
    return env


def build(emscripten, jobs=2):
    """Return the directory containing only the verified decoder pair and its build stamp."""
    emscripten = Path(emscripten)
    emcc = [sys.executable, str(emscripten / "emcc.py")]
    CACHE.mkdir(parents=True, exist_ok=True)
    fingerprint = hashlib.sha256(nod.SOURCE_SHA256.encode())
    for path in (Path(__file__), Path(nod.__file__), READER / "Cargo.toml",
                 READER / "rvz.rs", READER / "input.c", emscripten / "emscripten-version.txt"):
        fingerprint.update(bytes.fromhex(_hash(path)))
    fingerprint.update(subprocess.check_output(["rustc", "--version"]))
    stamp = CACHE / "build.json"
    key = fingerprint.hexdigest()
    if stamp.is_file():
        data = json.loads(stamp.read_text(encoding="utf-8"))
        if data.get("key") == key and all((CACHE / n).is_file() and
                                         data.get(n) == _hash(CACHE / n) for n in OUTPUTS):
            return CACHE
    target_dir = subprocess.check_output(
        ["rustc", "--print", "target-libdir", "--target", TARGET], text=True).strip()
    if not list(Path(target_dir).glob("libstd-*.rlib")):
        raise RuntimeError(f"Install the Rust target with rustup target add {TARGET}")
    archive = Path(nod.NOD_DIR) / "_dl" / f"nod-src-{nod.NOD_VERSION}.tar.gz"
    nod._download(nod.SOURCE_URL, str(archive), nod.SOURCE_SHA256)
    with tempfile.TemporaryDirectory(prefix="compile-", dir=CACHE) as name:
        work = Path(name)
        home, manifest = _prepare(work, archive)
        env = _environment(work, home, emscripten, max(1, int(jobs)))
        subprocess.run(["cargo", "build", "--offline", "--release", "--lib", "--target", TARGET,
                        "--manifest-path", str(manifest)], cwd=home, env=env, check=True)
        library = work / "target" / TARGET / "release/libstarlit_disc.a"
        subprocess.run(emcc + [
            str(READER / "input.c"), str(library), "-Os", "-flto",
            "-sMODULARIZE=1", "-sEXPORT_ES6=1", "-sENVIRONMENT=worker",
            "-sEXPORTED_FUNCTIONS=_rvz_open,_rvz_next,_rvz_close,_malloc,_free",
            "-sEXPORTED_RUNTIME_METHODS=HEAPU8", "-sSTACK_SIZE=2097152",
            "-sINITIAL_MEMORY=16777216", "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=134217728",
            "-sFILESYSTEM=0", "-sASSERTIONS=0", "-sMALLOC=emmalloc",
            "-sERROR_ON_UNDEFINED_SYMBOLS=1", "-sNO_EXIT_RUNTIME=1", "-Wl,--strip-all",
            "-o", str(work / "rvz.js"),
        ], cwd=home, env=env, check=True)
        for n in OUTPUTS:
            os.replace(work / n, CACHE / n)
    stamp.write_text(json.dumps({"key": key, **{n: _hash(CACHE / n) for n in OUTPUTS}}),
                     encoding="utf-8")
    return CACHE


if __name__ == "__main__":
    sdk = Path(os.environ.get("EMSDK", ROOT.parent / "toolchain/emsdk"))
    print(build(sdk / "upstream/emscripten"))
