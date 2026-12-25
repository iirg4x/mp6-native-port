# Partyboard launcher attribution and provenance

The launcher and settings interface includes code adapted from Partyboard.
This notice records the source revision, the original credits and the changes
made for this port. Keep it with the adapted code.

## Source

### Redistribution permission recorded on 2026-09-12

For the public MP6 port release, the project maintainer confirmed that they
have permission to redistribute both the adapted Partyboard launcher UI and
the N64 Party font. Publication proceeds on that confirmation, with all
original credits and this provenance notice retained. This records the
maintainer's confirmation; it does not claim that upstream has published a
license or grant a new license to upstream material.

The original private-only restriction below is superseded by this confirmation
for this MP6 port release. The file ledger and historical adaptation notes
remain a record of the original import, not a description of every later edit.

| Fact | Value |
|---|---|
| Repository | `mariopartyrd/partyboard` (local checkout `external_refs/repos/partyboard`, read-only) |
| Commit copied from | `9f607425e37703adc2650c799faf5175c62a1907` ("Update aurora", 2026-06-13) |
| Upstream license | No public `LICENSE`/`COPYING` was found at copy time. See the permission confirmation above for this port's release; upstream copyright and attribution remain unchanged. |
| Destination | Originally restricted to the private local repository. Public MP6 port redistribution was subsequently authorized by the maintainer's permission confirmation recorded above. |
| Authorship credit | The UI framework files carry `// Credits: TwilitRealm` upstream; README credits Mario Party R&D contributors, the aurora developers, "[ImWhoreHay] for the font", and "justcamtro for designing the assets". All such credit lines are preserved in the copies. |

The rendering substrate underneath the copied UI is **not** part of this
notice's concern: aurora (including its RmlUi integration module) is MIT
licensed, RmlUi is MIT licensed, and our aurora pin (`1dde08f`) already
contained the module — see `docs/L4_RIPPED_UI.md` for the substrate
decision. Only the partyboard-authored files below are unlicensed
material.

## File map (every ripped file)

### Code: `src/port/ui/<name>` → `src/gx/ui/<name>`

Copied and adapted (namespace `partyboard::ui` → `mp6::ui`, includes
retargeted, `[MP6]`-marked content adaptations; each file carries a
RIPPED-provenance header + the original Credits line):

| # | File | Adaptation level |
|---|---|---|
| 1 | `ui.hpp` / `ui.cpp` | light (font paths → `res/fonts/`, res base resolution, controller-toast gate always-on, debugger include dropped) |
| 2 | `nav_types.hpp` | mechanical only |
| 3 | `event.hpp` / `event.cpp` | mechanical only |
| 4 | `component.hpp` / `component.cpp` | mechanical only |
| 5 | `document.hpp` / `document.cpp` | mechanical only |
| 6 | `button.hpp` / `button.cpp` | adapted for action rows and modal buttons |
| 7 | `select_button.hpp` / `select_button.cpp` | rewritten for inline choices and native focus |
| 8 | `bool_button.hpp` / `bool_button.cpp` | rewritten as a typed switch |
| 9 | `number_button.hpp` / `number_button.cpp` | adapted for inline slider steps and reset |
| 11 | `pane.hpp` / `pane.cpp` | rewritten as one focusable chapter list with value-only details |
| 12 | `tab_bar.hpp` / `tab_bar.cpp` | mechanical only |
| 13 | `window.hpp` / `window.cpp` | light (document-source hrefs routed through our res-base resolver; magic_enum include dropped) |
| 14 | `modal.hpp` / `modal.cpp` | mechanical only |
| 15 | `input.hpp` / `input.cpp` | mechanical only (their aurora PAD-extension API exists in our aurora pin) |
| 16 | `overlay.hpp` / `overlay.cpp` | light (our flat config for FPS chip keys; magic_enum replaced by a local name table; achievements include dropped) |
| 19 | `prelaunch.hpp` / `prelaunch.cpp` | heavy (disc-image concept → our content-root concept; their globals → our loop flags; hero → runtime-decoded MP6 wordmark; single-OK restart-modal branch; see file headers) |
| 20 | `settings.hpp` / `settings.cpp`, `settings_window.cpp`, `settings_preload.cpp` | heavy adaptation with a port-specific chapter catalog, window lifecycle and startup resources |

Copied at first and removed again on 2026-11-10 because nothing used them:
`string_button.*` (10), `menu_bar.*` (17), `graphics_tuner.*` (18) and the
`popup.rcss` / `tuner.rcss` stylesheets.

NOT copied: `compat.cpp` (their C bridge; ours is `launcher_core.cpp`),
`achievements.*`, `controller_config.*`, `preset.*` (systems our port
does not have), `portmain.cpp` (read as wiring reference only, per the
lane brief).

OURS (not ripped, listed for completeness): `src/gx/ui/
launcher_core.cpp` + `launcher_state.hpp` — the kept L1–L3 MP6 glue
(config model, automation-skip mode decision, settings application,
HSF wordmark decode) carried forward from the deleted launcher_menu.cpp.

### Stylesheets: `res/rml/<name>` → `res/rml/<name>` (copied VERBATIM)

`window.rcss`, `tabbing.rcss`, `prelaunch.rcss`, `overlay.rcss` — each
with a provenance header comment
prepended; `prelaunch.rcss` additionally carries a clearly-marked
`[MP6] ADDITIVE BLOCK` at the end (originally two rules for our
watermark/hero fallback elements, joined by a third — a mobile-breakpoint
override for `.watermark` — in the A5 lane; see this file's closing
section). No other rule was altered.

### Fonts: `res/<name>` → `res/fonts/<name>`

The five faces partyboard's `ui.cpp` loads (three have since been removed):

| File | Family | License status |
|---|---|---|
| ~~`AlegreyaSC-Regular.ttf`~~ / ~~`AlegreyaSC-Bold.ttf`~~ (REMOVED) | Alegreya SC | SIL OFL 1.1. Removed 2026-11-10: no style sheet selected the family. |
| `MaterialSymbolsRounded-Regular.ttf` | Material Symbols Rounded | Apache-2.0 (Google) — redistributable |
| ~~`N64Party-Monochromatic.otf`~~ (REMOVED) | "N64 Party" | No public license text; Partyboard credits ImWhoreHay. Removed 2026-11-10: no style sheet selected the family, so the port no longer ships it. |
| ~~`FOT-NewRodin Pro DB.otf`~~ (REMOVED) | FOT-NewRodin Pro | **Commercial (Fontworks), no redistribution rights — REMOVED before publication.** Replaced by Inter (SIL OFL) as the UI body font; all `.rcss` body rules re-pointed from `"FOT-NewRodin Pro"` to `"Inter"`. |
| `Inter-Regular.ttf` / `Inter-Bold.ttf` | Inter | SIL OFL 1.1 (The Inter Project Authors) — redistributable. The open replacement for FOT-NewRodin; see res/fonts/LICENSES.txt. |

Their remaining `res/` fonts (`Inter-*`, `NotoMono-Regular`,
`N64Party.otf` color variant) and images (`logo.png`, `prelaunch-bg.png`,
`icon.png`) were **not** copied — nothing in the ripped UI loads them, and
our branding stays the runtime-decoded, never-committed disc art
(wordmark/watermark), exactly as in L2/L3.

## Adaptation ground rules used

1. Every ripped file keeps its upstream `// Credits: TwilitRealm` line and
   gains a header naming the source repo+commit, the adaptation, and
   the no-license status.
2. Mechanical changes (namespace, include paths) are not marked inline;
   all content-level changes are marked `[MP6]`.
3. Their widget/framework semantics, animations, and stylesheet values
   are preserved as coded; only the SETTINGS CONTENT (our config model)
   and the disc-picker→content-root mapping differ, plus the branding
   swap to our runtime-decoded disc art.
4. `docs/L4_RIPPED_UI.md` carries the stitch map, substrate decision, and
   gate evidence for the change this notice covers.

## A4 addendum (2026-07-17): android CMake read as reference, nothing new ripped

The A4 lane (`docs/A4_ANDROID_UI.md` — Android launcher UI, first-run content
onboarding, APK size) enabled the already-ripped RmlUi launcher on the Android
build and added one new, unripped file: `src/gx/ui/content_setup.cpp` /
`.hpp` (the first-run "Game Content Setup" dialog). It is **our own code**,
built on classes and stylesheet rules already covered by this notice
(`WindowSmall`/`Button` from the ripped `window.hpp`/`button.hpp`; the
`.modal-*`/`.verification-*` CSS classes already present in the ripped,
verbatim-copied `window.rcss`, originally partyboard's own disc-hash-
verification modal styling) — no new file map entry is needed.

`external_refs/repos/partyboard`'s top-level `CMakeLists.txt` was read **as a
build-recipe reference only, not copied**, the same treatment this notice
already gives `portmain.cpp` ("read as wiring reference only, per the lane
brief"): it confirmed `AURORA_ENABLE_RMLUI` is set unconditionally (not
Android-gated) in a project that ships the same ripped UI framework on
Android in production, and that their `ANDROID` branch builds a single
`SHARED` library named `main` for `SDLActivity` to `dlsym` — a shape this
port's own `libmain.so` bootstrap already used independently since U-A2, not
something copied from this read. No CMake text, build logic, or file was
copied from it; `tools/build.py` remains the sole build brain for this port,
unchanged in kind by this observation.

## A5 addendum (2026-07-17): mobile aspect fix, one new rule in our own additive block

The A5 lane (`docs/A5_LAUNCHER_ASPECT.md` — launcher layout on phone/tablet
aspect ratios) added exactly one new CSS rule, entirely inside the
already-declared `[MP6] ADDITIVE BLOCK` at the end of `res/rml/prelaunch.rcss`
— a `@media (max-height: 640dp)` override that hides `.watermark` (our own
floating character-art element, not partyboard's) on the same breakpoint
partyboard's own verbatim rules already use for their mobile layout. No
partyboard-authored rule was read, copied, or modified for this — the fix
is scoped entirely to content this notice already attributes to MP6. The
actual root cause fixed by this lane was in our own C glue
(`src/gx/aurora_bridge.c`, `src/gx/ui/launcher_core.cpp`,
`src/main_native.c`): the RmlUi launcher's presentation dimensions were
being computed from the same `AURORA_VIEWPORT_FIT`-fitted framebuffer size
the GAME's 4:3 GX viewport uses, so the launcher was quietly composed for a
letterboxed 4:3 sub-rectangle instead of the real window/display surface —
see that doc for the full analysis, including how partyboard's own
`portmain.cpp` calls the same `AuroraSetViewportPolicy` API at the same
point in boot but defaults its equivalent config key
(`video.lockAspectRatio`, their `src/port/settings.cpp`) to `false`, which
is why their launcher doesn't hit this by default.
