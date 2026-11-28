// Copyright (C) 2026 Jorge Barbosa
// SPDX-License-Identifier: GPL-3.0-only
// Part of naruto-rise-recomp (https://github.com/jorjbarbosa/naruto-rise-recomp); see LICENSE.

#pragma once

#include "gpu/renderer/descriptors.h"
#include "gpu/renderer/renderer.h"

#include <plume_render_interface.h>

#include <cstdint>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace gpu
{
    class Context;
    class Targets;
    namespace textures
    {
        struct Format;
    }

    // The descriptor indices a draw's shaders read a fetch slot through; the defaults read as zero.
    struct TextureBinding
    {
        uint32_t texture2D = Descriptors::kNullTexture;
        uint32_t textureCube = Descriptors::kNullTexture;
        uint32_t sampler = 0;
    };

    // The host copies of the guest textures the draws sample, by (GPU address, layout key), filled
    // from the uploads the guest side posts when their memory changes. Owner thread only.
    class Textures
    {
    public:
        // anisotropy: Settings::anisotropy, the filter of the trilinear fetches of uploaded textures
        // (0: the title's).
        Textures(Context& context, Targets& targets, Descriptors& descriptors, uint32_t anisotropy);

        // The filter of the trilinear fetches from now on, as in the constructor; moves Changes().
        void SetAnisotropy(uint32_t anisotropy);

        // Creates the texture on first use and records the copy of every level and face.
        void Upload(const TextureUpload& upload);
        // Releases the textures uploaded from the GPU addresses [begin, end), once the GPU no longer
        // uses them.
        void Release(uint32_t begin, uint32_t end);
        // The descriptor indices of a fetch slot's texture, recording the barrier that makes it
        // readable. A texture that is missing or not covered reads as zero. The answer and the barrier
        // hold for the draws that follow while Changes() stays the same, so a texture bound again
        // before then is answered from memory, with no barrier.
        TextureBinding Bind(plume::RenderCommandList& list, const DrawTexture& texture);
        // A number that moves whenever Bind may answer differently for the same texture or has to
        // record its barrier again: an upload, a release, a filter change, or a change to the resolved
        // textures.
        uint64_t Changes() const;

    private:
        struct Texture
        {
            const textures::Format* format = nullptr;
            bool cube = false;
            std::unique_ptr<plume::RenderTexture> texture;
            TextureViews views; // released before the texture
            // In SHADER_READ with no upload since: the draws that sample it need no barrier.
            bool readable = false;
        };
        using Key = std::pair<uint32_t, uint64_t>;

        // A texture bound while Changes() was at `changes`, with its binding: good while Changes()
        // stays there, since the binding and its barrier hold until then.
        struct Remembered
        {
            DrawTexture texture;
            TextureBinding binding;
            uint64_t changes = UINT64_MAX; // none: Changes() never reaches it
        };
        // Slots of remembered_: one texture each, the later of two with the same slot replacing the
        // earlier. A frame binds a few hundred different textures between changes.
        static constexpr uint32_t kRememberedBits = 10;

        Texture* Create(const TextureUpload& upload, const textures::Format& format);
        // The slot of remembered_ a texture goes in.
        static size_t RememberedSlot(const DrawTexture& texture);
        // Bind without remembered_: the descriptors looked up, created on first use.
        TextureBinding Find(plume::RenderCommandList& list, const DrawTexture& texture);

        Context& context_;
        Targets& targets_;
        Descriptors& descriptors_;
        // The anisotropic field of SamplerState::filter the trilinear fetches take (0: the title's).
        uint32_t anisotropyField_ = 0;
        std::map<Key, std::unique_ptr<Texture>> textures_; // ordered by address, for Release
        uint64_t changes_ = 0; // uploads, releases and filter changes
        // The textures bound since Changes() last moved, which Bind answers without looking them up.
        std::vector<Remembered> remembered_ = std::vector<Remembered>(size_t(1) << kRememberedBits);
    };
}
