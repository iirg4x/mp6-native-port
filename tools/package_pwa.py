"""Stage the offline web app around an existing, unmodified game engine."""
import base64
import hashlib
import json
from pathlib import Path
import shutil
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[1]
PACKAGING = ROOT / "packaging"
PWA = PACKAGING / "pwa"
ENGINE = ("mp6native.js", "mp6native.wasm", "mp6native.data")
ICONS = ("icon-180.png", "icon-192.png", "icon-512.png", "icon-maskable-512.png")
IMPORTER = ("archive.js", "blocks.js", "decode.js", "image.js", "import-worker.js", "layout.js", "legacy.js", "storage.js")
SHARED = ("byte-source.js", "crc32.js", "disc-visuals.js", "fst.js")


def stage(tree, decoder):
    """Write an explicit asset list, shared by the ZIP and offline cache."""
    tree, decoder = Path(tree), Path(decoder)
    sources = {name: PWA / name for name in ("manifest.webmanifest", "sw.js")}
    sources.update({"icons/" + icon: PWA / "icons" / icon for icon in ICONS})
    sources["apple-touch-icon.png"] = PWA / "icons/icon-180.png"
    sources.update({"pwa/disc/" + name: PWA / "disc" / name for name in IMPORTER})
    sources.update({"pwa/disc/" + name: decoder / name for name in ("rvz.js", "rvz.wasm")})
    sources.update({"web/js/" + name: PACKAGING / "web/js" / name for name in SHARED})
    for name, source in sources.items():
        target = tree / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)

    # iOS Home Screen also probes the inline icon and /apple-touch-icon.png.
    page = (PWA / "index.html").read_text(encoding="utf-8")
    icon = base64.b64encode(sources["apple-touch-icon.png"].read_bytes()).decode("ascii")
    link = '<link rel="apple-touch-icon" sizes="180x180" href="icons/icon-180.png">'
    if page.count(link) != 1:
        raise RuntimeError("index.html: missing touch icon")
    page = page.replace(link, link.replace("icons/icon-180.png", "data:image/png;base64," + icon))
    (tree / "index.html").write_bytes(page.encode("utf-8"))

    files = sorted((*ENGINE, "index.html", *sources))
    hashes = {}
    digest = hashlib.sha256()
    for name in files:
        sha = hashlib.sha256((tree / name).read_bytes()).digest()
        digest.update(name.encode() + b"\0" + sha)
        if name != "sw.js":
            hashes[name] = sha.hex()
    version = {"v": digest.hexdigest()[:16],
               "bytes": sum((tree / name).stat().st_size for name in hashes),
               "files": hashes}
    (tree / "version.json").write_bytes(json.dumps(version, separators=(",", ":")).encode("ascii"))
    return sorted([*files, "version.json"])


def package(tree, decoder, destination):
    tree = Path(tree)
    names = stage(tree, decoder)
    with zipfile.ZipFile(destination, "x", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as archive:
        for name in names:
            archive.write(tree / name, name)
    return names


if __name__ == "__main__":
    import os
    import build_web_reader
    if len(sys.argv) != 3:
        raise SystemExit("Usage: python tools/package_pwa.py WEB_DIRECTORY OUTPUT.zip")
    sdk = Path(os.environ.get("EMSDK", ROOT.parent / "toolchain/emsdk"))
    package(sys.argv[1], build_web_reader.build(sdk / "upstream/emscripten"), sys.argv[2])
