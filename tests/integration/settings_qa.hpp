// Included only by the generated QA launcher. Never compiled into the game.
#include "settings.hpp"
#include "prelaunch.hpp"
#include "content_setup.hpp"
#include "modal.hpp"
#include "console.hpp"
#include "storybook_view.hpp"
#include "mp6_shadow_quality.h"
#include "lib/rmlui/WebGPURenderInterface.hpp"
#include "lib/webgpu/gpu.hpp"
#include "lib/gfx/render_worker.hpp"
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#include <fmt/format.h>
#include <algorithm>
#include <initializer_list>
#include <stdexcept>
#include <set>
#include <string_view>

extern "C" void mp6_touch_pad_begin_edit(void) {}
#if defined(MP6_SETTINGS_TOUCH_QA)
// The host menu can display Android actions, but cannot launch its file picker.
// Fail if a navigation test accidentally activates either platform operation.
extern "C" int mp6_android_diagnostic_finish(const char *, char *, size_t) { std::abort(); }
extern "C" int mp6_android_diagnostic_files(const char *) { std::abort(); }
#endif

namespace {
class PrelaunchProbe : public mp6::ui::Prelaunch {
public:
    Rml::ElementDocument *document() {return mDocument;}
};
class SettingsProbe : public mp6::ui::SettingsWindow {
public:
    explicit SettingsProbe(bool inGame = false) : SettingsWindow(false, 0, inGame) {}
    Rml::ElementDocument *document() { return mDocument; }
    Rml::Element *root() { return mRoot; }
    mp6::ui::StorybookView *book() { return mStorybook; }
};

void settings_qa_require(bool ok, const char *message)
{
    if (!ok) throw std::runtime_error(message);
    static std::set<std::string> reported;
    if (reported.insert(message).second) printf("[SETTINGS-QA] PASS %s\n", message);
}

void settings_qa_capture(const aurora::webgpu::TextureWithSampler &target, const char *path)
{
    using namespace aurora::webgpu;
    aurora::gfx::render_worker::synchronize();
    const uint32_t width = target.size.width, height = target.size.height;
    const uint32_t pitch = (width * 4 + 255u) & ~255u;
    const uint64_t size = uint64_t(pitch) * height;
    const wgpu::BufferDescriptor bd{.usage = wgpu::BufferUsage::MapRead | wgpu::BufferUsage::CopyDst, .size = size};
    auto buffer = g_device.CreateBuffer(&bd);
    auto encoder = g_device.CreateCommandEncoder();
    wgpu::TexelCopyTextureInfo src{.texture = target.texture};
    wgpu::TexelCopyBufferInfo dst{.layout = {.bytesPerRow = pitch, .rowsPerImage = height}, .buffer = buffer};
    wgpu::Extent3D extent{width, height, 1};
    encoder.CopyTextureToBuffer(&src, &dst, &extent);
    auto commands = encoder.Finish();
    g_queue.Submit(1, &commands);
    bool mapped = false;
    const auto future = buffer.MapAsync(wgpu::MapMode::Read, 0, size, wgpu::CallbackMode::WaitAnyOnly,
        [&](wgpu::MapAsyncStatus status, wgpu::StringView) { mapped = status == wgpu::MapAsyncStatus::Success; });
    g_instance.WaitAny(future, 5000000000ull);
    settings_qa_require(mapped, "GPU readback");
    const auto *pixels = static_cast<const unsigned char *>(buffer.GetConstMappedRange(0, size));
    FILE *file = fopen(path, "wb");
    settings_qa_require(file != nullptr, "capture file");
    fprintf(file, "P6\n%u %u\n255\n", width, height);
    const bool bgra = target.format == wgpu::TextureFormat::BGRA8Unorm || target.format == wgpu::TextureFormat::BGRA8UnormSrgb;
    for (uint32_t y = 0; y < height; ++y) for (uint32_t x = 0; x < width; ++x) {
        const auto *p = pixels + y * pitch + x * 4;
        const unsigned char rgb[]{p[bgra ? 2 : 0], p[1], p[bgra ? 0 : 2]};
        fwrite(rgb, 1, 3, file);
    }
    fclose(file); buffer.Unmap();
}

#include "storybook_qa.hpp"
}
