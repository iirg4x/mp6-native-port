# Post effects: bloom, HDR, depth of field, motion blur

Three rows on the Picture tab, next to Ambient Occlusion:

| Row | Choices | Default | Platforms |
| --- | --- | --- | --- |
| Bloom | Off, Subtle, Strong | Subtle (Modern preset), Off (Vanilla, Vanilla Plus) | everywhere |
| Camera Effects | Off, Depth of Field, Motion Blur, Both | Off (every preset) | Windows, Android; web: Off and Depth of Field only |
| HDR (Display section) | Off, On | Off | Windows, only while Windows has HDR on for the game's display |

Config keys: `enhancements.bloom` (0-2), `enhancements.camera_effects` (bit 0
depth of field, bit 1 motion blur), `video.hdr`. Automation levers:
`MP6_ENH_BLOOM`, `MP6_ENH_CAMERA_EFFECTS`, `MP6_HDR=0/1`. Automation runs stay
retail (no bloom) unless a lever asks for it.

## Where each effect runs

```
3D camera draws ──► AO ──► depth of field ──► motion blur ──► sprites, text, windows (HUD)
                                                                    │
EFB (render resolution) ──► upscaler (DLSS/XeSS/FSR/FSR 1) ──► bloom ──► FXAA/RCAS + roll-off ──► menus, touch UI ──► HDR conversion ──► display
```

- **Depth of field and motion blur** run at the end of each Hu3D camera, at
  the point ambient occlusion shades (`mp6_ao_camera_end`), before the game
  draws its sprites. The HUD is therefore never blurred, and split-screen
  cameras are blurred inside their own viewport only. They work on the EFB,
  at render resolution, before any upscaler: an upscaler sees the blurred
  scene with unchanged motion vectors, as it would in a game that blurs
  before upscaling. Interpolated (Unlocked FPS) frames apply them again at
  their own marker in the retained stream, just after AO's. Code:
  `src/gx/scene_post.cpp`.
- **Bloom** runs in the present pass on whatever is presented: the EFB, or
  the upscaler's output at display size (`third_party/aurora/lib/webgpu/post.cpp`).
  The present shader adds it before FXAA/RCAS finish the image, then rolls
  highlights off.
- **HDR** converts the finished image, menus and touch controls included,
  into the HDR swapchain as the very last step.

## Bloom and tone mapping

The game's picture is display-ready sRGB in 0-1, not scene light, so a film
tone mapper would change every colour. Instead:

- Bright parts above a threshold (soft knee) are filtered down a chain of
  half-size RGBA16Float targets (13-tap downsample with a Karis average on the
  first level against flickering sparkles) and back up (3x3 tent), as in
  Jimenez, *Next Generation Post Processing in Call of Duty: Advanced Warfare*
  (SIGGRAPH 2014). Subtle: threshold 0.82, strength 0.12. Strong: 0.72, 0.22.
- The present shader adds the bloom image and compresses only what goes past
  0.8 (by the brightest channel, so hues hold): `0.8 + 0.2 (1 - e^-(m-0.8)/0.2)`.
  Below 0.8 every pixel keeps its original value. Off skips both: the picture
  is bit-identical to a build without bloom.

## Depth of field

Depth of field runs on the boards (`w01dll`...) and in minigames (`m601dll`...)
only. Menus, results screens and the like are 3D cards laid out as a flat
picture; blurring the cards behind the characters only smeared them.

Only the first 3D camera to draw a part of the screen in a frame gets depth of
field and motion blur: that is the world. The cameras drawn after it (board
dice and items after a depth clear, the host shown over dialogs, 3D parts of
the HUD) draw on top of a finished picture, so they are neither blurred nor
used for depth or focus. Running the effects for them as well blurred the
whole screen, HUD included (the cleared depth read as far away), or focused on
the overlay. Split-screen cameras do not overlap, so each keeps its own pass.

Far-only: pixels farther than 3x the camera's focus distance blur, up to
full radius at 12x. The focus distance is the distance from `Hu3DCamera.pos` to
`Hu3DCamera.target`, which on boards is the current player and in most
minigames the play area. Nearer surfaces (characters, dice, close effects)
stay sharp. The ramp started at 1.35x (full at 4x) until 2026-11-05: in fast
minigames with a chase camera (m608 snowboarding) nearly everything past the
player, the course included, sat beyond that and the picture looked blurry
while the camera swung. 20-tap golden-angle gather, radius 0.45% of the picture height;
each sample counts only as far as its own blur reaches the pixel, so a sharp
foreground does not smear over a blurred background. Depth comes from
Aurora's depth snapshot and is linearised with the camera's near/far, as AO
does.

A camera needs a subject to focus on. One whose target lies within twice its
near plane has none and gets no depth of field (motion blur still runs). That
is a camera aimed by direction: the C++ minigame framework builds a camera
from a position and a rotation and puts the target one unit in front of the
eye (m652, m654, m681), Clean Team (m645) aims its two panes the same way,
and m603's photo views aim 100 to 150 units ahead with the near plane at 100.
The target then says which way the camera looks, not how far away the play
area is. Until 2026-11-12 a target inside the near plane was read as a focus
distance of 8x the near plane: Clean Team's tower, 2900 units away, sat past
the full-blur distance of 1920 (near plane 20), and in Control Shtick (near
plane 1) everything past 96 units was fully blurred. In the other minigames
the target is 4 to 20000 near planes away.

Translucent surfaces are focused at their own distance. Hu3D draws a blended
surface (glass, water, cutout cards, a backdrop with an alpha pass) depth
tested but without writing depth, so the depth buffer holds whatever is
behind it: m612's glass floor was blurred as if it were the scenery far below
it, and m656's star backdrop as if it were at the far plane. At the end of a
camera that gets depth of field, after ambient occlusion has read the scene
depth, those surfaces are drawn once more, depth only, with their own
textures and an alpha test at one half (`include/mp6_dof_surface_draw.h`; the
surfaces are the ones `mp6_ao_foreground_policy.h` names: ordinary blend,
depth tested, no hooks). A pixel is then focused at the surface when the
surface is the larger part of it, and at what lies behind when the surface is
faint, so a soft rim never becomes a sharp outline. Additive glows and
particle hooks are not surfaces and stay as they were. Nothing is drawn with
depth of field off or for a camera that gets none. Limits: what is seen
through a surface is as sharp as the surface; the depth written stays in the
depth buffer for anything a later camera draws there without clearing it.

## Motion blur

Uses the motion vectors Aurora writes for the temporal upscalers.
`aurora_set_motion_vectors(1)` makes EFB draws write them without an upscaler
(no jitter). Each camera end copies the motion target as it stands (an encoder
task: the target is still attached to later EFB passes), then streaks each
pixel along half its motion since the previous presented frame (a 180 degree
shutter), 8 samples, capped at 4% of the picture height. At higher frame
rates each frame moves less, so the streaks shrink, as a camera's would.

Web: motion blur is off and not offered. Motion vectors double the GX
pipeline variants (iPhone gate board: ~370 -> ~510 live pipelines, past the
~500 where Safari's GPU process dies). Depth of field and bloom pass the gate
(board ~370 pipelines, ~610 MB of the 1300 MB budget).

Limits: the motion target is single-sample, so with MSAA (the **Sharp**
anti-aliasing setting) nothing blurs. Motion vectors turn Aurora's retained
replay off, as they do for the temporal upscalers.

## HDR

Windows D3D12 only. Once a second the game asks DXGI whether the window's
monitor runs in HDR (`DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020`), its peak
brightness, and Windows' SDR white level (the "SDR content brightness"
slider, via `DisplayConfigGetDeviceInfo`). With the option on and HDR
available, the swapchain becomes RGBA16Float (scRGB). Everything still draws
in the usual 8-bit format into a compose texture, so every pipeline keeps its
target; a last pass converts it to linear light at the SDR white level and
lifts the top of the range (above 60% linear) smoothly towards the display's
peak, at most twice the SDR white. Mid-tones look as they do in SDR on the
same display; highlights and bloom glow. The row is disabled while HDR is
unavailable and hidden on Android and the web.

## Testing

- `MP6_ENH_BLOOM=2`, `MP6_ENH_CAMERA_EFFECTS=3`, `MP6_HDR=1` turn the effects
  on in automation runs.
- `tests/test_post_effects.py` checks the settings, config keys, the
  camera-end and replay hooks and the shader contracts.
