# Code map

The active build entry point is [tools/build.py](../tools/build.py). Its source
lists define the recovered game, board and overlay files compiled into the port.

| Working on | Start here |
| --- | --- |
| Settings, config, launcher | [Settings workflow](SETTINGS.md#maintaining-the-settings-menu), `src/gx/ui/settings.cpp`, `settings_window.cpp`, `launcher_core.cpp` |
| Book motion and input | `src/gx/ui/storybook_motion.hpp`, `storybook_controls.hpp`, `storybook_view.hpp`, [menu tests](TESTING.md#settings-menu) |
| FPS, display, input | `src/gx/aurora_bridge.c`, `frame_interp.c` |
| Audio / voice limits | `src/audio/msm_bridge.c` (mixer, API), `msm_bank.c`, `msm_internal.h`; 3D listener/emitter maths `msm_3d.c` |
| Scheduling / heaps | `src/os/process_native.c`, `arena.c`, `heap_scale.c` |
| Saves | `src/os/savestate.c`, `card_native.c`, `save_endian.c` |
| Player mods (Quick Party, Unlock All) | `src/mods/` |
| Debug and QA traces | `src/diag/`, `src/gx/console/`, `src/gx/frame_dump.c`, `framescope.c` |
| Models, cameras, shadows | `src/hsf/` |
| Disc import / file access | `src/content/`, `src/dvd/` |
| Windows / Android OS calls | `src/host/` |
| Android application | `packaging/android/` |
| Browser packager | `packaging/web/` |
| Dependency adaptations | `compat/`, `include/` |

Edit native implementations in `src/` and port contracts in `include/`.
Recovered game code comes from the pinned, read-only decomp checkout.
`compat/decomp/` is applied to `build/patched-src/`; do not edit that generated
copy or the dependency checkout to implement a Port change.

Boards compile the decomp's own `board/mgcall.c`; every minigame module is
native, so there is no stand-in for a missing one.
`board_mgcall_abi.c` gives two mgcall exports the signatures their callers use.

The numbered Aurora adaptations remain ordered, content-attested build inputs.
See [Compatibility](../compat/README.md), [Building](BUILDING.md) and
[Testing](TESTING.md). Generated files, local assets and diagnostic artifacts
belong under ignored `build/`; history belongs in Git.
