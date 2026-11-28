// Copyright (C) 2026 Jorge Barbosa
// SPDX-License-Identifier: GPL-3.0-only
// Part of naruto-rise-recomp (https://github.com/jorjbarbosa/naruto-rise-recomp); see LICENSE.

// The swap chain, the present of the front buffer and the display clock that paces it.

#include "gpu/renderer/presenter.h"

#include "gpu/renderer/backend.h"
#include "gpu/renderer/context.h"
#include "gpu/renderer/passes.h"
#include "gpu/renderer/targets.h"
#include "gpu/renderer/ui_pass.h"
#include "gpu/settings.h"
#include "log.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace gpu
{
    namespace
    {
        constexpr uint32_t kSwapBuffers = 3;
        constexpr uint32_t kFrameLatency = 1;
        // Longest wait for the swap chain to accept another frame.
        constexpr uint32_t kLatencyWaitMs = 100;
        // DXGI's largest sync interval.
        constexpr uint32_t kMaxSyncInterval = 4;
        // A refresh rate within 1 Hz of a multiple of 60 Hz counts as that multiple (59.94 Hz, 239.76 Hz).
        constexpr uint32_t kRateToleranceMillihertz = 1000;
    }

    Presenter::Presenter(Context& context, bool vsync) : context_(context), vsync_(vsync), backdrop_(context)
    {
        // The identity ramp: 8-bit index i to 10-bit i * 1023 / 255, which the 8-bit back buffer
        // rounds back to i.
        for (uint32_t i = 0; i < 256; i++)
            for (uint32_t channel = 0; channel < 3; channel++)
                ramp_[4 * i + channel] = (i * 1023 + 127) / 255;
    }

    void Presenter::SetVSync(bool vsync)
    {
        if (vsync == vsync_)
            return;
        vsync_ = vsync;
        // Vulkan picks the present mode at the next resize, which needsResize asks for now.
        swapChain_->setVsyncEnabled(vsync);
        refreshMillihertz_ = 0; // the next present logs how frames are paced now
        Log("gpu: vsync %s", vsync ? "on" : "off");
    }

    void Presenter::SetImageFit(ImageFit fit)
    {
        fit_ = fit;
    }

    Presenter::Area Presenter::Shown(uint32_t imageWidth, uint32_t imageHeight, float stretch) const
    {
        uint32_t width = swapChain_->getWidth();
        uint32_t height = swapChain_->getHeight();
        if (width == 0 || height == 0 || imageWidth == 0 || imageHeight == 0)
            return {};
        if (fit_ == ImageFit::Stretch)
            return { 0, 0, width, height };
        double shownWidth = double(imageWidth) * stretch;
        double scale = std::min(double(width) / shownWidth, double(height) / imageHeight);
        // The largest whole multiple, when at least the image's own size fits.
        if (fit_ == ImageFit::Integer && scale >= 1.0)
            scale = std::floor(scale);
        Area area;
        area.width = std::clamp(uint32_t(std::lround(shownWidth * scale)), 1u, width);
        area.height = std::clamp(uint32_t(std::lround(imageHeight * scale)), 1u, height);
        area.x = (width - area.width) / 2;
        area.y = (height - area.height) / 2;
        return area;
    }

    void Presenter::SetGammaRamp(const GammaRamp& ramp)
    {
        for (uint32_t channel = 0; channel < 3; channel++)
            for (uint32_t i = 0; i < 256; i++)
                ramp_[4 * i + channel] = ramp[256 * channel + i] >> kGammaRampShift;
    }

    std::unique_ptr<Presenter> Presenter::Create(Context& context, void* window, const Settings& settings)
    {
        std::unique_ptr<Presenter> presenter(new Presenter(context, settings.vsync));
        presenter->fit_ = settings.imageFit;
        plume::RenderSwapChain* swapChain = (presenter->swapChain_ = CreateSwapChain(context.Queue(),
            static_cast<plume::RenderWindow>(window), kFormat, kSwapBuffers, kFrameLatency)).get();
        if (!IsCreated(swapChain))
        {
            Log("gpu: error: cannot create the swap chain");
            return nullptr;
        }
        // Vulkan picks the present mode from it at the resize that makes the images (D3D12 has them
        // already and ignores it: its presents pass their own interval).
        swapChain->setVsyncEnabled(settings.vsync);
        if (swapChain->needsResize() && !swapChain->resize())
            Log("gpu: the swap chain has no images yet (window %ux%u)", swapChain->getWidth(), swapChain->getHeight());
        presenter->CreateFramebuffers();
        if (UsesPresentSemaphores(*swapChain))
        {
            for (uint32_t i = 0; i < kSwapBuffers; i++)
                presenter->acquired_.push_back(context.Device().createCommandSemaphore());
            presenter->acquiredSubmissions_.resize(kSwapBuffers);
        }
        Log("gpu: swap chain %ux%u, %u images, vsync %s", swapChain->getWidth(), swapChain->getHeight(),
            swapChain->getTextureCount(), settings.vsync ? "on" : "off");
        return presenter;
    }

    void Presenter::CreateFramebuffers()
    {
        framebuffers_.clear();
        rendered_.clear();
        if (swapChain_->isEmpty())
            return;
        for (uint32_t i = 0; i < swapChain_->getTextureCount(); i++)
        {
            const plume::RenderTexture* attachment = swapChain_->getTexture(i);
            framebuffers_.push_back(context_.Device().createFramebuffer(plume::RenderFramebufferDesc(&attachment, 1)));
            if (UsesPresentSemaphores(*swapChain_))
                rendered_.push_back(context_.Device().createCommandSemaphore());
        }
    }

    uint32_t Presenter::RefreshMultiple(uint32_t refreshMillihertz)
    {
        constexpr uint32_t kGuestMillihertz = kVblankRate * 1000;
        uint32_t multiple = (refreshMillihertz + kGuestMillihertz / 2) / kGuestMillihertz;
        if (multiple == 0 ||
            uint32_t(std::abs(int64_t(refreshMillihertz) - int64_t(multiple) * kGuestMillihertz)) > kRateToleranceMillihertz)
            multiple = 0;
        if (refreshMillihertz != refreshMillihertz_)
        {
            refreshMillihertz_ = refreshMillihertz;
            double hertz = refreshMillihertz / 1000.0;
            if (!vsync_)
                Log("gpu: display at %.3f Hz, frames paced by the limiter (vsync off)", hertz);
            else if (!HasSyncInterval(*swapChain_))
                Log("gpu: display at %.3f Hz, frames paced by the limiter (the presents have no interval)", hertz);
            else if (multiple != 0)
                Log("gpu: display at %.3f Hz, frames paced by the display (%u refreshes per 60 Hz vblank)", hertz, multiple);
            else
                Log("gpu: display at %.3f Hz, not a multiple of 60 Hz: frames paced by the limiter", hertz);
        }
        return vsync_ && HasSyncInterval(*swapChain_) ? multiple : 0;
    }

    void Presenter::WaitForRoom()
    {
        // The frame latency object counts the presents that left the queue (shown or replaced). One
        // wait per present keeps the count matched, so with a latency of one this returns once the
        // last present is on screen. A wait that times out stays owed, so the late signal of its
        // present is taken by the next wait instead of releasing a later one early. Without the
        // object, the GPU finishing the last present's work stands in for it.
        while (unmatchedPresents_ != 0)
        {
            LatencyWait wait = WaitForFrameLatency(*swapChain_, kLatencyWaitMs);
            if (wait == LatencyWait::Unavailable)
            {
                context_.WaitSubmission(presentSubmission_);
                unmatchedPresents_ = 0;
                return;
            }
            if (wait == LatencyWait::TimedOut)
            {
                if (!roomTimedOut_)
                {
                    roomTimedOut_ = true;
                    Log("gpu: the swap chain took longer than %u ms to accept a frame", kLatencyWaitMs);
                }
                return;
            }
            unmatchedPresents_--;
        }
    }

    Context::Upload Presenter::UploadRamp()
    {
        static_assert(sizeof(ramp_) == Passes::kRampBytes);
        Context::Upload ramp = context_.Allocate(Passes::kRampBytes, Context::kConstantAlignment);
        memcpy(ramp.data, ramp_.data(), sizeof(ramp_));
        return ramp;
    }

    void Presenter::Submit(const Passes& passes, UiPass& ui, ResolvedTexture* image, float stretch, float blur,
        uint32_t syncInterval)
    {
        plume::RenderCommandSemaphore* acquired = nullptr;
        uint32_t slot = 0;
        if (UsesPresentSemaphores(*swapChain_))
        {
            // The frame's work goes first, so that only the present pass waits for the image.
            context_.Flush();
            slot = nextAcquired_;
            nextAcquired_ = (nextAcquired_ + 1) % uint32_t(acquired_.size());
            context_.WaitSubmission(acquiredSubmissions_[slot]);
            acquired = acquired_[slot].get();
        }
        uint32_t index = 0;
        if (!swapChain_->acquireTexture(acquired, &index))
        {
            // Out of date: the next present makes the swap chain again (needsResize).
            if (!acquireFailed_)
            {
                acquireFailed_ = true;
                Log("gpu: the swap chain gave no image to present");
            }
            context_.Flush();
            return;
        }
        if (acquired != nullptr)
            acquiredSubmissions_[slot] = context_.OpenSubmission();
        plume::RenderTexture* backBuffer = swapChain_->getTexture(index);
        plume::RenderCommandList& list = context_.Commands();
        if (image != nullptr)
            Targets::MakeReadable(list, *image);
        uint32_t width = swapChain_->getWidth();
        uint32_t height = swapChain_->getHeight();
        list.barriers(plume::RenderBarrierStage::GRAPHICS,
            plume::RenderTextureBarrier(backBuffer, plume::RenderTextureLayout::COLOR_WRITE));
        context_.SetFramebuffer(framebuffers_[index].get());
        list.clearColor(0, plume::RenderColor(0.0f, 0.0f, 0.0f, 1.0f));
        if (image != nullptr)
        {
            const Area shown = Shown(image->width, image->height, stretch);
            const plume::RenderViewport viewport{ float(shown.x), float(shown.y), float(shown.width),
                float(shown.height) };
            const plume::RenderRect scissor(int32_t(shown.x), int32_t(shown.y), int32_t(shown.x + shown.width),
                int32_t(shown.y + shown.height));
            list.setViewports(&viewport, 1);
            list.setScissors(&scissor, 1);
            passes.Present(list, *image->sampling, UploadRamp().Reference());
            if (blur > 0.0f)
                backdrop_.Compose(list, passes, blur);
        }
        // Over the whole window, black bars included; not through the gamma ramp.
        ui.Draw(list, width, height);
        list.barriers(plume::RenderBarrierStage::NONE,
            plume::RenderTextureBarrier(backBuffer, plume::RenderTextureLayout::PRESENT));
        plume::RenderCommandSemaphore* rendered = acquired != nullptr ? rendered_[index].get() : nullptr;
        presentSubmission_ = context_.OpenSubmission();
        context_.Flush(acquired, rendered);

        // Tearing is only asked for with vsync off.
        unmatchedPresents_++;
        if (!PresentSwapChain(*swapChain_, index, syncInterval, !vsync_, rendered) && !presentFailed_)
        {
            presentFailed_ = true;
            Log("gpu: Present failed");
        }
    }

    void Presenter::Present(const Passes& passes, UiPass& ui, ResolvedTexture* image, float stretch, uint32_t vblanks,
        uint32_t refreshMillihertz, const std::function<void(bool paced)>& shown)
    {
        if (swapChain_->needsResize())
        {
            context_.WaitIdle();
            framebuffers_.clear();
            if (swapChain_->resize())
                CreateFramebuffers();
            else if (swapChain_->getWidth() != 0 && swapChain_->getHeight() != 0)
                Log("gpu: swap chain resize to %ux%u failed", swapChain_->getWidth(), swapChain_->getHeight());
        }
        if (swapChain_->isEmpty() || framebuffers_.empty())
        {
            // Minimized: the frame's work still runs, and the caller paces itself.
            context_.Flush();
            shown(false);
            return;
        }

        // The blurred image behind the UI, made once for all the presents of this image: the targets
        // keep it across the submissions.
        const float blur = image != nullptr ? ui.Blur() : 0.0f;
        if (blur > 0.0f)
        {
            plume::RenderCommandList& list = context_.Commands();
            Targets::MakeReadable(list, *image);
            backdrop_.Prepare(list, passes, *image, UploadRamp().Reference());
        }

        uint32_t refreshes = vblanks * RefreshMultiple(refreshMillihertz);
        if (refreshes == 0)
        {
            WaitForRoom();
            Submit(passes, ui, image, stretch, blur, vsync_ ? 1 : 0);
            shown(false);
            return;
        }
        // The first present goes once the previous image is on screen, and the caller is released
        // then: it makes its next frame while this one is held and drawn by the GPU, one frame ahead
        // of the display. The other presents of a long hold follow as the queue frees, keeping the
        // owner here until all but the last are on screen.
        uint32_t presents = (refreshes + kMaxSyncInterval - 1) / kMaxSyncInterval;
        for (uint32_t i = 0; i < presents; i++)
        {
            WaitForRoom();
            Submit(passes, ui, image, stretch, blur, refreshes / presents + (i < refreshes % presents ? 1 : 0));
            if (i == 0)
                shown(true);
        }
    }
}
