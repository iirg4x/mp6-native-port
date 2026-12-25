# Selective visual grounding

`src/hsf/mp6_grounding.c` corrects measured starting surfaces and selected
Towering Treetop scenery in every rendered graphics mode. Color, shadow and ray
geometry use the same floor and prop placement. The ambient occlusion setting
controls shading and receiver exclusions independently. Headless runs retain
the original geometry.

## Board starts

The board data supplies the start height used by the opening choreography.
The renderer identifies each supported floor by archive entry, mesh name,
vertex count and a bounded height band around that marker. Static corrections
use a registered draw copy only when the expected number of vertices matches.
Slot reuse invalidates the registration. Game positions, source vertices,
board-space artwork and motion time keep their original values.

| Board | Contact surface |
| --- | --- |
| Towering Treetop | Calibrated path and lawn described below |
| E. Gadd's Garage | Original platform, already within one unit |
| Faire Square | Central paving, excluding the upper step and side streets |
| Snowflake Lake | Ice, rim, glints and overlaid markings lifted together |
| Castaway Bay | Grass crown, leaving the lower cliff and sea separate |
| Clockwork Castle | Top of the star platform |
| Thirsty Gulch | Starting cylinder |
| Astro Avenue | A draw-only vertical adjustment on the rotating globe |
| Infernal Tower | Starting deck, excluding raised edges |
| Party tutorial | Upper platform surface |
| Solo tutorial | Four metal plates and rivets, preserving the joint |

For verification, compare the lowest vertices of a standing character with
the actual triangles under the feet. The center of a platform may be a
joint between two supporting plates. Skip airborne poses. Check the day
and night resource variants with ambient occlusion disabled, then compare
the same placement with ambient occlusion enabled.

## Towering Treetop

- Explicit W01 registration builds a bounded triangle cache from the actual
  static lawn meshes `haikei10`, `haikei11`, and `haikei17`. The cache follows HSF
  hierarchy transforms and native GX triangle/quad/strip index order. Queries
  stay inside the triangle footprint, reject steep surfaces, and require nearby
  support (at most 32 units). This is not a universal terrain raycaster.
- Flower, clover and grass branches with a measured small base gap are fitted
  together, preserving their internal wind animation. Grounded signposts are
  handled as well. The start graphic and its descendant terrain keep their
  authored matrices.
- The starting path and flat lawn are raised to the authored start-space floor,
  rather than lowering actors. The path's highest point sits 0.25 units below
  the flagged starting position used by the original opening logic; the lawn
  retains 0.5 units of clearance below the path's lowest point. Calibration
  verifies the supported footprint, flatness and static start-space reference.
  The full connected background (nine `haikei` terrain meshes and the `grid309`
  lower plane) receives one uniform world-up translation, including its slopes,
  cliffs and distant sections. The path retains its separately calibrated
  clearance. Source arrays and every model/object matrix remain unchanged. Unsupported paths, non-flat
  supporting terrain, animated reference transforms or changed reference geometry
  disable the lift. The contact cache is rebuilt from the raised draw copies so
  the existing vegetation and log/tree-base corrections use the same surface.
  Their candidate vertices/branches are still selected against original support,
  so raising the lawn cannot draw upper vertices into the bottom repair band.
- Three static log meshes (`obj34`, `kirikabu`, `obj37`) have measured base gaps
  of about 3-12 world units. `obj34` contains two disconnected logs in one mesh.
  Separate, bounded draw-vertex copies fit only their supported bottom rings
  to 0.1 units below the lawn. Tops, branches, platform heights and original HSF
  buffers stay unchanged. Animated objects use the original vertex array.
- The main tree is a separate W01 model, explicitly registered at its creation
  (day asset `0x00D7002B`, root `b01_m240`). Its two `b01_m240` meshes and
  `r_ashi`/`l_ashi` roots use the same bounded bottom-vertex fitting for measured
  gaps under 32 units. The slide, platforms, branches and facial pieces are not
  translated. The four alternate event models are not registered.
- Draw copies require unchanged model identity, source buffer, owner transform,
  every ancestor pose, and source vertex contents. Shape/cluster updates, animated
  parents or moved models fall back to the live original array, never a frozen
  snapshot. At most nineteen copies (path, ten background meshes, seven log/tree bases and
  the white connector mesh), each at
  most 768 vertices, are retained.
- Players, guides, board-space artwork and board effects retain their original
  transforms for every AO setting. There is no actor sole calibration, space
  plane fitting, player-slot binding or per-event attachment exception. All
  dynamic participants use the same authored coordinate system.
- The separate white-link mesh `b01_m001` uses bounded draw copies for its four
  lawn-level quads only. They sit 0.5 units above the raised path's highest point,
  below the space icons. Elevated links retain their exact original vertices;
  unsupported/sloped quads, shared-vertex topology and animated/moved meshes are
  excluded. Original blending, textures, depth tests and source buffers remain.
- Corrections affect render matrices, selected draw-vertex copies and original
  shadow passes only. Model positions, board coordinates, collision, original HSF
  vertex buffers, motion time and the camera remain unchanged. No camera,
  including the original shadow pass, applies an actor correction.
  Frame interpolation retains the static scenery's corrected GX
  matrices through its existing path.
- No external heap/GPU allocations: registries live with captured game state,
  validate model identity, and clear at W01 exit. Quick-state restores rewind
  those registries along with their game-heap pointers.

The corrections exclude arbitrary props, sky artwork, the tree's facial
pieces and dynamic bridge geometry. New surface rules need world-space
measurements and movement tests.
