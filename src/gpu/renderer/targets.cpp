// Copyright (C) 2026 Jorge Barbosa
// SPDX-License-Identifier: GPL-3.0-only
// Part of naruto-rise-recomp (https://github.com/jorjbarbosa/naruto-rise-recomp); see LICENSE.

// Guest surfaces and resolved texture memory: creation, clears and resolves.

#include "gpu/renderer/targets.h"

#include "gpu/renderer/context.h"
#include "gpu/renderer/passes.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <vector>

namespace gpu
{
    namespace
    {
        plume::RenderMultisampling Multisampling(uint32_t samples)
        {
            plume::RenderMultisampling multisampling;
            multisampling.sampleCount = plume::RenderSampleCounts(samples); // the bits are the counts
            return multisampling;
        }

        void Barrier(plume::RenderCommandList& list, plume::RenderBarrierStages stages, plume::RenderTexture* texture,
            plume::RenderTextureLayout layout)
        {
            list.barriers(stages, plume::RenderTextureBarrier(texture, layout));
        }

        // A barrier that takes a resolved texture out of SHADER_READ (a write or a copy).
        void Barrier(plume::RenderCommandList& list, plume::RenderBarrierStages stages, ResolvedTexture& texture,
            plume::RenderTextureLayout layout)
        {
            Barrier(list, stages, texture.texture.get(), layout);
            texture.readable = false;
        }

        // Reduces an RGBA8 image to a smaller size, each destination pixel the average of the source
        // area it covers (the texels it partly covers weighed by their share), one axis at a time.
        void ReduceArea(const std::vector<uint8_t>& source, uint32_t sourceWidth, uint32_t sourceHeight,
            std::vector<uint8_t>& dest, uint32_t destWidth, uint32_t destHeight)
        {
            // The source texels under each destination texel of one axis, with their weights.
            struct Tap
            {
                uint32_t texel;
                float weight;
            };
            auto taps = [](uint32_t sourceSize, uint32_t destSize) {
                std::vector<std::vector<Tap>> all(destSize);
                double ratio = double(sourceSize) / destSize;
                for (uint32_t i = 0; i < destSize; i++)
                {
                    double begin = i * ratio;
                    double end = std::min((i + 1) * ratio, double(sourceSize));
                    for (uint32_t texel = uint32_t(begin); texel < end; texel++)
                    {
                        double covered = std::min(end, texel + 1.0) - std::max(begin, double(texel));
                        if (covered > 0)
                            all[i].push_back({ texel, float(covered / ratio) });
                    }
                }
                return all;
            };
            std::vector<std::vector<Tap>> columns = taps(sourceWidth, destWidth);
            std::vector<std::vector<Tap>> rows = taps(sourceHeight, destHeight);

            std::vector<float> narrow(size_t(destWidth) * sourceHeight * 4);
            for (uint32_t y = 0; y < sourceHeight; y++)
                for (uint32_t x = 0; x < destWidth; x++)
                    for (const Tap& tap : columns[x])
                        for (uint32_t channel = 0; channel < 4; channel++)
                            narrow[(size_t(y) * destWidth + x) * 4 + channel] +=
                                tap.weight * source[(size_t(y) * sourceWidth + tap.texel) * 4 + channel];
            dest.assign(size_t(destWidth) * destHeight * 4, 0);
            for (uint32_t y = 0; y < destHeight; y++)
                for (uint32_t x = 0; x < destWidth; x++)
                    for (uint32_t channel = 0; channel < 4; channel++)
                    {
                        float sum = 0.0f;
                        for (const Tap& tap : rows[y])
                            sum += tap.weight * narrow[(size_t(tap.texel) * destWidth + x) * 4 + channel];
                        dest[(size_t(y) * destWidth + x) * 4 + channel] =
                            uint8_t(std::clamp(std::lround(sum), 0l, 255l));
                    }
        }
    }

    void Targets::MakeReadable(plume::RenderCommandList& list, ResolvedTexture& texture)
    {
        if (texture.readable)
            return;
        Barrier(list, plume::RenderBarrierStage::GRAPHICS, texture.texture.get(), plume::RenderTextureLayout::SHADER_READ);
        texture.readable = true;
    }

    Targets::Surface& Targets::EnsureSurface(const SurfaceDesc& desc)
    {
        auto it = surfaces_.find(desc.key);
        if (it != surfaces_.end())
        {
            if (it->second.desc == desc)
                return it->second;
            RetireSurface(desc.key);
        }

        plume::RenderDevice& device = context_.Device();
        Surface surface;
        surface.desc = desc;
        surface.samples = HostSamples(desc.samples);
        if (desc.depth)
        {
            surface.texture = device.createTexture(plume::RenderTextureDesc::DepthTarget(scale_.Width(desc.width),
                scale_.Height(desc.height), kDepthFormat, Multisampling(surface.samples)));
            surface.view = surface.texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kDepthFormat));
            surface.framebuffer = device.createFramebuffer(plume::RenderFramebufferDesc(nullptr, 0, surface.texture.get()));
        }
        else
        {
            surface.texture = device.createTexture(plume::RenderTextureDesc::ColorTarget(scale_.Width(desc.width),
                scale_.Height(desc.height), kColorFormat, Multisampling(surface.samples)));
            surface.view = surface.texture->createTextureView(plume::RenderTextureViewDesc::Texture2D(kColorFormat));
            const plume::RenderTexture* attachment = surface.texture.get();
            surface.framebuffer = device.createFramebuffer(plume::RenderFramebufferDesc(&attachment, 1));
        }
        return surfaces_.emplace(desc.key, std::move(surface)).first->second;
    }

    ResolvedTexture& Targets::EnsureResolved(uint32_t address, uint32_t width, uint32_t height, bool depth)
    {
        ResolvedAddress& entry = resolved_[address];
        ResolvedTexture* resolved = nullptr;
        for (auto texture = entry.textures.begin(); texture != entry.textures.end(); ++texture)
        {
            if ((*texture)->width != width || (*texture)->height != height || (*texture)->depth != depth)
                continue;
            if ((*texture)->hostWidth == scale_.Width(width) && (*texture)->hostHeight == scale_.Height(height))
            {
                resolved = texture->get();
                break;
            }
            // Made at another scale: replaced, and started over like a new one. A resolve covers its
            // whole destination in every frame the census saw (the scene's tiles together), so no
            // image is lost past the frame of the change.
            if (texture->get() == entry.latest)
                entry.latest = nullptr;
            context_.Retire(std::shared_ptr<ResolvedTexture>(std::move(*texture)));
            entry.textures.erase(texture);
            resolvedChanges_++;
            break;
        }
        if (resolved == nullptr)
        {
            plume::RenderDevice& device = context_.Device();
            resolved = entry.textures.emplace_back(std::make_unique<ResolvedTexture>()).get();
            resolved->width = width;
            resolved->height = height;
            resolved->hostWidth = scale_.Width(width);
            resolved->hostHeight = scale_.Height(height);
            resolved->depth = depth;
            resolved->format = depth ? kResolvedDepthFormat : kColorFormat;
            // A render target too: the resolve passes draw into it.
            resolved->texture = device.createTexture(
                plume::RenderTextureDesc::ColorTarget(resolved->hostWidth, resolved->hostHeight, resolved->format));
            const plume::RenderTexture* attachment = resolved->texture.get();
            resolved->framebuffer = device.createFramebuffer(plume::RenderFramebufferDesc(&attachment, 1));
            resolved->sampling = passes_.CreateTextureSet(*resolved->texture, nullptr);
            resolved->descriptor = TextureDescriptor(descriptors_, TextureSet::k2D, *resolved->texture);
        }
        if (resolved != entry.latest)
        {
            // New, or back after a resolve of another size or kind took the memory: the image it held
            // is not the memory's any more. It starts over, reading zero where no resolve writes.
            plume::RenderCommandList& list = context_.Commands();
            Barrier(list, plume::RenderBarrierStage::GRAPHICS, *resolved, plume::RenderTextureLayout::COLOR_WRITE);
            context_.SetFramebuffer(resolved->framebuffer.get());
            list.clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 0.0f));
            resolved->region = {};
            entry.latest = resolved;
        }
        return *resolved;
    }

    void Targets::SetScale(const Scale& scale)
    {
        if (scale == scale_)
            return;
        scale_ = scale;
        while (!surfaces_.empty())
            RetireSurface(surfaces_.begin()->first);
    }

    void Targets::SetSampleCounts(const SampleCounts& samples)
    {
        if (samples == samples_)
            return;
        samples_ = samples;
        while (!surfaces_.empty())
            RetireSurface(surfaces_.begin()->first);
    }

    void Targets::RetireSurface(uint32_t key)
    {
        auto it = surfaces_.find(key);
        if (it == surfaces_.end())
            return;
        context_.Retire(std::make_shared<Surface>(std::move(it->second)));
        surfaces_.erase(it);
        lastDraw_ = {};
        for (auto framebuffer = drawFramebuffers_.begin(); framebuffer != drawFramebuffers_.end();)
        {
            if (framebuffer->first.first == key || framebuffer->first.second == key)
            {
                context_.Retire(std::shared_ptr<plume::RenderFramebuffer>(std::move(framebuffer->second)));
                framebuffer = drawFramebuffers_.erase(framebuffer);
            }
            else
            {
                ++framebuffer;
            }
        }
    }

    void Targets::BindForDraw(plume::RenderCommandList& list, const SurfaceDesc& color, const SurfaceDesc& depth)
    {
        if (lastDraw_.framebuffer == nullptr || !(lastDraw_.color == color) || !(lastDraw_.depth == depth))
        {
            // Both first: creating one must not retire the framebuffer of the other.
            Surface* colorSurface = color.key != 0 ? &EnsureSurface(color) : nullptr;
            Surface* depthSurface = depth.key != 0 ? &EnsureSurface(depth) : nullptr;
            std::unique_ptr<plume::RenderFramebuffer>& framebuffer = drawFramebuffers_[{ color.key, depth.key }];
            if (!framebuffer)
            {
                const plume::RenderTexture* attachment = colorSurface != nullptr ? colorSurface->texture.get() : nullptr;
                framebuffer = context_.Device().createFramebuffer(plume::RenderFramebufferDesc(
                    colorSurface != nullptr ? &attachment : nullptr, colorSurface != nullptr ? 1 : 0,
                    depthSurface != nullptr ? depthSurface->texture.get() : nullptr));
            }
            lastDraw_.color = color;
            lastDraw_.depth = depth;
            lastDraw_.colorTexture = colorSurface != nullptr ? colorSurface->texture.get() : nullptr;
            lastDraw_.depthTexture = depthSurface != nullptr ? depthSurface->texture.get() : nullptr;
            lastDraw_.framebuffer = framebuffer.get();
        }
        // Every time: a clear, a resolve or a pass in between may have moved them to other layouts,
        // and on Vulkan the barrier is what orders the writes of a render pass the draw starts again.
        if (lastDraw_.colorTexture != nullptr)
            Barrier(list, plume::RenderBarrierStage::GRAPHICS, lastDraw_.colorTexture, plume::RenderTextureLayout::COLOR_WRITE);
        if (lastDraw_.depthTexture != nullptr)
            Barrier(list, plume::RenderBarrierStage::GRAPHICS, lastDraw_.depthTexture, plume::RenderTextureLayout::DEPTH_WRITE);
        context_.SetFramebuffer(lastDraw_.framebuffer);
    }

    ResolvedTexture* Targets::Resolved(uint32_t address)
    {
        auto it = resolved_.find(address);
        return it != resolved_.end() ? it->second.latest : nullptr;
    }

    void Targets::Clear(const ClearOp& op)
    {
        auto area = [&](const SurfaceDesc& desc) -> std::optional<plume::RenderRect> {
            if (!op.rect)
                return std::nullopt;
            Rect rect = scale_.Map(Intersect(*op.rect, { 0, 0, int32_t(desc.width), int32_t(desc.height) }));
            return plume::RenderRect(rect.left, rect.top, rect.right, rect.bottom);
        };

        plume::RenderCommandList& list = context_.Commands();
        for (const SurfaceDesc& desc : op.colors)
        {
            if (desc.key == 0)
                continue;
            std::optional<plume::RenderRect> rect = area(desc);
            if (rect && rect->isEmpty())
                continue;
            Surface& surface = EnsureSurface(desc);
            Barrier(list, plume::RenderBarrierStage::GRAPHICS, surface.texture.get(), plume::RenderTextureLayout::COLOR_WRITE);
            context_.SetFramebuffer(surface.framebuffer.get());
            list.clearColor(0, plume::RenderColor(op.color[0], op.color[1], op.color[2], op.color[3]),
                rect ? &*rect : nullptr, rect ? 1 : 0);
        }
        if (op.depth.key != 0 && (op.clearDepth || op.clearStencil))
        {
            std::optional<plume::RenderRect> rect = area(op.depth);
            if (rect && rect->isEmpty())
                return;
            Surface& surface = EnsureSurface(op.depth);
            Barrier(list, plume::RenderBarrierStage::GRAPHICS, surface.texture.get(), plume::RenderTextureLayout::DEPTH_WRITE);
            context_.SetFramebuffer(surface.framebuffer.get());
            list.clearDepthStencil(op.clearDepth, op.clearStencil, op.depthValue, op.stencil, rect ? &*rect : nullptr,
                rect ? 1 : 0);
        }
    }

    void Targets::Resolve(const ResolveOp& op)
    {
        // The source rect, within the source and, moved to the destination point, within the
        // destination. A resolve that copies nothing leaves the destination as it is.
        int32_t offsetX = int32_t(op.destX) - op.sourceRect.left;
        int32_t offsetY = int32_t(op.destY) - op.sourceRect.top;
        Rect region = Intersect(op.sourceRect, { 0, 0, int32_t(op.source.width), int32_t(op.source.height) });
        region = Intersect(region,
            { -offsetX, -offsetY, int32_t(op.destWidth) - offsetX, int32_t(op.destHeight) - offsetY });
        if (region.Empty())
            return;
        uint32_t destX = uint32_t(region.left + offsetX);
        uint32_t destY = uint32_t(region.top + offsetY);

        Surface& source = EnsureSurface(op.source);
        ResolvedTexture& dest = EnsureResolved(op.destAddress, op.destWidth, op.destHeight, op.source.depth);
        dest.header = op.destHeader;

        const Rect hostRegion = scale_.Map(region);
        const uint32_t hostX = uint32_t(scale_.EdgeX(int32_t(destX)));
        const uint32_t hostY = uint32_t(scale_.EdgeY(int32_t(destY)));
        CopyRegion(source, dest, hostRegion, hostX, hostY, op.sample);
        FillGap(source, dest, hostRegion, hostX, hostY, op.sample, region.left == 0, region.top == 0);

        Rect written = { int32_t(destX), int32_t(destY), int32_t(destX) + (region.right - region.left),
            int32_t(destY) + (region.bottom - region.top) };
        dest.region = dest.region.Empty() ? written
                                          : Rect{ std::min(dest.region.left, written.left), std::min(dest.region.top, written.top),
                                                std::max(dest.region.right, written.right), std::max(dest.region.bottom, written.bottom) };
        resolvedChanges_++;
    }

    void Targets::CopyRegion(Surface& source, ResolvedTexture& dest, const Rect& region, uint32_t destX, uint32_t destY,
        int32_t sample)
    {
        plume::RenderCommandList& list = context_.Commands();
        if (source.desc.depth || (source.samples > 1 && sample >= 0))
        {
            ResolvePass(source, dest, region, destX, destY, sample);
        }
        else if (source.samples > 1)
        {
            Barrier(list, plume::RenderBarrierStage::COPY, source.texture.get(), plume::RenderTextureLayout::RESOLVE_SOURCE);
            Barrier(list, plume::RenderBarrierStage::COPY, dest, plume::RenderTextureLayout::RESOLVE_DEST);
            const plume::RenderRect rect(region.left, region.top, region.right, region.bottom);
            list.resolveTextureRegion(dest.texture.get(), destX, destY, source.texture.get(), &rect);
        }
        else
        {
            Barrier(list, plume::RenderBarrierStage::COPY, source.texture.get(), plume::RenderTextureLayout::COPY_SOURCE);
            Barrier(list, plume::RenderBarrierStage::COPY, dest, plume::RenderTextureLayout::COPY_DEST);
            const plume::RenderBox box(region.left, region.top, region.right, region.bottom);
            list.copyTextureRegion(plume::RenderTextureCopyLocation::Subresource(dest.texture.get()),
                plume::RenderTextureCopyLocation::Subresource(source.texture.get()), destX, destY, 0, &box);
        }
    }

    void Targets::FillGap(Surface& source, ResolvedTexture& dest, const Rect& region, uint32_t destX, uint32_t destY,
        int32_t sample, bool left, bool top)
    {
        // The first covered column and row of the surface, repeated over the ones before them; the
        // corner from the first covered pixel, since that row starts in the column gap.
        const int32_t gapX = left ? scale_.GapX() : 0;
        const int32_t gapY = top ? scale_.GapY() : 0;
        if ((gapX == 0 && gapY == 0) || region.right - region.left <= gapX || region.bottom - region.top <= gapY)
            return;
        const int32_t column = region.left + gapX;
        const int32_t row = region.top + gapY;
        for (int32_t x = 0; x < gapX; x++)
            CopyRegion(source, dest, { column, region.top, column + 1, region.bottom }, destX + x, destY, sample);
        for (int32_t y = 0; y < gapY; y++)
            CopyRegion(source, dest, { region.left, row, region.right, row + 1 }, destX, destY + y, sample);
        for (int32_t y = 0; y < gapY; y++)
            for (int32_t x = 0; x < gapX; x++)
                CopyRegion(source, dest, { column, row, column + 1, row + 1 }, destX + x, destY + y, sample);
    }

    void Targets::ResolvePass(Surface& source, ResolvedTexture& dest, const Rect& region, uint32_t destX, uint32_t destY,
        int32_t sample)
    {
        if (!source.sampling)
            source.sampling = passes_.CreateTextureSet(*source.texture, source.view.get());
        uint32_t samples = source.samples;
        Passes::Resolve kind = !source.desc.depth ? Passes::Resolve::ColorSample
            : samples > 1                         ? Passes::Resolve::DepthMultisample
                                                  : Passes::Resolve::Depth;

        plume::RenderCommandList& list = context_.Commands();
        Barrier(list, plume::RenderBarrierStage::GRAPHICS, source.texture.get(), plume::RenderTextureLayout::SHADER_READ);
        Barrier(list, plume::RenderBarrierStage::GRAPHICS, dest, plume::RenderTextureLayout::COLOR_WRITE);
        context_.SetFramebuffer(dest.framebuffer.get());
        uint32_t width = uint32_t(region.right - region.left);
        uint32_t height = uint32_t(region.bottom - region.top);
        const plume::RenderViewport viewport{ float(destX), float(destY), float(width), float(height) };
        const plume::RenderRect scissor(int32_t(destX), int32_t(destY), int32_t(destX + width), int32_t(destY + height));
        list.setViewports(&viewport, 1);
        list.setScissors(&scissor, 1);
        // A sample the source lacks wraps around, as on a 2x Xenos surface.
        passes_.DrawResolve(list, kind, *source.sampling, region.left - int32_t(destX), region.top - int32_t(destY),
            uint32_t(std::max(sample, 0)) % samples);
    }

    bool Targets::ReadResolved(uint32_t address, ResolvedImage& image)
    {
        ResolvedTexture* resolved = Resolved(address);
        if (resolved == nullptr || resolved->depth)
            return false;
        constexpr uint32_t kRowAlignment = Context::kTextureRowAlignment;
        uint32_t width = resolved->hostWidth;
        uint32_t height = resolved->hostHeight;
        uint32_t rowBytes = width * kColorBytes;
        uint32_t pitch = (rowBytes + kRowAlignment - 1) / kRowAlignment * kRowAlignment;
        std::unique_ptr<plume::RenderBuffer> buffer =
            context_.Device().createBuffer(plume::RenderBufferDesc::ReadbackBuffer(uint64_t(pitch) * height));

        plume::RenderCommandList& list = context_.Commands();
        Barrier(list, plume::RenderBarrierStage::COPY, *resolved, plume::RenderTextureLayout::COPY_SOURCE);
        list.copyTextureRegion(plume::RenderTextureCopyLocation::PlacedFootprint(buffer.get(), kColorFormat,
                                   width, height, 1, pitch / kColorBytes),
            plume::RenderTextureCopyLocation::Subresource(resolved->texture.get()));
        context_.WaitIdle();
        resolvedChanges_++;

        const uint8_t* data = static_cast<const uint8_t*>(buffer->map());
        if (data == nullptr)
            return false;
        std::vector<uint8_t> rgba(size_t(rowBytes) * height);
        for (uint32_t row = 0; row < height; row++)
            memcpy(rgba.data() + size_t(row) * rowBytes, data + size_t(row) * pitch, rowBytes);
        buffer->unmap();
        image.width = resolved->width;
        image.height = resolved->height;
        image.region = resolved->region;
        if (width == resolved->width && height == resolved->height)
            image.rgba = std::move(rgba);
        else
            ReduceArea(rgba, width, height, image.rgba, resolved->width, resolved->height);
        return true;
    }

    void Targets::ReleaseSurface(uint32_t key)
    {
        // The surface and the backing of its tiled passes.
        for (uint32_t surfaceKey : { key, key | 1 })
            RetireSurface(surfaceKey);
    }

    void Targets::ReleaseTexture(uint32_t address, uint32_t header)
    {
        auto it = resolved_.find(address);
        if (it == resolved_.end())
            return;
        ResolvedAddress& entry = it->second;
        bool released = false;
        for (auto texture = entry.textures.begin(); texture != entry.textures.end();)
        {
            if ((*texture)->header != header)
            {
                ++texture;
                continue;
            }
            if (texture->get() == entry.latest)
                entry.latest = nullptr;
            context_.Retire(std::shared_ptr<ResolvedTexture>(std::move(*texture)));
            texture = entry.textures.erase(texture);
            released = true;
        }
        if (!released)
            return;
        if (entry.textures.empty())
            resolved_.erase(it);
        resolvedChanges_++;
    }

    void Targets::ReleaseResolved(uint32_t begin, uint32_t end)
    {
        for (auto it = resolved_.begin(); it != resolved_.end();)
        {
            if (it->first < begin || it->first >= end)
            {
                ++it;
                continue;
            }
            for (std::unique_ptr<ResolvedTexture>& texture : it->second.textures)
                context_.Retire(std::shared_ptr<ResolvedTexture>(std::move(texture)));
            it = resolved_.erase(it);
            resolvedChanges_++;
        }
    }
}
