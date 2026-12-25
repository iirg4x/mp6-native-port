"""Exercise the production Windows ray scene capture without a GPU."""
import os
from pathlib import Path
import math
import re
import subprocess
import sys
import tempfile
import unittest

from tools import apply_patches, build


ROOT = Path(__file__).resolve().parents[1]


def _rt_material_state_fixture(header, draw):
    def span(text, first, last):
        begin = text.index(first)
        return text[begin:text.index(last, begin)]

    state = span(header, "static void mp6RtMaterialState(void)",
                 "/* Test-only control for proving")
    setup = span(header, "    mp6RtMaterialFixedRaster = !mixedFog;",
                 "    for (size_t i = 0; i < count; ++i) {")
    restore_flags = span(header, "    mp6RtMaterialDrawing = 0;",
                         "    mp6RtMaterialAuthored = 0;")
    restore_state = span(header, "    GXSetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP);",
                         "    Hu3DObjInfoP = savedObject;")
    stock_gate = span(draw, "        const int stockRasterState = ",
                      "        if (stockRasterState) {")
    restore_material = next(line for line in draw.splitlines()
                            if "if (!mp6RtMaterialFixedRaster) mp6RtMaterialState();" in line)
    return state + f"""
static void begin_material(int mixedFog)
{{
    mp6RtMaterialDrawing = 1;
{setup}
}}

static void material_face(const Model *modelP, unsigned flags)
{{
{stock_gate}
    if (stockRasterState) {{
        GXSetBlendMode(GX_BM_BLEND, GX_BL_SRCALPHA, GX_BL_INVSRCALPHA, GX_LO_NOOP);
        GXSetColorUpdate(GX_TRUE);
        GXSetAlphaUpdate(GX_TRUE);
        GXSetZMode(GX_TRUE, GX_LEQUAL, GX_TRUE);
        GXSetAlphaCompare(GX_GEQUAL, 1, GX_AOP_AND, GX_GEQUAL, 1);
        if (modelP->matHook && (flags & HSF_MATERIAL_MATHOOK)) modelP->matHook();
    }}
{restore_material}
}}

static void end_material(void)
{{
{restore_flags}
    mp6RtMaterialFogTint = 0;
{restore_state}
}}
"""


@unittest.skipUnless(sys.platform == 'win32', 'Windows scene capture')
class RayTracingScene(unittest.TestCase):
    def test_caster_sweep_encloses_the_production_soft_sample_cone(self):
        shader = (ROOT / 'tools/rt_helper/raytracing.hlsl').read_text()
        receiver = (ROOT / 'src/hsf/mp6_rt_scene.c').read_text()
        shader_cosine = float(re.search(r'kDirectionalEmitterCos = ([0-9.]+)', shader)[1])
        cosine, sine = map(float, re.search(r'const double cosine = ([0-9.]+), sine = ([0-9.]+)', receiver).groups())
        self.assertLessEqual(cosine, shader_cosine)
        self.assertGreaterEqual(sine, math.sqrt(1 - shader_cosine * shader_cosine))
        planner = (ROOT / 'tools/rt_helper/planar_visibility.hpp').read_text()
        cap = float(re.search(r'constexpr double cap = ([0-9.]+)', planner)[1])
        self.assertGreater(cap, math.sqrt(2 * (1 - shader_cosine)))

    def test_planar_grid_encloses_the_most_grazing_ao_sample(self):
        source = ROOT / 'tools/rt_helper'
        planner = (source / 'planar_visibility.hpp').read_text()
        consumer = (source / 'scene_visibility.hlsli').read_text()
        grid = (source / 'planar_grid.hlsl').read_text()
        shader = (source / 'raytracing.hlsl').read_text()
        alignment = float(re.search(r'kMinimumPlaneAlignment = ([0-9.]+)', consumer)[1])
        host_alignment = float(re.search(r'kGpuPlanarNormalDot = ([0-9.]+)', planner)[1])
        self.assertGreaterEqual(alignment, host_alignment)
        travel = float(re.search(r'kMaxAoTravelPerRise = ([0-9.]+)', grid)[1])
        directions = re.search(r'kAoDirections\[8\] = \{([^}]+)', shader)[1]
        vectors = re.findall(r'float3\(([^)]+)\)', directions)
        self.assertEqual(len(vectors), 8)
        for vector in vectors:
            x, y, z = map(float, vector.split(','))
            rise = z * alignment - math.hypot(x, y) * math.sqrt(1 - alignment**2)
            self.assertGreater(travel * rise, 1.0)

    def test_hsf_creation_uses_the_decoded_file_id(self):
        source = apply_patches.generated_source(
            apply_patches.require_pinned_decomp(), 'src/game/hsfman.c')
        create_at = source.index('HU3D_MODELID fn_80025A04(void *hsfData)')
        link_at = source.index('HU3D_MODELID fn_80025D4C(HU3D_MODELID linkMdlId)')
        create = source[create_at:link_at]
        role = 'mp6_rt_scene_classify_asset(modelId, fn_8000C1B4(hsfData));'
        self.assertLess(create.index('fn_80020DCC(modelId, modelP->mallocNo);'), create.index(role))
        self.assertIn('modelP->attr = linkModelP->attr;', source[link_at:])

    def test_stock_shadow_fallback_uses_authored_flags(self):
        decomp = apply_patches.require_pinned_decomp()
        manager = apply_patches.generated_source(decomp, 'src/game/hsfman.c')
        first = manager.index('static void Hu3DShadowExec(BOOL bgColorF)\n{')
        self.assertIn('if ((modelP->attr & (1 << 2))', manager[first:])
        self.assertNotIn('mp6_rt_scene_ui_model(modelP)', manager[first:])
        draw = apply_patches.generated_source(decomp, 'src/game/hsfdraw.c')
        stock = re.search(r'^static void FaceDrawShadow\([^;{}]*\)\n\{(.*?)^\}', draw, re.M | re.S)
        self.assertIsNotNone(stock)
        stock = stock.group(1)
        self.assertIn('if(!(constDataP->attr & (1 << 10)))', stock)
        self.assertNotIn('shadowModelDrawF && mp6_rt_scene_ui_model', draw)

    def test_tour_marks_the_ui_before_linking_the_cards(self):
        menu = apply_patches.generated_source(apply_patches.require_pinned_decomp(),
                                              'src/REL/mdminidll/menu_setup.c')
        start = menu.index('void fn_1_B3E0(void)\n{')
        stop = menu.index('void fn_1_B610(void)\n{', start)
        cards = menu[start:stop]
        self.assertLess(cards.index('fn_80025A04('), cards.index('mp6_rt_scene_mark_ui('))
        self.assertLess(cards.index('mp6_rt_scene_mark_ui('), cards.index('fn_80025D4C('))

    def test_board_cull_records_camera_visibility_at_the_transform_hook(self):
        decomp = apply_patches.require_pinned_decomp()
        math = apply_patches.generated_source(decomp, 'src/board/math.c')
        hook = math[math.index('static void ObjectCullHook('):math.index('void mbObjCullInit(')]
        self.assertLess(hook.index('ObjectCullUpdate(object, *currMtx);'),
                        hook.index('constant->attr |= MP6_RT_CONST_CAMERA_CULLED;'))
        self.assertIn('!lbl_802C01B0 && (object->flags & HSF_MATERIAL_DISPOFF) && mp6_rt_scene_capturing()', hook)
        draw = apply_patches.generated_source(decomp, 'src/game/hsfdraw.c')
        mesh = draw[draw.index('static void objMesh(HU3D_MODEL *model, HSF_OBJECT *object)\n{'):]
        self.assertLess(mesh.index('constData->attr &= ~MP6_RT_CONST_CAMERA_CULLED;'),
                        mesh.index('hook(object, transform, &MTXBuf[MTXIdx-1], &MTXBuf[MTXIdx]);'))
        self.assertIn('if (hidden || displayOff) {\n                shouldDraw = FALSE;', mesh)

    def test_material_raster_state_scope(self):
        decomp = apply_patches.require_pinned_decomp()
        header = (ROOT / 'include/mp6_rt_material_draw.h').read_text(encoding='utf8')
        draw = apply_patches.generated_source(decomp, 'src/game/hsfdraw.c')
        fixture = ROOT / 'tests/native/rt_material_state_selftest.c'
        with tempfile.TemporaryDirectory(prefix='rt-material-state-') as temporary:
            folder = Path(temporary)
            (folder / 'rt_material_state.inc').write_text(_rt_material_state_fixture(header, draw),
                                                           encoding='utf8')
            executable = folder / 'rt-material-state.exe'
            compiled = subprocess.run([build.ZIG, 'cc', '-std=c99', '-O2', '-UNDEBUG',
                                       '-I', str(folder), str(fixture), '-o', str(executable)],
                                      cwd=ROOT, capture_output=True, text=True, timeout=60)
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_scene_capture(self):
        with tempfile.TemporaryDirectory(prefix='rt-scene-', dir=ROOT / 'build') as temporary:
            executable = Path(temporary) / 'scene.exe'
            compile_result = subprocess.run(
                [build.ZIG, 'cc', *build.COMMON_FLAGS, '-idirafter', 'third_party/aurora/include',
                 '-O2', '-UNDEBUG',
                 'tests/native/raytracing_scene_selftest.c', 'src/hsf/mp6_rt_scene.c',
                 'third_party/aurora/lib/dolphin/mtx/mtx.c',
                 'third_party/aurora/lib/dolphin/mtx/vec.c',
                 '-o', str(executable)],
                cwd=ROOT, capture_output=True, text=True, timeout=90)
            self.assertEqual(compile_result.returncode, 0, compile_result.stderr)
            env = {key: value for key, value in os.environ.items() if not key.startswith('MP6_RT_')}
            result = subprocess.run([str(executable)], cwd=ROOT, env=env,
                                    capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            omit = subprocess.run([str(executable), '--omit-staff'], cwd=ROOT,
                                  env=dict(env, MP6_RT_OMIT_TWILA_STAFF='1'),
                                  capture_output=True, text=True, timeout=10)
            self.assertEqual(omit.returncode, 0, omit.stdout + omit.stderr)
            geometry = Path(temporary) / 'geometry.txt'
            env.update(MP6_BACKGROUND_QA='1', MP6_RT_DUMP_GEOMETRY=str(geometry), MP6_RT_DUMP_ANY='1',
                       MP6_RT_MASK_QA_OBJECT='rod', MP6_RT_MASKS_OPAQUE='1')
            proof = subprocess.run([str(executable), '--diagnostics'], cwd=ROOT, env=env,
                                   capture_output=True, text=True, timeout=10)
            self.assertEqual(proof.returncode, 0, proof.stdout + proof.stderr)
            self.assertIn('MESH 1 rod 1 0', geometry.read_text())
