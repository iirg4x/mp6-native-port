"""Native renderer stage 1a: model batches drawn from resident geometry.

By default (MP6_NATIVE_MODELS=0 turns it off) FaceDraw draws a batch run with GX2DrawResident (one
24-byte command) instead of copying its display list into the GX stream;
Aurora draws it from geometry uploaded once (third_party/aurora/lib/gx/
resident.cpp). The exit line "[NATIVE-DRAW] N objects resident, ..." counts
them."""
from pathlib import Path
import re
import unittest

from tests.test_frame_resource_lifetimes import function

ROOT = Path(__file__).resolve().parents[1]
AURORA = ROOT / 'third_party/aurora'


def read(path):
    return Path(path).read_text(encoding='utf-8')


class NativeDraw(unittest.TestCase):
    def test_registry(self):
        import subprocess, tempfile
        from tools import build
        with tempfile.TemporaryDirectory(prefix='resident-', dir=ROOT / 'build') as temporary:
            exe = Path(temporary) / 'rr.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', '-Ithird_party/aurora/lib',
                                     'tests/native/resident_registry_selftest.cpp',
                                     'third_party/aurora/lib/gx/resident.cpp', '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('resident registry: PASS', result.stdout)

    def test_facedraw_falls_back_to_gx(self):
        patch = read(ROOT / 'compat/decomp/src__game__hsfdraw.c.patch')
        self.assertEqual(patch.count('+        if (!mp6NativeDrawRun(drawObj, drawCnt, batches, omitRaster)) {'), 2)
        self.assertIn('+            GXCallDisplayList(list, omitRaster ? 0 : mp6HsfDrawBytes(DrawData, drawCnt, batches));', patch)
        self.assertIn('+            GXFastCallDisplayList(list, omitRaster ? 0 : mp6HsfDrawBytes(DrawData, drawCnt, batches));', patch)

    def test_lifetime_hooks(self):
        self.assertIn('mp6_native_models_released(start, end);', read(ROOT / 'src/os/heap_index.c'))
        self.assertIn('mp6_native_models_reset();', read(ROOT / 'src/os/savestate.c'))
        build = read(ROOT / 'tools/build.py')
        # Built everywhere, and its statics (Aurora handles) are host state.
        self.assertEqual(build.count('"src/hsf/mp6_native_draw.c"'), 2)
        draw = read(ROOT / 'src/hsf/mp6_native_draw.c')
        self.assertLess(draw.index('#include "mp6_host_section.h"'), draw.index('static NativeObject *s_table'))

    def test_command_layout_matches_both_walkers(self):
        header = read(AURORA / 'include/dolphin/gx/GXAurora.h')
        self.assertIn('#define GX2_DRAW_RESIDENT 0x1009', header)
        self.assertIn('#define GX2_DRAW_RESIDENT_SAMPLES 0x100D', header)
        source = read(AURORA / 'lib/dolphin/gx/GXAurora.cpp')
        for entry, opcode in (('GX2DrawResident', 'GX2_DRAW_RESIDENT'),
                              ('GX2DrawResidentSamples', 'GX2_DRAW_RESIDENT_SAMPLES'),
                              ('GX2DrawResidentRanges', 'GX2_DRAW_RESIDENT_RANGES')):
            self.assertIn('write_resident_draw(' + opcode + ',', function(source, entry))
        writer = function(source, 'write_resident_draw')
        self.assertIn('GX_WRITE_AURORA(command);', writer)
        self.assertEqual(writer.count('GX_WRITE_U32('), 6)
        decoder = read(AURORA / 'lib/gx/command_processor.cpp')
        self.assertIn('CHECK(pos + 24 <= size, "GX2_DRAW_RESIDENT read overrun");', decoder)
        self.assertIn('subCmd == GX2_DRAW_RESIDENT || subCmd == GX2_DRAW_RESIDENT_SAMPLES', decoder)
        interp = read(ROOT / 'src/gx/frame_interp.c')
        self.assertRegex(interp, r'case GX2_DRAW_RESIDENT_SAMPLES:\s*case GX2_DRAW_RESIDENT:\s*len = 24; break;')
        prefetch = function(read(AURORA / 'lib/gx/gx.cpp'), 'aurora_gx_prefetch_command')
        self.assertIn('#define GX2_DRAW_RESIDENT_RANGES 0x100E', header)
        self.assertIn('subCmd == GX2_DRAW_RESIDENT_RANGES', decoder)
        self.assertRegex(interp, r'case GX2_DRAW_RESIDENT_RANGES:\s*case GX2_DRAW_RESIDENT_SAMPLES:')
        for code in ('GX2_DRAW_RESIDENT', 'GX2_DRAW_RESIDENT_SAMPLES', 'GX2_DRAW_RESIDENT_RANGES'):
            self.assertIn('c.auroraSub == ' + code + ' ||', interp)
            self.assertRegex(prefetch, r'\bsub == ' + code + r'\b')

    def test_four_masked_draws_preserve_layout_and_bindings(self):
        import subprocess
        import tempfile
        from tools import build
        decoder = read(AURORA / 'lib/gx/command_processor.cpp')
        body = function(decoder, 'draw_resident_samples')
        code = r"""
#include <cassert>
#include <cstdint>

struct DrawData { int pipeline, uniformOffset, firstIndex, count; };
struct PipelineConfig { uint16_t msaaSamples, sampleMask; int shader; };

namespace gfx {
unsigned coverage = 0;
unsigned draws = 0;
bool usingUber = false;
int find_gx_masked_pipeline(const PipelineConfig& part, bool uber) {
    assert(uber == usingUber && part.msaaSamples == 4 && part.shader == 123);
    return part.sampleMask;
}
void push_draw_command(const DrawData& cmd) {
    assert(cmd.uniformOffset == 512 && cmd.firstIndex == 42 && cmd.count == 12);
    unsigned mask = cmd.pipeline;
    assert(mask && !(mask & (mask - 1)) && !(coverage & mask));
    coverage |= mask;
    ++draws;
}
}

""" + body + r"""

int main() {
    DrawData draw{1234, 512, 42, 12};
    PipelineConfig key{4, 0, 123};
    for (int i = 0; i < 2; ++i) {
        gfx::coverage = gfx::draws = 0;
        gfx::usingUber = i != 0;
        draw_resident_samples(draw, key, gfx::usingUber);
        assert(gfx::draws == 4 && gfx::coverage == 15);
        assert(draw.pipeline == 1234 && key.sampleMask == 0);
    }
}
"""
        with tempfile.TemporaryDirectory(prefix='coverage-', dir=ROOT / 'build') as directory:
            src = Path(directory) / 'coverage.cpp'
            exe = src.with_suffix('.exe')
            src.write_text(code, encoding='utf-8')
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', str(src), '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_resident_ranges_cover_each_triangle_once(self):
        import subprocess
        import tempfile
        from tools import build
        decoder = read(AURORA / 'lib/gx/command_processor.cpp')
        start = decoder.index('static constexpr u32 MaxRangeIndices = ')
        bound = decoder[start:decoder.index(';', start) + 1]
        body = function(decoder, 'draw_resident_ranges')
        code = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <initializer_list>
using u32 = uint32_t;
namespace gfx {
struct Range { u32 offset, size; };
}
struct DrawData {
    gfx::Range idxRange, uniformRange;
    u32 indexCount;
    int pipeline;
};
namespace gfx {
u32 calls, end;
void push_draw_command(const DrawData& part) {
    assert(part.indexCount && part.indexCount % 3 == 0 && part.indexCount <= 384);
    assert(part.idxRange.size == 4 * part.indexCount && part.idxRange.offset == end);
    assert(part.uniformRange.offset == (calls % 2 == 0 ? 256u : 768u));
    assert(part.uniformRange.size == 444 && part.pipeline == 71);
    ++calls;
    end += part.idxRange.size;
}
}

""" + bound + "\n" + body + r"""

int main() {
    for (u32 size : {3u, 381u, 384u, 387u, 1368u, 1656u, 8076u}) {
        DrawData draw{{148, 4 * size}, {256, 444}, size, 71};
        gfx::end = draw.idxRange.offset;
        gfx::calls = 0;
        draw_resident_ranges(draw, {768, 444});
        assert(draw.indexCount == size && draw.uniformRange.offset == 256);
        assert(gfx::end == 148 + 4 * size && gfx::calls == (size + 383) / 384);
    }
}
"""
        with tempfile.TemporaryDirectory(prefix='ranges-', dir=ROOT / 'build') as directory:
            src = Path(directory) / 'ranges.cpp'
            exe = src.with_suffix('.exe')
            src.write_text(code, encoding='utf-8')
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', str(src), '-o', str(exe)],
                                    cwd=ROOT, capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_widescreen_arrays_follow_the_applied_scale(self):
        draw = read(ROOT / 'src/hsf/mp6_native_draw.c')
        build_fn = function(draw, 'object_build')
        self.assertIn('static_arrays(hsf) ? mp6_widescreen_array_scale(hsf, objPtr) : -1.0f', build_fn)
        self.assertIn('if (object->arrayScale >= 0) {', build_fn)
        lookup = function(draw, 'object_for')
        self.assertIn('same_mesh(object, objPtr)', lookup)
        self.assertIn('!edited_since(object, hsf, objPtr)', lookup)
        since = function(draw, 'edited_since')
        self.assertIn('if (!object->withArrays || object->editCheckTick == mp6_tick_count) return 0;', since)
        self.assertIn('object->arrayScale != mp6_widescreen_array_scale(hsf, objPtr)', since)
        # The widescreen module answers from every registry it edits through.
        extrude = read(ROOT / 'src/hsf/mp6_widescreen_extrude.c')
        query = function(extrude, 'mp6_widescreen_array_scale')
        grow = function(extrude, 'mp6_ws_extend_grow')
        self.assertIn('if (e && mp6_ws_fixed_rim(e))', grow)
        self.assertLess(grow.index('mp6_ws_extend_apply('), grow.index('mp6_ws_rebuild_display_list('))
        self.assertIn('if (!mp6_ws_fixed_rim(e) || !e->rimApplied) return -1', query)
        self.assertIn('scale = e->lastRimScale', query)
        for registry in ('g_mp6WsModels', 'g_mp6WsRepeat', 'g_mp6WsSelective', 'g_mp6WsReposition',
                         'g_mp6WsBorder', 'g_mp6WsSplit', 'g_mp6WsExtend', 'g_mp6WsOuterX', 'g_mp6WsMirrored',
                         'g_mp6WsFloorDup'):
            self.assertIn(registry, query)
        registries = set(re.findall(r'^static MP6WS\w+ (g_mp6Ws\w+)\[', extrude, re.M))
        self.assertEqual(registries - set(re.findall(r'g_mp6Ws\w+', query)), set())

    def test_resident_boxes_are_kept_while_the_arrays_are_static(self):
        decoder = read(AURORA / 'lib/gx/command_processor.cpp')
        known = function(decoder, 'known_resident_box')
        # Only for the geometry's own resident position array, never once stale.
        self.assertIn('entry.stale.load(std::memory_order_relaxed)', known)
        self.assertIn('array.attr == static_cast<u32>(GX_VA_POS) && array.key == bound.data', known)
        # Computed by the same function the first time, keyed by what it reads.
        self.assertIn('box.box = draw_position_bounds(fmt, verts, vertexCount, vtxSize);', known)
        for field in ('box.vtxSize != vtxSize', 'box.layout != layout', 'box.array != bound.data',
                      'box.arraySize != bound.size'):
            self.assertIn(field, known)
        self.assertIn('if (sKnownBox != nullptr && verts == sKnownVerts && count == sKnownBox->vertexCount) '
                      'return sKnownBox->box;', function(decoder, 'draw_position_bounds'))
        # Both whole-array boxes go through the helper; the draw clears what it set.
        self.assertEqual(decoder.count('const auto whole = whole_position_bounds(array);'), 2)
        resident = function(decoder, 'draw_resident')
        self.assertLess(resident.index('known_resident_box('), resident.index('early_reject('))
        self.assertIn('~KnownBoxScope()', resident)

    def test_render_switches_group_and_index_buffer(self):
        render = function(read(AURORA / 'lib/gx/pipeline.cpp'), 'render')
        self.assertIn('pass.SetBindGroup(0, group);', render)
        self.assertIn('wgpu::IndexFormat::Uint32', render)
        self.assertIn('pass.SetBindGroup(0, gfx::g_staticBindGroup);', render)
        decoder = read(AURORA / 'lib/gx/command_processor.cpp')
        resident = function(decoder, 'draw_resident')
        # Never merged. A retained recording that holds one is reused: its
        # ranges are in the resident heaps, which reuse does not rebase.
        self.assertNotIn('retained_note_external_state', resident)
        self.assertIn('A retained recording may hold this draw', resident)
        self.assertIn('.mergeable = !sResidentDraw &&', decoder)
        cmake = read(AURORA / 'cmake/aurora_gx.cmake')
        self.assertIn('lib/gx/resident.cpp', cmake)
        self.assertIn('../lib/gx/resident.cpp', read(AURORA / 'tests/CMakeLists.txt'))


if __name__ == '__main__':
    unittest.main()
