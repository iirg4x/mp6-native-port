# Player settings

Settings keep the existing party-style interface, with short descriptions of
what changes during play. Existing saved configuration keys remain compatible.

| Chapter | Contents |
| --- | --- |
| Picture | **Display** (desktop window mode, window size, monitor and HDR), **Preset** (Original, Classic+, Modern, Modern+, Custom), **Look** (Widescreen, Lighting, Shadow Quality, Ambient Occlusion), **Effects** (Bloom, Camera Effects), **Sharpness** (Edge Smoothing, Texture Sharpness, 2D Art Upscaling), **Motion** (Unlocked FPS, Show FPS Counter, desktop VSync) |
| Sound | Master, Music and Effects volume, More Sound Effects, Use Microphone |
| Controls | Android: the touch controller (size/opacity, floating sticks, layout editor, visible controls). Elsewhere: the keyboard keys, for reference; they cannot be changed |
| Game | Guided game selection, desktop save-folder shortcut, save-state slots and Quick Save / Load during play |
| Extras | Fast Forward, Quick Party, Free Camera, Unlock All, About |

Each chapter is printed as book pages: a ruled heading opens every group and a
rule with a star closes it, each setting is a line with a dotted leader to its
value, and only the selected line shows its arrows. Pages hold as many lines as
fit under their headings; a group that fits on one page is never split across
two. The button prompts sit on a paper slip under the book.

When the selected setting differs from its default, the right page says so. **X** on a
controller, **Delete** or **X** on a keyboard, or the Reset prompt puts the
selected setting back. Under the description, the right page shows the choices
on either side of the current one, and says when a change needs a restart.

Android does not expose Window Mode, Window Size, monitor selection, desktop
save-folder actions, keyboard quick-save labels, or desktop-only supersampling.
Game files can only be changed before starting play. Raw Content Root and Clear
Path controls were removed; existing paths still work and guided selection is
the supported way to replace them.

Android always uses immersive fullscreen, independently of saved desktop window
preferences and the selected picture aspect ratio. Swiping from an edge can
temporarily reveal Android's system bars. Fullscreen is restored when returning
to the game.

## When changes apply

Volume, VSync, FPS counter, Unlocked FPS, Lighting, Ambient Occlusion, texture filtering,
Fast Forward, sound-effect limits,
desktop window controls and monitor selection apply live. Shadow quality
replaces active shadow maps when memory permits. Widescreen adjusts the picture
live; scene-specific camera/background changes finish on the next scene change.

All anti-aliasing modes apply live in the optimized Windows build.
Android may require a restart for some anti-aliasing changes. Presets
also set the audio and memory options described in the preset details.

**More Sound Effects** lets up to 32 effects play at once. All presets use
this limit. Turning it off limits playback to 16. Existing 16-effect
settings stay in place until you change the option or select a preset.

### Presets on phones (Android and web)

The four presets keep their names but use phone values
(`src/enh/mp6_enhancements.c`, `MP6_ENH_MOBILE_PRESETS`), so the
recommended tier stays within reach of a 120 Hz screen:

| Preset | Wide | Unlocked FPS | Shadows | Edge Smoothing | Bloom | Lighting | Texture Sharpness | 2D Art |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Original | off | off | 1x | Off | Off | Original | Off | Off |
| Classic+ | off | on | 4x | FXAA | Off | Original | Off | Off |
| Modern (default) | on | on | 4x | FXAA | Off | Original | Off | Off |
| Modern+ | on | on | 8x | FXAA | Subtle | Per-pixel | 4x | 2x |

No phone preset turns on camera effects or ambient occlusion; both stay
opt-in. A phone config saved on the older tiers (Modern with bloom) shows
as Custom until a preset is chosen again.

On Android and web, **Shadow Quality** includes 8x Sharp and 8x Soft.
Modern+ starts at 8x Soft. Changing another option keeps that quality
when you reopen the game, even if the preset now reads Custom.

Fast Forward speeds up gameplay. Unlocked FPS smooths motion at normal speed;
these are intentionally separate controls. Explicit launch overrides still
take priority without changing the saved configuration.

**Picture > Motion > Show FPS Counter** is off by default. Turn it on to
show a single number in the corner during play. The number updates twice a
second and counts frames shown, including interpolated frames. Changing
this preference leaves game speed and frame pacing alone.

## Quick Party

Mods > **Quick Party** (Off / 2x .. 10x) shortens a party without touching
minigames. It is off by default, applies live and is saved as
`game.quick_play` (1 = off, 2..10). `MP6_QUICK_PLAY=0..10` overrides it for a
run; `MP6_QUICK_PLAY_TRACE=1` logs every change between full speed and the
wait that holds normal speed.

- Boards and results screens run the chosen multiple faster. Where the
  device keeps up, the board simply runs that many more ticks a second and
  shows one per display refresh (also on the web, where the game otherwise
  follows the display). Whatever the device cannot reach is made up inside
  the game at the normal 60 ticks a second: board event waits, walking
  between spaces, turning on the spot and camera moves take fewer ticks.
  Minigames, their instructions, file select and every mode menu stay at
  normal speed.
- The board drops to normal speed for exactly the ticks it waits on a human:
  the dice block, path choices, the orb menu and targeting, the shop, item
  roulettes, the minigame pick, the map view, choice windows and the pause
  menu. Cursors, roulettes and the dice keep their usual timing.
- Message text prints at once and "press A to continue" pauses move on by
  themselves straight away, so lines that only explain or comment no longer
  stop the game; questions never answer themselves, and help panels stay up. The turn-start
  banner and the solo board guide pass without a press, as they already do
  for CPU players.
- The game boots straight to save-file selection: no warning screen, logos,
  opening or title. Backing out of file select still reaches the title.
- Mode select skips the hosts' greeting, and Party Mode skips the welcome
  lines, the "learn how to play Party Mode?" question and the "choose the
  game settings" line, opening straight on board selection. The saved-party
  resume question and every setting screen (board, mode, players,
  characters, skill levels, turns) still come up as usual; backing out of
  board selection asks whether to leave Party Mode.

VSync is never changed. Fast Forward is separate: it runs every scene as
fast as the device allows. Nothing reaches the save file.

## Unlock All

Mods > **Unlock All** makes every board, character, minigame, Star Bank
extra and Solo-mode prize record available without unlocking it first, like
the game's own debug unlock but without its bank-star grant. It is off by
default, applies live (menus already open update when next entered) and is
saved as `game.unlock_all`. `MP6_UNLOCK_ALL=1`/`0` overrides it for a run.

The memory card is never changed by it. The mod answers the game's unlock
queries without touching the loaded save data, so turning it off shows exactly
what the save has unlocked. While it is on, the Star Bank cannot write its
"owned" items back and new unlocks are not recorded; the bank's on/off
minigame-mode option still saves normally. `tests/test_unlock_all.py` checks
this against the real save format.

## Ambient Occlusion

Settings > Picture > **Ambient Occlusion** adds soft contact shading between
characters and scenery. **Subtle** and **Strong** use visible scene depth for
lighter or darker shading. **Ray Traced** uses nearby geometry submitted by
the game, including surfaces hidden behind visible scenery. **Off** is the
default and the setting used in all presets. Changes apply live, including
with Unlocked FPS.

Ray Traced is available with a compatible GPU and Direct3D 12 on Windows.
The game uses the saved Off, Subtle or Strong setting when the ray-traced
effect is unavailable. RT ambient occlusion and RT lighting can be selected
independently. Front HUD sprites and settings overlays are drawn afterwards.

The saved keys are `enhancements.ambient_occlusion` (0/1/2) and `video.rt_ao`
(true/false). Automation can override them with
`MP6_ENH_AMBIENT_OCCLUSION=0|1|2` and `MP6_RT_AO=0|1` for a run.

Renderer ownership, resource lifetime and verification are documented in
[AMBIENT_OCCLUSION.md](AMBIENT_OCCLUSION.md).

## Lighting

Settings > Picture > **Lighting** chooses where the game's own lights are worked
out. **Original** (the default) lights each model corner and blends across the
surface, like the GameCube. **Per-pixel** evaluates the same lights at each
pixel for smoother shading and rounder highlights. **Ray Traced** uses hardware
ray tracing for lighting and shadows in supported scenes on Windows with a
compatible GPU and Direct3D 12. It replaces direct lighting on supported
materials. Pre-lit surfaces such as Towering Treetop's path and grass keep
their original colors and can receive cast shadows. When Ray Traced lighting
is active, rays replace the game's projected shadow maps, including shadows
from menu objects such as the file-select stars. The saved raster lighting
and original shadows apply when hardware ray tracing is unavailable.
If a camera loses the traced replacement for an original shadow, the game
holds the last complete picture and draws a fresh frame with raster shadows.
It retries temporary failures automatically. If the helper reports a device
loss, both ray-traced choices stay unavailable until the renderer restarts.
Your saved choices are preserved. Changes apply live.

Modern+ selects Per-pixel. Choosing Ray Traced in either selector marks the
picture Custom. Reset on each selector restores Original lighting or Off
ambient occlusion.

The saved keys are `video.per_pixel_lighting` and `video.rt_shadows` (both
true/false). `MP6_PER_PIXEL_LIGHTING=0|1` and `MP6_RT_SHADOWS=0|1` override
them for a run. Existing configurations with ray tracing enabled load into
the Ray Traced choices and keep their saved raster settings as fallbacks.

## Global Illumination

On Windows, open **Settings > Picture**, set **Lighting** to **Ray Traced**,
then enable **Global Illumination**. It adds one bounce of colored light
from nearby surfaces to supported characters and scenery. In Throw Me a
Bone, for example, the sand warms the shaded sides of the stone pillars.
Pre-lit artwork, projected warning shadows and the HUD keep their own colors.

The setting starts **Off** and uses additional GPU time. It works with sharp
or soft shadows and with or without ambient occlusion. You can switch it
during play. Choosing Original or Per-pixel lighting suspends the effect
until you return to Ray Traced. Applying a picture preset turns it off.

The saved key is `video.rt_gi` (true/false). For a single run, use
`MP6_RT_SHADOWS=1 MP6_RT_GI=1`. Set `MP6_RT_GI=0` to compare the same
ray-traced lighting without the bounce. The option requires the Windows
DXR renderer and its matching `mp6_rt.dll`.

## Shadow Quality

With **Lighting** set to **Ray Traced**, **Shadow Quality** offers **Soft**
and **Sharp**. Soft shadows stay tight where a caster touches a surface and
get wider as the gap grows. Sharp traces one direction per light and uses
less GPU time. Both choices apply during play.

With Original or Per-pixel lighting, **Shadow Quality** picks the character shadow map's size
and edges as one ordered list: 1x (Original), 4x Sharp, 4x Soft (the
default), 16x Sharp, 16x Soft, so the arrows stop at the highest setting.
A config saved with the former 2x or 8x loads as 4x; the
`MP6_SHADOW_QUALITY` / `MP6_ENH_SHADOW_QUALITY` overrides still take any of
1/2/4/8/16.
From 4x up the shadow is drawn into its own larger target; **Soft** (the
default) then blurs that map by about one original shadow texel (a separable
9-tap Gaussian in Aurora, `GXSetTexCopyFilter`) so the edge fades like the
original without its stair steps. **Sharp** keeps the map as resolved. 1x (and
the override-only 2x) use the original in-framebuffer path and are never
blurred.

Saved as `enhancements.shadow_quality` and `video.shadow_soft`.
`MP6_SHADOW_SOFT=0|1` overrides the edges; `MP6_SHADOW_SOFT_RADIUS=<texels>`
tunes the blur for testing. For compatible maps the renderer stores only the
red channel used for shadow intensity. Set `MP6_SHADOW_R8_TARGET=0` to
compare with the full color and depth buffers at the same quality.

## Texture filtering

Picture has two texture choices, both off by default and live:

- **Texture Sharpness** (anisotropic filtering: Off/2x/4x/8x/16x, saved as `video.anisotropy`)
  sharpens surfaces seen at a glancing angle, such as boards and floors. The
  game ships almost every texture without mipmaps, which anisotropic filtering
  needs, so while it is on, colour textures get a generated mip chain when
  they are converted. Turning it on or off converts the loaded textures again
  (a short pause); changing between 2x and 16x does not. Only linear-filtered
  textures in 3D draws use it: 2D draws and point-sampled textures sample
  exactly as before, and intensity textures (mostly lookup ramps) keep their
  single level.
- **2D Art Upscaling** (Off/2x/3x/4x, saved as `video.texture_upscale`)
  draws textures used by orthographic (2D) draws, such as menus, text, icons
  and 2D backdrops, from an xBR-upscaled copy. Each copy is made on the GPU at
  the texture's first 2D draw and freed with the texture; copies are at most
  2048 pixels on a side (1024 on Android and the web), so large images get a
  smaller factor. EFB copies, HD pack replacements and indirect textures are
  never upscaled. The algorithm is Hyllian's xBR level 2 (MIT,
  `res/licenses/xBR.txt`).

Both work on every platform (WebGPU core features only). Automation can opt in
with `MP6_ANISOTROPY=<n>` and `MP6_TEXTURE_UPSCALE=<n>`, which also win over
the saved values. Aurora's side is `aurora_set_texture_filtering`
(`third_party/aurora/lib/gfx/tex_upscale.cpp`).

## Android touch controller

The overlay has independent main and C sticks, an eight-way D-pad, A/B/X/Y,
Z, Start, and L/R. Both sticks and multiple buttons can be held together.
The main stick controls analog-only menus; the D-pad sends digital directions.

Open the gear and choose **Controls** to adjust size (75–150%), opacity (20–100%),
floating stick centers, or individual button visibility. These changes apply
immediately. The gear stays available with the controller hidden.

L/R are full-press buttons across their entire touch area. There is no slider.

During play, choose **Edit Layout**, drag visible controls, then **Save**.
**Cancel** restores the previous layout. The editor's **Reset** restores
default positions. To restore visibility, size, opacity and stick behavior
as well, choose **Reset Touch Controls** and confirm with **Reset**.
**Cancel** is selected first and leaves the layout untouched.
Editing blocks controller input while game time continues.

Layouts respect screen cutouts and have separate default arrangements for
landscape and portrait. Saved custom centers are proportional to the usable
screen. Size increases may need a layout adjustment to keep controls apart.
Preferences live in the existing config's `touch.*` keys, not in game save states.

This is an independent port implementation inspired by
[Dolphin's configurable Android overlay](https://github.com/dolphin-emu/dolphin/blob/master/Source/Android/app/src/main/java/org/dolphinemu/dolphinemu/overlay/InputOverlay.kt),
not a copy of Dolphin's source or artwork.

## Maintaining the settings menu

The native book is the only visible settings view. Its Rml document owns
focus and keyboard or controller events. The renderer draws the finished book
in window pixels after game effects. The Picture photo borrows the live game
texture, so changing an effect can change the photo while the text, paper
and controls stay sharp. The separate `interface.menu_motion` preference
controls menu animation.

### Changing a setting

1. Register the row once in its chapter in `src/gx/ui/settings.cpp`. The
   `chapters` table in `settings_window.cpp` controls chapter order. Keep
   live application, persistence, platform guards and reset behavior with
   the setting. Reuse the existing configuration key when changing a label.
2. Use a switch for a Boolean, a slider for a range or `add_choice` for an
   ordered list. Include the selected predicate, default and apply callback.
   The focused row builds `SettingDetails` on demand. Its list determines
   step limits, neighboring labels and reset. Copy values into callbacks
   that outlive a builder. A read-only row should leave focus in place.
3. Include every new live dependency in `SettingsInputs` or `SettingsRuntime`.
   A change in another part of the app must reach an open book. A stable
   display frame should skip the option builders. Keep expensive queries
   such as save-slot probes tied to chapter activation and their own change
   notifications.
4. Keep pagination and print data in `storybook_state.hpp`. Share hit
   bounds with `storybook_controls.hpp`. Put transition math in
   `storybook_motion.hpp` and keep renderer objects in `storybook_view.hpp`.
   Texture uploads and hidden startup layout belong in `settings_preload.cpp`.
5. Extend the [menu checks](TESTING.md#settings-menu) for the behavior being
   changed. Exercise keyboard, virtual controller and touch paths, disabled
   rows, resetting to defaults and reopening with a saved selection.

### Animation and frame order

`visible()` determines who receives input. `presenting()` includes the exit
animation, so Back releases controls immediately while the final pages still
receive display frames. One monotonic timestamp drives all book layers per
render. The entry and exit share their current progress when interrupted.
A slide translates retained geometry at subpixel precision. Rebuild the
print only when its content, layout, font atlas or photo dimensions change.

The game thread reads menu state while the frame thread is parked. A delayed
game image already contains its UI, so presenting it later could put an older
book over a newer one. `frame_interp.c` drops those queued images on entry
and skips holding composited frames while the live menu needs fresh draws.
Normal frame reuse resumes after exit. Extra replay work can increase GPU
load while the book is on screen. The menu follows available presentations.
The game simulation and requested display mode keep their existing timing.

## Unavailable minigames

Boards roll and launch minigames with the game's own flow on every platform.
When the rolled minigame's module is not recovered yet, it ends at once with
nobody scoring (Bowser minigames: everyone escapes), the results screen and
turn save still run, and the board continues. The UI shows a notice.

Outside boards the missing-module fallback returns through the real overlay
manager to the nearest supported history entry instead of idling on a black
screen. One-shot boot initialization is not a return target. If no usable
history exists, it resets the history root to mode select.

Tests cover native return decisions, board continuation, one-shot notifications,
and preprocessed desktop/Android menu visibility. Android visibility tests are
not a substitute for a device run.

The native inventory covers all 82 numbered minigame DLLs in the overlay
table. After building the release headless executable with local disc assets,
run `python tests/integration/check_overlay_routes.py` to verify that every
overlay the game calls is native and that the Star Bank starts.
