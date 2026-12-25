# Water rendering

The existing per-pixel lighting option enables water shading on PC and
Android. The art direction follows the pale shallows, darker blue channels
and short white glints in [Jamboree’s Goomba Lagoon](https://play.nintendo.com/news-tips/tips-tricks/super-mario-party-jamboree-tips-and-tricks/).
The renderer generates the ripples locally. It needs no additional art.

## Where it runs

`src/hsf/mp6_rt_scene.c` marks individual meshes by archive entry and
object name when an HSF loads. Some games submit the water in a custom
draw instead. The patches for those games bracket only the surface.
The shader runs after the original texture stages and before fog. It keeps
refraction, underwater scenery and shadow cues intact. Cash Flow’s spray
and Wrasslin’ Rapids’ foam use their original alpha as maximum coverage.

| Scene | Selected surface and contacts |
| --- | --- |
| Treasure Trawlers | Refracting disc, four moving cranes and fixed piles. Preserve fish and treasure lights even at night. |
| Tally Me Banana | Refracting disc, harbor walls and visible floating barrels. Picking up a barrel removes its ring. |
| Pier Factor | Disc, eight lane markers and the quay. The game draws the planks and pickups. |
| Castaway Bay | Wave mesh, island shelf, two hooked ships and three buoys. |
| Wrasslin’ Rapids | Ripples and foam follow the scrolling river through the cavern, around the islands and into the exit bend. |
| Cash Flow | Open sea, clear water over the pink and mint track, and broken white spray. Each camera sees its own riders’ wakes. |
| Towering Treetop | The banks run continuously under the bridge and across the layered pond. The wake follows the moving lily pad during the day. |
| Blooper Scooper | The outer water turns clockwise with the original rings. The reef stays fixed and the two hulls sink independently. |
| Sink or Swim | Side view through the pool, with light fading at depth. |
| Light Breeze | Moonlit channel, islands and pier supports. |
| Tricky Tires | Water on the day course. The night course uses the same slot for lava and bypasses the shader. |
| Trap Ease Artist | Pond surface only. Cage shadows still come from the normal shadow path. |
| Daft Rafts | The two halves of the log use circular arcs and straight cut edges. Other platforms keep their own shapes. The current rolls over the crest and accelerates down the face. |
| Banana Shake | The wet edge advances and recedes across the sand with the tide. The sea wall stays fixed. |
| Rocky Road | The sea meets the cliff in both camera views, by day and at night. The wave decal and horizon keep their original materials. |
| Thirsty Gulch | Separate banks for the upper and lower channels. Each cliff has its own crest height, fall direction and area of foam at the base. |
| Talkie Walkie | Bright streaks on the translucent fountain jet and outward ripples where it lands in the pool. |
| Other meshes | The mode-select island, the tutorial moat and the small pools at E. Gadd’s Garage and Faire Square. |

Daft Rafts extends the bottom corners of its cliff for wide displays.
The extra faces follow the slope and texture scale of the brick wall.
Above 2.4:1 they turn toward the camera to cover the far corners.
At 4:3 the faces fold away and the original texture clamp returns.
Castaway Bay also widens its distant sea and horizon for wide displays.
The original board vertices, wave dynamics, particle bounds and collisions
stay in game coordinates. This framing correction is independent of lighting.

## Boundaries and motion

Castaway Bay uses the board's accumulated texture offsets. A texture repeat
spans five percent of the mesh width or depth. Multiplying by those extents
converts the two offsets to world units. Signed replay uses the change since
the last tick. This preserves the authored turns and speed, freezes on pause
and keeps each ripple layer moving with the same current.

The board can depress a vertex 120 units below its rest height. The visible
draw copy limits that motion to one unit in the sheltered bay around the
ships, raft and buoys. It blends into the distant sea behind the islands.
The wake artwork sits at −184.5, just above the shared −185.75 waterline
used for the island distance field. The original particle and wave arrays
continue to advance normally. If the coast field is unavailable, the
original animated texture still follows the board's flow.

The bank texture carries both distance and the colour of the nearest
surface. At load time a small grid of samples estimates each material’s
diffuse colour, weighted by alpha to ignore transparent borders. The
distance sweep carries that colour into the shallows. Its influence on the
water and reflection fades over a wider band than the foam. Beach height
and the two Gulch levels use their own slices. This approximation needs
no screen readback and stays stable as objects cross in front of a bank.

The shader moves several scales of filtered height and slope along the
channel. A broad greyscale term varies brightness with the same current.
At a fall, distance along the sheet becomes travel time from the crest.
As speed increases, the streaks stretch and the water turns white. The
geometry, collisions, platform speeds and simulation clock are unchanged.

Cash Flow uses the same materials for the track, its rails and the walls.
Only slots 1–3 of the two course assets have a wet floor. The central
5/16 of their texture atlas follows the surface through the turns. A
face slope check excludes the vertical cap that reuses those coordinates.
The shader reads each rider’s position and movement when the original
spray is placed. It never changes motion, item collection or collisions.

Towering Treetop uses `grid309` beneath the cutouts `grid98`, `suimen2`
and `test` in the two versions of `mizu3`. The lighting uses one point on
the camera ray at the pond’s surface so glints stay aligned across layers.
The lily pad’s animated node supplies its position. It has no counterpart
at night. The frog, leaf and bridge keep their own materials.

The narrow shaded strip and broken foam sit on the water side of each
intersection. For stationary banks the renderer slices only named meshes
at the water level. It skips sky sheets, silhouettes, spray and decals.
Camera, reflection and hook slots hold non-mesh data in the model union
and must be skipped before reading an HSF pointer.

Blooper Scooper packs four slices of the hulls and reef into one map. The
shader interpolates the two nearest slices for the ship under the sample.
Banana Shake stores wall distance and sand height in separate halves of
its map. The current sea height determines which strip of sand is wet.

## Inputs and cost

* `src/hsf/mp6_water.c` reads the transforms on the game thread. A GX
  begin command carries a world transform, eye, clock, surface parameters
  and any contacts the material uses. The end command restores ordinary
  GX draws. The decoder never reads a live game model.
* In Tally Me Banana the game thread bins the rounded barrel centers into
  a 6 by 6 grid once per water draw. Each 184-unit tile holds up to four
  centers whose ripples can reach it. Crowded tiles use the original
  sixteen candidates from neighbouring blocks. This adds 576 bytes to
  this draw only. Both searches use the same half-unit positions and the
  same 105.75-unit outer ripple radius.
* Tally Me Banana and Pier Factor always supply daylight to their water
  hooks. Their materials omit the night calculations. The wave scale,
  signed playback clock and surface strength remain live parameters.
* One 128 × 128 RGBA8 slope, height and curvature field with eight mip
  levels takes 87,380 bytes. Aurora creates it on first use. The slide
  and fountain jet use two samples per fragment. The river foam overlay
  uses one. Most surfaces use four, including the broad height sample.
  Waterfall streaks and underwater light shafts each use one more.
  If a material needs the final sampler slot it keeps its original shading.
* `src/hsf/mp6_water_coast.c` reuses one 512 × 512 RGBA8 field (1 MiB)
  with distance or bed height in R and diffuse colour in GBA
  across views and layers. It rebuilds on model replacement, a change to
  the set of hulls, or an interpolation reset. Restoring a save state
  renews model generations. A reset never allocates a new game block.
  The existing Castaway Bay hook keeps its own island map in its model
  allocation group.
* A banked draw appends four floats to its contact data and uses texture
  slot 6. Most surfaces read one bank sample. A hull between slices and
  the tidal beach use two.
* Foam and local reflections use the known outlines of hulls and posts.
  These effects add no scene reflection pass or per-frame texture copy.
  Original scene captures used for refraction are still required.

## Timing and regression checks

A 60 Hz simulation step advances the clock once, including in split-screen.
Pause freezes it. The signed interpolation offset updates the phase and
moving contacts on each presentation. Retained draws recompute from their
recorded time to avoid accumulating fractional steps. Integer texture
travel over 1,024 seconds makes clock wrap continuous.

Run the following from the checkout root with the optional `wgpu` and
`numpy` dependencies used by `tests/integration/test_ao_gpu.py`.

```text
python -m unittest tests.integration.test_water_gpu
python -m unittest tests.test_water_coast tests.test_uniform_direct
python -m unittest tests.test_frame_replay_batch tests.test_fi_ao_identity
```

The first suite renders the production WGSL against synthetic inputs.
It checks dry sidewalls, spray transparency, moving wakes, the lily pad,
overlapping pond layers, day and night lighting, bank colour, sinking
ships, wet sand and split log contacts. Successive frames test direction
through the river bend and acceleration down the falls. The native tests
exercise the real triangle walker, texture tiles, transparent padding,
model reuse, uniform sizes, command lengths and replay.
For in-game verification, compare the same camera ticks in daylight and
at night, check the corners during the Castaway Bay fly-in and pause
Treasure Trawlers mid-turn. Verify that collecting a barrel removes its
rim and that the silhouettes and cage shadows stay legible in Trap Ease Artist.
