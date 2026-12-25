# Browser / PWA build

A WebAssembly build of the windowed game that runs in a browser with
WebGPU and installs as a home-screen app (PWA), including on iPhone
(iOS 26 Safari). Choose your own Mario Party 6 (USA) disc as an ISO, GCM,
RVZ or ZIP. Import runs locally on your device. Once the app finishes
caching the engine and storing the disc, you can play offline.

## Build

Needs the Emscripten SDK (tested with 6.0.12) at `../toolchain/emsdk`
(or `EMSDK`), plus the same decomp/disc inputs as the Windows build.
The graphical build uses Rust and Cargo for the standalone RVZ reader.
Install its target once with `rustup target add wasm32-unknown-emscripten`. The
build verifies the same pinned nod source and crates as the native reader
and caches the compiled module in `build/wasm/reader/`.

```
python tools/build_wasm.py --configure-aurora   # first build and after vendored Aurora updates
python tools/build_wasm.py                       # game -> build/wasm/web/
python tools/build_wasm.py --headless            # node build, no graphics
node build/wasm/headless/mp6native_headless.js 600
```

`--configure-aurora` configures the vendored `third_party/aurora/` source
(the same one PC and Android use) and builds it with emcmake into
`build/wasm/aurora-build`, taking dependency sources from the existing
Windows RmlUi tree (no downloads apart from the Emscripten SDL3 and
emdawnwebgpu ports).

If a previous build has profiling enabled, rerun with `--configure-aurora`
to rebuild the WebAssembly archives for the player.

## Run

Serve `build/wasm/web/` with any static web server over HTTPS (WebGPU and
the offline service worker need a secure origin; `http://localhost` also
counts). For example, on the same machine:

```
python -m http.server 8642 --directory build/wasm/web
```

then open `http://localhost:8642/`. To play on a phone, put the folder on
any HTTPS host. For a self-hosted release, extract the entire web ZIP and
serve its contents together. On iPhone, add the page to the Home Screen
from Safari's Share menu and select the disc in the installed app.

## Importing a disc

Use an ISO, GCM, RVZ or a ZIP containing exactly one of those files.
ZIP supports Store and Deflate without a password. If the browser lacks
private storage or space to unpack an archive, extract it on your device
and choose the ISO directly. A session-only import asks again next time.

The app still reads discs stored by previous versions. Use
`?replace` to choose a new file. The previous disc stays selected until
the replacement passes validation. `?forget` offers a separate confirmation
to remove the local disc. Both operations leave the memory card alone.

The import worker reads bounded chunks, verifies ZIP size and CRC, and
decodes RVZ once. To save space it skips the largest unused gap after
the file table and adjusts file slices on open. If the browser cannot write
private files, the importer stores chunks in a dedicated IndexedDB database,
separate from game saves. Only the known older
browser export with a matching file table and a completely blank
executable area uses generated lighting maps and system text. Regular
images supply their own graphics.

To package a built engine, run
`python tools/package_pwa.py build/wasm/web starlit-web.zip`.
To run the disc and packager tests with Node.js 24, use

```
node --test packaging/pwa/test/disc.mjs
node packaging/web/test/run.js
```

## Saves and updates

The browser keeps memory cards and settings in IndexedDB. After loading
them, the app checks for changes every five seconds and requests a write
when you switch away. An in-app update waits for the last write before
restarting. If you enter a party while the automatic update is waiting,
the restart moves to the next menu.

If a write fails, keep the game open and check free space. The warning
clears after the next successful write. If the app cannot read its saves
at launch, it leaves stored files untouched and warns that the session
will not be saved. Reopen the app to retry before starting a new party.
Closing the browser forcibly can interrupt a write in progress.


## How it works

- **Memory model.** wasm32 pointers are 32 bits, so the port's
  u32/pointer round trips hold by construction. `src/host/host_emscripten.c`
  is the host backend. Static data is placed at 16 MB (`GLOBAL_BASE`) so
  pointers never look like packed message ids, and the GameCube
  high-bit heap check is skipped on wasm (`memory.c` patch).
- **Coroutines and the main loop.** minicoro's Emscripten fiber backend
  on ASYNCIFY. The same mechanism lets the blocking game loop yield to
  the browser: each Aurora frame waits for `requestAnimationFrame`, and
  GPU waits sleep through `emscripten_sleep`.
- **Graphics.** Aurora runs on emdawnwebgpu (Dawn's webgpu_cpp.h over the
  browser's WebGPU) with SDL3's Emscripten port; the render worker and
  pipeline-cache threads run inline. The changes are `__EMSCRIPTEN__` paths in `third_party/aurora/`.
- **Game content.** `mp6_fopen_utf8` routes read-only disc opens to
  `src/web/web_content.c`, an `fopencookie` stream whose reads await the
  page's provider (`packaging/pwa/content.js`), which reads the stored disc
  image (`Blob`s from the picked file or OPFS) via `mp6ContentSource`.
- **Prototype mismatches.** The decomp disagrees with itself about ~60
  prototypes (void vs int returns, s16 vs int, unprototyped shims).
  Native ABIs absorb this; wasm traps. The build therefore avoids LTO,
  emulates function-pointer casts, and rewrites wasm-ld's trapping
  "signature_mismatch" stubs into adapters after the link
  (`tools/wasm_sigfix.py`, run through the `tools/wasm_ld_wrap.c` wrapper).

## Known gaps

- Removing the home-screen app on iOS deletes its storage: saves and the
  stored disc image have to be set up again.
- Performance depends heavily on the device; ASYNCIFY and emulated pointer
  casts both cost speed.
