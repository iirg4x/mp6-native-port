"""Compile real frame-resource functions against deterministic lifetime oracles."""
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
from tools import build

ROOT = Path(__file__).resolve().parents[1]


def function(source, name):
    match = re.search(r'^([A-Za-z_][^\n;{}]*\b' + re.escape(name) + r'\((?:[^;{}]|\{\})*?\)\s*(?:noexcept\s*)?\{.*?^\})', source, re.M | re.S)
    if not match:
        raise AssertionError('Missing function: ' + name)
    return match.group(1)


def declaration(source, name):
    start = source.index(f'struct {name} {{')
    return source[start:source.index('\n};', start)+3]


def frame_stream_source(common):
    return '\n'.join([
        declaration(common, 'FrameStream'), declaration(common, 'StreamReservation'),
        *(function(common, name) for name in ('frame_stream_size', 'frame_stream_target',
                                             'reserve_frame_stream', 'append_frame_stream', 'frame_stream_data')),
    ])


class FrameResourceLifetimes(unittest.TestCase):
    def test_actual_frame_and_attachment_lifetimes(self):
        renderer = ROOT / 'third_party/aurora'
        common = (renderer / 'lib/gfx/common.cpp').read_text()
        header = (renderer / 'lib/gfx/common.hpp').read_text()
        with tempfile.TemporaryDirectory(prefix='frame-lifetimes-', dir=ROOT / 'build') as tmp:
            folder = Path(tmp)
            parts = {
                'frame_ops': ['current_high_water', 'capture_frame_op', 'enqueue_op', 'recycle_frame_packet'],
                'offscreen_target': ['begin_offscreen_target', 'end_color_pass'],
                'bindings': ['cached_bind_group', 'expire_cached_bind_groups'],
                'retained_streams': ['retained_begin_record', 'retained_restore_buffers', 'copy_region'],
            }
            for filename, names in parts.items():
                (folder / (filename + '.inc')).write_text('\n'.join(function(common, n) for n in names))
            # Trace host copies. The stand-in encoder reads staging to
            # validate the bytes that the actual GPU-side copy would consume.
            buffer = header[header.index('class ByteBuffer {'):header.index('} // namespace aurora')]
            buffer = buffer.replace('std::memcpy(', 'memcpy(').replace('memcpy(', 'checked_host_copy(')
            (folder / 'buffer.inc').write_text(buffer)
            stream = frame_stream_source(common).replace('std::memcpy(', 'checked_host_copy(')
            (folder / 'frame_stream.inc').write_text(stream)
            overflow = '\n'.join([declaration(common, 'OverflowBuffer'), *(
                function(common, name) for name in ('prepare_frame_overflow', 'upload_frame_tail', 'upload_frame_overflow')
            )])
            (folder / 'overflow.inc').write_text(overflow.replace('std::memcpy(', 'checked_host_copy('))
            texture = (renderer / 'lib/gfx/texture.hpp').read_text()
            (folder / 'upload_page.inc').write_text('\n'.join((
                declaration(texture, 'TextureUpload'), function(common, 'copy_texture_rows'),
                declaration(common, 'TextureUploadPage'))))
            (folder / 'packed_upload.inc').write_text('\n'.join((
                function(common, 'queue_texture_upload'), function(common, 'write_packed_texture'))))
            gpu = (renderer / 'lib/webgpu/gpu.cpp').read_text()
            (folder / 'present_bindings.inc').write_text(function(gpu, 'resample_present_bind_group'))
            post = (renderer / 'lib/webgpu/post.cpp').read_text()
            (folder / 'bloom_resources.inc').write_text('\n'.join((
                post[post.index('constexpr uint32_t MaxLevels'):post.index('// The chain asked for')],
                declaration(post, 'Params'), declaration(post, 'Level'),
                post[post.index('wgpu::Buffer g_uniforms;'):post.index('wgpu::Texture g_blackTexture;')])))
            (folder / 'bloom_passes.inc').write_text(function(post, 'ensure_levels') + '\n' + function(post, 'bloom'))
            exe = folder / 'test.exe'
            result = subprocess.run([build.ZIG, 'c++', '-std=c++20', '-O2', '-UNDEBUG', '-I'+str(folder),
                str(ROOT / 'tests/native/frame_resource_lifetimes_selftest.cpp'), '-o', str(exe)],
                capture_output=True, text=True, timeout=90)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_shared_platform_sources_and_call_sites(self):
        for unit in ('include/aurora/gfx.hpp', 'lib/gfx/common.cpp', 'lib/gfx/common.hpp', 'lib/gfx/texture.hpp',
                     'lib/gfx/tex_copy_conv.cpp', 'lib/rmlui/WebGPURenderInterface.cpp'):
            self.assertEqual((ROOT/'third_party/aurora'/unit).read_text(),
                             (ROOT/'third_party/aurora'/unit).read_text(), unit)
        # gpu.cpp also contains intentionally different platform presentation policies.
        for name in ('resample_present_bind_group', 'create_copy_bind_group'):
            self.assertEqual(function((ROOT/'third_party/aurora/lib/webgpu/gpu.cpp').read_text(), name),
                             function((ROOT/'third_party/aurora/lib/webgpu/gpu.cpp').read_text(), name))
        common = (ROOT/'third_party/aurora/lib/gfx/common.cpp').read_text()
        self.assertNotIn('frame.ops', common)
        self.assertIn('static std::atomic_uint32_t g_frameIndex', common)
        self.assertIn('recycle_frame_packet(packet)', function(common, 'end_frame'))
        self.assertIn('recycle_frame_packet(frame)', function(common, 'begin_frame'))
        self.assertIn('g_snapshotPassDepth = {};', function(common, 'clear_caches'))
        self.assertIn('g_snapshotPassDepth = {};', function(common, 'shutdown'))
        upload = function(common, 'copy_staging_to_high_water')
        self.assertIn('for (const auto* upload : op.textureUploads)', upload)
        self.assertIn('frame.copied.textureUploadCount = highWater.textureUploadCount', upload)
        self.assertLess(upload.index('write_packed_texture(item)'), upload.index('cmd.CopyBufferToTexture'))
        encode = function(common, 'encode_op')
        self.assertLess(encode.index('copy_staging_to_high_water('), encode.index('render(cmd,'))
        images = (ROOT/'third_party/aurora/lib/gfx/texture.cpp').read_text()
        static = function(images, 'new_static_texture_2d')
        self.assertIn('upload.packed = std::move(converted.data)', static)
        self.assertIn('queue_texture_upload(std::move(upload))', static)
        self.assertIn('if constexpr (UseTextureBuffer)', static)
        self.assertNotIn('!smallSprite', static)
        end = function(common, 'end_frame')
        begin = function(common, 'begin_frame')
        self.assertLess(begin.index('try_enqueue_begin_frame'), begin.index('g_unframedPage.seal()'))
        self.assertLess(begin.index('g_unframedPage.seal()'), begin.index('g_unframedUploads.clear()'))
        unmap = end.index('g_stagingBuffers[stagingSlot].Unmap()')
        self.assertLess(end.index('packet.textureOverflow.seal()'), unmap)
        deferred = end.index('for (const auto& op : packet.deferredOps)')
        reuse = function(common, 'retained_reuse')
        can_reuse = function(common, 'retained_can_reuse')
        for stream in ('verts', 'uniforms', 'indices', 'storage'):
            upload_func = 'upload_frame_tail' if stream in ('verts', 'uniforms') else 'upload_frame_overflow'
            self.assertLess(end.index(f'prepare_frame_overflow(packet.{stream})'), unmap)
            tail_upload = end.index(f'{upload_func}(packet, packet.{stream}')
            self.assertLess(unmap, tail_upload)
            self.assertLess(tail_upload, deferred)
            self.assertIn(f'append_frame_stream(frame.{stream}, (*g_retainedCur).{stream}.data()', reuse)
            self.assertIn(f'now.{stream} == (*g_retainedCur).start.{stream}', can_reuse)
        for active, shared in (('g_indexBuffer', 'sharedIndices'), ('g_storageBuffer', 'sharedStorage'),
                               ('g_staticBindGroup', 'sharedStaticBindGroup')):
            self.assertLess(end.index(f'std::exchange({active},'), deferred)
            self.assertLess(deferred, end.index(f'{active} = std::move({shared})'))
        ui = (ROOT/'third_party/aurora/lib/rmlui/WebGPURenderInterface.cpp').read_text()
        self.assertIn('gfx::end_color_pass(true)', function(ui, 'EndFrame'))
        self.assertIn('gfx::end_color_pass()', function(ui, 'EndActivePass'))
        ao = (ROOT/'src/gx/ambient_occlusion.cpp').read_text()
        self.assertNotIn('job.depth = job.cleanDepth.CreateView()', ao)
        self.assertNotIn('.CreateBindGroup(', ao)
        self.assertIn('job.depth = job.cleanDepth->view', ao)
        self.assertIn('job.cleanDepth.reset()', ao)
        mip = (ROOT/'third_party/aurora/lib/gfx/tex_copy_conv.cpp').read_text()
        self.assertIn('if (ref.generatedMipViews.empty())', function(mip, 'generate_mips'))
        self.assertNotIn('.CreateBindGroup(', function(mip, 'snapshot_depth'))


if __name__ == '__main__':
    unittest.main()
