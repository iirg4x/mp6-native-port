# Upscalers

The Picture tab's **Anti-Aliasing / Upscaling** row is one selector for every
anti-aliasing and upscaling mode. Besides Off, MSAA, FXAA and SSAA it offers:

| Mode | Platforms | How |
| --- | --- | --- |
| FSR 1 Quality / Balanced / Performance | everywhere | spatial: EASU + RCAS in WGSL |
| DLAA, DLSS Quality ... Ultra Performance | Windows, NVIDIA RTX | temporal, NVIDIA NGX |
| XeSS Native AA ... Ultra Performance | Windows, any DX12 GPU with DP4a | temporal, Intel XeSS |
| FSR Native AA ... Ultra Performance | Windows, any DX12 GPU | temporal, AMD FSR 3.1 (FSR 4 on RX 9000) |

Temporal modes only appear once their probe (started at GPU init, off the
main thread) found the SDK runtime and a capable GPU. The config stores the
mode as `video.aa` 5-23 (`MP6_ENH_AA_*` in `include/mp6_enhancements.h`);
`MP6_ENH_AA=<n>` selects one for automation runs.

## How the temporal path works

- **Render size.** Each mode sets Aurora's render scale to its vendor's ratio
  (`gfx/upscale.cpp` `ratio_for`); the EFB is rebuilt at that size.
- **Jitter.** Every presented frame moves the projection by a Halton(2,3)
  sub-pixel offset (`gx/motion.cpp` `jitter_projection`, applied in both GX
  uniform writers). Hidden Smooth-mode tick frames neither jitter nor upscale.
- **Motion vectors.** EFB draws of a temporal frame use pipeline variants with
  a second RG16Float target (`ShaderConfig::motionVectors`, a spare bit, so
  existing pipeline keys are unchanged). The vertex stage also transforms by
  last frame's matrices; the fragment stage writes previous minus current
  position in render-target UV. GX has no object identity, so each draw is
  paired with last frame's draws of the same geometry (position array, or a
  hash of an immediate-mode draw's vertex bytes) and matrix slot, picking the
  nearest translation. Opaque draws replace the motion, alpha-blended ones
  mix it by alpha, additive effects and depth-only draws leave it alone.
  Skinned and morphed meshes rewrite their position arrays every frame under
  unchanged matrices, so matrix pairing alone read them as still (m608's
  spinning riders smeared under DLAA). Each position array upload is kept as a
  CPU snapshot; when a frame's kth upload of an array differs from the frame
  before's kth, the old bytes are pushed as well and the vertex stage reads the
  previous position at the same index from them (`motion::note_pos_array`).
- **The helper.** The game links with a MinGW-ABI compiler, which can link
  neither Dawn's C++ native API nor NVIDIA's MSVC static library, so the
  vendor SDKs run in `mp6_upscale.dll` (`tools/upscale_helper/`, built with
  MSVC by `tools/build_upscale_helper.py`). It opens its own D3D12 device on
  Dawn's adapter and owns the color, depth, motion and output textures; Dawn
  imports them through NT shared handles, and the two queues order their work
  with shared fences. The C ABI is `third_party/aurora/lib/gfx/upscale_helper_api.h`.
- **Present.** The upscaled image replaces the EFB in the present pass
  (`webgpu::set_present_override`); FSR 1's RCAS runs there too.

Retained replay (Unlocked FPS) is off while a temporal upscaler runs: every
replay needs its own jitter and motion.

## Building

```
python tools/fetch_upscaler_sdks.py
python tools/build.py --configuration release
```

`build.py` builds the helper and stages it beside the exe with
`nvngx_dlss.dll`, `libxess.dll`, `amd_fidelityfx_loader_dx12.dll`,
`amd_fidelityfx_upscaler_dx12.dll` and `licenses/upscalers/`. Without the
SDKs the build still works and only FSR 1 is offered. A release package must
carry the `licenses/upscalers/` folder with the DLLs.

## Licences

- DLSS (NVIDIA RTX SDK licence): credit NVIDIA (About page, README), no
  NVIDIA logo without approval, no copyleft licence on the app, notify NVIDIA
  before a commercial release.
- XeSS (Intel Simplified Software License): ship the DLL unmodified with its
  licence text.
- FSR (MIT): keep the licence text; FSR 1's WGSL port carries AMD's notice.

## Diagnosis

- `MP6_UPSCALE_SHOW_MOTION=1` presents the motion vectors instead of the
  upscaled frame: grey is still, red/green grow with motion, blue is how much
  of the pixel a surface reported motion for.
- `MP6_GPU_VALIDATION=1` turns Dawn validation on (catches a pipeline whose
  targets do not match its pass).
- The log names each backend and version at startup (`aurora::upscale`).
