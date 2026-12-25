/* Adapted from mariopartyrd/partyboard (unlicensed upstream; see docs/PARTYBOARD_PROVENANCE.md).
 * Credit: TwilitRealm. */
// Startup only. The interactive window has no knowledge of graphics pipelines.
#include "settings.hpp"
#include "storybook_view.hpp"

#include <aurora/rmlui.hpp>
#include "lib/gfx/common.hpp"
#include "lib/gfx/render_worker.hpp"
#include "lib/rmlui/WebGPURenderInterface.hpp"
#include "lib/webgpu/gpu_prof.hpp"
#include "lib/window.hpp"
#include <utility>
#include <vector>

#include "mp6_host_section.h"

namespace mp6::ui {
namespace {

// Aurora defers uploads and pipeline creation until the first draw. Exercise
// the book and its remaining textures together on one private pixel, without
// acquiring a surface or making any document interactive.
void prepare_graphics(Rml::Context &context, aurora::rmlui::WebGPURenderInterface &renderer,
                      const std::vector<Rml::Texture> &textures, StorybookView &book)
{
    if (!aurora::gfx::begin_frame()) return;
    aurora::gfx::finish();
    auto target = aurora::webgpu::create_render_texture(1, 1, false);
    auto &manager = context.GetRenderManager();
    const auto viewport = manager.GetViewport();
    renderer.SetWindowSize({1, 1});
    renderer.BeginFrame(target, {}, aurora::rmlui::BaseLayerContent::Transparent);
    manager.PrepareRender({1, 1});

    Rml::Mesh mesh;
    const Rml::ColourbPremultiplied white{255, 255, 255, 255};
    mesh.vertices = {{{0, 0}, white, {0, 0}}, {{1, 0}, white, {1, 0}},
                     {{1, 1}, white, {1, 1}}, {{0, 1}, white, {0, 1}}};
    mesh.indices = {0, 1, 2, 0, 2, 3};
    auto geometry = manager.MakeGeometry(std::move(mesh));
    for (const auto &texture : textures)
        geometry.Render({0, 0}, texture);

    book.prime_paint(context.GetDimensions());

    manager.ResetState();
    renderer.EndFrame();
    manager.SetViewport(viewport);
    renderer.SetWindowSize(context.GetDimensions());
    aurora::gfx::finish();
    aurora::gfx::end_frame([](wgpu::CommandEncoder &encoder) {
        aurora::webgpu::gpu_prof::frame_end(encoder);
        const auto commands = encoder.Finish();
        aurora::webgpu::g_queue.Submit(1, &commands);
        aurora::webgpu::gpu_prof::after_submit();
    });
    aurora::gfx::render_worker::synchronize();
}

} // namespace

void SettingsWindow::preload_resources()
{
    auto *context = aurora::rmlui::get_context();
    auto *renderer = static_cast<aurora::rmlui::WebGPURenderInterface *>(Rml::GetRenderInterface());
    if (!context || !renderer) return;

    // Match the full native window even if the game uses an inset viewport.
    // Restore the original dimensions before the first game or overlay frame.
    const auto originalDimensions = context->GetDimensions();
    const auto windowSize = aurora::window::get_window_size();
    if (windowSize.native_fb_width && windowSize.native_fb_height)
        context->SetDimensions({int(windowSize.native_fb_width), int(windowSize.native_fb_height)});
    const auto textures = StorybookView::preload_resources(*context);
    aurora::rmlui::discard_predecoded_images();

    // Prime shared fonts and style caches without showing or focusing a menu.
    // The playable document will bind to the current preferences at creation.
    {
        SettingsWindow warmup(true);
        warmup.mDocument->UpdateDocument();
        if (warmup.mList)
            warmup.update_storybook();
        prepare_graphics(*context, *renderer, textures, *warmup.mStorybook);
    }
    context->SetDimensions(originalDimensions);
    renderer->SetWindowSize(originalDimensions);
    context->Update();
}

// Run once at the transition to gameplay, outside the render loop. The first
// in-game open can reuse this book's text and geometry at native resolution.
void SettingsWindow::prepare_for_game()
{
    if (!mInGame || !mList || presenting()) return;
    auto *context = aurora::rmlui::get_context();
    auto *renderer = static_cast<aurora::rmlui::WebGPURenderInterface *>(Rml::GetRenderInterface());
    if (!context || !renderer) return;

    update_storybook();
    prepare_graphics(*context, *renderer, {}, *mStorybook);
}

} // namespace mp6::ui
