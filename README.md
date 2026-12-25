# Starlit Party

A native Windows, Android and browser (iPhone) port of Mario Party 6, built on
recovered game code, Aurora, SDL3 and Dawn/WebGPU. No emulator is involved.
Starlit Party is an unofficial fan project, not affiliated with or endorsed by
Nintendo or Hudson Soft.

All six Party Mode boards, Solo Mode, Mini-Game Mode, Mic Mode, the Option
menu, and the opening, ending and credits run natively, with
widescreen support. All 82 numbered minigames in the US game's minigame table
have native modules, including Dark ’n Crispy and Seer Terror. The
[decomp pin](docs/DECOMP_DEPENDENCY.md) identifies the upstream source revision.
See [what’s new in v0.6.0](docs/releases/0.6.0.md).

## Build and play

You need your own Mario Party 6 (USA) disc image or extracted disc folder.
[Download the latest release](https://github.com/iirg4x/mp6-native-port/releases/latest)
or [play in a WebGPU browser](https://iirg4x.github.io/mp6-native-port/play/).
If you’re updating from v0.5.0, make an in-game save and link your disc again
if the launcher asks. Keep your existing saves and settings in place.

For a configured Windows checkout, use the optimized gameplay build:

```powershell
python tools/build_windows_release.py
python tools/build.py --configuration release
build\release\mp6native.exe
```

VSync off + Unlocked FPS uncaps rendering while keeping game logic at 60 Hz.
Press **F10** for settings, **F5** to quick-save and **F8** to quick-load.
Save states require the same linked build; memory-card GCIs are durable saves.

Android includes a full GameCube touch controller. Tap the gear and choose
**Controls** to resize, fade, hide or move controls. See [Touch controls](docs/SETTINGS.md#android-touch-controller).
For a single FPS number, enable **Picture > Motion > Show FPS Counter**.
It starts off on a fresh install.

First-time setup: `setup.bat --disc "path\to\Mario Party 6 (USA).iso"`.
See [Building](docs/BUILDING.md) for prerequisites, Port-local asset overrides,
Debug/headless builds and Android. Setup can provision dependencies; ordinary
builds consume the pinned decomp checkout read-only. Read
[Setup](docs/SETUP_TOOL.md) before running it in a shared workspace.

## Repository map

| Directory | Purpose |
| --- | --- |
| `src/` | Native runtime, graphics/UI, audio, host OS and board support |
| `include/` | Port APIs and game compatibility headers |
| `compat/` | Active dependency adaptations, not historical patch proposals |
| `packaging/` | Android app and browser-based local disc packager |
| `res/` | Launcher stylesheets and licensed fonts |
| `tools/`, `setup/` | Build, validation, release and setup commands |
| `tests/` | Runtime and repository-contract regressions |
| `docs/` | Current instructions and subsystem references |
| `build/` | Ignored binaries, generated files, local assets and diagnostics |

Start with [Code map](docs/CODE_MAP.md), [Architecture](docs/ARCHITECTURE.md),
[Testing](docs/TESTING.md), or [Settings](docs/SETTINGS.md).
Git history holds retired scaffolding; it does not belong beside active source.

The [browser packager](packaging/web/) combines engine binaries with files read
locally from your disc. Android can import content on-device. Do not redistribute
extracted game files or the resulting content folder. See [Releasing](docs/RELEASING.md).

## Legal

The player reads models, graphics, movies and audio from the player’s own
disc. Windows and Android imports keep a small local file with the additional
graphics the game needs at startup. The browser reads those ranges directly
from the disc image. Keep copied game content private.

The source tree uses a [pinned decompilation dependency](docs/DECOMP_DEPENDENCY.md).
Its source remains in the separate checkout. The player links the recovered
game logic as native code or WebAssembly.

The pre-boot launcher UI (`src/gx/ui/`, `res/rml/`) is adapted from the
unlicensed `mariopartyrd/partyboard` project; see
[docs/PARTYBOARD_PROVENANCE.md](docs/PARTYBOARD_PROVENANCE.md) for the full
provenance ledger, including exactly which files were copied, from which
commit, and their licensing status. On 2026-09-12, the maintainer confirmed
permission to redistribute the adapted launcher UI with this port. This
confirmation does not constitute a public upstream license; the original
credits and provenance notice are retained.

## Credits

This port stands on the work of a lot of other people:

- The GC/Wii decompilation community, whose tools and conventions this
  project's [decompilation dependency](docs/DECOMP_DEPENDENCY.md) builds on.
- The [Aurora](https://github.com/encounter/aurora) developers (encounter),
  for the GameCube GX/VI/PAD/CARD-over-modern-GPU backend this port renders
  and reads input through.
- The Dusk developers.
- Mario Party R&D and the contributors to
  [mariopartyrd/partyboard](https://github.com/mariopartyrd/partyboard), the
  Mario Party 4 PC port this port's launcher/settings UI was adapted from --
  see [docs/PARTYBOARD_PROVENANCE.md](docs/PARTYBOARD_PROVENANCE.md) for the
  full ledger, including the original per-file credit lines.
- justcamtro, for the launcher's UI visual design.
- The open fonts bundled under `res/fonts/`: **Titan One**, **Bree Serif**
  and **Inter** (SIL Open Font License), and **Material Symbols**
  (Apache-2.0). Titan One and Bree Serif draw the storybook menus; Inter is
  the body font, replacing a commercial face the upstream UI used. See
  [res/fonts/LICENSES.txt](res/fonts/LICENSES.txt).
- The upscalers: **NVIDIA DLSS** (NVIDIA RTX SDK licence), **Intel XeSS**
  (Intel Simplified Software License) and **AMD FidelityFX Super Resolution**
  (MIT). Their runtime DLLs ship with the Windows build together with their
  licence texts in `licenses/upscalers/`; FSR 1's two passes are ported to
  WGSL in Aurora. NVIDIA, DLSS, Intel, XeSS, AMD and FidelityFX are
  trademarks of their owners. Building them: `tools/fetch_upscaler_sdks.py`.
- This port's direct dependencies: [RmlUi](https://github.com/mikke89/RmlUi)
  (mikke89), [nod](https://github.com/encounter/nod) (encounter), SDL3, and
  Dawn/WebGPU.
