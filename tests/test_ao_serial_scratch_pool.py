"""CPU and source-contract checks for serial AO scratch leases."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from tools import build


ROOT = Path(__file__).resolve().parents[1]


CPP_TEST = r"""
#include "ao_serial_scratch_pool.hpp"

#include <cassert>
#include <memory>

struct FakeScratch {
    static int constructed;
    static int destroyed;

    int width;
    int height;
    int format;
    int marker;

    FakeScratch(int w, int h, int f, int m) : width(w), height(h), format(f), marker(m) {
        ++constructed;
    }
    ~FakeScratch() { ++destroyed; }
};

int FakeScratch::constructed = 0;
int FakeScratch::destroyed = 0;

using Pool = mp6::ao::SerialScratchPool<FakeScratch>;

int main() {
    int creates = 0;
    auto make = [&](int width, int height, int format, int marker) {
        ++creates;
        return std::make_shared<FakeScratch>(width, height, format, marker);
    };

    Pool pool;
    auto matches640 = [](const FakeScratch &value) {
        return value.width == 640 && value.height == 360 && value.format == 1;
    };

    // A released lease leaves the pool's sole cached owner, so a serial
    // acquire reuses identity and does not allocate in the hot loop.
    auto first = pool.acquire(matches640, [&] { return make(640, 360, 1, 11); });
    FakeScratch *firstIdentity = first.get();
    first.reset();
    for (int i = 0; i < 1000; ++i) {
        auto lease = pool.acquire(matches640, [&] { return make(640, 360, 1, 11); });
        assert(lease.get() == firstIdentity);
    }
    assert(creates == 1);

    // An outstanding producer/consumer lease forces a distinct object. The
    // old object retains its data while the new object is modified.
    auto oldLease = pool.acquire(matches640, [&] { return make(640, 360, 1, 11); });
    oldLease->marker = 77;
    auto overlapLease = pool.acquire(matches640, [&] { return make(640, 360, 1, 22); });
    assert(overlapLease.get() != oldLease.get());
    overlapLease->marker = 88;
    assert(oldLease->marker == 77);
    assert(overlapLease->marker == 88);

    // A dimensions/format mismatch replaces the idle cached object.
    overlapLease.reset();
    auto replacement = pool.acquire(
        [](const FakeScratch &value) {
            return value.width == 1280 && value.height == 720 && value.format == 2;
        },
        [&] { return make(1280, 720, 2, 33); });
    assert(replacement.get() != firstIdentity);
    assert(replacement->width == 1280 && replacement->height == 720 && replacement->format == 2);

    // Reset drops only the pool owner; a live lease remains valid and keeps
    // the object alive until that lease is released.
    int destroyedBeforeReset = FakeScratch::destroyed;
    FakeScratch *resetIdentity = replacement.get();
    pool.reset();
    assert(!pool.retained());
    assert(replacement.get() == resetIdentity && replacement->marker == 33);
    assert(FakeScratch::destroyed == destroyedBeforeReset);

    // A failed/null replacement must not invalidate an outstanding old lease
    // or mutate its data, even though the pool's cached owner is cleared.
    auto outstanding = replacement;
    outstanding->marker = 44;
    auto failed = pool.acquire(
        [](const FakeScratch &) { return true; },
        []() -> std::shared_ptr<FakeScratch> { return {}; });
    assert(!failed);
    assert(!pool.retained());
    assert(outstanding->marker == 44);
    outstanding.reset();
    replacement.reset();
    assert(FakeScratch::destroyed == destroyedBeforeReset + 1);

    // Destruction occurs once the last lease and the pool owner disappear.
    int destroyedBeforeScope = FakeScratch::destroyed;
    {
        Pool scoped;
        auto lease = scoped.acquire(
            [](const FakeScratch &value) { return value.width == 32 && value.height == 32; },
            [&] { return make(32, 32, 7, 55); });
        scoped.reset();
        assert(FakeScratch::destroyed == destroyedBeforeScope);
        lease.reset();
        assert(FakeScratch::destroyed == destroyedBeforeScope + 1);
    }
    assert(FakeScratch::constructed == creates);
    return 0;
}
"""


class AoSerialScratchPoolTests(unittest.TestCase):
    def test_executable_serial_lease_lifecycle(self):
        self.run_cpp(CPP_TEST)

    def test_ordered_images_across_cameras_resizes_and_hidden_frames(self):
        source = (ROOT / "src/gx/ambient_occlusion.cpp").read_text(encoding="utf-8")
        worker = source[source.index("struct ScratchImage {"):source.index("struct Job {")]
        self.run_cpp(r"""
#include <memory>
#include <cassert>
#include <utility>
#include <cstdint>
struct Job {};
unsigned allocated = 0, retired = 0;
namespace wgpu {
struct TextureView { unsigned id; };
struct TextureDescriptor { struct { unsigned width, height; } size; unsigned format = 0; };
struct Texture {
    unsigned width, height, id, format;
    unsigned GetFormat() const { return format; }
    unsigned GetWidth() const { return width; }
    unsigned GetHeight() const { return height; }
    TextureView CreateView() const { return {id}; }
};
struct Device {
    Texture CreateTexture(const TextureDescriptor *d) const {
        return {d->size.width, d->size.height, ++allocated, d->format};
    }
};
}
namespace gfx { void retire_texture(wgpu::Texture) { ++retired; } }
""" + worker + r"""
int main() {
    const wgpu::Device device;
    Image a, b, c, d, e;
    g_blurScratch.acquire(a, device, {{1200, 750}});
    g_blurScratch.acquire(b, device, {{1200, 750}});
    assert(a == b && allocated == 1);
    g_blurScratch.acquire(c, device, {{1200, 720}});
    assert(c != a && a->view.id == 1 && c->view.id == 2);
    g_blurScratch.acquire(d, device, {{960, 720}});
    assert(d != c && allocated == 3 && !retired);
    b.reset();
    assert(!retired);
    a.reset();
    assert(retired == 1);
    c.reset();
    d.reset();
    assert(g_blurScratch.last.expired() && retired == allocated);
    g_blurScratch.acquire(e, device, {{960, 720}});
    assert(e->view.id == 4);
    g_blurScratch = {};
    assert(e->view.id == 4 && retired == 3);
    e.reset();
    assert(retired == allocated);

    Job one, two, three;
    const wgpu::TextureDescriptor depth{{1200, 750}, 1};
    g_depthScratch.acquire(a, device, depth, &one, 5);
    g_depthScratch.acquire(b, device, depth, &two, 5);
    assert(a != b); // Earlier composite has not been encoded yet.
    b->finish(two);
    g_depthScratch.acquire(c, device, depth, &three, 5);
    assert(c == b);
    b->finish(two); // A skipped camera must not release another camera's lease.
    g_depthScratch.acquire(d, device, depth, &two, 5);
    assert(c != d);
    g_depthScratch.acquire(e, device, depth, &one, 6);
    assert(e == d); // The hidden frame had no composite.
    e->finish(one);
    g_depthScratch.acquire(a, device, {{1200, 750}, 2}, &two, 6);
    assert(a != e && a->texture.GetFormat() == 2);
    g_depthScratch.acquire(e, device, depth, &one, 6);
    assert(e == d); // Fall back to this slot when sizes or formats alternate.
    g_signalScratch.acquire(c, device, depth, &three, 6);
    assert(c != e && c != a);
    a.reset(); b.reset(); c.reset(); d.reset(); e.reset();
    assert(g_depthScratch.last.expired() && g_signalScratch.last.expired() && retired == allocated);
}
""")

    def run_cpp(self, program):
        with tempfile.TemporaryDirectory(prefix="ao-serial-scratch-", dir=ROOT / "build") as folder:
            directory = Path(folder)
            source = directory / "serial_scratch_selftest.cpp"
            source.write_text(program, encoding="utf-8")
            exe = directory / "serial-scratch-selftest.exe"
            result = subprocess.run(
                [build.ZIG, "c++", "-std=c++20", "-O2", "-UNDEBUG",
                 "-I" + str(ROOT / "src/gx"), str(source), "-o", str(exe)],
                capture_output=True, text=True, timeout=90,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_pool_header_contract_is_serial_and_non_destructive(self):
        header = (ROOT / "src/gx/ao_serial_scratch_pool.hpp").read_text(encoding="utf-8")
        self.assertIn("std::shared_ptr<T> cached;", header)
        self.assertIn("cached.use_count() != 1", header)
        self.assertIn("cached = std::forward<Create>(create)();", header)
        self.assertIn("void reset() { cached.reset(); }", header)
        self.assertNotIn("std::mutex", header)
        self.assertNotIn("std::vector", header)

    def test_ambient_source_contract_keeps_serial_lease_until_draw_end(self):
        source = (ROOT / "src/gx/ambient_occlusion.cpp").read_text(encoding="utf-8")
        composite = source.split("void composite(", 1)[1].split("void foliage_seed(", 1)[0]
        # The composite draws through draw_composite before releasing its lease.
        draw = composite.index("draw_composite(ctx, pass, job.composite")
        lease_reset = composite.index("end_lease(job);")
        end_lease = source.split("void end_lease(Job &job) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("job.upstream.scratch.reset();", end_lease)
        available = composite.index("job.available.store(true, std::memory_order_release);")
        self.assertLess(draw, lease_reset)
        self.assertLess(lease_reset, available)
        shutdown = source.split('extern "C" void mp6_ao_shutdown', 1)[1]
        self.assertIn("gfx::synchronize();", shutdown)
        self.assertLess(shutdown.index("gfx::synchronize();"), shutdown.index("job.upstream = {};"))

        # Scratch is a worker-side upstream resource. The game-thread apply
        # path may select a Job, but must not acquire/reset the shared pool.
        apply = source.split("extern \"C\" void mp6_ao_apply", 1)[1].split(
            "extern \"C\" void mp6_ao_shutdown", 1
        )[0]
        self.assertNotIn("scratch", apply)
        self.assertNotIn("release_idle_scratch", apply)

    def test_native_source_contract_uses_per_job_uniforms_and_shared_scratch(self):
        source = (ROOT / "src/gx/xegtao/native.hpp").read_text(encoding="utf-8")
        resources = source.split("struct Resources {", 1)[1].split("};", 1)[0]
        self.assertIn("wgpu::Buffer constants, adapter;", resources)
        self.assertIn("std::shared_ptr", resources)
        self.assertIn("std::shared_ptr<Scratch> scratch;", resources)
        self.assertNotIn("SerialScratchPool", resources)
        self.assertNotIn("wgpu::Buffer uniform", resources)

        pipeline = source.split("class Pipeline {", 1)[1]
        self.assertIn("SerialScratchPool", pipeline)
        self.assertIn("release_idle_scratch", pipeline)

        # Uniform buffers remain per-Resources/per-Job; the serial pool is only
        # for the shared texture bundle and must not replace those bindings.
        self.assertIn("r.constants", pipeline)
        self.assertIn("r.adapter", pipeline)

    def test_game_thread_enqueue_order_seals_encoder_before_composite(self):
        source = (ROOT / "src/gx/ambient_occlusion.cpp").read_text(encoding="utf-8")
        apply = source.split('extern "C" void mp6_ao_apply', 1)[1].split(
            'extern "C" void mp6_ao_shutdown', 1
        )[0]
        task = apply.index("gfx::push_frame_effect_task(g_taskType")
        note = apply.index("mp6_fi_note_ao(view)")
        composite = apply.index("gfx::push_frame_effect_draw(g_drawType")
        self.assertLess(task, note)
        self.assertLess(note, composite)
        renderer = (ROOT / "third_party/aurora/lib/gfx/common.cpp").read_text(encoding="utf-8")
        enqueue = renderer.split("static bool push_encoder_task_impl(", 1)[1].split("\n}", 1)[0]
        self.assertLess(enqueue.index("gx::fifo::drain()"), enqueue.index("enqueue_pass("))


if __name__ == "__main__":
    unittest.main()
