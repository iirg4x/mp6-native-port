#pragma once

#include <aurora/gfx.hpp>
#include <array>
#include <cstdint>
#include <utility>

#include "ao_tiles_shader.hpp"

namespace mp6::ao {

inline wgpu::ShaderModule tile_module(const wgpu::Device &device) {
    const wgpu::ShaderSourceWGSL source{wgpu::ShaderSourceWGSL::Init{.code = tileShader}};
    const wgpu::ShaderModuleDescriptor desc{.nextInChain = &source, .label = "MP6 AO changed tiles"};
    return device.CreateShaderModule(&desc);
}

// The original fragment entry points, layouts and formats remain unchanged.
// Each pass draws the part of a tile that can change at that stage.
// Clean tiles emit degenerate strips. All three pipelines share one mask.
inline wgpu::RenderPipeline tile_pipeline(const wgpu::Device &device, const wgpu::BindGroupLayout &bindings,
                                          const wgpu::ShaderModule &shader,
                                          const char *entry, const char *vertex) {
    const wgpu::PipelineLayoutDescriptor layout{.bindGroupLayoutCount = 1, .bindGroupLayouts = &bindings};
    const wgpu::VertexAttribute flag{.format = wgpu::VertexFormat::Uint32, .offset = 0, .shaderLocation = 0};
    const wgpu::VertexBufferLayout instances{
        .stepMode = wgpu::VertexStepMode::Instance, .arrayStride = 4, .attributeCount = 1, .attributes = &flag,
    };
    const wgpu::ColorTargetState target{.format = wgpu::TextureFormat::RGBA16Float};
    const wgpu::FragmentState fragment{.module = shader, .entryPoint = entry, .targetCount = 1, .targets = &target};
    const wgpu::RenderPipelineDescriptor desc{
        .label = entry, .layout = device.CreatePipelineLayout(&layout),
        .vertex = {.module = tile_module(device), .entryPoint = vertex, .bufferCount = 1, .buffers = &instances},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleStrip}, .fragment = &fragment,
    };
    return device.CreateRenderPipeline(&desc);
}

inline wgpu::ComputePipeline comparison_pipeline(const wgpu::Device &device) {
    constexpr auto stage = wgpu::ShaderStage::Compute;
    const std::array entries{
        wgpu::BindGroupLayoutEntry{.binding = 0, .visibility = stage, .buffer = {.type = wgpu::BufferBindingType::Uniform}},
        wgpu::BindGroupLayoutEntry{.binding = 1, .visibility = stage,
            .texture = {.sampleType = wgpu::TextureSampleType::UnfilterableFloat, .viewDimension = wgpu::TextureViewDimension::e2D}},
        wgpu::BindGroupLayoutEntry{.binding = 2, .visibility = stage, .buffer = {.type = wgpu::BufferBindingType::Storage}},
        wgpu::BindGroupLayoutEntry{.binding = 3, .visibility = stage, .buffer = {.type = wgpu::BufferBindingType::Storage}},
        wgpu::BindGroupLayoutEntry{.binding = 4, .visibility = stage, .buffer = {.type = wgpu::BufferBindingType::ReadOnlyStorage}},
    };
    const wgpu::BindGroupLayoutDescriptor bindings{.entryCount = entries.size(), .entries = entries.data()};
    const auto bindLayout = device.CreateBindGroupLayout(&bindings);
    const wgpu::PipelineLayoutDescriptor layout{.bindGroupLayoutCount = 1, .bindGroupLayouts = &bindLayout};
    const wgpu::ComputePipelineDescriptor desc{
        .label = "MP6 AO depth changes", .layout = device.CreatePipelineLayout(&layout),
        .compute = {.module = tile_module(device), .entryPoint = "cs_mark"},
    };
    return device.CreateComputePipeline(&desc);
}

// Single ordered GPU stream. The comparison state and the three images are
// allocated and retired as a unit. No CPU readback or frame-number inference.
struct TileImages {
    uint32_t width, height;
    uint32_t columns, rows;
    wgpu::Buffer previous, tiles, previousTiles;
    std::array<wgpu::Texture, 3> images;
    std::array<wgpu::TextureView, 3> views;

    TileImages(const wgpu::Device &device, uint32_t w, uint32_t h, bool grouped = false)
        : width(w), height(h), columns((w + 15) / 16), rows((h + 15) / 16) {
        wgpu::TextureDescriptor desc{
            .label = "MP6 AO tile results",
            .usage = wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::TextureBinding,
            .size = {w, h, 1}, .format = wgpu::TextureFormat::RGBA16Float,
        };
        for (size_t i = 0; i < images.size(); ++i) {
            desc.size.width = grouped && i == 1 ? (w + 3u) / 4u : w;
            desc.size.height = grouped && i == 2 ? (h + 3u) / 4u : h;
            images[i] = device.CreateTexture(&desc);
            views[i] = images[i].CreateView();
        }
        // Five input vectors followed by 64 groups of four exact R32
        // depths per tile. Include padding even for a 1x1 final tile.
        const uint64_t historyBytes = 80 + uint64_t(columns) * rows * 64 * 16;
        const wgpu::BufferDescriptor inputs{
            .label = "MP6 AO compared inputs", .usage = wgpu::BufferUsage::Storage, .size = historyBytes,
        };
        // Draw flags followed by one receiver depth mask per tile. The
        // preceding masks stay read-only while all groups build new ones.
        const wgpu::BufferDescriptor flags{
            .label = "MP6 AO draw flags and receiver depths",
            .usage = wgpu::BufferUsage::Storage | wgpu::BufferUsage::Vertex | wgpu::BufferUsage::CopyDst,
            .size = uint64_t(columns) * rows * 8,
        };
        previous = device.CreateBuffer(&inputs);
        tiles = device.CreateBuffer(&flags);
        previousTiles = device.CreateBuffer(&flags);
    }

    ~TileImages() {
        for (auto &image : images) aurora::gfx::retire_texture(std::move(image));
    }

    void mark(const wgpu::CommandEncoder &encoder, const wgpu::ComputePipeline &pipeline,
              const wgpu::Buffer &uniform, const wgpu::TextureView &depth) {
        std::swap(tiles, previousTiles);
        const std::array entries{
            wgpu::BindGroupEntry{.binding = 0, .buffer = uniform},
            wgpu::BindGroupEntry{.binding = 1, .textureView = depth},
            wgpu::BindGroupEntry{.binding = 2, .buffer = previous},
            wgpu::BindGroupEntry{.binding = 3, .buffer = tiles},
            wgpu::BindGroupEntry{.binding = 4, .buffer = previousTiles},
        };
        const wgpu::BindGroupDescriptor desc{
            .layout = pipeline.GetBindGroupLayout(0), .entryCount = entries.size(), .entries = entries.data(),
        };
        const wgpu::ComputePassDescriptor passDesc{
            .label = "MP6 AO depth changes",
#ifdef AURORA_GPU_STAT_ROWS
            .timestampWrites = aurora::gfx::gpu_pass_timestamps("AO depth changes"),
#endif
        };
        encoder.ClearBuffer(tiles);
        auto pass = encoder.BeginComputePass(&passDesc);
        pass.SetPipeline(pipeline);
        pass.SetBindGroup(0, aurora::gfx::cached_bind_group(desc));
        pass.DispatchWorkgroups(columns, rows);
        pass.End();
    }
};

} // namespace mp6::ao
