"""One ray tracing scene for every camera of a frame: the merge, and the hooks around it."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from tools import build

ROOT = Path(__file__).resolve().parents[1]

# The merge only needs the job description's data members, not the renderer.
GFX_STUB = '''#pragma once
namespace wgpu { struct CommandEncoder {}; struct TextureView {}; }
namespace aurora::gfx { struct EncoderTaskContext; }
'''


class RtSharedScene(unittest.TestCase):
    def test_merge(self):
        with tempfile.TemporaryDirectory(prefix='rt-shared-scene-', dir=ROOT / 'build') as temporary:
            directory = Path(temporary)
            (directory / 'aurora').mkdir()
            (directory / 'aurora' / 'gfx.hpp').write_text(GFX_STUB)
            sdk = ROOT / 'third_party/aurora/include/aurora'
            (directory / 'aurora' / 'raytracing.hpp').write_text((sdk / 'raytracing.hpp').read_text())
            # The one definition of the shared types (the game header includes it by path).
            (directory / 'aurora' / 'raytracing_types.h').write_text(
                '#include "%s"\n' % (sdk / 'raytracing_types.h').as_posix())
            exe = directory / 'test.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', '-I' + str(directory),
                                     '-I' + str(ROOT / 'src/gx'), '-I' + str(ROOT / 'include'),
                                     str(ROOT / 'tests/native/rt_shared_scene_selftest.cpp'), '-o', str(exe)],
                                    capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_helper_and_shader_agree(self):
        helper = (ROOT / 'tools/rt_helper/mp6_rt.cpp').read_text(errors='replace')
        shader = (ROOT / 'tools/rt_helper/raytracing.hlsl').read_text()
        types = (ROOT / 'third_party/aurora/include/aurora/raytracing_types.h').read_text()
        # The flag that turns the scene transform on, on both sides.
        self.assertIn('constexpr uint32_t kEffectSharedScene = 0x8000;', helper)
        self.assertIn('static const uint kEffectSharedScene = 0x8000;', shader)
        # Owner bits sit above the opacity byte in all three places.
        self.assertIn('#define MP6RT_CAMERA_OWNER_SHIFT 8u', types)
        self.assertIn('uint owners = authoredOpacity >> 8;', shader)
        self.assertIn('uint alpha = packedOpacity & 255u;', shader)
        # The constant block's tail: transform, camera bit, owned groups.
        self.assertIn('row_major float3x4 sceneFromView;', shader)
        self.assertLess(shader.index('float projectorCoordinatePad;'), shader.index('row_major float3x4 sceneFromView;'))
        self.assertIn('float sceneFromView[3][4];\n    uint32_t cameraBit;\n    uint32_t ownedGroups;', helper)
        # A follower never builds: it traces the first job's structures.
        follow = helper[helper.index('bool Context::record_follow('):helper.index('bool valid_evaluation(')]
        self.assertNotIn('BuildRaytracingAccelerationStructure', follow)
        self.assertIn('follow.tlas->GetGPUVirtualAddress()', follow)

    def test_single_camera_frames_keep_their_own_scene(self):
        game = (ROOT / 'src/gx/mp6_raytracing.cpp').read_text(errors='replace')
        frame = game[game.index('void describe_frame('):game.index('wgpu::TextureView dispatch(')]
        self.assertIn('if (!every || count < 2) {', frame)
        self.assertIn('MP6_RT_SHARED_SCENE', game)


if __name__ == '__main__':
    unittest.main()
